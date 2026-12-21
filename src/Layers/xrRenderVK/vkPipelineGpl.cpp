// vkPipelineGpl.cpp : graphics pipeline libraries for VK_PipelineManager (-vkgpl).
//
// A pipeline miss that only changes fixed-function state (a new vertex declaration, blend or attachment format set) re-compiles
// shaders the driver has compiled before. With VK_EXT_graphics_pipeline_library the shader-bearing parts (pre-rasterization
// shaders, fragment shader) are compiled once as libraries and a miss links them with the cheap parts (vertex input, fragment
// output) in a fast link. A fast-linked pipeline can run up to ~50% slower on the GPU, so it is provisional: the same background
// worker then builds the optimized monolithic pipeline and the render thread swaps it in (ApplyReadyUpgrades).
//
// Nothing here runs unless the device enabled the extension (HWVK.has_gpl). Every failure path ends in the monolithic build.

#include "stdafx.h"
#include "vkPipeline.h"
#include "vkGplKeys.h"
#include "vkVertexDecl.h" // r5_decl_length
#include "vkLog.h"
#include "vkDebugGate.h"
#include "vkEngineThread.h"

namespace
{
	//	Libraries kept at most (pre-rasterization and fragment-shader together); a longer session keeps linking what it has and
	//	builds the rest monolithically.
	constexpr size_t k_gpl_max_libs = 2048;

	static_assert(R5_GPL_FILL_WIREFRAME == D3DFILL_WIREFRAME, "the GPL key mirrors the polygon mode mapping of r5_polygon_mode");
	static_assert(R5_GPL_BLEND_A2C == 1u, "bit 0 of a blend signature is alpha-to-coverage (r5_blend_sig_a2c)");

	//	Everything the four library keys derive from, read from the stamped key and the shader modules' reflected facts. Mirrors
	//	what VK_PipelineManager::Prepare decides, so a library found under these keys is the one Prepare would have built.
	R5_GplFacts r5_gpl_facts(const VK_PipelineKey& key, VkPipelineLayout layout)
	{
		R5_GplFacts f;
		f.vs_id = key.vs_id;
		f.hs_id = key.hs_id;
		f.ds_id = key.ds_id;
		f.gs_id = key.gs_id;
		f.ps_id = key.ps_id;
		f.decl_uid = key.decl_uid;
		f.layout = u64(uintptr_t(layout));
		f.blend_sig = key.blend_sig;
		f.fill_mode = key.fill_mode;
		f.topology_class = key.topology_class;
		f.patch_control_points = key.patch_control_points;
		f.color_count = key.color_count;
		f.samples = key.samples;
		for (u32 i = 0; i < 4; ++i)
			f.color[i] = u32(key.color[i]);
		f.depth = u32(key.depth);
		f.fill_mode_non_solid = FALSE != HWVK.has_fill_mode_non_solid;
		const bool drop = (0 == key.color_count) && !HWVK.ModuleHasDiscard(key.ps);
		f.drop_fragment = drop;
		const u32 outputs = (VK_NULL_HANDLE == key.ps || drop) ? 0u : HWVK.ModuleFragmentOutputMask(key.ps);
		f.ps_out_mask = outputs;
		f.strip_color = !drop && VK_NULL_HANDLE != key.ps && 0 == key.color_count && 0 != outputs;
		const VkShaderModule rate_writer =
		    (VK_NULL_HANDLE != key.gs) ? key.gs : (VK_NULL_HANDLE != key.ds ? VK_NULL_HANDLE : key.vs);
		f.rate_writer = HWVK.ModuleWritesShadingRate(rate_writer);
		return f;
	}

	u64 r5_gpl_pending_key(const R5_GplKeys& k)
	{
		const u64 a = vk_hash::Fnv1a64(&k.pre, sizeof(k.pre));
		const u64 b = vk_hash::Fnv1a64(&k.fs, sizeof(k.fs));
		return vk_hash::Fnv1a64Word(a, b);
	}

