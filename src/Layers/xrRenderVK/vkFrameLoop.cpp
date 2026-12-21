// vkFrameLoop.cpp - VK_FrameLoop: per-frame command buffers, acquire / submit / present,
// the async present worker, the set-0 fallback descriptor arena and swapchain rebuild
// from the frame loop. VK_HW's device and swapchain are in vkDeviceInit.cpp and
// vkSwapchain.cpp.

#include "stdafx.h"
#include "vkHW.h"
#include "vkHW_internal.h"
#include "vkPipeline.h" // PipelineManagerVK.PurgeModule on module destroy
#include "vkConstantTable.h" // RemapGraphicsSets on the way into vkCreateShaderModule
#include "vkBarrier.h"
#include "vkGpuPhaseTimer.h"
#include "vkGpuProfiler.h"
#include "vkInterfaceFill.h" // VS->PS interface scan at module creation, zero-fill at pipeline build
#include "vkShaderCache.h" // include resolution and atomic writes for the FXC signature cache
#include "vkRenderTarget.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkTexture.h"
#include "vkLog.h"
#include "vkStreamline.h"
#include "vkDraw.h"
#include "vkFeatureBits.h"
#include "vkHash.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/xrRender_console.h" // ps_r4_hdr10_on
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

//--------------------------------------------------------------------------------------------------------------
// VK_FrameLoop

VK_FrameLoop FrameLoopVK;

//	Set-0 fallback arena. First chunk size per layout and slot, and the cap for the doubling: a chunk
//	holds max_sets sets of exactly one layout, so it runs out only by sets, which is what growth answers.
static constexpr u32 k_set0_first_chunk_sets = 256;
static constexpr u32 k_set0_max_chunk_sets = 4096;

void VK_FrameLoop::DestroySet0Pools()
{
	if (VK_NULL_HANDLE == HWVK.device)
	{
		for (Frame& f : frames)
			f.set0_chunks.clear();
		return;
	}
	for (Frame& f : frames)
	{
		for (Set0Chunk& ch : f.set0_chunks)
			if (VK_NULL_HANDLE != ch.pool)
				vkDestroyDescriptorPool(HWVK.device, ch.pool, nullptr);
		f.set0_chunks.clear();
	}
}

//	Results meaning "this pool cannot give another set": grow once, then fail. Some drivers report an
//	exhausted descriptor pool as OUT_OF_DEVICE_MEMORY instead of OUT_OF_POOL_MEMORY, so it is not an
//	immediate hard failure. OUT_OF_HOST_MEMORY and everything else stay fatal.
static inline bool r5_set0_pool_exhausted(VkResult res)
{
	return VK_ERROR_OUT_OF_POOL_MEMORY == res || VK_ERROR_FRAGMENTED_POOL == res ||
	       VK_ERROR_OUT_OF_DEVICE_MEMORY == res;
}

VkDescriptorSet VK_FrameLoop::AllocSet0(const VK_Set0Layout& a)
{
	Frame& f = current();

	VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	ai.descriptorSetCount = 1;
	ai.pSetLayouts = &a.layout;

	//	Out of sets in every chunk of this layout (or none yet): the next chunk is twice the largest
	//	existing one for this layout.
	u32 next_sets = k_set0_first_chunk_sets;
	bool fatal = false;
	VkResult fatal_result = VK_SUCCESS;
	for (size_t i = f.set0_chunks.size(); i-- > 0;)
	{
		Set0Chunk& ch = f.set0_chunks[i];
		if (ch.layout != a.layout)
			continue;
		u32 grown = ch.max_sets * 2;
		if (grown > k_set0_max_chunk_sets)
			grown = k_set0_max_chunk_sets;
		if (grown > next_sets)
			next_sets = grown;
		if (ch.full)
			continue;
		ai.descriptorPool = ch.pool;
		VkDescriptorSet set = VK_NULL_HANDLE;
		const VkResult res = vkAllocateDescriptorSets(HWVK.device, &ai, &set);
		if (VK_SUCCESS == res)
		{
			vkGpuProfiler::NoteSet0FallbackAlloc();
			return set;
		}
		if (r5_set0_pool_exhausted(res))
		{
			ch.full = true;
			continue;
		}
		fatal = true;
		fatal_result = res;
		break;
	}

	VkDescriptorSet set = VK_NULL_HANDLE;
	if (!fatal)
	{
		VkDescriptorPoolSize sizes[R5_SET0_MAX_DESC_TYPES];
		for (u32 i = 0; i < a.per_set_count; ++i)
		{
			sizes[i].type = a.per_set[i].type;
			sizes[i].descriptorCount = a.per_set[i].descriptorCount * next_sets;
		}
		VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		pci.maxSets = next_sets;
		pci.poolSizeCount = a.per_set_count;
		pci.pPoolSizes = sizes;
		VkDescriptorPool pool = VK_NULL_HANDLE;
		VkResult res = vkCreateDescriptorPool(HWVK.device, &pci, nullptr, &pool);
		if (VK_SUCCESS == res)
		{
			Set0Chunk ch;
			ch.pool = pool;
			ch.layout = a.layout;
			ch.max_sets = next_sets;
			f.set0_chunks.push_back(ch);
			++set0_pool_creates;
			static std::atomic<u32> s_reported_set0_pool{0};
			if (s_reported_set0_pool.fetch_add(1, std::memory_order_relaxed) + 1 <= 8)
				RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				    "VK set0: allocated-set fallback pool for slot %u, %u sets x %u descriptor types "
				    "(%u pools this run)",
				    frame_index, next_sets, a.per_set_count, set0_pool_creates);

			ai.descriptorPool = pool;
			res = vkAllocateDescriptorSets(HWVK.device, &ai, &set);
			if (VK_SUCCESS == res)
			{
				vkGpuProfiler::NoteSet0FallbackAlloc();
				return set;
			}
			if (r5_set0_pool_exhausted(res))
				f.set0_chunks.back().full = true; // a fresh pool this size cannot hold one set
		}
		fatal_result = res;
	}

	r5_note_hard_failure("VK set0: descriptor set allocation");
	static std::atomic<bool> s_reported_set0_fail{false};
	if (!s_reported_set0_fail.exchange(true, std::memory_order_relaxed))
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK set0: allocated-set fallback failed (VkResult %d) - draws using it are dropped", int(fatal_result));
	return VK_NULL_HANDLE;
}

void VK_FrameLoop::DestroyResources()
{
	m_ready = FALSE;
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	timeline_next = 0;

	DestroySet0Pools();

	if (VK_NULL_HANDLE != HWVK.device)
	{
		for (VkSemaphore s : render_done)
		{
			if (VK_NULL_HANDLE != s)
				vkDestroySemaphore(HWVK.device, s, nullptr);
		}

		for (Frame& f : frames)
		{
			if (VK_NULL_HANDLE != f.acquire)
				vkDestroySemaphore(HWVK.device, f.acquire, nullptr);
			if (VK_NULL_HANDLE != f.pool)
				vkDestroyCommandPool(HWVK.device, f.pool, nullptr);
		}

		if (VK_NULL_HANDLE != timeline)
			vkDestroySemaphore(HWVK.device, timeline, nullptr);
	}

	render_done.clear();
	for (Frame& f : frames)
		f = Frame{};
	timeline = VK_NULL_HANDLE;
}