	void r5_log_gpl_create_failure(const char* what, VkResult res)
	{
		static volatile LONG s_reported = 0;
		if (::InterlockedIncrement(&s_reported) <= 8)
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK gpl: %s failed (VkResult %d); the pipeline is built monolithically instead", what, int(res));
	}
}

// ---------------------------------------------------------------------------
// Jobs
// ---------------------------------------------------------------------------

//	A VK_PipelineBuildInfo that outlives its GetGraphics call. The engine objects the live info points at (reflected VS inputs,
//	the declaration's elements, shader names) are copied; the constant table is not, because only the layout lookup reads it and
//	a job carries the resolved layout.
struct VK_PipelineManager::GplJob
{
	VK_PipelineKey key; // stamped
	VkPipelineLayout layout = VK_NULL_HANDLE;
	u64 purge_epoch0 = 0;
	u64 reset_epoch0 = 0;
	VkShaderStageFlags stages = 0;
	bool has_vs_inputs = false;
	xr_vector<VK_VertexInput> vs_inputs;
	xr_vector<D3DVERTEXELEMENT9> elements; // up to and including the terminator; empty = no declaration
	std::string debug_name, vs_name, ps_name;
	bool has_debug_name = false, has_vs_name = false, has_ps_name = false;
	u64 pending_key = 0; // library jobs: the m_gpl_pending entry to release

	VK_PipelineBuildInfo Info() const
	{
		VK_PipelineBuildInfo info;
		info.vs_inputs = has_vs_inputs ? &vs_inputs : nullptr;
		info.d3d_elements = elements.empty() ? nullptr : elements.data();
		info.debug_name = has_debug_name ? debug_name.c_str() : nullptr;
		info.vs_name = has_vs_name ? vs_name.c_str() : nullptr;
		info.ps_name = has_ps_name ? ps_name.c_str() : nullptr;
		info.ctable = nullptr;
		info.stages = stages;
		return info;
	}
};

std::shared_ptr<VK_PipelineManager::GplJob> VK_PipelineManager::GplMakeJob(
    const VK_PipelineKey& key, const VK_PipelineBuildInfo& info, VkPipelineLayout layout, u64 purge_epoch0,
    u64 reset_epoch0) const
{
	auto job = std::make_shared<GplJob>();
	job->key = key;
	job->layout = layout;
	job->purge_epoch0 = purge_epoch0;
	job->reset_epoch0 = reset_epoch0;
	job->stages = info.stages;
	if (info.vs_inputs)
	{
		job->has_vs_inputs = true;
		job->vs_inputs = *info.vs_inputs;
	}
	if (info.d3d_elements)
	{
		const u32 n = r5_decl_length(info.d3d_elements);
		job->elements.assign(info.d3d_elements, info.d3d_elements + n);
		const D3DVERTEXELEMENT9 end = D3DDECL_END();
		job->elements.push_back(end);
	}
	if (info.debug_name)
	{
		job->has_debug_name = true;
		job->debug_name = info.debug_name;
	}
	if (info.vs_name)
	{
		job->has_vs_name = true;
		job->vs_name = info.vs_name;
	}
	if (info.ps_name)
	{
		job->has_ps_name = true;
		job->ps_name = info.ps_name;
	}
	return job;
}

R5_GplKeys VK_PipelineManager::GplKeysFor(const VK_PipelineKey& key, VkPipelineLayout layout)
{
	return r5_gpl_keys(r5_gpl_facts(key, layout));
}

void VK_PipelineManager::GplEnqueueLibraries(const R5_GplKeys& keys, const VK_PipelineKey& key,
                                             const VK_PipelineBuildInfo& info, VkPipelineLayout layout, u64 purge_epoch0,
                                             u64 reset_epoch0)
{
	if (m_gpl_pre.size() + m_gpl_fs.size() >= k_gpl_max_libs || m_equal_vs.find(key.vs_id) != m_equal_vs.end() ||
	    r5_key_is_masked_colour_pass(key))
		return;
	if (m_gpl_pre.find(keys.pre) != m_gpl_pre.end() && m_gpl_fs.find(keys.fs) != m_gpl_fs.end())
		return;
	const u64 pending = r5_gpl_pending_key(keys);
	if (!m_gpl_pending.insert(pending).second)
		return;
	std::shared_ptr<GplJob> job = GplMakeJob(key, info, layout, purge_epoch0, reset_epoch0);
	job->pending_key = pending;
	gpl_lib_jobs_pending.fetch_add(1, std::memory_order_relaxed);
	GplPush(job, false);
}

void VK_PipelineManager::GplPush(const std::shared_ptr<GplJob>& job, bool upgrade)
{
	{
		std::lock_guard<std::mutex> lock(m_job_guard);
		if (!m_worker.joinable())
		{
			m_worker_stop = false;
			m_worker = std::thread(&VK_PipelineManager::WorkerMain, this);
		}
		(upgrade ? m_upgrade_queue : m_library_queue).push_back(job);
	}
	m_job_cv.notify_one();
}

void VK_PipelineManager::DiscardGplJobs()
{
	std::lock_guard<std::mutex> lock(m_job_guard);
	gpl_lib_jobs_pending.fetch_sub(u32(m_library_queue.size()), std::memory_order_relaxed);
	m_library_queue.clear();
	m_upgrade_queue.clear();
}

void VK_PipelineManager::StopWorker()
{
	std::thread worker;
	{
		std::lock_guard<std::mutex> lock(m_job_guard);
		m_worker_stop = true;
		gpl_lib_jobs_pending.fetch_sub(u32(m_library_queue.size()), std::memory_order_relaxed);
		m_library_queue.clear();
		m_upgrade_queue.clear();
		worker = std::move(m_worker);
	}
	m_job_cv.notify_all();
	if (worker.joinable())
		worker.join();
}

VK_PipelineManager::~VK_PipelineManager()
{
	std::lock_guard<std::mutex> lock(m_job_guard);
	m_worker_stop = true;
	m_library_queue.clear();
	m_upgrade_queue.clear();
	if (m_worker.joinable())
		m_worker.detach();
	m_job_cv.notify_all();
}

void VK_PipelineManager::WorkerMain()
{
	PROF_THREAD("VK pso");
	::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	std::unique_lock<std::mutex> lock(m_job_guard);
	for (;;)
	{
		m_job_cv.wait(lock, [this] { return m_worker_stop || !m_upgrade_queue.empty() || !m_library_queue.empty(); });
		if (m_worker_stop)
			return;
		//	An optimized replacement ends a provisional pipeline's slow window, so it goes ahead of a library for a later miss.
		const bool upgrade = !m_upgrade_queue.empty();
		std::deque<std::shared_ptr<GplJob>>& queue = upgrade ? m_upgrade_queue : m_library_queue;
		std::shared_ptr<GplJob> job = std::move(queue.front());
		queue.pop_front();
		lock.unlock();
		if (upgrade)
			RunUpgradeJob(*job);
		else
			RunLibraryJob(*job);
		job.reset();
		lock.lock();
	}
}