//	-----------------------------------------------------------------------
//	Async present (default; -vksyncpresent presents on the render thread instead)
//	-----------------------------------------------------------------------
//	One thread owns vkQueuePresentKHR. A job is the frame's {swapchain, image, render_done semaphore}; the
//	depth is one, because BeginFrame applies a job's result before it acquires again. That keeps at most
//	one acquired-but-unpresented image, as the synchronous path does, and satisfies the swapchain's
//	external synchronisation: acquire (render thread) and present (worker) never overlap. The worker takes
//	queue_guard like every other queue operation and touches nothing else (no frame-loop state, recovery
//	flags or side-effecting logging). Its VkResult is handed back and classified on the render thread.
struct VK_FrameLoop::PresentWorker
{
	enum class State { Idle, Queued, Done };
	std::mutex m;
	std::condition_variable cv_job;  // the worker waits here for a job or quit
	std::condition_variable cv_done; // render thread and idle-waiters wait here for the job to finish
	std::thread thread;
	// Idle: no job. Queued: posted and not finished (it may be running). Done: finished, result not taken yet.
	State state = State::Idle;
	bool quit = false;
	// Job, written under `m` before state becomes Queued.
	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	VkSemaphore wait = VK_NULL_HANDLE;
	u32 image_index = 0;
	bool timed = false;
	bool acquire_suboptimal = false; // the frame's acquire reported SUBOPTIMAL; returned with the result
	// Result, written under `m` before state becomes Done.
	VkResult result = VK_SUCCESS;
	u64 cpu_ticks = 0; // QPC ticks inside vkQueuePresentKHR including the queue_guard wait; 0 when not timed
};

static void r5_present_worker_main(VK_FrameLoop::PresentWorker* w)
{
	using State = VK_FrameLoop::PresentWorker::State;
	PROF_THREAD("VK present");
	std::unique_lock<std::mutex> lock(w->m);
	for (;;)
	{
		w->cv_job.wait(lock, [w] { return w->quit || State::Queued == w->state; });
		if (State::Queued != w->state)
			return; // quit with nothing queued
		const VkSwapchainKHR swapchain = w->swapchain;
		const VkSemaphore wait = w->wait;
		u32 image_index = w->image_index;
		const bool timed = w->timed;
		lock.unlock();

		VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
		pi.waitSemaphoreCount = 1;
		pi.pWaitSemaphores = &wait;
		pi.swapchainCount = 1;
		pi.pSwapchains = &swapchain;
		pi.pImageIndices = &image_index;
		VkResult res;
		u64 ticks = 0;
		{
			PROF_EVENT("VK::QueuePresent", PROF_CAT(Wait));
			const u64 t_present = timed ? CPU::QPC() : 0;
			{
				xrCriticalSectionGuard queue_guard(HWVK.queue_guard);
				res = WsiVK.QueuePresentKHR(HWVK.queue_graphics, &pi);
			}
			if (timed)
				ticks = CPU::QPC() - t_present;
		}

		lock.lock();
		w->result = res;
		w->cpu_ticks = ticks;
		w->state = State::Done;
		w->cv_done.notify_all();
	}
}

void VK_FrameLoop::StartPresentWorker()
{
	static const bool sync_requested = xrParams::HasFlag("vksyncpresent");
	//	Streamline's Reflex/PCL present markers are bound to the frame id of the thread that presents, and
	//	DLSS-G hooks the present call itself, so both stay synchronous, as does -vksyncpresent.
	const char* why = nullptr;
	if (sync_requested)
		why = "-vksyncpresent was given";
	else if (vk_sl_active())
		why = "Streamline is active, its present markers and DLSS-G hook the present call on the render thread";
	if (why)
	{
		static bool s_reason_logged = false;
		if (!s_reason_logged)
		{
			s_reason_logged = true;
			RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK: async present not used, %s; presents run on the render thread", why);
			PROF_MSG_C("VK: async present not used, presenting on the render thread", 0xFF8800);
		}
		return;
	}
	m_present = xr_new<PresentWorker>();
	m_present->thread = std::thread(r5_present_worker_main, m_present);
	RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		"VK: async present (default, -vksyncpresent turns it off), vkQueuePresentKHR runs on the 'VK present' thread, "
		"one frame deep; acquire, submit and the present result stay on the render thread (offscreen frames present "
		"nothing)");
	PROF_MSG_C("VK: async present ON", 0x44FF88);
}

void VK_FrameLoop::StopPresentWorker()
{
	if (!m_present)
		return;
	{
		std::lock_guard<std::mutex> lock(m_present->m);
		m_present->quit = true;
	}
	m_present->cv_job.notify_one();
	m_present->thread.join();
	xr_delete(m_present);
	m_present_outstanding = false;
}

void VK_FrameLoop::WaitAsyncPresentIdle()
{
	using State = PresentWorker::State;
	PresentWorker* const w = m_present;
	if (!w)
		return;
	std::unique_lock<std::mutex> lock(w->m);
	if (State::Queued != w->state)
		return;
	PROF_EVENT("VK::PresentIdleWait", PROF_CAT(Wait));
	w->cv_done.wait(lock, [w] { return State::Queued != w->state; });
}

void VK_FrameLoop::PostAsyncPresent(bool timed)
{
	using State = PresentWorker::State;
	//	The render thread spends no time in present, so the frame record carries the enqueue instant for
	//	both ends and counts the frame as presented; a later failure surfaces through the recovery flags.
	if (Device.frame_record_on)
	{
		const u64 now = CPU::QPC();
		Device.frame_record.present[0] = now;
		Device.frame_record.present[1] = now;
		Device.frame_record.presented = true;
	}
	edge_present = 0;
	{
		std::lock_guard<std::mutex> lock(m_present->m);
		m_present->swapchain = HWVK.swapchain;
		m_present->wait = render_done[image_index];
		m_present->image_index = image_index;
		m_present->timed = timed;
		//	BeginFrame resets the latch before it acquires, so the job carries this frame's value to its sync point.
		m_present->acquire_suboptimal = s_acquire_suboptimal;
		m_present->state = State::Queued;
	}
	m_present->cv_job.notify_one();
	m_present_outstanding = true;
}

void VK_FrameLoop::CompleteAsyncPresent()
{
	using State = PresentWorker::State;
	if (!m_present_outstanding)
		return;
	PresentWorker& w = *m_present;
	const bool time_wait = RenderDebug::Enabled() || xrProfiler::IsConnected();
	//	The perf hub's frame record counts this block on presentation as wait, whether or not telemetry is on.
	const bool record_wait = Device.frame_record_on;
	const u64 t_wait = (time_wait || record_wait) ? CPU::QPC() : 0;
	VkResult res;
	bool acquire_suboptimal;
	u64 cpu_ticks;
	{
		PROF_EVENT("VK::PresentJobWait", PROF_CAT(Wait));
		std::unique_lock<std::mutex> lock(w.m);
		Device.Statistic->RenderDUMP_Wait.Begin();
		w.cv_done.wait(lock, [&w] { return State::Queued != w.state; });
		Device.Statistic->RenderDUMP_Wait.End();
		res = w.result;
		acquire_suboptimal = w.acquire_suboptimal;
		cpu_ticks = w.cpu_ticks;
		w.state = State::Idle;
	}
	m_present_outstanding = false;
	const u64 wait_ticks = (time_wait || record_wait) ? CPU::QPC() - t_wait : 0;
	if (record_wait)
		Device.frame_record.wait += wait_ticks;
	m_present_plot = PresentPlot{true, 1, time_wait ? wait_ticks : 0, cpu_ticks};
	//	SUBOPTIMAL can repeat every frame until the throttled rebuild runs; only failures get a marker.
	if (VK_SUCCESS != res && VK_SUBOPTIMAL_KHR != res && xrProfiler::IsConnected())
	{
		char text[64];
		xr_sprintf(text, sizeof(text), "VK async present result %d", int(res));
		PROF_MSG_C(text, 0xFF8800);
	}
	HandlePresentResult(res, acquire_suboptimal);
}

//	Classifies one vkQueuePresentKHR result. Every branch only classifies/logs and arms recovery flags: the
//	submit already succeeded and signalled the timeline, so this frame's GPU work is real regardless of
//	presentation. EndFrame's return means "submitted", not "presented" (its caller,
//	CRenderDeviceRenderR5::End, reads it that way), so no branch may return FALSE; all fall through to
//	the same slot/timeline advance as a successful submit.
void VK_FrameLoop::HandlePresentResult(VkResult res, bool acquire_suboptimal)
{
	if (VK_ERROR_OUT_OF_DATE_KHR == res)
	{
		//	Not VK_SUCCESS/VK_SUBOPTIMAL_KHR: the swapchain no longer matches the surface. Mirror
		//	BeginFrame's acquire OUT_OF_DATE handling: flag the next BeginFrame to bail into
		//	RecreateSwapchainBracket, the swapchain-only rebuild. The surface is fine, so
		//	surface_recreate_pending stays untouched.
		ArmRecreate(FALSE);
		RendererLog(ELogCategory::Presentation, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
			"VK: vkQueuePresentKHR reported OUT_OF_DATE_KHR, swapchain recreate pending");
	}
	else if (r5_wsi_classify("vkQueuePresentKHR", res))
	{
		//	r5_wsi_classify already logged/counted this VkResult, and DEVICE_LOST/OOM already terminated
		//	the process inside it; only SURFACE_LOST_KHR reaches here. It also needs the ordinary recreate
		//	flag (so Begin() routes into RecreateSwapchainBracket) alongside the surface-specific flag
		//	already set (CRenderDeviceRenderR5::RecreateSwapchain checks that one before rebuilding via
		//	VK_HW::RecreateSurface).
		if (VK_ERROR_SURFACE_LOST_KHR == res)
			ArmRecreate(FALSE);
	}
	else if (VK_SUCCESS != res && VK_SUBOPTIMAL_KHR != res)
	{
		//	Any VkResult the branches above do not name (e.g. VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT,
		//	never requested): render_done[image_index] is left signaled with nothing waiting on it and
		//	there is no recovery path, so terminate rather than continue into an unsafe next BeginFrame.
		r5_wsi_fatal("vkQueuePresentKHR", res); // does not return
	}
	else if (VK_SUBOPTIMAL_KHR == res || acquire_suboptimal)
	{
		//	The frame presented (or will); the swapchain just no longer matches the surface. Arm the
		//	ordinary recreate so the next BeginFrame bails into RecreateSwapchainBracket, throttled by
		//	r5_suboptimal_rebuild_due so a swapchain that stays suboptimal after a rebuild cannot rebuild
		//	every frame. Armed swapchain-only: RecreateSwapchainBracket tries the in-place rebuild first
		//	and still runs the full bracket when the new swapchain's shape differs.
		if (r5_suboptimal_rebuild_due(VK_SUBOPTIMAL_KHR == res ? "present" : "acquire"))
			ArmRecreate(TRUE);
	}
	else if (VK_SUCCESS == res)
		r5_suboptimal_clean_present();
}

//	Swapchain-only counterpart of Destroy()+Create() for a swapchain just replaced by
//	VK_HW::RebuildSwapchainSameShape (same extent/format/image count). What survives: the timeline
//	semaphore (so timeline_epoch/timeline_next and every timeline-gated retire in the RT, texture and
//	static-buffer collectors stay valid), the per-slot command pools/buffers and each slot's
//	timeline_value. What is replaced: render_done (one binary semaphore per swapchain image, waited by
//	that image's present) and each slot's `acquire` (it may be left signalled by a frame that acquired
//	and never submitted). The caller has waited device idle, so no queue operation references the
//	semaphores destroyed here. On FALSE nothing was replaced and the caller falls back to the full
//	Destroy()+Create().
BOOL VK_FrameLoop::RebuildSwapchainSync()
{
	//	The caller replaced the swapchain after waiting the worker idle. The result of that last present
	//	belongs to the old swapchain, but a lost device must still end the run, so apply it before the
	//	flags are reset below.
	CompleteAsyncPresent();
	if (!m_ready || VK_NULL_HANDLE == HWVK.swapchain || HWVK.swapchain_images.empty())
		return FALSE;

	VkSemaphoreCreateInfo bci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	xr_vector<VkSemaphore> new_render_done(HWVK.swapchain_images.size(), VK_NULL_HANDLE);
	VkSemaphore new_acquire[R5_FRAMES_IN_FLIGHT] = {};
	BOOL ok = TRUE;
	for (VkSemaphore& s : new_render_done)
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &s))
		{
			s = VK_NULL_HANDLE;
			ok = FALSE;
			break;
		}
	for (u32 i = 0; ok && i < R5_FRAMES_IN_FLIGHT; ++i)
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &new_acquire[i]))
		{
			new_acquire[i] = VK_NULL_HANDLE;
			ok = FALSE;
		}
	if (!ok)
	{
		for (VkSemaphore s : new_render_done)
			if (VK_NULL_HANDLE != s)
				vkDestroySemaphore(HWVK.device, s, nullptr);
		for (VkSemaphore s : new_acquire)
			if (VK_NULL_HANDLE != s)
				vkDestroySemaphore(HWVK.device, s, nullptr);
		return FALSE;
	}

	for (VkSemaphore s : render_done)
		if (VK_NULL_HANDLE != s)
			vkDestroySemaphore(HWVK.device, s, nullptr);
	render_done.swap(new_render_done);
	for (u32 i = 0; i < R5_FRAMES_IN_FLIGHT; ++i)
	{
		if (VK_NULL_HANDLE != frames[i].acquire)
			vkDestroySemaphore(HWVK.device, frames[i].acquire, nullptr);
		frames[i].acquire = new_acquire[i];
	}
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	m_recreate_pending = FALSE;
	m_recreate_swapchain_only = FALSE;
	return TRUE;
}