void VK_PipelineManager::RunLibraryJob(const GplJob& job)
{
	//	Shared hold on the build gate for the whole job, as for any create: modules the key names stay alive, and Invalidate /
	//	Destroy (exclusive) wait for it.
	BuildScope build_scope(m_build_gate);
	const u64 ids[5] = {job.key.vs_id, job.key.ps_id, job.key.gs_id, job.key.hs_id, job.key.ds_id};
	//	Reads module facts (VK_HW takes its own lock for them), so it runs before m_guard is taken.
	const R5_GplKeys keys = GplKeysFor(job.key, job.layout);

	bool need_pre = false, need_fs = false;
	{
		xrCriticalSectionGuard guard(m_guard);
		//	Epochs of the build that queued this job: a module purged or a layout table cleared since then ends it.
		const bool valid = BuildStillValid(ids, 5, job.purge_epoch0, job.reset_epoch0);
		need_pre = valid && m_gpl_pre.find(keys.pre) == m_gpl_pre.end();
		need_fs = valid && m_gpl_fs.find(keys.fs) == m_gpl_fs.end();
		if (!need_pre && !need_fs)
		{
			m_gpl_pending.erase(job.pending_key);
			gpl_lib_jobs_pending.fetch_sub(1, std::memory_order_relaxed);
			return;
		}
	}

	const VK_PipelineBuildInfo info = job.Info();
	PsoPlan plan;
	VkPipeline pre = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
	if (Prepare(plan, job.key, info, job.layout))
	{
		if (need_pre)
			pre = GplCreatePart(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, plan, job.layout);
		if (need_fs)
			fs = GplCreatePart(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, plan, job.layout);
	}

	xrCriticalSectionGuard guard(m_guard);
	m_gpl_pending.erase(job.pending_key);
	gpl_lib_jobs_pending.fetch_sub(1, std::memory_order_relaxed);
	//	Same publish rule as a pipeline: nothing built across a purge or a layout reset is handed out.
	const bool valid = BuildStillValid(ids, 5, job.purge_epoch0, job.reset_epoch0);
	auto publish = [&](auto& map, const auto& key, VkPipeline lib)
	{
		if (VK_NULL_HANDLE == lib)
			return;
		if (!valid || !map.emplace(key, lib).second)
		{
			vkDestroyPipeline(HWVK.device, lib, nullptr);
			return;
		}
		gpl_lib_builds.fetch_add(1, std::memory_order_relaxed);
	};
	publish(m_gpl_pre, keys.pre, pre);
	publish(m_gpl_fs, keys.fs, fs);
}

VkPipeline VK_PipelineManager::GplBuildOptimized(const GplJob& job)
{
	//	PurgeModule erases the entry of every key naming a purged module before the module can be destroyed, and destroying it
	//	waits for the shared gate the caller holds: an entry that is still provisional proves the handles are alive.
	{
		xrCriticalSectionGuard guard(m_guard);
		const auto it = m_cache.find(job.key);
		if (m_reset_epoch.load(std::memory_order_acquire) != job.reset_epoch0 || it == m_cache.end() ||
		    !it->second.provisional)
			return VK_NULL_HANDLE;
	}
	const VK_PipelineBuildInfo info = job.Info();
	PsoPlan plan;
	if (!Prepare(plan, job.key, info, job.layout))
		return VK_NULL_HANDLE;
	VkResult res = VK_SUCCESS;
	return CreateMonolithic(plan, job.key, info, job.layout, &res, nullptr, false);
}