BOOL VK_FrameLoop::Create()
{
	m_ready = FALSE;
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	GpuPhaseTimerVK.ClearBookkeeping();

	if (VK_NULL_HANDLE == HWVK.swapchain || HWVK.swapchain_images.empty())
	{
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: VK_FrameLoop::Create with no swapchain");
		return FALSE;
	}

	VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
	type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	type.initialValue = 0;
	VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	sci.pNext = &type;
	VkSemaphore new_timeline = VK_NULL_HANDLE;
	if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &sci, nullptr, &new_timeline))
	{
		RendererLog(ELogCategory::Synchronization, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: timeline semaphore creation failed");
		DestroyResources();
		return FALSE;
	}
	timeline = new_timeline;
	timeline_next = 0;
	HWVK.SetObjectName(VK_OBJECT_TYPE_SEMAPHORE, u64(uintptr_t(timeline)), "frame timeline");

	VkSemaphoreCreateInfo bci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	for (Frame& f : frames)
	{
		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.queueFamilyIndex = HWVK.queue_family_graphics;
		VkCommandPool new_pool = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateCommandPool(HWVK.device, &pci, nullptr, &new_pool))
		{
			DestroyResources();
			return FALSE;
		}
		f.pool = new_pool;

		VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandPool = f.pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = R5_FRAME_PARTS_MAX;
		VkCommandBuffer new_parts[R5_FRAME_PARTS_MAX] = {};
		if (VK_SUCCESS != vkAllocateCommandBuffers(HWVK.device, &cai, new_parts))
		{
			DestroyResources();
			return FALSE;
		}
		for (u32 i = 0; i < R5_FRAME_PARTS_MAX; ++i)
			f.parts[i] = new_parts[i];
		f.cmd = f.parts[0];

		VkSemaphore new_acquire = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &new_acquire))
		{
			DestroyResources();
			return FALSE;
		}
		f.acquire = new_acquire;
		f.timeline_value = 0;
	}

	render_done.resize(HWVK.swapchain_images.size());
	for (VkSemaphore& s : render_done)
	{
		VkSemaphore new_render_done = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &new_render_done))
		{
			DestroyResources();
			return FALSE;
		}
		s = new_render_done;
	}

	frame_index = 0;
	m_recreate_pending = FALSE;
	m_recreate_swapchain_only = FALSE;
	m_present_plot = PresentPlot{};
	StartPresentWorker();
	m_ready = TRUE;
	timeline_epoch.fetch_add(1, std::memory_order_release);
	//	Frame index and every timeline value restarted above while the occlusion pool survives: forget
	//	every slot's used/submitted/harvest state so no old-epoch entry is read against the new timeline.
	HWVK.OccqClearBookkeeping();
	return TRUE;
}

//	Idles the device for a frame that will not reach Collect, then settles the Tracy GPU context. WaitIdle
//	takes queue_guard for the wait; the profiler calls stay outside it because rebuilding the context
//	submits to the queue under that guard itself. A lost device never rebuilds the context (its creation
//	would wait on the dead queue forever).
static void r5_idle_and_settle_profiler(bool had_open_frame)
{
	const VkResult idle_res = HWVK.WaitIdle("frame abandon");
	if (VK_SUCCESS == idle_res && 0 == HWVK.device_lost.load(std::memory_order_relaxed))
	{
		if (had_open_frame)
			vkGpuProfiler::AbandonFrame();
	}
	else
		vkGpuProfiler::Destroy();
}

//	Upload-batch policy at teardown differs on purpose between the two owners:
//	- VK_FrameLoop::Destroy flushes the open batch. It runs for a swapchain/device recreate as well as
//	  shutdown, while the textures and buffers the batch's copies target are alive and must survive, so
//	  the copies must reach the queue before the idle wait.
//	- VK_HW::DestroyStagingRing (vkBufferUtils.cpp, called from DestroyDevice) discards it: the
//	  resources the batch names may already be destroyed, so submitting would record copies into freed
//	  objects, and nothing can sample a copy after device teardown.
//	Do not unify them: flushing in DestroyStagingRing is a use-after-free, discarding here drops live
//	uploads.
void VK_FrameLoop::Destroy()
{
	//	The worker may still be presenting this swapchain's last frame: apply that result first
	//	(SURFACE_LOST must still reach surface_recreate_pending, DEVICE_LOST must still end the run), then
	//	join the thread. Nothing below may touch the swapchain or the queue while a present is running.
	CompleteAsyncPresent();
	StopPresentWorker();
	const BOOL had_open_frame = m_frame_valid;
	m_recreate_pending = TRUE;
	m_recreate_swapchain_only = FALSE;
	m_ready = FALSE;
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	GpuPhaseTimerVK.ClearBookkeeping();
	if (0 != had_open_frame)
		RenderScopeVK.EndFrame(VK_NULL_HANDLE);
	if (VK_NULL_HANDLE != HWVK.device)
	{
		//	Submit any pending upload batch before the idle wait so the wait covers it; afterwards it
		//	could be submitted against resources the teardown below is about to free.
		HWVK.FlushUploadBatch();
		r5_idle_and_settle_profiler(0 != had_open_frame);
	}
	DestroyResources();
}

BOOL VK_FrameLoop::BeginFrame(float r, float g, float b, VkImageView offscreen_target)
{
	//	Cleared before any early return below (m_ready, then the presentation-mode m_recreate_pending
	//	gate): a caller that reads m_frame_valid without checking the return value must never see a stale
	//	TRUE.
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;

	//	Async present sync point: the previous frame's present must finish before this frame acquires or
	//	submits (the swapchain is externally synchronised), and its result is applied here on the render
	//	thread. Before every return below, so a recreate it arms is seen by the m_recreate_pending gate.
	CompleteAsyncPresent();

	//	Frame start: submit the pending upload batch so this frame reads textures/buffers whose copies
	//	are already on the queue. Before every early return below, so no batch outlives a frame that
	//	never renders.
	HWVK.FlushUploadBatch();
	//	Deferred shader-module destroys may be due (cheap atomic when none).
	HWVK.FlushRetiredShaderModules();

	//	m_recreate_pending records damage to this slot's acquire semaphore or the swapchain's own
	//	presentability: WSI-only concerns an offscreen frame never touches. Gated on presentation mode
	//	alone, so a suppressed frame still records and submits while the flag waits for the next
	//	presenting frame's recreate-and-retry (CRenderDeviceRenderR5::Begin); see the flag's comment in
	//	vkHW.h. Never cleared here in either mode; only Create()'s full success does that.
	const BOOL offscreen = (VK_NULL_HANDLE != offscreen_target);
	if (!m_ready)
		return FALSE;
	//	Live rs_v_sync: the present mode is baked into the swapchain at CreateSwapchain, so a console
	//	toggle arms the same recreate the OUT_OF_DATE paths use; the caller's bracket rebuilds the
	//	swapchain (re-reading rs_v_sync) and retries this frame. Presenting frames only: an offscreen
	//	frame has no swapchain to rebuild.
	if (!offscreen && !m_recreate_pending &&
	    s_swapchain_vsync_requested_at_create != !!psDeviceFlags.test(rsVSync))
	{
		ArmRecreate(TRUE);
		RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			"VK: rs_v_sync now %s (swapchain was presenting %s), rebuilding swapchain",
			psDeviceFlags.test(rsVSync) ? "on" : "off", r5_present_mode_name(s_swapchain_present_mode_at_create));
	}
	if (!offscreen && m_recreate_pending)
		return FALSE;
	Frame& f = current();
	//	Time the wait. With vsync off and no per-frame texture work, a frame pinned near a round frame
	//	rate is either waiting on the GPU or on the driver paging VRAM back in, and both land here
	//	rather than in any CPU-side counter (R5 never resets the engine's stat timers, so R_RENDER cannot
	//	split them). The edge timers (wait, acquire, submit, present) are -dxdebug/-vkdebug telemetry:
	//	eight QPC reads a frame an ordinary run has no consumer for. The edge_* fields read 0 when the
	//	gate is off.
	const bool frame_timing = RenderDebug::Enabled() || xrProfiler::IsConnected();
	//	The perf hub's frame record wants the same two blocking spans regardless of the telemetry gate.
	const bool record_wait = Device.frame_record_on;
	const bool time_waits = frame_timing || record_wait;
	CTimer wait_timer;
	if (time_waits)
		wait_timer.Start();

	//	The stats Wait timer covers each host block on the GPU or the presentation engine: this slot wait,
	//	the acquire below and the present call in EndFrame. Begin/End pairs never nest.
	Device.Statistic->RenderDUMP_Wait.Begin();
	if (f.timeline_value)
	{
		PROF_EVENT("VK::TimelineWait", PROF_CAT(Wait));
		VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
		wi.semaphoreCount = 1;
		wi.pSemaphores = &timeline;
		wi.pValues = &f.timeline_value;
		//	VK_TIMEOUT is a legal return even at UINT64_MAX (the spec permits an implementation-defined
		//	internal wait granularity), so it is retried with the same request rather than treated as a
		//	failure: the slot's previous submission is neither proven complete nor proven lost, and only
		//	completion makes vkResetCommandPool below safe.
		VkResult wait_res;
		do
		{
			wait_res = vkWaitSemaphores(HWVK.device, &wi, UINT64_MAX);
		} while (VK_TIMEOUT == wait_res);
		if (VK_SUCCESS != wait_res)
		{
			//	Every other result is unrecoverable: the previous submission is not proven complete, so
			//	vkResetCommandPool below would race whatever the GPU still reads or writes through it.
			if (VK_ERROR_DEVICE_LOST == wait_res)
				HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
			r5_wsi_fatal("vkWaitSemaphores (frame slot wait)", wait_res); // does not return
			return FALSE; // unreachable safety net
		}
	}
	Device.Statistic->RenderDUMP_Wait.End();

	u64 wait_ticks = 0;
	if (time_waits)
	{
		//	Ticks rather than ms so the conversion happens once per report, not once per frame.
		wait_ticks = wait_timer.GetElapsed_ticks();
		if (record_wait)
			Device.frame_record.wait += wait_ticks;
	}
	edge_wait = frame_timing ? wait_ticks : 0;

	//	This slot's previous submit (if any) is now known complete: the one point a query written two
	//	uses ago is guaranteed available. Occlusion queries: read this slot's previous use into the result
	//	cache now, while its pool range is intact. The reset for the new use is a GPU command recorded
	//	below and executed after this frame's submit, so the host read here always precedes it;
	//	OccqResetSlot clears the bookkeeping the read depends on.
	{
		PROF_EVENT("VK::OccqCollect");
		HWVK.OccqCollectSlot(frame_index);
	}

	//	Acquire on its own. On a full presentation queue this is where the driver blocks instead of in
	//	the timeline wait above (a mailbox/FIFO swapchain with no free image parks here while gpu_wait
	//	reads zero). Skipped in offscreen mode: there is no swapchain image, and image_index keeps the
	//	last presenting frame's stale value, never read this frame (ActiveColorView()/ActiveColorImage()
	//	read offscreen_target instead).
	s_acquire_suboptimal = false;
	if (!offscreen)
	{
		const u64 t_acquire = time_waits ? CPU::QPC() : 0;
		VkResult res;
		{
			PROF_EVENT("VK::AcquireNextImage", PROF_CAT(Wait));
			Device.Statistic->RenderDUMP_Wait.Begin();
			do
			{
				res = WsiVK.AcquireNextImageKHR(HWVK.device, HWVK.swapchain, UINT64_MAX, f.acquire, VK_NULL_HANDLE,
					&image_index);
			} while (VK_TIMEOUT == res || VK_NOT_READY == res);
			Device.Statistic->RenderDUMP_Wait.End();
		}
		if (time_waits)
		{
			const u64 acquire_ticks = CPU::QPC() - t_acquire;
			if (record_wait)
				Device.frame_record.wait += acquire_ticks;
			edge_acquire = frame_timing ? acquire_ticks : 0;
		}
		else
			edge_acquire = 0;
		if (VK_ERROR_OUT_OF_DATE_KHR == res)
			return FALSE;
		if (r5_wsi_classify("vkAcquireNextImageKHR", res))
		{
			//	r5_wsi_classify already logged/counted this VkResult. SURFACE_LOST_KHR also needs this
			//	slot's m_recreate_pending set, so the next BeginFrame bails instead of reusing f.acquire
			//	against the surface about to be rebuilt.
			if (VK_ERROR_SURFACE_LOST_KHR == res)
				ArmRecreate(FALSE);
			return FALSE;
		}
		if (VK_SUCCESS != res && VK_SUBOPTIMAL_KHR != res)
		{
			//	Any other VkResult (e.g. VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT, never requested):
			//	no recovery path, so terminate rather than return FALSE into the caller's unconditional
			//	bracket retry.
			r5_wsi_fatal("vkAcquireNextImageKHR", res); // does not return
			return FALSE; // unreachable safety net
		}
		//	SUBOPTIMAL at acquire still handed over an image and signalled f.acquire, so this frame runs
		//	to completion (returning FALSE would strand a signalled binary semaphore); EndFrame requests
		//	the rebuild once the frame has presented.
		s_acquire_suboptimal = (VK_SUBOPTIMAL_KHR == res);
	}
	else
	{
		edge_acquire = 0;
	}

	{
		PROF_EVENT("VK::BeginCmdAndReset");
		const VkResult reset_res = vkResetCommandPool(HWVK.device, f.pool, 0);
		if (VK_SUCCESS != reset_res)
			r5_wsi_fatal("vkResetCommandPool", reset_res);
		//	Same proof as the command pool above: the slot's previous submit is complete, so the Set-0
		//	fallback sets its draws bound are no longer in use and the pools can recycle them all.
		for (Set0Chunk& ch : f.set0_chunks)
		{
			vkResetDescriptorPool(HWVK.device, ch.pool, 0);
			ch.full = false;
		}
		m_part = 0;
		m_acquire_waited = false;
		edge_submit = 0;
		f.cmd = f.parts[0];
		VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		const VkResult begin_res = vkBeginCommandBuffer(f.cmd, &bi);
		if (VK_SUCCESS != begin_res)
			r5_wsi_fatal("vkBeginCommandBuffer", begin_res);
	}
	++record_serial;
	m_active_view = offscreen ? offscreen_target : HWVK.swapchain_views[image_index];
	m_offscreen_active = offscreen;
	m_frame_valid = TRUE;

	// First command after vkBeginCommandBuffer: a query must be reset before it is written again, and
	// this is the one point where every query this slot could have written last time is both complete
	// (waited above) and already read (OccqCollectSlot above). Outside any render scope.
	HWVK.OccqResetSlot(f.cmd, frame_index);
	//	-vkdebug or r__gpu_timeline: read this slot's GPU phase stamps and start the new frame's.
	GpuPhaseTimerVK.BeginFrame(f.cmd, frame_index);
	//	-gpu_breadcrumbs only: rewind this slot's marker ring (its previous submit completed above) and
	//	stamp the frame start.
	HWVK.BreadcrumbResetSlot(frame_index);
	HWVK.Breadcrumb(f.cmd, "frame begin");

	// Video textures decoded during the previous frame are copied in here, before any scope opens: a
	// buffer-to-image copy inside a rendering scope is invalid, and this is the one point with a live
	// command buffer and no scope.
	{
		PROF_EVENT("VK::FlushVideoUploads");
		TexturesVK.FlushVideoUploads(f.cmd);
	}

	// The frame target's rendering scope opens lazily (see vkHW.h "Lazy frame-target open"): anything
	// that needs it goes through VK_RenderScope so a later u_setrt can end it and open its own; two
	// owners calling vkCmdBeginRendering would nest, which is invalid.
	if (!offscreen)
	{
		// srcStageMask must be COLOR_ATTACHMENT_OUTPUT, not TOP_OF_PIPE: the submit below waits on
		// f.acquire at COLOR_ATTACHMENT_OUTPUT, and TOP_OF_PIPE forms no execution dependency with that
		// wait, so the barrier could reorder ahead of the presentation engine's read (a
		// WRITE_AFTER_READ hazard). oldLayout is UNDEFINED, so nothing needs making available; the
		// execution dependency alone suffices (srcAccessMask stays 0).
		vk_barrier::Record(f.cmd, vk_barrier::Image(HWVK.swapchain_images[image_index], vk_barrier::ColorRange(0, 1),
		                                            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
		                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		                                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT));
	}
	//	The offscreen target's entry barrier is SetFrameTarget's own Transition() call: unlike the
	//	swapchain it is a registered VK_RenderTargets record (resting layout SHADER_READ_ONLY_OPTIMAL, or
	//	wherever the last using frame left it, never UNDEFINED past first creation), so the generic
	//	incoming-transition path applies and no manual barrier belongs here. The clear travels with the
	//	pending state (a deferred frame-target open takes it as its load op).
	m_pending_clear[0] = r;
	m_pending_clear[1] = g;
	m_pending_clear[2] = b;
	m_discard_next_open = FALSE;
	m_frame_open_pending = TRUE;
	return TRUE;
}