void VK_PipelineManager::RunUpgradeJob(const GplJob& job)
{
	BuildScope build_scope(m_build_gate);
	VkPipeline pipeline = GplBuildOptimized(job);
	census.worker_builds.fetch_add(1, std::memory_order_relaxed);

	GplReady ready;
	ready.key = job.key;
	ready.pipeline = pipeline;
	ready.reset_epoch0 = job.reset_epoch0;
	std::lock_guard<std::mutex> lock(m_ready_guard);
	m_upgrades_ready.push_back(ready);
	m_ready_count.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Swap and retire (render thread)
// ---------------------------------------------------------------------------

bool VK_PipelineManager::GplPublishUpgrade(const VK_PipelineKey& key, VkPipeline pipeline, u64 reset_epoch0)
{
	auto it = m_cache.find(key);
	if (m_reset_epoch.load(std::memory_order_acquire) != reset_epoch0 || it == m_cache.end() || !it->second.provisional)
	{
		if (VK_NULL_HANDLE != pipeline)
			vkDestroyPipeline(HWVK.device, pipeline, nullptr);
		return false;
	}
	m_provisional_jobs.erase(key);
	builds.fetch_add(1, std::memory_order_relaxed);
	it->second.provisional = false;
	//	A failed optimized build leaves the fast-linked pipeline as the permanent one (the create already logged why).
	if (VK_NULL_HANDLE == pipeline)
		return false;
	//	Command buffers recorded this frame, and not yet submitted, may name the fast-linked pipeline: it stays alive until
	//	timeline_next + 1 completes, the rule HWVK.DestroyStaticBuffer uses for the same reason.
	m_swapped_out.push_back({it->second.pipeline, FrameLoopVK.timeline_next.load() + 1});
	m_swapped_count.store(u32(m_swapped_out.size()), std::memory_order_relaxed);
	it->second.pipeline = pipeline;
	gpl_upgrades.fetch_add(1, std::memory_order_relaxed);
	return true;
}

void VK_PipelineManager::ApplyReadyUpgrades()
{
	if (0 == m_ready_count.load(std::memory_order_relaxed))
		return;
	xr_vector<GplReady> ready;
	{
		std::lock_guard<std::mutex> lock(m_ready_guard);
		ready.swap(m_upgrades_ready);
		m_ready_count.store(0, std::memory_order_relaxed);
	}
	xrCriticalSectionGuard guard(m_guard);
	for (const GplReady& r : ready)
		GplPublishUpgrade(r.key, r.pipeline, r.reset_epoch0);
}

void VK_PipelineManager::CollectRetiredPipelines(bool force)
{
	if (0 == m_swapped_count.load(std::memory_order_relaxed))
		return;
	u64 completed = 0;
	if (!force)
		vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
	xr_vector<VkPipeline> dead;
	{
		xrCriticalSectionGuard guard(m_guard);
		for (size_t i = 0; i < m_swapped_out.size();)
		{
			if (force || m_swapped_out[i].timeline_value <= completed)
			{
				dead.push_back(m_swapped_out[i].pipeline);
				m_swapped_out[i] = m_swapped_out.back();
				m_swapped_out.pop_back();
			}
			else
				++i;
		}
		m_swapped_count.store(u32(m_swapped_out.size()), std::memory_order_relaxed);
	}
	for (VkPipeline p : dead)
		vkDestroyPipeline(HWVK.device, p, nullptr);
}

void VK_PipelineManager::GplReleaseAll()
{
	for (auto& kv : m_gpl_vi)
		vkDestroyPipeline(HWVK.device, kv.second, nullptr);
	for (auto& kv : m_gpl_pre)
		vkDestroyPipeline(HWVK.device, kv.second, nullptr);
	for (auto& kv : m_gpl_fs)
		vkDestroyPipeline(HWVK.device, kv.second, nullptr);
	for (auto& kv : m_gpl_fo)
		vkDestroyPipeline(HWVK.device, kv.second, nullptr);
	m_gpl_vi.clear();
	m_gpl_pre.clear();
	m_gpl_fs.clear();
	m_gpl_fo.clear();
	m_gpl_pending.clear();
	m_provisional_jobs.clear();
	{
		std::lock_guard<std::mutex> lock(m_ready_guard);
		for (const GplReady& r : m_upgrades_ready)
			if (VK_NULL_HANDLE != r.pipeline)
				vkDestroyPipeline(HWVK.device, r.pipeline, nullptr);
		m_upgrades_ready.clear();
		m_ready_count.store(0, std::memory_order_relaxed);
	}
	for (const GplSwapped& s : m_swapped_out)
		vkDestroyPipeline(HWVK.device, s.pipeline, nullptr);
	m_swapped_out.clear();
	m_swapped_count.store(0, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Equal-depth guard
// ---------------------------------------------------------------------------
//
// A fast-linked vertex shader and the monolithic build of the same shader need not produce bit-identical depth, so a depth
// compare of EQUAL against depth the other variant wrote fails. Two writers are covered:
//   - a writer that runs another vertex shader than its reader (the terrain z-prepass): it has a colour-masked pass with colour
//     attachments, a key shape GplFastLink and GplEnqueueLibraries refuse outright;
//   - a writer that runs the reader's vertex shader: the shader enters m_equal_vs at the reader's first EQUAL draw, and the
//     provisional pipelines of it are upgraded on the spot.
// Known residual: a same-vertex-shader writer that drew fast-linked before the first EQUAL draw leaves mismatching depth for
// that one frame; the upgrade fixes every later one. A depth-only writer whose key does not have the colour-masked shape is
// not covered when it runs another vertex shader than its reader.

VK_PipelineManager::Entry VK_PipelineManager::RequireOptimized(const VK_PipelineKey& caller_key)
{
	ApplyReadyUpgrades();

	BuildScope build_scope(m_build_gate);
	VK_PipelineKey key = caller_key;
	const VkShaderModule mods[5] = {key.vs, key.ps, key.gs, key.hs, key.ds};
	u64 ids[5];
	HWVK.ModuleUids(mods, ids, 5);
	key.vs_id = ids[0];
	key.ps_id = ids[1];
	key.gs_id = ids[2];
	key.hs_id = ids[3];
	key.ds_id = ids[4];

	//	Every provisional pipeline that runs this vertex shader, the requested one included when it is provisional. The shader is
	//	recorded even when the requested pipeline is already monolithic (or absent): its siblings, now and later, are what the
	//	guard protects.
	xr_vector<std::pair<VK_PipelineKey, std::shared_ptr<GplJob>>> todo;
	{
		xrCriticalSectionGuard guard(m_guard);
		m_equal_vs.insert(key.vs_id);
		for (const auto& kv : m_provisional_jobs)
			if (kv.first.vs_id == key.vs_id)
				todo.emplace_back(kv.first, kv.second);
	}

	for (const auto& item : todo)
	{
		gpl_equal_denied.fetch_add(1, std::memory_order_relaxed);
		const VkPipeline pipeline = GplBuildOptimized(*item.second);
		xrCriticalSectionGuard guard(m_guard);
		GplPublishUpgrade(item.first, pipeline, item.second->reset_epoch0);
	}

	xrCriticalSectionGuard guard(m_guard);
	auto it = m_cache.find(key);
	return it != m_cache.end() ? it->second : Entry();
}

// ---------------------------------------------------------------------------
// Libraries and the fast link
// ---------------------------------------------------------------------------

VkPipeline VK_PipelineManager::GplCreatePart(VkGraphicsPipelineLibraryFlagsEXT part, const PsoPlan& plan,
                                             VkPipelineLayout layout)
{
	VkGraphicsPipelineLibraryCreateInfoEXT lib_ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
	lib_ci.flags = part;
	//	The plan's own chains end in its creation-feedback struct (and the shading-rate struct points at it); each part gets
	//	copies with the links it needs. Formats and counts that a part ignores stay zero.
	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	VkPipelineFragmentShadingRateStateCreateInfoKHR rate = plan.shading_rate;
	rate.pNext = nullptr;

	//	No LINK_TIME_OPTIMIZATION: the link is a fast link, so the libraries retain nothing extra.
	VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gp.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
	gp.pDynamicState = &plan.dyn;
	gp.renderPass = VK_NULL_HANDLE;
	gp.pNext = &lib_ci;

	switch (part)
	{
	case VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT:
		gp.pVertexInputState = &plan.vi;
		gp.pInputAssemblyState = &plan.ia;
		break;
	case VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT:
		gp.stageCount = plan.ps_stage_index;
		gp.pStages = plan.stages;
		gp.layout = layout;
		gp.pViewportState = &plan.vp;
		gp.pRasterizationState = &plan.rs;
		gp.pTessellationState = plan.gp.pTessellationState;
		lib_ci.pNext = &rendering;
		if (plan.rate_writes)
			rendering.pNext = &rate;
		break;
	case VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT:
		//	A depth-only drop (or no pixel shader) leaves this part without a stage.
		gp.stageCount = plan.stage_count - plan.ps_stage_index;
		gp.pStages = gp.stageCount ? plan.stages + plan.ps_stage_index : nullptr;
		gp.layout = layout;
		gp.pDepthStencilState = &plan.dss;
		lib_ci.pNext = &rendering;
		if (plan.rate_writes)
			rendering.pNext = &rate;
		break;
	default: // FRAGMENT_OUTPUT_INTERFACE
		gp.pColorBlendState = &plan.cb;
		gp.pMultisampleState = &plan.ms;
		rendering = plan.rendering;
		rendering.pNext = nullptr;
		lib_ci.pNext = &rendering;
		break;
	}

	VkPipeline pipeline = VK_NULL_HANDLE;
	const u32 ctx = r5_creation_context_open("graphics pipeline library");
	const VkResult res = vkCreateGraphicsPipelines(HWVK.device, m_pipeline_cache.load(), 1, &gp, nullptr, &pipeline);
	r5_creation_context_close();
	if (VK_SUCCESS != res)
	{
		char what[64];
		xr_sprintf(what, sizeof(what), "library create (part 0x%X, ctx %u)", u32(part), ctx);
		r5_log_gpl_create_failure(what, res);
		return VK_NULL_HANDLE;
	}
	return pipeline;
}

VkPipeline VK_PipelineManager::GplFastLink(PsoPlan& plan, bool& prepare_tried, bool& prepared, const VK_PipelineKey& key,
                                           const VK_PipelineBuildInfo& info, VkPipelineLayout layout)
{
	//	A colour-masked pass with colour attachments is a depth writer a later EQUAL pass may read (the terrain z-prepass runs
	//	another vertex shader than its reader, so m_equal_vs cannot name it): it builds monolithic, like the reader.
	if (r5_key_is_masked_colour_pass(key))
		return VK_NULL_HANDLE;
	const R5_GplKeys keys = GplKeysFor(key, layout);
	VkPipeline vi = VK_NULL_HANDLE, pre = VK_NULL_HANDLE, fs = VK_NULL_HANDLE, fo = VK_NULL_HANDLE;
	{
		xrCriticalSectionGuard guard(m_guard);
		//	A vertex shader a depth compare of EQUAL has drawn with keeps one code path: see RequireOptimized.
		if (m_equal_vs.find(key.vs_id) != m_equal_vs.end())
			return VK_NULL_HANDLE;
		const auto pre_it = m_gpl_pre.find(keys.pre);
		const auto fs_it = m_gpl_fs.find(keys.fs);
		if (pre_it == m_gpl_pre.end() || fs_it == m_gpl_fs.end())
			return VK_NULL_HANDLE; // no shader libraries for this stage set yet: compile
		pre = pre_it->second;
		fs = fs_it->second;
		const auto vi_it = m_gpl_vi.find(keys.vi);
		if (vi_it != m_gpl_vi.end())
			vi = vi_it->second;
		const auto fo_it = m_gpl_fo.find(keys.fo);
		if (fo_it != m_gpl_fo.end())
			fo = fo_it->second;
	}

	//	The two parts without shader code are cheap and made on demand, on this thread.
	if (VK_NULL_HANDLE == vi || VK_NULL_HANDLE == fo)
	{
		prepare_tried = true;
		prepared = Prepare(plan, key, info, layout);
		if (!prepared)
			return VK_NULL_HANDLE;
		VkPipeline made_vi = VK_NULL_HANDLE, made_fo = VK_NULL_HANDLE;
		if (VK_NULL_HANDLE == vi)
			made_vi = GplCreatePart(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, plan, layout);
		if (VK_NULL_HANDLE == fo)
			made_fo = GplCreatePart(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, plan, layout);
		//	A part that exists is kept whatever happened to the other one.
		{
			xrCriticalSectionGuard guard(m_guard);
			auto keep = [this](auto& map, const auto& k, VkPipeline made, VkPipeline& slot)
			{
				if (VK_NULL_HANDLE == made)
					return;
				const auto ins = map.emplace(k, made);
				if (!ins.second)
					vkDestroyPipeline(HWVK.device, made, nullptr);
				else
					gpl_lib_builds.fetch_add(1, std::memory_order_relaxed);
				slot = ins.first->second;
			};
			keep(m_gpl_vi, keys.vi, made_vi, vi);
			keep(m_gpl_fo, keys.fo, made_fo, fo);
		}
		if (VK_NULL_HANDLE == vi || VK_NULL_HANDLE == fo)
		{
			gpl_fallback.fetch_add(1, std::memory_order_relaxed);
			return VK_NULL_HANDLE;
		}
	}

	//	The fast link: all four parts, the layout the monolithic pipeline would have, no other state. A null pipeline cache: the
	//	driver may skip cache work for a fast link, and it keeps pipeline.cache what a run without -vkgpl writes.
	const VkPipeline libraries[4] = {vi, pre, fs, fo};
	VkPipelineLibraryCreateInfoKHR link_ci{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
	link_ci.libraryCount = 4;
	link_ci.pLibraries = libraries;
	const bool want_feedback = HWVK.physical_device_props.apiVersion >= VK_API_VERSION_1_3;
	VkPipelineCreationFeedback feedback{};
	VkPipelineCreationFeedbackCreateInfo feedback_ci{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
	if (want_feedback)
	{
		//	No per-stage array: the link itself names no stage.
		feedback_ci.pPipelineCreationFeedback = &feedback;
		link_ci.pNext = &feedback_ci;
	}
	VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gp.pNext = &link_ci;
	gp.layout = layout;
	gp.renderPass = VK_NULL_HANDLE;

	VkPipeline pipeline = VK_NULL_HANDLE;
	if (RenderDebug::ValidationEnabled())
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK pipeline: linking vs='%s' ps='%s'", info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?");
	const u32 ctx = r5_creation_context_open("graphics pipeline link");
	const VkResult res = vkCreateGraphicsPipelines(HWVK.device, VK_NULL_HANDLE, 1, &gp, nullptr, &pipeline);
	r5_creation_context_close();
	if (VK_SUCCESS != res)
	{
		char what[64];
		xr_sprintf(what, sizeof(what), "link (ctx %u)", ctx);
		r5_log_gpl_create_failure(what, res);
		gpl_fallback.fetch_add(1, std::memory_order_relaxed);
		return VK_NULL_HANDLE;
	}

	if (HWVK.ext_debug_utils && RenderDebug::MarkersEnabled())
	{
		string256 pso_name;
		xr_sprintf(pso_name, sizeof(pso_name), "pso '%s' vs=%s ps=%s [gpl-link]",
		    info.debug_name ? info.debug_name : "?", info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?");
		HWVK.SetObjectName(VK_OBJECT_TYPE_PIPELINE, u64(uintptr_t(pipeline)), pso_name);
	}
	if (RenderDebug::Enabled() || RenderDebug::ValidationEnabled())
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info,
		    VkLogSinkEnabled() ? ERendererLogVisibility::DedicatedOnly : ERendererLogVisibility::MainAndDedicated,
		    "VK pipeline: ctx %u '%s' vs='%s' ps='%s' key %016llX [gpl-link] %u colour attachments, VkResult %d, %llu us",
		    ctx, info.debug_name ? info.debug_name : "?", info.vs_name ? info.vs_name : "?",
		    info.ps_name ? info.ps_name : "?", (unsigned long long)VK_PipelineKeyHash()(key), key.color_count, int(res),
		    (unsigned long long)(feedback.duration / 1000));
	return pipeline;
}