BOOL VK_FrameLoop::OpenPendingFrameScope()
{
	//	m_active_view, not m_frame_valid: EndFrame clears m_frame_valid first and still needs this for a
	//	frame nothing opened.
	if (!m_frame_open_pending || VK_NULL_HANDLE == m_active_view)
		return FALSE;
	//	Consume before the open: SetFrameTarget asks TakePendingFrameClear for this view and must not
	//	take it a second time.
	m_frame_open_pending = FALSE;
	const float r = m_pending_clear[0], g = m_pending_clear[1], b = m_pending_clear[2];
	RenderScopeVK.SetFrameTarget(current().cmd, m_active_view, RenderTargetsVK.ExtentOf(m_active_view), r, g, b, TRUE);
	return TRUE;
}

BOOL VK_FrameLoop::SubmitPart(LPCSTR why)
{
	enum Refusal : u32
	{
		kNoFrame,
		kPartLimit,
		kStreamline,
		kLabelOpen,
		kPhaseOpen,
		kZoneOpen,
		kFrameTargetOpened,
		kRefusalCount
	};
	static bool s_logged[kRefusalCount] = {};
	auto refuse = [&](Refusal reason, const char* text) -> BOOL {
		if (!s_logged[reason])
		{
			s_logged[reason] = true;
			RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK: split submit at '%s' refused: %s", why, text);
		}
		return FALSE;
	};
	if (!m_frame_valid)
		return refuse(kNoFrame, "no frame is being recorded");
	if (m_part + 1 >= R5_FRAME_PARTS_MAX)
		return refuse(kPartLimit, "part limit reached");
	//	Streamline's frame markers and DLSS evaluation are bound to one frame command stream.
	if (vk_sl_active())
		return refuse(kStreamline, "Streamline is active");
	//	A debug label, a GPU phase and a profiler zone each end on the buffer they began on.
	if (0 != RenderScopeVK.ExternalLabelDepth())
		return refuse(kLabelOpen, "a debug label is open");
	if (0 != GpuPhaseTimerVK.OpenDepth())
		return refuse(kPhaseOpen, "a GPU phase or timeline scope is open");
	if (0 != vkGpuProfiler::OpenDepth())
		return refuse(kZoneOpen, "a profiler zone is open");
	//	No swapchain write may precede the split: the pending frame target is the proof that none has run.
	if (!m_frame_open_pending)
		return refuse(kFrameTargetOpened, "the frame target was already opened");

	PROF_EVENT("VK::SubmitPart");
	Frame& f = current();

	//	Closes the rendering instance and its pass label; the frame target stays pending with its
	//	deferred clear.
	RenderScopeVK.End(f.cmd);
	GpuPhaseTimerVK.NotePartBoundary(true);
	ConstantRingVK.Flush();
	IndirectRingVK.Flush();
	const VkResult end_res = vkEndCommandBuffer(f.cmd);
	if (VK_SUCCESS != end_res)
	{
		//	An earlier part may already be on the queue, so there is no safe partial recovery.
		if (VK_ERROR_DEVICE_LOST == end_res)
			HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
		r5_wsi_fatal("vkEndCommandBuffer (part)", end_res); // does not return
	}

	//	Only the part that holds the frame's first commands waits the acquire semaphore: it contains the
	//	CB-head swapchain barrier whose source scope the wait covers.
	const bool wait_acquire = 0 == m_part && !m_offscreen_active;
	VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	wait.semaphore = f.acquire;
	wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
	cbi.commandBuffer = f.cmd;
	VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
	si.waitSemaphoreInfoCount = wait_acquire ? 1 : 0;
	si.pWaitSemaphoreInfos = &wait;
	si.commandBufferInfoCount = 1;
	si.pCommandBufferInfos = &cbi;
	const bool edge_timing = RenderDebug::Enabled() || xrProfiler::IsConnected();
	{
		xrCriticalSectionGuard queue_guard(HWVK.queue_guard);
		//	Every upload batch that can hold a copy this part's draws read is on the queue before the part.
		HWVK.FlushUploadBatch();
		const u64 t_submit = edge_timing ? CPU::QPC() : 0;
		const VkResult res = vkQueueSubmit2(HWVK.queue_graphics, 1, &si, VK_NULL_HANDLE);
		if (edge_timing)
			edge_submit += CPU::QPC() - t_submit;
		if (VK_SUCCESS != res)
		{
			if (VK_ERROR_DEVICE_LOST == res)
				HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
			r5_wsi_fatal("vkQueueSubmit2 (part)", res); // does not return
		}
	}
	if (wait_acquire)
		m_acquire_waited = true;

	++m_part;
	f.cmd = f.parts[m_part];
	VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	const VkResult begin_res = vkBeginCommandBuffer(f.cmd, &bi);
	if (VK_SUCCESS != begin_res)
		r5_wsi_fatal("vkBeginCommandBuffer (part)", begin_res);
	//	New recording: drops the draw-state memo of the part just submitted.
	++record_serial;
	GpuPhaseTimerVK.RebindCommandBuffer(f.cmd);
	GpuPhaseTimerVK.NotePartBoundary(false);
	HWVK.Breadcrumb(f.cmd, "part begin");
	return TRUE;
}

BOOL VK_FrameLoop::EndFrame()
{
	if (!m_frame_valid)
		return FALSE; // BeginFrame failed: nothing recorded, image_index stale
	m_frame_valid = FALSE;

	Frame& f = current();

	RenderScopeVK.End(f.cmd);
	//	A frame target nothing opened (no draw, no set_RT_present) still owes its clear: open it with the
	//	clear load op and close it so the image holds defined contents before PRESENT_SRC (and the
	//	offscreen target is left in the layout the next frame expects).
	if (OpenPendingFrameScope())
		RenderScopeVK.End(f.cmd);
	m_discard_next_open = FALSE;
	//	Closes any RENDER_SCOPE label a caller left open, on this buffer, before it ends.
	RenderScopeVK.EndFrame(f.cmd);

	//	The PRESENT_SRC transition and vkQueuePresentKHR are WSI-only: an offscreen frame never acquired
	//	an image. Everything else below (GPU frame-end timestamp, ring flush, vkEndCommandBuffer, the
	//	timeline signal) runs identically in both modes.
	if (!m_offscreen_active)
	{
		VkImage image = HWVK.swapchain_images[image_index];
		vk_barrier::Record(f.cmd, vk_barrier::Image(image, vk_barrier::ColorRange(0, 1),
		                                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		                                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0));
	}

	GpuPhaseTimerVK.EndFrame();
	//	Every R5 phase and render scope is closed by now: close any zone still open, then read back the
	//	finished timestamps. Before vkEndCommandBuffer (it may record a query reset), outside any render
	//	pass, and for offscreen frames as well.
	vkGpuProfiler::Collect(f.cmd);

	// Host-visibility flush for what this frame wrote into the constant ring: a CPU-side cache op, so
	// any point before the submit is fine; a no-op on the coherent heaps desktop GPUs land on.
	ConstantRingVK.Flush();
	IndirectRingVK.Flush();
	VkResult end_res;
	{
		PROF_EVENT("VK::EndCmd");
		end_res = vkEndCommandBuffer(f.cmd);
	}
	if (VK_SUCCESS != end_res)
	{
		//	vkEndCommandBuffer can return OUT_OF_HOST_MEMORY/OUT_OF_DEVICE_MEMORY as well as a generic
		//	recording-state failure; DEVICE_LOST is checked too, as at this file's other WSI call sites.
		//	Any of the three means the device itself is in trouble, which recreating the swapchain cannot
		//	fix, so terminate here rather than fold it into the recreate below.
		if (VK_ERROR_DEVICE_LOST == end_res)
			HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
		if (VK_ERROR_OUT_OF_HOST_MEMORY == end_res || VK_ERROR_OUT_OF_DEVICE_MEMORY == end_res ||
		    VK_ERROR_DEVICE_LOST == end_res)
			r5_wsi_fatal("vkEndCommandBuffer", end_res); // does not return

		//	Log once: a broken command buffer repeats every frame.
		static bool once = false;
		if (!once)
		{
			once = true;
			RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: vkEndCommandBuffer failed at EndFrame (%d) - submit/present skipped this frame", end_res);
		}
		//	Presentation mode only: the COLOR_ATTACHMENT->PRESENT_SRC barrier for `image` is recorded only
		//	here, and the buffer holding it failed to close. Nothing can legally present `image`, and
		//	f.acquire is left signaled with nothing to wait on it when no earlier part took the wait (the
		//	wait lives in the vkQueueSubmit2 below, which this skips; after a split submit part 0 already
		//	consumed it, m_acquire_waited). Set the flag the next presenting BeginFrame checks first (vkHW.h) so
		//	recovery runs through the same destroy/recreate path OUT_OF_DATE uses. An offscreen frame
		//	acquired nothing and recorded no such barrier, so arming it would only force an unrelated
		//	presenting frame through a needless swapchain rebuild.
		if (!m_offscreen_active)
			ArmRecreate(FALSE);
		//	Alongside ActiveColorView/ActiveColorImage's own m_frame_valid guard (already FALSE above): a
		//	failed frame is fully outside the valid window.
		if (VK_NULL_HANDLE != HWVK.device)
			r5_idle_and_settle_profiler(true);
		m_active_view = VK_NULL_HANDLE;
		m_offscreen_active = FALSE;
		return FALSE;
	}

	// The value is committed only after a successful submit: a failed submit never signals, so
	// recording it would deadlock this slot's next BeginFrame wait.
	const u64 submit_value = timeline_next + 1;

	VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	wait.semaphore = f.acquire;
	wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSemaphoreSubmitInfo signal[2]{};
	signal[0] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	signal[1] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	signal[1].semaphore = timeline;
	signal[1].value = submit_value;
	signal[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
	cbi.commandBuffer = f.cmd;
	VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
	si.commandBufferInfoCount = 1;
	si.pCommandBufferInfos = &cbi;
	//	Offscreen: timeline-only; there is no acquire to wait on and no render_done to signal.
	if (!m_offscreen_active)
	{
		//	render_done only hands the swapchain image to the presentation engine. Its sole writers are
		//	colour-attachment output and transfer (clear/blit/copy): the image has no STORAGE usage
		//	(k_swapchain_image_usage), so no shader can write it. The PRESENT_SRC barrier above ends in
		//	COLOR_ATTACHMENT_OUTPUT so its layout transition sits inside this signal's first scope. The
		//	timeline value stays at ALL_COMMANDS: it gates reuse of everything the frame recorded.
		signal[0].semaphore = render_done[image_index];
		signal[0].stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		//	An earlier part (SubmitPart) already consumed the acquire semaphore's signal.
		si.waitSemaphoreInfoCount = m_acquire_waited ? 0 : 1;
		si.pWaitSemaphoreInfos = &wait;
		si.signalSemaphoreInfoCount = 2;
		si.pSignalSemaphoreInfos = signal;
	}
	else
	{
		si.waitSemaphoreInfoCount = 0;
		si.signalSemaphoreInfoCount = 1;
		si.pSignalSemaphoreInfos = &signal[1];
	}
	VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
	if (!m_offscreen_active)
	{
		pi.waitSemaphoreCount = 1;
		pi.pWaitSemaphores = &render_done[image_index];
		pi.swapchainCount = 1;
		pi.pSwapchains = &HWVK.swapchain;
		pi.pImageIndices = &image_index;
	}

	VkResult res;
	const bool edge_timing = RenderDebug::Enabled() || xrProfiler::IsConnected();
	//	The present call with its Streamline markers, Wait stat and frame record.
	auto present = [&]() {
		const u64 t_present = edge_timing ? CPU::QPC() : 0;
		CRenderDevice::FrameRecord* const record = Device.frame_record_on ? &Device.frame_record : nullptr;
		if (record)
			record->presented = false;
		Device.SetStreamlineMarker(sl::PCLMarker::ePresentStart);
		{
			PROF_EVENT("VK::QueuePresent", PROF_CAT(Wait));
			Device.Statistic->RenderDUMP_Wait.Begin();
			if (record)
				record->present[0] = CPU::QPC();
			res = WsiVK.QueuePresentKHR(HWVK.queue_graphics, &pi);
			if (record)
				record->present[1] = CPU::QPC();
			Device.Statistic->RenderDUMP_Wait.End();
		}
		if (record)
			record->presented = (VK_SUCCESS == res || VK_SUBOPTIMAL_KHR == res);
		Device.SetStreamlineMarker(sl::PCLMarker::ePresentEnd);
		edge_present = edge_timing ? CPU::QPC() - t_present : 0;
		m_present_plot = PresentPlot{true, 0, 0, edge_present};
	};
	//	Async present: a presenting frame hands vkQueuePresentKHR to the worker once the submit is out.
	//	Offscreen frames present nothing and never use it.
	const bool present_async = !m_offscreen_active && nullptr != m_present;
	{
		//	Submit and present are queue operations, and loader threads upload through the same queue
		//	while the loading screen draws. Scoped so the lock is released before the frame bookkeeping.
		xrCriticalSectionGuard queue_guard(HWVK.queue_guard);

		//	Frame end: every upload batch that can hold a copy this frame's draws read is on the queue
		//	before the frame's own submit. Inside the queue lock so no loader submit interleaves between
		//	this flush and the frame submit; queue_guard -> upload batch guard is the allowed lock
		//	direction (vkHW.h).
		{
			PROF_EVENT("VK::FlushUploadBatch");
			HWVK.FlushUploadBatch();
		}

		//	Submit and present are timed separately because they fail differently: a costly submit is
		//	command-buffer size or driver state validation; a costly present is the compositor or a full
		//	swapchain. The queue lock is inside both spans on purpose: if a loader thread holds it, that is
		//	this frame's cost.
		const u64 t_submit = edge_timing ? CPU::QPC() : 0;
		{
			PROF_EVENT("VK::QueueSubmit2");
			res = vkQueueSubmit2(HWVK.queue_graphics, 1, &si, VK_NULL_HANDLE);
		}
		if (edge_timing)
			edge_submit += CPU::QPC() - t_submit;
		if (VK_SUCCESS != res)
		{
			//	vkQueueSubmit2 can legally return only OUT_OF_HOST_MEMORY, OUT_OF_DEVICE_MEMORY or
			//	DEVICE_LOST (OUT_OF_DATE_KHR/SURFACE_LOST_KHR are presentation results and not classified
			//	here). Each leaves f.acquire signaled with nothing to wait on it (unless a split submit's part 0
			//	already took the wait) and no recovery path (see
			//	r5_wsi_fatal): terminate rather than return FALSE into a next BeginFrame that reuses it.
			if (VK_ERROR_DEVICE_LOST == res)
				HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
			r5_wsi_fatal("vkQueueSubmit2", res); // does not return
			return FALSE; // unreachable safety net
		}
		timeline_next = submit_value;
		f.timeline_value = submit_value;
		//	Only after vkQueueSubmit2 succeeded: a use that failed at vkEndCommandBuffer returned above,
		//	never executes its reset or queries, and must not be harvested.
		HWVK.OccqNoteSubmitted(frame_index);
		GpuPhaseTimerVK.NoteSubmitted(frame_index);
		vkGpuProfiler::NoteSubmitted();

		if (!m_offscreen_active)
		{
			if (!present_async)
				present();
		}
		else
		{
			edge_present = 0;
			res = VK_SUCCESS;
		}
	}
	//	The submit already succeeded and signalled the timeline, so none of the present handling may fail
	//	this function (see HandlePresentResult). The worker presents now and the next BeginFrame applies
	//	the result, which also receives this frame's acquire-SUBOPTIMAL latch through the job.
	if (!m_offscreen_active)
	{
		if (present_async)
			PostAsyncPresent(edge_timing);
		else
			HandlePresentResult(res, s_acquire_suboptimal);
	}
	s_acquire_suboptimal = false;

	frame_index = (frame_index + 1) % R5_FRAMES_IN_FLIGHT;
	//	Outside BeginFrame/EndFrame's validity window from here on (see m_active_view in vkHW.h). The next
	//	BeginFrame overwrites both before either is read; cleared here so a read between frames finds a
	//	sentinel rather than stale content.
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	return TRUE;
}
//	Out of line because the offscreen case resolves through RenderTargetsVK (vkRenderTarget.h), which
//	vkHW.h cannot include (vkRenderTarget.h includes vkHW.h). Presentation mode answers from the
//	swapchain_images array BeginFrame's acquire wrote image_index against; VK_RenderTargets::ImageOf()
//	has no swapchain-view fallback (unlike FormatOf()/ExtentOf()), so the two modes read different
//	backing stores.
VkImage VK_FrameLoop::ActiveColorImage()
{
	//	Guarded on m_frame_valid, not just m_active_view != VK_NULL_HANDLE: see ActiveColorView in
	//	vkHW.h for why the latter alone is insufficient after a failed EndFrame.
	if (!m_frame_valid || VK_NULL_HANDLE == m_active_view)
		return VK_NULL_HANDLE;
	if (m_offscreen_active)
		return RenderTargetsVK.ImageOf(m_active_view);
	//	Bounds-checked: image_index is meaningful only against the swapchain array BeginFrame's acquire
	//	wrote it against, and a caller reading after a recreate swapped that array must get
	//	VK_NULL_HANDLE, not an out-of-range read.
	return (image_index < HWVK.swapchain_images.size()) ? HWVK.swapchain_images[image_index] : VK_NULL_HANDLE;
}
