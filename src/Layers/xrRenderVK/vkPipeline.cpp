// vkPipeline.cpp : PSO cache and descriptor set layout construction.

#include "stdafx.h"
#include <algorithm>
#include "vkPipeline.h"
#include "vkFormatTraits.h"
#include "vkHash.h"
#include "vkState.h"
#include "vkVertexLayout.h"
#include "vkVertexDecl.h" // r5_decl_length - the identity record's declaration element count
#include "vkConstantTable.h"
#include "vkSamplerCache.h" // canonical set: r5_canon_sampler_binding, CanonLayout
#include "vkDraw.h"
#include "vkLog.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkShaderCache.h" // WriteFileAtomic
#include "vkShaderShim.h"  // IsDepthOnlyCasterPs
#include "vkGpuProfiler.h" // PSO hit/miss/build counters
#include "vkConstantRing.h" // ConstantRingVK.sets: persistent cb sets die with the layouts
#include "vkEngineThread.h" // vk_on_engine_thread: the census counts render-thread builds only
#include <mutex>

VK_PipelineManager PipelineManagerVK;

//	A null pipeline caused by memory pressure is a fact about this moment, not about the key: memoising it would leave the key
//	without a pipeline for the rest of the session.
static bool r5_pso_failure_is_transient(VkResult res)
{
	return VK_ERROR_OUT_OF_HOST_MEMORY == res || VK_ERROR_OUT_OF_DEVICE_MEMORY == res;
}

//	A fragment module built by VK_HW::CreatePatchedFragment for one pipeline build. It is not in the module records, so nothing
//	else destroys it. Vulkan allows destroying a module once the create call that used it has returned, and the pipeline cache
//	keys on the key (which names the original ps), so the patched copy never outlives its plan.
VK_PipelineManager::PsoPlan::~PsoPlan()
{
	if (VK_NULL_HANDLE != ps_filled && VK_NULL_HANDLE != HWVK.device)
		vkDestroyShaderModule(HWVK.device, ps_filled, nullptr);
}

namespace
{
	//	Identity of one pipeline's stage set, state excluded: the module uids of every stage (the fragment one is the effective
	//	stage, 0 when it was dropped), the pipeline layout, whether the fragment stage was patched (patched and unpatched compile
	//	different code) and, for a retargeted fragment stage, which Locations moved (0 = none). FNV-1a over the words; the same stage
	//	set under different fixed-function state is what a graphics-pipeline-library link would reuse.
	u64 r5_stage_set_hash(const u64 (&uids)[5], VkPipelineLayout layout, bool ps_patched, u64 retarget_digest)
	{
		u64 h = vk_hash::kFnv64Offset;
		auto mix = [&h](u64 v) { h = vk_hash::Fnv1a64(&v, sizeof(v), h); };
		for (u64 u : uids)
			mix(u);
		mix(u64(uintptr_t(layout)));
		mix(ps_patched ? 1ull : 0ull);
		mix(retarget_digest);
		return h;
	}

	//	Count and log each application once: one "VK interface zero-fill" line per (ps module, location), carrying the running total
	//	of pipelines built with a filled module. Pipeline builds are few and one-off per key, so a lock and a short linear list are
	//	cheap. `producer_stage` is the stage whose output is missing (VS, DS or GS); only the vertex shader's name is known, so it
	//	is printed as the pair's vertex shader.
	void r5_note_interface_fill(u64 ps_uid, const char* ps_name, const char* vs_name, const char* producer_stage,
	                            u32 filled)
	{
		static std::mutex s_guard;
		static xr_vector<std::pair<u64, u32>> s_seen;
		static u32 s_pipelines = 0;

		std::lock_guard<std::mutex> lock(s_guard);
		++s_pipelines;
		for (u32 loc = 0; loc < 32; ++loc)
		{
			if (0 == ((filled >> loc) & 1u))
				continue;
			const std::pair<u64, u32> id(ps_uid, loc);
			if (std::find(s_seen.begin(), s_seen.end(), id) != s_seen.end())
				continue;
			s_seen.push_back(id);
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK interface zero-fill: ps='%s' location %u (vs='%s'; no %s output, D3D11 reads 0) "
				"[%u pipeline builds filled so far]",
				ps_name ? ps_name : "?", loc, vs_name ? vs_name : "?", producer_stage, s_pipelines);
#if XR_PROFILER_ENABLED
			//	A parked pixel input (VK FXC link) lands here too; the plan's own message names the move, this one the Location it ended up
			//	zero-filled at.
			char prof_msg[256];
			xr_sprintf(prof_msg, sizeof(prof_msg), "VK zero-fill: ps='%.180s' location %u (no %s output)",
				ps_name ? ps_name : "?", loc, producer_stage);
			PROF_MSG_C(prof_msg, 0x44CCFF);
#endif
		}
	}
}

static const ULONGLONG k_pso_oom_backoff_ms = 500;

// ---------------------------------------------------------------------------
// Engine resource index to descriptor binding: the inverse of what vkConstantTable.cpp does at reflection time. It turns the
// engine's class-and-stage-encoded resource index back into the SPIR-V binding. The round trip is exact because every
// (register class, stage) pair has its own 128-slot binding window, and the index carries the class.
// ---------------------------------------------------------------------------
bool r5_resource_binding(u16 index, u16 cls, u32& out_binding, VkDescriptorType& out_type)
{
    R5_VK_StageOrdinal stage;
    u32 local;
    if (!r5_vk_resource_index_decompose(index, stage, local))
        return false;

    R5_VK_ResourceClass resourceClass;
    switch (cls)
    {
    case RC_dx10texture:
        resourceClass = R5_VK_RESOURCE_TEXTURE;
        out_type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        break;
    case RC_sampler:
        resourceClass = R5_VK_RESOURCE_SAMPLER;
        out_type = VK_DESCRIPTOR_TYPE_SAMPLER;
        break;
    case RC_dx11UAV:
        resourceClass = R5_VK_RESOURCE_UAV;
        out_type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        break;
    default:
        return false;
    }

    //	The declared class and the class window the index sits in must agree, or the recovered binding would name a slot in the
    //	wrong window. Only the UAV window is distinguishable from the index alone (sampled images and samplers share one).
    if (r5_vk_resource_index_is_uav(index) != (R5_VK_RESOURCE_UAV == resourceClass))
        return false;

    out_binding = r5_vk_resource_binding_base(resourceClass, stage) + local;
    return true;
}

// Same index decomposition as above, as the (stage, slot) pair CBackend's resource arrays and vkState::samplers are indexed by.
// The pair is per-class: a t0 and a u0 in one stage both decompose to (stage, 0) and are told apart by the descriptor type,
// which routes them to different backend state. Only called for an index r5_resource_binding accepted, so the slot is in range
// by construction.
static bool r5_resource_stage(u16 index, u8& out_stage, u8& out_slot)
{
    R5_VK_StageOrdinal stage;
    u32 slot;
    if (!r5_vk_resource_index_decompose(index, stage, slot))
        return false;

    static_assert(R5_SS_PIXEL == R5_VK_STAGE_PIXEL && R5_SS_VERTEX == R5_VK_STAGE_VERTEX &&
                  R5_SS_GEOMETRY == R5_VK_STAGE_GEOMETRY && R5_SS_HULL == R5_VK_STAGE_HULL &&
                  R5_SS_DOMAIN == R5_VK_STAGE_DOMAIN && R5_SS_COMPUTE == R5_VK_STAGE_COMPUTE,
                  "R5 sampler-stage order must match Vulkan binding stage order");
    //	VK_SamplerBind narrows both to u8; the decomposition's own range checks make that lossless, so they must stay in step with it.
    static_assert(R5_VK_RESOURCE_SLOT_COUNT <= 256 && R5_VK_STAGE_COUNT <= 256,
                  "VK_SamplerBind stores stage and slot as u8");
    out_stage = u8(stage);
    out_slot = u8(slot);
    return true;
}

// ---------------------------------------------------------------------------
// Table generation. R_constant_table carries no parse counter and is rewritten in place by parse_vk/merge/_copy/clear
// (vkConstantTable.cpp and friends), so the manager derives its generation from content: a 64-bit FNV-1a over precisely the
// fields GetLayoutEntry consumes, in walk order (every sampler-destination constant's destination/index/class/dim/name, then
// every constant block's key/size). Same address + same fingerprint = same layout by construction; a re-parse or a free+reuse
// that changed any of them gives a new generation, so a stale layout is never returned. 0 for a null table.
// ---------------------------------------------------------------------------
static u64 r5_ctable_generation(const R_constant_table* t)
{
	if (!t)
		return 0;

	u64 h = vk_hash::kFnv64Offset;
	auto mix = [&h](u64 v) { h = vk_hash::Fnv1a64(&v, sizeof(v), h); };

	mix(t->table.size());
	for (const ref_constant& rc : t->table)
	{
		const R_constant* C = &*rc;
		if (!C || 0 == (C->destination & RC_dest_sampler))
			continue;
		mix(C->destination);
		mix(C->samp.index);
		mix(C->samp.cls);
		mix(C->vk_dim);
		mix(C->components);
		LPCSTR name = C->name.c_str();
		if (name)
			h = vk_hash::Fnv1a64(name, strlen(name), h);
		mix(0xFFFFull);   // name terminator, so adjacent names cannot merge
	}
	mix(t->m_VKBlocks.size());
	for (const R_constant_table::vk_block_record& b : t->m_VKBlocks)
	{
		mix(b.key);
		mix(b.size);
	}
	return h;
}

// ---------------------------------------------------------------------------
// Descriptor set layout
// ---------------------------------------------------------------------------
//	The stage a constant block's CB_Buffer* type tag names; false for a tag that names none.
static bool r5_cb_type_stage(u32 type, R5_VK_StageOrdinal& out)
{
	switch (type)
	{
	case CB_BufferPixelShader: out = R5_VK_STAGE_PIXEL; return true;
	case CB_BufferVertexShader: out = R5_VK_STAGE_VERTEX; return true;
	case CB_BufferGeometryShader: out = R5_VK_STAGE_GEOMETRY; return true;
	case CB_BufferHullShader: out = R5_VK_STAGE_HULL; return true;
	case CB_BufferDomainShader: out = R5_VK_STAGE_DOMAIN; return true;
	case CB_BufferComputeShader: out = R5_VK_STAGE_COMPUTE; return true;
	default: return false;
	}
}

VkPipelineLayout VK_PipelineManager::GetLayout(const R_constant_table* ctable, VkShaderStageFlags stages)
{
	const LayoutEntry* e = GetLayoutEntry(ctable, stages);
	return e ? e->sig->pipeline_layout : VK_NULL_HANDLE;
}

const VK_PipelineManager::LayoutEntry* VK_PipelineManager::GetLayoutEntry(const R_constant_table* ctable,
                                                                          VkShaderStageFlags stages)
{
	xrCriticalSectionGuard guard(m_guard);

	const LayoutKey layout_key{ctable, r5_ctable_generation(ctable), stages};
	auto it = m_layouts.find(layout_key);
	if (it != m_layouts.end())
		return &it->second;

	xr_vector<VkDescriptorSetLayoutBinding> bindings;
	LayoutEntry entry;

	//	A graphics layout is [set 0 canonical samplers, set 1 per-draw push] (R5_SET_GRAPHICS_CANON, r5_set_graphics_draw), or with
	//	-vkcbdyn [set 0 canonical samplers, set 1 dynamic cbuffers, set 2 per-draw push]; compute is [set 0] alone, and its modules
	//	are never remapped (RemapGraphicsSets), so a compute table keeps every sampler in set 0.
	const bool graphics = 0 == (stages & VK_SHADER_STAGE_COMPUTE_BIT);

	//	Every binding carries the full stage class of the pipeline kind, not this table's exact stage mask: a layout may name more
	//	stages than a shader uses, and keeping the mask out of the layout makes its definition a function of the bindings alone,
	//	which lets tables with equal bindings share one VkPipelineLayout (GetSigLayout).
	const VkShaderStageFlags layout_stages =
		graphics ? VK_SHADER_STAGE_ALL_GRAPHICS : VK_SHADER_STAGE_COMPUTE_BIT;

	auto add = [&bindings, layout_stages](u32 binding, VkDescriptorType type)
	{
		for (VkDescriptorSetLayoutBinding& b : bindings)
			if (b.binding == binding)
			{
				//	Every (class, stage) pair owns a disjoint binding window, so a duplicate binding is either the same name declared in the
				//	same stage by both modules of a pass (the ordinary case, one layout entry) or two resources the compiler put on one register.
				if (b.descriptorType != type)
				{
					if (RenderDebug::Enabled())
						RendererLog(ELogCategory::Descriptor, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
						    "VK layout: binding %u is both type %u and %u", binding, b.descriptorType, type);
				}
				return;
			}

		VkDescriptorSetLayoutBinding b{};
		b.binding = binding;
		b.descriptorType = type;
		b.descriptorCount = 1;
		//	Widened to every stage of the pipeline kind rather than tracked per stage: R_constant merges the stages of a name into one
		//	record, so the per-stage detail is gone by the time the layout is built. A layout may name more stages than a shader uses;
		//	the reverse is what Vulkan rejects.
		b.stageFlags = layout_stages;
		bindings.push_back(b);
	};

	if (ctable)
	{
		for (const ref_constant& rc : ctable->table)
		{
			const R_constant* C = &*rc;
			if (!C || 0 == (C->destination & RC_dest_sampler))
				continue;

			u32 binding;
			VkDescriptorType type;
			if (!r5_resource_binding(C->samp.index, C->samp.cls, binding, type))
				continue;

			//	StructuredBuffer / RWStructuredBuffer / Buffer<T> / RWBuffer<T>. r5_resource_binding only knows image descriptors, so the
			//	layout takes the buffer's descriptor type from vk_dim (r5_vk_dim_buffer). It must be declared or the pipeline layout would
			//	lack a binding the shader uses. It stays out of entry.samplers: the draw paths write the VK_BufferBind list below instead
			//	(a live shader bus texel buffer view when the registered resolver has one, else a null descriptor (robustness2) or the
			//	dummy buffer, never an unwritten descriptor).
			if (r5_vk_dim_is_buffer(C->vk_dim))
			{
				const VkDescriptorType buffer_type = VkDescriptorType(r5_vk_dim_buffer_descriptor_type(C->vk_dim));
				add(binding, buffer_type);
				//	One entry per distinct binding, like add(): two names on one register need one descriptor, not two writes.
				bool have_bind = false;
				for (const VK_BufferBind& bb : entry.buffer_binds)
					if (bb.binding == binding)
					{
						have_bind = true;
						break;
					}
				if (!have_bind)
				{
					VK_BufferBind& bb = entry.buffer_binds.emplace_back();
					bb.name = C->name;
					bb.index = C->samp.index;
					bb.uav = r5_vk_resource_index_is_uav(C->samp.index);
					bb.components = C->components;
					if (!r5_resource_stage(C->samp.index, bb.stage, bb.slot))
						bb.stage = bb.slot = 0; // unreachable: r5_resource_binding accepted this index above
					bb.binding = binding;
					bb.type = buffer_type;
					bb.elem = u8(r5_vk_dim_buffer_elem(C->vk_dim));
				}
				static volatile LONG s_reported_buffer_resource = 0;
				if (::InterlockedIncrement(&s_reported_buffer_resource) <= 4)
					RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
					    "VK layout: '%s' is a buffer resource (descriptor type %u) - declared in the layout; "
					    "the draw path binds a live shader bus buffer when one resolves, else a null descriptor or a dummy zeroed buffer",
					    C->name.c_str(), r5_vk_dim_buffer_descriptor_type(C->vk_dim));
				continue;
			}
			//	A name in the canonical table is a sampler of a graphics module that VK_HW::CreateShaderModule left in set 0 at its table
			//	binding (every other resource moved to the per-draw set 1): it is neither declared in the per-draw set nor pushed. The
			//	module remap keys on the same two facts (the name and "not compute"), so both sides agree on which samplers are canonical.
			if (graphics && VK_DESCRIPTOR_TYPE_SAMPLER == type)
			{
				const int set1_binding = r5_canon_sampler_binding(C->name.c_str());
				if (set1_binding >= 0)
				{
					VK_SamplerBind& s1 = entry.canon_samplers.emplace_back();
					s1.name = C->name;
					s1.binding = u32(set1_binding);
					s1.type = type;
					s1.index = C->samp.index;
					s1.dim = C->vk_dim;
					if (!r5_resource_stage(C->samp.index, s1.stage, s1.slot))
						entry.canon_samplers.pop_back();
					continue;
				}
			}
			add(binding, type);

			//	The draw path's copy of this walk, resolved. add() dedupes by binding because a layout may not declare one twice; this list
			//	does not, because the descriptor push tolerates it: two constants on one binding push two writes, the last one winning.
			VK_SamplerBind& s = entry.samplers.emplace_back();
			s.name = C->name;
			s.binding = binding;
			s.type = type;
			s.index = C->samp.index;
			s.dim = C->vk_dim;
			if (!r5_resource_stage(C->samp.index, s.stage, s.slot))
            {
                entry.samplers.pop_back();
                continue;
            }
		}

		//	Constant blocks. A stage whose blocks the module remap moved to the cb set declares them as UNIFORM_BUFFER_DYNAMIC
		//	(r5_cb_stage_dynamic: decided by the stage and its block count alone, which is all a module's numbering can depend on,
		//	so the layout and the remap agree without looking at each other); the ring offset is then a dynamic offset. Every
		//	other block is a plain UNIFORM_BUFFER in the per-draw set, and the ring slice is named by the VkDescriptorBufferInfo
		//	offset of its push write.
		//	A zero-size block reflects when DXC keeps a cbuffer binding whose members were all eliminated; the draw path has no bytes to
		//	name for it, so a static one stays out of the layout too. The two walks must agree on which bindings exist or a pushed set
		//	leaves one unwritten. A dynamic one stays in: the module declares the variable in set 1 and the offset list is one per
		//	binding.
		const u32 cb_cap = graphics ? HWVK.cb_dyn_cap : 0;
		u32 stage_blocks[R5_VK_STAGE_COUNT] = {};
		if (cb_cap)
			for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
			{
				R5_VK_StageOrdinal stage;
				if (r5_cb_type_stage(b.key & CB_BufferTypeMask, stage))
					++stage_blocks[stage];
			}
		for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
		{
			const u32 binding = (b.key & CB_BufferIndexMask) + r5_vk_b_base(b.key & CB_BufferTypeMask);
			R5_VK_StageOrdinal stage;
			if (cb_cap && r5_cb_type_stage(b.key & CB_BufferTypeMask, stage) &&
			    r5_cb_stage_dynamic(stage, stage_blocks[stage], cb_cap))
				add(binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC);
			else if (b.size)
				add(binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
		}
	}

	//	Canonical binding order: the layout is keyed by its definition, not by the order a table lists its constants in.
	std::sort(bindings.begin(), bindings.end(),
	    [](const VkDescriptorSetLayoutBinding& a, const VkDescriptorSetLayoutBinding& b) { return a.binding < b.binding; });

	entry.sig = GetSigLayout(bindings, graphics);
	if (!entry.sig)
		return nullptr;
	++layout_tables;
	if (RenderDebug::Enabled())
		RendererLog(ELogCategory::Descriptor, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK layout: %u per-draw bindings, %u canonical samplers on set 0 (%s) | %u table layouts over %u signatures",
		    u32(bindings.size()), u32(entry.canon_samplers.size()), graphics ? "graphics" : "compute",
		    layout_tables.load(), layout_sigs.load());

	//	Address stability is what the Entry::samplers pointer rides on: an unordered_map is node-based, so a later insert can rehash
	//	without moving the element this returns.
	return &(m_layouts[layout_key] = std::move(entry));
}

// ---------------------------------------------------------------------------
// Shared layout objects, one per descriptor signature. Two constant tables that declare the same (binding, type) set, however
// they name or order them and whichever stage mask they were built under, get the same VkDescriptorSetLayout and
// VkPipelineLayout. A pipeline switch between them is then a no-op for descriptor state: the same pipeline layout handle means
// "identically defined" layouts, so a push descriptor set already recorded stays valid across the bind (VK_DrawStateCache
// keeps its memo).
// ---------------------------------------------------------------------------
const VK_PipelineManager::SigLayout* VK_PipelineManager::GetSigLayout(
    const xr_vector<VkDescriptorSetLayoutBinding>& all_bindings, bool graphics)
{
	SigKey sig_key;
	sig_key.graphics = graphics;
	sig_key.bindings.reserve(all_bindings.size());
	for (const VkDescriptorSetLayoutBinding& b : all_bindings)
		sig_key.bindings.push_back((u64(b.binding) << 16) | u64(b.descriptorType));

	auto found = m_sig_layouts.find(sig_key);
	if (found != m_sig_layouts.end())
		return &found->second;

	//	The dynamic cbuffers (-vkcbdyn) are the cb set; `bindings` from here on is the per-draw set alone. Without any dynamic
	//	binding it is the table's list itself, untouched.
	xr_vector<VkDescriptorSetLayoutBinding> per_draw_bindings;
	xr_vector<u32> cb_bindings;
	for (const VkDescriptorSetLayoutBinding& b : all_bindings)
		if (VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC == b.descriptorType)
			cb_bindings.push_back(b.binding);
	if (!cb_bindings.empty())
		for (const VkDescriptorSetLayoutBinding& b : all_bindings)
			if (VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC != b.descriptorType)
				per_draw_bindings.push_back(b);
	const xr_vector<VkDescriptorSetLayoutBinding>& bindings = cb_bindings.empty() ? all_bindings : per_draw_bindings;

	//	Push vs allocated Set 0: a pure function of the signature (binding count) against the device limit, so every table of one
	//	signature agrees. <= limit: the push layout. > limit: a normal layout whose sets VK_FrameLoop::AllocSet0 hands out per
	//	draw; its descriptor needs are recorded per type so the pools can be sized exactly.
	const bool push_layout = bindings.size() <= HWVK.max_push_descriptors;
	SigLayout sig;
	if (!push_layout)
	{
		u32 per_type[R5_SET0_MAX_DESC_TYPES] = {};
		bool type_ok = true;
		for (const VkDescriptorSetLayoutBinding& b : bindings)
		{
			if (u32(b.descriptorType) >= R5_SET0_MAX_DESC_TYPES)
				type_ok = false;
			else
				++per_type[b.descriptorType];
		}
		if (bindings.size() > R5_MaxDescriptorWrites || !type_ok)
		{
			//	The draw path assembles into R5_MaxDescriptorWrites-sized arrays, so a wider set could never be fully written; refuse it
			//	loudly instead of drawing with unwritten descriptors.
			r5_note_hard_failure("VK layout: too many set-0 descriptors");
			static volatile LONG s_reported_push_desc = 0;
			if (0 == ::InterlockedExchange(&s_reported_push_desc, 1))
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK layout: %u set-0 descriptors needed, the allocated-set fallback takes at most %u "
				    "(or a descriptor type it cannot pool) - pipeline skipped",
				    u32(bindings.size()), u32(R5_MaxDescriptorWrites));
			return nullptr;
		}
		for (u32 t = 0; t < R5_SET0_MAX_DESC_TYPES; ++t)
			if (per_type[t])
			{
				sig.set0.per_set[sig.set0.per_set_count].type = VkDescriptorType(t);
				sig.set0.per_set[sig.set0.per_set_count].descriptorCount = per_type[t];
				++sig.set0.per_set_count;
			}
		static volatile LONG s_reported_set0_fallback = 0;
		if (::InterlockedIncrement(&s_reported_set0_fallback) <= 8)
			RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK layout: %u set-0 descriptors exceed the %u pushable - allocated-set fallback (%s)",
			    u32(bindings.size()), HWVK.max_push_descriptors, graphics ? "graphics" : "compute");
	}

	VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	dslci.flags = push_layout ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0;
	dslci.bindingCount = u32(bindings.size());
	dslci.pBindings = bindings.empty() ? nullptr : bindings.data();

	if (VK_SUCCESS != vkCreateDescriptorSetLayout(HWVK.device, &dslci, nullptr, &sig.set_layout))
	{
		r5_note_hard_failure("VK layout: vkCreateDescriptorSetLayout");
		static volatile LONG s_reported_set_layout = 0;
		if (0 == ::InterlockedExchange(&s_reported_set_layout, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK layout: vkCreateDescriptorSetLayout failed (%u bindings)", u32(bindings.size()));
		return nullptr;
	}

	sig.set0_allocated = !push_layout;
	sig.set0.layout = push_layout ? VK_NULL_HANDLE : sig.set_layout;

	//	Graphics: [0] the canonical sampler set layout (the same object in every graphics layout, so set 0 stays compatible, and
	//	bound, across layout changes); with -vkcbdyn [1] the cb set, an empty one for a table without dynamic cbuffers, so that
	//	the per-draw set is the last, as every graphics module was renumbered for; then the per-draw set. Compute: the per-draw
	//	set alone, at 0.
	VkDescriptorSetLayout set_layouts[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
	u32 set_layout_count = 1;
	if (graphics)
	{
		const u32 cb_cap = HWVK.cb_dyn_cap;
		set_layouts[R5_SET_GRAPHICS_CANON] = SamplerCacheVK.CanonLayout();
		set_layouts[r5_set_graphics_draw(cb_cap)] = sig.set_layout;
		set_layout_count = r5_set_graphics_draw(cb_cap) + 1;
		if (cb_cap)
		{
			if (!cb_bindings.empty())
				sig.cb = GetCbLayout(cb_bindings);
			set_layouts[R5_SET_GRAPHICS_CB] =
			    !cb_bindings.empty() ? (sig.cb ? sig.cb->layout : VK_NULL_HANDLE) : EmptySetLayout();
		}
		if (VK_NULL_HANDLE == set_layouts[R5_SET_GRAPHICS_CANON] ||
		    (cb_cap && VK_NULL_HANDLE == set_layouts[R5_SET_GRAPHICS_CB]))
		{
			//	CanonLayout (or GetCbLayout / EmptySetLayout) logged it. Without the canonical set a remapped module's canonical
			//	samplers would be declared by no layout, so no graphics pipeline could be built; without the cb set its cbuffers
			//	would not be.
			vkDestroyDescriptorSetLayout(HWVK.device, sig.set_layout, nullptr);
			return nullptr;
		}
	}
	else
		set_layouts[R5_SET_COMPUTE_DRAW] = sig.set_layout;

	VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	plci.setLayoutCount = set_layout_count;
	plci.pSetLayouts = set_layouts;
	if (VK_SUCCESS != vkCreatePipelineLayout(HWVK.device, &plci, nullptr, &sig.pipeline_layout))
	{
		r5_note_hard_failure("VK layout: vkCreatePipelineLayout");
		static volatile LONG s_reported_pipeline_layout = 0;
		if (0 == ::InterlockedExchange(&s_reported_pipeline_layout, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK layout: vkCreatePipelineLayout failed");
		vkDestroyDescriptorSetLayout(HWVK.device, sig.set_layout, nullptr);
		return nullptr;
	}

	//	set0.layout names sig.set_layout by value, so the stored copy stays correct; the node's address is what LayoutEntry::sig keeps.
	++layout_sigs;
	return &(m_sig_layouts[std::move(sig_key)] = sig);
}

// ---------------------------------------------------------------------------
// The cb set (R5_SET_GRAPHICS_CB, -vkcbdyn): the vertex and pixel cbuffers of a signature as dynamic uniform buffers, one
// VkDescriptorSetLayout per distinct binding list. The window of a binding gives its stage and its backend slot, so the whole
// layout is a function of the binding list (the signature key), like the per-draw set.
// ---------------------------------------------------------------------------
const VK_CbLayout* VK_PipelineManager::GetCbLayout(const xr_vector<u32>& bindings)
{
	CbKey key;
	key.bindings = bindings;
	auto found = m_cb_layouts.find(key);
	if (found != m_cb_layouts.end())
		return &found->second;

	const u32 count = u32(bindings.size());
	const u32 vs_base = r5_vk_b_binding_base(R5_VK_STAGE_VERTEX);
	const u32 ps_base = r5_vk_b_binding_base(R5_VK_STAGE_PIXEL);
	bool ok = count > 0 && count <= R5_CB_MAX_DYN &&
	          count <= HWVK.physical_device_props.limits.maxDescriptorSetUniformBuffersDynamic;
	for (u32 i = 0; ok && i < count; ++i)
		ok = bindings[i] >= vs_base && bindings[i] < ps_base + R5_VK_SHIFT_B_STRIDE &&
		     (0 == i || bindings[i] > bindings[i - 1]);
	if (!ok)
	{
		r5_note_hard_failure("VK layout: cb set shape");
		static volatile LONG s_reported_cb_shape = 0;
		if (0 == ::InterlockedExchange(&s_reported_cb_shape, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK layout: %u dynamic cbuffers do not fit one cb set (max %u of the device's %u) - pipeline skipped", count,
			    u32(R5_CB_MAX_DYN), HWVK.physical_device_props.limits.maxDescriptorSetUniformBuffersDynamic);
		return nullptr;
	}

	VK_CbLayout cb;
	VkDescriptorSetLayoutBinding layout_bindings[R5_CB_MAX_DYN]{};
	for (u32 i = 0; i < count; ++i)
	{
		const u32 binding = bindings[i];
		const bool vertex = binding < ps_base;
		VkDescriptorSetLayoutBinding& lb = layout_bindings[i];
		lb.binding = binding;
		lb.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
		lb.descriptorCount = 1;
		lb.stageFlags = vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
		VK_CbBind& bind = cb.binds[i];
		bind.binding = binding;
		bind.bt = u8(vertex ? R_constants::BT_VertexBuffer : R_constants::BT_PixelBuffer);
		bind.index = u8(binding - (vertex ? vs_base : ps_base));
		cb.slot_mask |= 1u << (binding - vs_base);
	}
	cb.count = count;

	VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	ci.bindingCount = count;
	ci.pBindings = layout_bindings;
	if (VK_SUCCESS != vkCreateDescriptorSetLayout(HWVK.device, &ci, nullptr, &cb.layout))
	{
		r5_note_hard_failure("VK layout: cb set vkCreateDescriptorSetLayout");
		static volatile LONG s_reported_cb_layout = 0;
		if (0 == ::InterlockedExchange(&s_reported_cb_layout, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK layout: vkCreateDescriptorSetLayout failed for the cb set (%u bindings)", count);
		return nullptr;
	}
	cb.alloc.layout = cb.layout;
	cb.alloc.per_set[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
	cb.alloc.per_set[0].descriptorCount = count;
	cb.alloc.per_set_count = 1;
	return &(m_cb_layouts[std::move(key)] = cb);
}

VkDescriptorSetLayout VK_PipelineManager::EmptySetLayout()
{
	if (VK_NULL_HANDLE != m_empty_set_layout)
		return m_empty_set_layout;
	VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
	if (VK_SUCCESS != vkCreateDescriptorSetLayout(HWVK.device, &ci, nullptr, &m_empty_set_layout))
	{
		m_empty_set_layout = VK_NULL_HANDLE;
		r5_note_hard_failure("VK layout: empty cb set vkCreateDescriptorSetLayout");
		static volatile LONG s_reported_empty_layout = 0;
		if (0 == ::InterlockedExchange(&s_reported_empty_layout, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK layout: vkCreateDescriptorSetLayout failed for the empty cb set");
	}
	return m_empty_set_layout;
}

// ---------------------------------------------------------------------------
// Pipeline construction
// ---------------------------------------------------------------------------
VkPipeline VK_PipelineManager::Build(const VK_PipelineKey& key, const VK_PipelineBuildInfo& info,
                                     VkPipelineLayout layout, VkResult* out_result, BuildReport* out_report)
{
	if (out_result)
		*out_result = VK_SUCCESS;
	PsoPlan plan;
	if (!Prepare(plan, key, info, layout))
		return VK_NULL_HANDLE;
	return CreateMonolithic(plan, key, info, layout, out_result, out_report, true);
}

//	Everything a graphics create needs except the driver call: stage list, patched fragment stage, vertex input and every
//	fixed-function struct. The names below alias the plan's members, so the create infos chained here point into the plan.
bool VK_PipelineManager::Prepare(PsoPlan& plan, const VK_PipelineKey& key, const VK_PipelineBuildInfo& info,
                                 VkPipelineLayout layout)
{
	plan.t_start = CPU::QPC();
	VkPipelineShaderStageCreateInfo (&stages)[5] = plan.stages;
	u32& stage_count = plan.stage_count;

	//	`next` is the VkShaderModuleCreateInfo of an inline (maintenance5) stage, which has no module handle: a null module with no
	//	chain is "no stage", a null module with one is the stage itself.
	auto add_stage = [&stages, &stage_count](VkShaderModule m, VkShaderStageFlagBits s, const void* next = nullptr)
	{
		if (VK_NULL_HANDLE == m && nullptr == next)
			return;
		VkPipelineShaderStageCreateInfo& ci = stages[stage_count++];
		ci.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		ci.pNext = next;
		ci.stage = s;
		ci.module = m;
		//	Every shader R5 compiles uses "main"; the entry point is fixed in the DXC invocation, as in R4's D3DCompile call.
		ci.pName = "main";
	};

	add_stage(key.vs, VK_SHADER_STAGE_VERTEX_BIT);
	add_stage(key.hs, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT);
	add_stage(key.ds, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT);
	add_stage(key.gs, VK_SHADER_STAGE_GEOMETRY_BIT);

	//	Depth-only scopes drop the fragment stage. The smap families (r5_set_single_RT(nullptr, zb): sun cascade, rain, spot, point)
	//	open a zero-colour-attachment scope and draw opaque casters through the corpus's "dumb" PS, which is `return 0` into
	//	SV_Target. D3D tolerates a PS writing a target with no RTV bound; Vulkan's dynamic rendering validates the shader/attachment
	//	interface and reports every such draw. With zero colour attachments a non-discarding fragment stage has no observable
	//	effect (it cannot change which texels pass the depth test nor what depth they write), so omitting it is pixel-identical.
	//	Alpha-tested casters do discard, and clip() is what stops a killed texel from writing depth, so ModuleHasDiscard keeps their
	//	fragment stage: dropping it would shadow foliage and detail casters as fully opaque. An SV_Depth writer (BuiltIn FragDepth,
	//	models_scope_zwrite.ps) is the depth output itself and is kept by the same answer.
	//	The alpha-tested caster PS kept above had its SV_Target export stripped by the shader shim (rule 5), so it is only valid
	//	with no colour attachment. A colour-attachment bind would write nothing, so say so once instead of rendering silently wrong.
	if (0 != key.color_count && CShaderShimVK::IsDepthOnlyCasterPs(info.debug_name))
	{
		static volatile LONG s_reported_stripped_ps_colour = 0;
		if (0 == ::InterlockedExchange(&s_reported_stripped_ps_colour, 1))
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' binds a pixel shader whose SV_Target export the shim strips (depth-only "
			    "caster) to %u colour attachment(s) - it writes no colour", info.debug_name, key.color_count);
	}
	plan.depth_only_no_discard = (0 == key.color_count) && !HWVK.ModuleHasDiscard(key.ps);
	const bool depth_only_no_discard = plan.depth_only_no_discard;
	//	D3D11 reads a pixel-shader input no earlier output feeds as zero; Vulkan leaves an unwritten Location undefined (and the
	//	layer reports VUID-RuntimeSpirv-OpEntryPoint-08743). The corpus pairs models_selflight (SV_Position only) with
	//	accum_emissive, which samples s_base at TEXCOORD0.xy, so the fragment stage is swapped for a copy whose unmatched inputs are
	//	zero-initialised Private variables. The pixel inputs come from the last pre-rasterisation stage (the geometry shader if
	//	there is one, else the domain shader, else the vertex shader), so that is the interface judged. The same pass first moves a
	//	pixel input to the Location D3D11's register linkage feeds it from when FXC and DXC disagree about it
	//	(VK_HW::CreatePatchedFragment).
	//	The same copy drops the colour outputs of a fragment stage that survived into a scope with no colour attachment (an
	//	alpha-tested caster kept for its discard): D3D11 ignores the writes, Vulkan reports each one. The mask test skips a module
	//	that exports no colour; the rewrite leaves BuiltIn outputs (FragDepth) alone.
	//	With maintenance5 the patched SPIR-V goes into the stage inline (VkShaderModuleCreateInfo in the stage's pNext, module
	//	null): no throwaway module per build. The words and the create info are declared here so they outlive
	//	vkCreateGraphicsPipelines.
	xr_vector<u32>& ps_inline_words = plan.ps_inline_words;
	VkShaderModuleCreateInfo& ps_inline_ci = plan.ps_inline_ci;
	bool& ps_inline = plan.ps_inline;
	bool& ps_patched = plan.ps_patched;
	u32& ps_stage_index = plan.ps_stage_index;
	//	Locations the patched stage zero-fills. Reported only once a pipeline built from that stage exists (NoteBuilt), since a
	//	refused inline stage is rebuilt unpatched and fills nothing.
	u32& ps_filled_locations = plan.ps_filled_locations;
	//	Non-zero when the fragment stage's inputs were moved to other Locations (a hash of the moves); part of the stage-set
	//	identity (NoteBuilt).
	u64& ps_retarget_digest = plan.ps_retarget_digest;
	plan.producer_is_ds_gs = (VK_NULL_HANDLE != key.gs || VK_NULL_HANDLE != key.ds);
	plan.producer_stage = VK_NULL_HANDLE != key.gs ? "GS" : (VK_NULL_HANDLE != key.ds ? "DS" : "VS");
	VkShaderModule ps_module = depth_only_no_discard ? VK_NULL_HANDLE : key.ps;
	if (VK_NULL_HANDLE != ps_module)
	{
		const VkShaderModule producer = VK_NULL_HANDLE != key.gs ? key.gs : (VK_NULL_HANDLE != key.ds ? key.ds : key.vs);
		const bool match_iface = (VK_NULL_HANDLE != producer);
		const bool strip_color_outputs = (0 == key.color_count && 0 != HWVK.ModuleFragmentOutputMask(key.ps));
		if (HWVK.has_maintenance5)
		{
			ps_inline = HWVK.BuildPatchedFragmentWords(producer, key.ps, match_iface, strip_color_outputs,
			                                           ps_inline_words, &ps_filled_locations, nullptr, nullptr,
			                                           &ps_retarget_digest);
			if (ps_inline)
			{
				ps_inline_ci.codeSize = ps_inline_words.size() * sizeof(u32);
				ps_inline_ci.pCode = ps_inline_words.data();
				ps_patched = true;
			}
		}
		else
		{
			plan.ps_filled = HWVK.CreatePatchedFragment(producer, key.ps, match_iface, strip_color_outputs,
			                                            &ps_filled_locations, nullptr, &ps_retarget_digest);
			if (VK_NULL_HANDLE != plan.ps_filled)
			{
				ps_module = plan.ps_filled;
				ps_patched = true;
			}
		}
	}
	ps_stage_index = stage_count;
	add_stage(ps_inline ? VK_NULL_HANDLE : ps_module, VK_SHADER_STAGE_FRAGMENT_BIT,
	          ps_inline ? &ps_inline_ci : nullptr);

	//	The blend signature is the only carrier of the state's baked fields. A key that never went through SetBlend has none and
	//	would build a pipeline that writes no colour: refuse instead.
	if (!(key.blend_sig & R5_BLEND_SIG_PRESENT))
	{
		r5_note_hard_failure("VK pipeline: key has no blend signature");
		static volatile LONG s_reported_no_blend_sig = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_blend_sig, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' key carries no blend signature (SetBlend never called) - pipeline skipped",
			    info.debug_name ? info.debug_name : "?");
		return false;
	}

	if (VK_NULL_HANDLE == key.vs)
	{
		r5_note_hard_failure("VK pipeline: no vertex shader");
		static volatile LONG s_reported_no_vs = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_vs, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' has no vertex shader", info.debug_name ? info.debug_name : "?");
		return false;
	}

	//	Vertex input. Vulkan matches by location, X-Ray declares by semantic, so this is the CreateInputLayout step with locations
	//	taken from reflection.
	xr_vector<VkVertexInputBindingDescription>& vi_bindings = plan.vi_bindings;
	xr_vector<VkVertexInputAttributeDescription>& vi_attribs = plan.vi_attribs;
	if (info.vs_inputs && info.vs_inputs->empty())
	{
		//	Procedural fullscreen VS: an SV_VertexID-only signature reflects as a valid, empty input list and pairs with no declaration
		//	by design; an empty VkPipelineVertexInputStateCreateInfo is correct here.
	}
	else if (info.vs_inputs && info.d3d_elements)
	{
		const VK_VertexLayout::Result layout_result =
			VK_VertexLayout::BuildEx(*info.vs_inputs, info.d3d_elements, vi_bindings, vi_attribs, info.debug_name);
		if (VK_VertexLayout::Result::HardIncompatible == layout_result)
		{
			//	An unmapped declaration type, a float/int base-type mismatch or a location past maxVertexInputAttributes: the layout builder
			//	already logged which element. A pipeline built around it would read garbage (or be invalid Vulkan, VUID-08733 family), so
			//	refuse it. The caller memoises the null pipeline and skips the draw.
			r5_note_hard_failure("VK pipeline: vertex layout hard-incompatible");
			return false;
		}
		if (VK_VertexLayout::Result::Ok != layout_result)
		{
			//	Not fatal: R4 tolerates a declaration that feeds only part of the signature, and so does this. Worth a line because an input
			//	the VS reads but nothing writes reads as garbage (geometry displaced off screen, with nothing in validation to say so, which
			//	is how missing flora presents).
			if (RenderDebug::Enabled())
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				    "VK pipeline: '%s' vertex declaration does not feed every VS input",
				    info.debug_name ? info.debug_name : "?");
		}
	}
	else if (info.vs_inputs && !info.d3d_elements)
	{
		//	The VS reads vertex inputs and the draw names no declaration to feed them: every Location needs an attribute (VUID-07904)
		//	and there is nothing to describe them with. Refuse, as for an unbuildable layout above.
		r5_note_hard_failure("VK pipeline: vertex inputs without a vertex declaration");
		return false;
	}
	else
	{
		//	Only reached with no VS input signature (every vs_inputs case is handled above). Build never runs, so nothing above can
		//	report it. The pipeline gets an empty vertex input state and every attribute reads zero, drawing a degenerate mesh
		//	silently, like the unfed-input case.
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' missing VS input signature - no vertex input bound",
			    info.debug_name ? info.debug_name : "?");
	}

	VkPipelineVertexInputStateCreateInfo& vi = plan.vi;
	vi.vertexBindingDescriptionCount = u32(vi_bindings.size());
	vi.pVertexBindingDescriptions = vi_bindings.empty() ? nullptr : vi_bindings.data();
	vi.vertexAttributeDescriptionCount = u32(vi_attribs.size());
	vi.pVertexAttributeDescriptions = vi_attribs.empty() ? nullptr : vi_attribs.data();

	VkPipelineInputAssemblyStateCreateInfo& ia = plan.ia;
	switch (key.topology_class)
	{
	case R5_TOPO_POINT: ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
		break;
	case R5_TOPO_LINE: ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
		break;
	case R5_TOPO_PATCH: ia.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
		break;
	default: ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
		break;
	}
	//	X-Ray never emits a restart index; strips are drawn as separate calls.
	ia.primitiveRestartEnable = VK_FALSE;

	//	Choke point for both topology-class producers (vkDraw.cpp's in-frame path and the pipeline prewarm path): drift between
	//	them would build a PATCH_LIST pipeline missing a stage, or a stage pair with no PATCH_LIST topology
	//	(VUID-VkGraphicsPipelineCreateInfo-topology-08889). Refuse instead of creating an invalid pipeline; the draw path handles a
	//	null one.
	const bool has_hs = (VK_NULL_HANDLE != key.hs);
	const bool has_ds = (VK_NULL_HANDLE != key.ds);
	//	tessellationShader is an optional feature (VUID-VkGraphicsPipelineCreateInfo-pStages-00705, -topology-08889): without it no
	//	HS/DS stage or PATCH_LIST topology may appear. CBackend::is_TessEnabled() reports "off", so the draw path does not key these
	//	in; this is the choke point for any producer that does (prewarm, memo), so the failure is a skipped draw, not an invalid
	//	pipeline.
	if (!HWVK.has_tessellation && (has_hs || has_ds || R5_TOPO_PATCH == key.topology_class))
	{
		r5_note_hard_failure("VK pipeline: tessellation requested without tessellationShader");
		static volatile LONG s_reported_no_tess = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_tess, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' needs tessellation (hs=%d, ds=%d, patch=%d) but the device has no "
			    "tessellationShader - pipeline skipped",
			    info.debug_name ? info.debug_name : "?", has_hs, has_ds,
			    R5_TOPO_PATCH == key.topology_class);
		return false;
	}
	const bool is_patch = (R5_TOPO_PATCH == key.topology_class);
	if ((is_patch && !(has_hs && has_ds)) || (!is_patch && (has_hs || has_ds)))
	{
		r5_note_hard_failure("VK pipeline: topology/tess mismatch");
		static volatile LONG s_reported_topo_tess = 0;
		if (0 == ::InterlockedExchange(&s_reported_topo_tess, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' topology/tessellation-stage mismatch (patch=%d, hs=%d, ds=%d)",
			    info.debug_name ? info.debug_name : "?", is_patch, has_hs, has_ds);
		return false;
	}

	VkPipelineTessellationStateCreateInfo& tess = plan.tess;
	tess.patchControlPoints = key.patch_control_points;

	//	Counts only: the values are dynamic. Both must be 1 here, because VK_DYNAMIC_STATE_VIEWPORT leaves the count static.
	VkPipelineViewportStateCreateInfo& vp = plan.vp;
	vp.viewportCount = 1;
	vp.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo& rs = plan.rs;
	//	LINE needs fillModeNonSolid (VUID-VkPipelineRasterizationStateCreateInfo-polygonMode-01507); a device without it draws the
	//	wireframe override solid.
	rs.polygonMode = HWVK.has_fill_mode_non_solid ? r5_polygon_mode(key.fill_mode) : VK_POLYGON_MODE_FILL;
	//	Overwritten by vkCmdSetCullMode / vkCmdSetFrontFace before the draw; filled with the common case so a pipeline is valid if
	//	bound without them.
	rs.cullMode = VK_CULL_MODE_BACK_BIT;
	rs.frontFace = R5_FRONT_FACE;
	rs.lineWidth = 1.0f;
	rs.depthClampEnable = VK_FALSE;
	rs.rasterizerDiscardEnable = VK_FALSE;
	rs.depthBiasEnable = VK_FALSE;

	VkPipelineMultisampleStateCreateInfo& ms = plan.ms;
	ms.rasterizationSamples = key.samples ? (VkSampleCountFlagBits)key.samples : VK_SAMPLE_COUNT_1_BIT;

	//	Alpha-to-coverage. R4 asks for it only from an MSAA>1x context: the ATOC rasterization state is set inside the deferred
	//	alpha-test blender path, whose own flag is non-zero only while MSAA is enabled. AND-ing with rasterizationSamples>1
	//	reproduces that gate, so a caller that sets a2c without MSAA cannot produce a hardware no-op that matches no R4 configuration.
	//	samples is pinned to 1x. R4's MSAA is a per-sample deferred technique, not just alpha-to-coverage on alpha-tested draws: it
	//	changes the G-buffer target types, every accumulation-lighting shader reads the G-buffer through
	//	Texture2DMS.Load(pos2d, iSample) once USE_MSAA is defined, and edge pixels take SV_SAMPLEINDEX-driven per-sample invocation
	//	off a stencil-marked pre-pass. The R5 shader corpus has no multisample sampling path, so samples>1 on the G-buffer targets
	//	would resolve or discard per-sample data before lighting: silently wrong output, not anti-aliasing. The gate is inert at 1x.
	ms.alphaToCoverageEnable =
		(r5_blend_sig_a2c(key.blend_sig) && ms.rasterizationSamples > VK_SAMPLE_COUNT_1_BIT) ? VK_TRUE : VK_FALSE;

	//	All of this is dynamic state; the struct exists because Vulkan requires one whenever the pipeline has a depth or stencil
	//	attachment.
	VkPipelineDepthStencilStateCreateInfo& dss = plan.dss;
	dss.depthTestEnable = VK_TRUE;
	dss.depthWriteEnable = VK_TRUE;
	dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	dss.minDepthBounds = 0.0f;
	dss.maxDepthBounds = 1.0f;

	//	R4 applies one canonical OM blend/write state across every color attachment (Blender_Recorder_R2::r_ColorWriteEnable stamps
	//	the same mask onto all four RenderTargetWriteMask slots); every attachment starts as that one state. The per-attachment
	//	write masks adjusted below need independentBlend (enabled in device init when the device offers it); without it
	//	VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605 requires every blend[0..color_count) entry to be byte-identical,
	//	including interior VK_RenderScope holes that carry no view, and a non-uniform mask falls back to the canonical state.
	//	The signature already holds the translated equation and the effective write mask (the CBackend override folded in by
	//	VK_PipelineKey::SetBlend).
	const VkPipelineColorBlendAttachmentState canonical = r5_blend_sig_attachment(key.blend_sig);

	VkPipelineColorBlendAttachmentState (&blend)[4] = plan.blend;
	for (u32 i = 0; i < key.color_count && i < 4; ++i)
		blend[i] = canonical;

	//	Attachments the fragment stage never writes. D3D leaves an RTV the PS declares no SV_Target for untouched; Vulkan hands a
	//	write-enabled attachment undefined values when the stage exports nothing to that location (rt_Heat at slot 1 under a PS
	//	that writes only SV_Target0, the motion-vector slot 2 likewise), so such an attachment's write mask is zeroed. The mask is
	//	a pure function of the PS module the key already names (ps_id): the module's Output Locations were read from its words at
	//	creation, so no key field is needed and the prewarm path, which reaches this same Build, agrees by construction. A missing
	//	fragment stage (null ps, or dropped above) writes nothing at all. ~0u = interface not modelled / unknown module: leave the
	//	canonical mask.
	const u32 ps_outputs = (VK_NULL_HANDLE == key.ps || depth_only_no_discard)
		? 0u : HWVK.ModuleFragmentOutputMask(key.ps);
	if (0 != canonical.colorWriteMask && ~0u != ps_outputs)
	{
		bool masked_any = false;
		for (u32 i = 0; i < key.color_count && i < 4; ++i)
			if (0 == ((ps_outputs >> i) & 1u))
			{
				blend[i].colorWriteMask = 0;
				masked_any = true;
			}
		//	Without independentBlend every entry must be byte-identical (VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605):
		//	a non-uniform mask cannot be expressed, so the canonical state stays and the gap is reported once.
		if (masked_any && !HWVK.has_independent_blend)
		{
			bool uniform = true;
			for (u32 i = 1; i < key.color_count && i < 4; ++i)
				uniform = uniform && blend[i].colorWriteMask == blend[0].colorWriteMask;
			if (!uniform)
			{
				for (u32 i = 0; i < key.color_count && i < 4; ++i)
					blend[i] = canonical;
				masked_any = false;
				static volatile LONG s_reported_no_indep_blend = 0;
				if (0 == ::InterlockedExchange(&s_reported_no_indep_blend, 1))
					RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
					    "VK pipeline: '%s' declares fewer outputs (mask 0x%X) than its %u colour attachments but "
					    "the device lacks independentBlend - unwritten attachments keep the canonical write "
					    "mask (undefined values land in them)",
					    info.debug_name ? info.debug_name : "?", ps_outputs, key.color_count);
			}
		}
		if (masked_any && RenderDebug::Enabled())
		{
			static volatile LONG s_reported_masked = 0;
			if (::InterlockedIncrement(&s_reported_masked) <= 16)
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK pipeline: '%s' writes colour outputs 0x%X of %u attachments - the rest are write-masked",
				    info.debug_name ? info.debug_name : "?", ps_outputs, key.color_count);
		}
	}

	VkPipelineColorBlendStateCreateInfo& cb = plan.cb;
	cb.attachmentCount = key.color_count;
	cb.pAttachments = key.color_count ? blend : nullptr;

	static const VkDynamicState dynamic_states[] =
	{
		VK_DYNAMIC_STATE_VIEWPORT,
		VK_DYNAMIC_STATE_SCISSOR,
		VK_DYNAMIC_STATE_CULL_MODE,
		VK_DYNAMIC_STATE_FRONT_FACE,
		VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
		VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
		VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
		VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
		VK_DYNAMIC_STATE_STENCIL_OP,
		VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
		VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
		VK_DYNAMIC_STATE_BLEND_CONSTANTS,
		VK_DYNAMIC_STATE_STENCIL_REFERENCE,
	};

	VkPipelineDynamicStateCreateInfo& dyn = plan.dyn;
	dyn.dynamicStateCount = sizeof(dynamic_states) / sizeof(dynamic_states[0]);
	dyn.pDynamicStates = dynamic_states;

	//	Dynamic rendering: no VkRenderPass; the attachment formats travel with the pipeline.
	VkPipelineRenderingCreateInfo& rendering = plan.rendering;
	rendering.colorAttachmentCount = key.color_count;
	rendering.pColorAttachmentFormats = key.color_count ? key.color : nullptr;
	rendering.depthAttachmentFormat = key.depth;
	rendering.stencilAttachmentFormat = vk_format_has_stencil(key.depth) ? key.depth : VK_FORMAT_UNDEFINED;

	//	Core 1.3 VkPipelineCreationFeedback: the per-create signal for whether the VkPipelineCache served the compile. Chained only
	//	on a 1.3+ device (core there, no extension to enable). The per-stage array must be exactly stageCount long
	//	(VUID-...-pipelineStageCreationFeedbackCount-02668).
	VkPipelineCreationFeedback& feedback = plan.feedback;
	VkPipelineCreationFeedback (&stage_feedback)[5] = plan.stage_feedback;
	VkPipelineCreationFeedbackCreateInfo& feedback_ci = plan.feedback_ci;
	const bool want_feedback = HWVK.physical_device_props.apiVersion >= VK_API_VERSION_1_3;
	plan.want_feedback = want_feedback;
	if (want_feedback)
	{
		feedback_ci.pPipelineCreationFeedback = &feedback;
		feedback_ci.pipelineStageCreationFeedbackCount = stage_count;
		feedback_ci.pPipelineStageCreationFeedbacks = stage_feedback;
		rendering.pNext = &feedback_ci;
	}

	VkGraphicsPipelineCreateInfo& gp = plan.gp;
	gp.pNext = &rendering;
	//	A shader that writes SV_ShadingRate sets the shading rate of its triangles, and REPLACE is what makes the pipeline take it.
	//	Every other pipeline is built without this state and shades each pixel. The value that counts is the one the last
	//	pre-rasterization stage writes: the geometry shader when there is one, else the vertex shader. A tessellation evaluation
	//	shader cannot write it, so a vertex shader followed by one is left alone.
	VkPipelineFragmentShadingRateStateCreateInfoKHR& shading_rate = plan.shading_rate;
	const VkShaderModule rate_writer = (VK_NULL_HANDLE != key.gs) ? key.gs : (VK_NULL_HANDLE != key.ds ? VK_NULL_HANDLE : key.vs);
	plan.rate_writes = HWVK.ModuleWritesShadingRate(rate_writer);
	if (plan.rate_writes)
	{
		shading_rate.fragmentSize = {1, 1};
		shading_rate.combinerOps[0] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR;
		shading_rate.combinerOps[1] = VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR;
		shading_rate.pNext = gp.pNext;
		gp.pNext = &shading_rate;
	}
	gp.stageCount = stage_count;
	gp.pStages = stages;
	gp.pVertexInputState = &vi;
	gp.pInputAssemblyState = &ia;
	gp.pTessellationState = (key.hs || key.ds) ? &tess : nullptr;
	gp.pViewportState = &vp;
	gp.pRasterizationState = &rs;
	gp.pMultisampleState = &ms;
	//	Supplied even with no depth attachment: legal to omit then, but the depth and stencil dynamic states are declared
	//	unconditionally, and a null pointer alongside them invites a validation false positive for no gain.
	gp.pDepthStencilState = &dss;
	gp.pColorBlendState = &cb;
	gp.pDynamicState = &dyn;
	gp.layout = layout;
	gp.renderPass = VK_NULL_HANDLE;
	return true;
}

//	The monolithic create of a prepared plan, with the inline-stage retry, the census measurements and the identity record.
VkPipeline VK_PipelineManager::CreateMonolithic(PsoPlan& plan, const VK_PipelineKey& key, const VK_PipelineBuildInfo& info,
                                                VkPipelineLayout layout, VkResult* out_result, BuildReport* out_report,
                                                bool classify)
{
	VkPipelineShaderStageCreateInfo (&stages)[5] = plan.stages;
	const u32 stage_count = plan.stage_count;
	const u32 ps_stage_index = plan.ps_stage_index;
	const bool ps_inline = plan.ps_inline;
	bool& ps_patched = plan.ps_patched;
	u32& ps_filled_locations = plan.ps_filled_locations;
	u64& ps_retarget_digest = plan.ps_retarget_digest;
	const xr_vector<VkVertexInputAttributeDescription>& vi_attribs = plan.vi_attribs;
	const bool want_feedback = plan.want_feedback;
	const VkPipelineCreationFeedback& feedback = plan.feedback;
	VkGraphicsPipelineCreateInfo& gp = plan.gp;

	VkPipeline pipeline = VK_NULL_HANDLE;
	//	With the validation layer live, name the exact VS/PS pair before the call so a creation-time VUID (stage-interface
	//	mismatches such as 08743) lands right after the pair it is about. Outside the creation-context window on purpose: the
	//	identity record below carries the ctx number.
	if (RenderDebug::ValidationEnabled())
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK pipeline: building vs='%s' ps='%s'",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?");
	//	Same one-call creation-context window as VK_HW::CreateShaderModule: the VUID-RuntimeSpirv-* family is reported from inside
	//	this call and names no object a message text can be joined to, so r5_debug_callback tags those reports with this number and
	//	the identity record below resolves it. Nothing else may run inside the window. The zone opens outside the window (Tracy work
	//	must not run inside it) and closes after it.
	u32 ctx = 0;
	VkResult res = VK_SUCCESS;
	u64 create_ticks = 0;
	u64 prep_ticks = 0;
	bool state_miss = false;
	{
		PROF_EVENT("VK::CreateGraphicsPipeline", PROF_CAT(Rendering));
#if XR_PROFILER_ENABLED
		ZoneTextF("vs='%s' ps='%s' %s", info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?",
		    info.debug_name ? info.debug_name : "?");
		LARGE_INTEGER prof_freq, prof_t0, prof_t1;
		::QueryPerformanceFrequency(&prof_freq);
		::QueryPerformanceCounter(&prof_t0);
#endif
		const u64 t_create0 = CPU::QPC();
		ctx = r5_creation_context_open("graphics pipeline");
		res = vkCreateGraphicsPipelines(HWVK.device, m_pipeline_cache.load(), 1, &gp, nullptr, &pipeline);
		r5_creation_context_close();

		//	An inline patched fragment the driver refuses surfaces here, not at module creation, where the module path falls back to
		//	the unpatched module. Same fallback: rebuild once with key.ps. A memory failure says nothing about the SPIR-V, so it is not
		//	retried (and the unpatched stage would be wrong for a driver that was fine with it). The log runs after the second window
		//	closes, never inside one.
		if (VK_SUCCESS != res && ps_inline && !r5_pso_failure_is_transient(res))
		{
			const VkResult refused = res;
			stages[ps_stage_index].module = key.ps;
			stages[ps_stage_index].pNext = nullptr;
			ps_patched = false;
			ps_retarget_digest = 0;
			ps_filled_locations = 0;
			pipeline = VK_NULL_HANDLE;
			ctx = r5_creation_context_open("graphics pipeline");
			res = vkCreateGraphicsPipelines(HWVK.device, m_pipeline_cache.load(), 1, &gp, nullptr, &pipeline);
			r5_creation_context_close();
			static volatile LONG s_reported_inline_refused = 0;
			if (0 == ::InterlockedExchange(&s_reported_inline_refused, 1))
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				    "VK pipeline: the patched inline fragment stage was refused (VkResult %d) for vs='%s' "
				    "ps='%s'; the pipeline is rebuilt unpatched (retry VkResult %d). Reported once",
				    int(refused), info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?",
				    int(res));
		}
		create_ticks = CPU::QPC() - t_create0;
		prep_ticks = t_create0 - plan.t_start;
#if XR_PROFILER_ENABLED
		::QueryPerformanceCounter(&prof_t1);
		const double build_ms = double(prof_t1.QuadPart - prof_t0.QuadPart) * 1000.0 / double(prof_freq.QuadPart);
#endif
		//	After the timed region: resolves five uids (one lock) and takes a leaf lock, both negligible next to the compile above.
		if (VK_SUCCESS == res && classify)
			state_miss = NoteBuilt(plan, key, info, layout);
#if XR_PROFILER_ENABLED
		if (build_ms > 2.0)
		{
			char prof_msg[256];
			xr_sprintf(prof_msg, sizeof(prof_msg), "PSO build %.2f ms: vs='%s' ps='%s' %s%s", build_ms,
			    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?",
			    info.debug_name ? info.debug_name : "?", state_miss ? " [state miss]" : " [new shaders]");
			PROF_MSG_C(prof_msg, 0xFFAA00);
		}
#endif
	}
	vkGpuProfiler::NotePsoBuild();
	if (out_result)
		*out_result = res;
	const bool cache_hit = want_feedback && VK_SUCCESS == res && NoteCreationFeedback(feedback);
	if (out_report)
	{
		out_report->prep_ticks = prep_ticks;
		out_report->create_ticks = create_ticks;
		out_report->driver_us = (want_feedback && 0 != (feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT))
		    ? u64(feedback.duration / 1000)
		    : create_ticks * 1000000ull / CPU::qpc_freq;
		out_report->cache_hit = cache_hit;
		out_report->state_miss = state_miss;
		out_report->ps_patched = ps_patched;
		out_report->filled_locations = ps_filled_locations;
	}

	//	The VS/PS identities as minted at module creation, carried through rather than re-derived from a name: a corpus name is not
	//	unique across option sets, and a report against a stage interface must name the exact modules linked here. 0 means the
	//	handle is not one this device created, which for key.ps is also the legitimate depth-only case with no fragment stage.
	const u32 vs_id = HWVK.ModuleId(key.vs);
	const u32 ps_id = HWVK.ModuleId(key.ps);
	const unsigned long long key_hash = (unsigned long long)VK_PipelineKeyHash()(key);
	//	Elements the declaration declares, terminator excluded. Not the same number as the attributes the layout kept: an input no
	//	reflected VS signature consumes is dropped from vi_attribs while still declared, and that gap is what an unfed-input report
	//	is about. 0 when there is no declaration at all (the procedural SV_VertexID-only VS), a true zero rather than a missing
	//	measurement.
	const u32 decl_elements = info.d3d_elements ? r5_decl_length(info.d3d_elements) : 0;

	if (VK_SUCCESS != res)
	{
		//	An out-of-memory failure is retried rather than memoised, so the same key can fail again; cap its reports instead of
		//	logging each retry.
		static volatile LONG s_transient_reports = 0;
		if (r5_pso_failure_is_transient(res) && ::InterlockedIncrement(&s_transient_reports) > 8)
			return VK_NULL_HANDLE;

		r5_note_hard_failure("VK pipeline: vkCreateGraphicsPipelines");
		//	Every permanent failure, not the first only: the manager memoises it, so no key fails twice and this is bounded by the number
		//	of distinct broken pipelines. A one-shot line would name one and hide the rest. Ungated: a plain run needs to know which
		//	pipeline died.
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK pipeline: creation FAILED ctx %u '%s' vs='%s' ps='%s' key %016llX vs ctx %u ps ctx %u, "
		    "%u stages, %u decl elements, %u attribs, %u colour attachments, VkResult %d",
		    ctx, info.debug_name ? info.debug_name : "?",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?", key_hash, vs_id, ps_id,
		    stage_count, decl_elements, u32(vi_attribs.size()), key.color_count, int(res));
		return VK_NULL_HANDLE;
	}

	//	Capture-tool / validation name for the pipeline: the same identity the record below carries, so a RenderDoc object or a
	//	layer message joins to the log by name. Formatted only when something can show it.
	if (HWVK.ext_debug_utils && RenderDebug::MarkersEnabled())
	{
		string256 pso_name;
		xr_sprintf(pso_name, sizeof(pso_name), "pso '%s' vs=%s ps=%s",
		    info.debug_name ? info.debug_name : "?",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?");
		HWVK.SetObjectName(VK_OBJECT_TYPE_PIPELINE, u64(uintptr_t(pipeline)), pso_name);
	}

	//	Identity record: one line per pipeline actually built (the manager memoises, so per distinct key over the run, never per
	//	draw). Emitted when either debug logging is on or the validation layer is live: the record resolves a creation-time VUID's
	//	context number back to a shader pair, and those VUIDs only arrive in a validation run, a separate flag from the debug one.
	//	Visibility follows VkLogSinkEnabled(): diagnostic records are on only under debug logging, and RendererLog drops a
	//	DedicatedOnly record when they are off, so route on it.
	if (RenderDebug::Enabled() || RenderDebug::ValidationEnabled())
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info,
		    VkLogSinkEnabled() ? ERendererLogVisibility::DedicatedOnly
		                       : ERendererLogVisibility::MainAndDedicated,
		    "VK pipeline: ctx %u '%s' vs='%s' ps='%s' key %016llX vs ctx %u ps ctx %u, "
		    "%u stages, %u decl elements, %u attribs, %u colour attachments, VkResult %d, cache %s %llu us",
		    ctx, info.debug_name ? info.debug_name : "?",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?", key_hash, vs_id, ps_id,
		    stage_count, decl_elements, u32(vi_attribs.size()), key.color_count, int(res),
		    !want_feedback ? "n/a" : (cache_hit ? "hit" : "miss"),
		    (unsigned long long)(feedback.duration / 1000));
	return pipeline;
}

//	Files the stage set of a pipeline that just built, by whatever route (a compile or a fast link), and reports its interface
//	patching once. True when the set was built before under other state: a "state miss".
bool VK_PipelineManager::NoteBuilt(const PsoPlan& plan, const VK_PipelineKey& key, const VK_PipelineBuildInfo& info,
                                   VkPipelineLayout layout)
{
	const VkShaderModule stage_modules[5] = {key.vs, key.hs, key.ds, key.gs,
	                                         plan.depth_only_no_discard ? VK_NULL_HANDLE : key.ps};
	u64 stage_uids[5];
	HWVK.ModuleUids(stage_modules, stage_uids, 5);
	const bool state_miss =
	    NoteStageSet(r5_stage_set_hash(stage_uids, layout, plan.ps_patched, plan.ps_retarget_digest));
	if (plan.ps_patched && 0 != plan.ps_filled_locations)
		r5_note_interface_fill(stage_uids[4], info.ps_name, info.vs_name, plan.producer_stage, plan.ps_filled_locations);
	if (plan.ps_patched)
		HWVK.NoteInterfaceLink(0 != plan.ps_retarget_digest, plan.producer_is_ds_gs && 0 != plan.ps_filled_locations);
	return state_miss;
}

//	Records the stage set of a pipeline that just built. True when the set was built before (under other state): a "state
//	miss". Insert-then-classify under one leaf lock, so two concurrent builds of one new set can both count as "new" only
//	through the window between their own creates, which moves a count between the two buckets.
bool VK_PipelineManager::NoteStageSet(u64 stage_set_hash)
{
	bool inserted;
	{
		xrCriticalSectionGuard guard(m_stage_set_guard);
		inserted = m_stage_sets.insert(stage_set_hash).second;
	}
	if (inserted)
		pso_new_stage_sets.fetch_add(1, std::memory_order_relaxed);
	else
		pso_state_misses.fetch_add(1, std::memory_order_relaxed);
	return !inserted;
}

//	Census bucket of one miss: <1, <2, <4, <8, <16, >=16 ms.
static u32 r5_census_bucket(u64 us)
{
	u32 b = 0;
	for (u64 limit = 1000; b + 1 < VK_PipelineManager::PsoCensus::kBuckets && us >= limit; limit <<= 1)
		++b;
	return b;
}

void VK_PipelineManager::NoteCensus(const VK_PipelineKey& key, const VK_PipelineBuildInfo& info, const BuildReport& report,
                                    u64 layout_ticks, u64 total_ticks)
{
	//	A prewarm build, or any build off the engine thread, never stalls a draw: tallied apart from the census.
	if (info.warm || !vk_on_engine_thread())
	{
		census.worker_builds.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	if (!m_census_armed.load(std::memory_order_relaxed))
	{
		census.unarmed_builds.fetch_add(1, std::memory_order_relaxed);
		return;
	}

	const u64 freq = CPU::qpc_freq ? CPU::qpc_freq : 1;
	const u64 total_us = total_ticks * 1000000ull / freq;
	const u64 layout_us = layout_ticks * 1000000ull / freq;
	const u64 patch_us = report.prep_ticks * 1000000ull / freq;
	census.n[report.state_miss ? 0 : 1][report.cache_hit ? 1 : 0][r5_census_bucket(total_us)].fetch_add(
	    1, std::memory_order_relaxed);
	census.sum_us.fetch_add(total_us, std::memory_order_relaxed);
	census.layout_us.fetch_add(layout_us, std::memory_order_relaxed);
	census.patch_us.fetch_add(patch_us, std::memory_order_relaxed);
	census.driver_us.fetch_add(report.driver_us, std::memory_order_relaxed);
	u64 seen = census.max_us.load(std::memory_order_relaxed);
	while (total_us > seen && !census.max_us.compare_exchange_weak(seen, total_us, std::memory_order_relaxed))
	{
	}

	constexpr u64 k_census_spike_us = 4000;
	constexpr u32 k_census_spike_lines = 32;
	if (total_us <= k_census_spike_us || census.spike_lines.fetch_add(1, std::memory_order_relaxed) >= k_census_spike_lines)
		return;
	const bool have_feedback = HWVK.physical_device_props.apiVersion >= VK_API_VERSION_1_3;
	RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK pso spike: %.1f ms (layout %.1f, patch %.1f, driver %.1f; cache %s; %s; patched=%d fill=%u) "
	    "vs='%s' ps='%s' decl_elems=%u colour=%u frame=%u",
	    double(total_us) / 1000.0, double(layout_us) / 1000.0, double(patch_us) / 1000.0,
	    double(report.driver_us) / 1000.0, !have_feedback ? "n/a" : (report.cache_hit ? "hit" : "miss"),
	    report.state_miss ? "state-miss" : "new-set", int(report.ps_patched), report.filled_locations,
	    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?",
	    info.d3d_elements ? r5_decl_length(info.d3d_elements) : 0u, key.color_count, u32(Device.dwFrame));
}

void VK_PipelineManager::NoteFastLinkCensus(const VK_PipelineBuildInfo& info, u64 total_ticks)
{
	if (info.warm || !vk_on_engine_thread() || !m_census_armed.load(std::memory_order_relaxed))
		return;
	const u64 us = total_ticks * 1000000ull / (CPU::qpc_freq ? CPU::qpc_freq : 1);
	census.fast_links.fetch_add(1, std::memory_order_relaxed);
	census.fast_link_us.fetch_add(us, std::memory_order_relaxed);
	u64 seen = census.fast_link_max_us.load(std::memory_order_relaxed);
	while (us > seen && !census.fast_link_max_us.compare_exchange_weak(seen, us, std::memory_order_relaxed))
	{
	}
}

//	Folds one create's feedback into the public counters. True when the driver reported a valid result and it says the
//	VkPipelineCache served the compile.
bool VK_PipelineManager::NoteCreationFeedback(const VkPipelineCreationFeedback& fb)
{
	if (0 == (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT))
		return false;
	feedback_valid.fetch_add(1, std::memory_order_relaxed);
	const bool hit = 0 != (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
	if (hit)
		feedback_cache_hits.fetch_add(1, std::memory_order_relaxed);
	return hit;
}

// ---------------------------------------------------------------------------
// Compute pipeline construction. One stage, no rasterizer/blend/vertex-input state, no attachment formats: everything Build()
// assembles for those is graphics-only, so this is not a Build() overload.
// ---------------------------------------------------------------------------
VkPipeline VK_PipelineManager::BuildCompute(VkShaderModule cs, VkPipelineLayout layout, VkResult* out_result)
{
	if (out_result)
		*out_result = VK_SUCCESS;
	VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
	stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	stage.module = cs;
	//	Every shader R5 compiles uses "main" (vkShaderCompiler.cpp); same as Build().
	stage.pName = "main";

	VkComputePipelineCreateInfo cp{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
	cp.stage = stage;
	cp.layout = layout;

	//	See Build(): core 1.3 creation feedback; a compute pipeline has exactly one stage.
	VkPipelineCreationFeedback feedback{};
	VkPipelineCreationFeedback stage_feedback{};
	VkPipelineCreationFeedbackCreateInfo feedback_ci{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
	const bool want_feedback = HWVK.physical_device_props.apiVersion >= VK_API_VERSION_1_3;
	if (want_feedback)
	{
		feedback_ci.pPipelineCreationFeedback = &feedback;
		feedback_ci.pipelineStageCreationFeedbackCount = 1;
		feedback_ci.pPipelineStageCreationFeedbacks = &stage_feedback;
		cp.pNext = &feedback_ci;
	}

	VkPipeline pipeline = VK_NULL_HANDLE;
	//	Context window only, no identity record: Build()'s record schema is VS/PS/declaration and none exist here. The window must
	//	still be opened: without it a creation-time VUID raised by a compute create resolves to "n/a" in the validation census,
	//	which reads as "no attribution available" rather than "compute creation".
	VkResult res = VK_SUCCESS;
	{
		PROF_EVENT("VK::CreateComputePipeline", PROF_CAT(Rendering));
#if XR_PROFILER_ENABLED
		//	Compute modules carry no name here; the module identity is what the creation-context census resolves.
		ZoneTextF("cs module %u", HWVK.ModuleId(cs));
		LARGE_INTEGER prof_freq, prof_t0, prof_t1;
		::QueryPerformanceFrequency(&prof_freq);
		::QueryPerformanceCounter(&prof_t0);
#endif
		r5_creation_context_open("compute pipeline");
		res = vkCreateComputePipelines(HWVK.device, m_pipeline_cache.load(), 1, &cp, nullptr, &pipeline);
		r5_creation_context_close();
#if XR_PROFILER_ENABLED
		::QueryPerformanceCounter(&prof_t1);
		const double build_ms = double(prof_t1.QuadPart - prof_t0.QuadPart) * 1000.0 / double(prof_freq.QuadPart);
		if (build_ms > 2.0)
		{
			char prof_msg[128];
			xr_sprintf(prof_msg, sizeof(prof_msg), "PSO build %.2f ms: compute module %u", build_ms,
			    HWVK.ModuleId(cs));
			PROF_MSG_C(prof_msg, 0xFFAA00);
		}
#endif
	}
	vkGpuProfiler::NotePsoBuild();
	if (out_result)
		*out_result = res;
	if (want_feedback && VK_SUCCESS == res)
		NoteCreationFeedback(feedback);
	if (VK_SUCCESS != res)
	{
		r5_note_hard_failure("VK pipeline: vkCreateComputePipelines");
		static volatile LONG s_reported_compute_pso = 0;
		if (0 == ::InterlockedExchange(&s_reported_compute_pso, 1))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK pipeline: vkCreateComputePipelines failed (%d) for shader module %p", int(res), (void*)cs);
		return VK_NULL_HANDLE;
	}

	return pipeline;
}

bool VK_PipelineManager::BuildStillValid(const u64* ids, u32 count, u64 purge_epoch, u64 reset_epoch) const
{
	if (m_reset_epoch.load(std::memory_order_acquire) != reset_epoch)
		return false;
	const u64 now = m_purge_epoch.load(std::memory_order_acquire);
	if (now == purge_epoch)
		return true;
	if (now - purge_epoch > u64(k_recent_purges))
		return false;	//	the ring no longer remembers every bump since the miss
	for (u64 e = purge_epoch; e < now; ++e)
	{
		const u64 purged = m_recent_purges[e % k_recent_purges];
		if (!purged)
			continue;
		for (u32 i = 0; i < count; ++i)
			if (ids[i] == purged)
				return false;
	}
	return true;
}

void VK_PipelineManager::CacheInsert(const VK_PipelineKey& key, const Entry& entry)
{
	m_cache[key] = entry;
	const u64 ids[5] = {key.vs_id, key.ps_id, key.gs_id, key.hs_id, key.ds_id};
	for (u32 i = 0; i < 5; ++i)
		if (ids[i])
			m_keys_by_module[ids[i]].push_back(key);
}

void VK_PipelineManager::PurgeModule(u64 module_uid)
{
	if (!module_uid)
		return;

	xrCriticalSectionGuard guard(m_guard);

	auto idx = m_keys_by_module.find(module_uid);
	if (idx != m_keys_by_module.end())
	{
		for (const VK_PipelineKey& k : idx->second)
		{
			m_provisional_jobs.erase(k);
			auto it = m_cache.find(k);
			if (it == m_cache.end())
				continue;
			if (it->second.pipeline)
				m_retired_pipelines.push_back(it->second.pipeline);
			m_cache.erase(it);
		}
		m_keys_by_module.erase(idx);
	}

	//	The compute cache is keyed on the uid itself. The handle-tagged fallback ids never reach here (no record, so no uid to purge).
	auto cit = m_compute_cache.find(module_uid);
	if (cit != m_compute_cache.end())
	{
		if (cit->second.pipeline)
			m_retired_pipelines.push_back(cit->second.pipeline);
		m_compute_cache.erase(cit);
	}

	//	Every writer of the epoch holds m_guard, so the slot write and the bump are one step as far as BuildStillValid (also under
	//	m_guard) can tell.
	const u64 epoch = m_purge_epoch.load(std::memory_order_relaxed);
	m_recent_purges[epoch % k_recent_purges] = module_uid;
	m_purge_epoch.store(epoch + 1, std::memory_order_release);
}

std::unique_lock<std::shared_mutex> VK_PipelineManager::LockBuildGate(bool wait)
{
	std::unique_lock<std::shared_mutex> gate(m_build_gate, std::defer_lock);
	if (wait)
		gate.lock();
	else
		gate.try_lock();
	return gate;
}

VK_PipelineManager::Entry VK_PipelineManager::GetCompute(VkShaderModule cs, const R_constant_table* ctable)
{
	//	Entered before the module identity is read: a module destroy cannot take the build gate while this shared hold is live, so
	//	the module outlives the driver create below.
	BuildScope build_scope(m_build_gate);
	//	Epochs first, then the module identity: a purge landing between the two then shows as a later epoch (BuildStillValid),
	//	instead of slipping in after the uid was read and before the snapshot.
	const u64 purge_epoch0 = m_purge_epoch.load(std::memory_order_acquire);
	const u64 reset_epoch0 = m_reset_epoch.load(std::memory_order_acquire);
	//	A null or destroyed module has no identity to key on (uid 0). Nothing may build against it, so the caller gets the same
	//	null Entry as a backoff miss.
	const u64 cs_id = HWVK.ModuleUid(cs);
	if (0 == cs_id)
		return Entry();
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_compute_cache.find(cs_id);
		if (it != m_compute_cache.end())
		{
			hits.fetch_add(1, std::memory_order_relaxed);
			vkGpuProfiler::NotePsoHit();
			return it->second;
		}
		if (m_oom_retry_after_ms && ::GetTickCount64() < m_oom_retry_after_ms)
			return Entry();
	}
	vkGpuProfiler::NotePsoMiss();
	//	Lock-free build ahead; build_scope (top of function) keeps the module alive through it.

	//	Same warm start and layout cache as GetGraphics: one VkPipelineCache and one m_layouts table serve both.
	if (VK_NULL_HANDLE == m_pipeline_cache.load())
		LoadDiskCache();

	const LayoutEntry* le = GetLayoutEntry(ctable, VK_SHADER_STAGE_COMPUTE_BIT);

	Entry entry;
	if (!le || VK_NULL_HANDLE == le->sig->pipeline_layout)
	{
		xrCriticalSectionGuard guard(m_guard);
		failures.fetch_add(1, std::memory_order_relaxed);
		m_compute_cache[cs_id] = entry;
		return entry;
	}

	entry.layout = le->sig->pipeline_layout;
	entry.samplers = &le->samplers;
	entry.buffers = &le->buffer_binds;
	entry.set0 = le->sig->set0_allocated ? &le->sig->set0 : nullptr;
	VkResult build_result = VK_SUCCESS;
	entry.pipeline = BuildCompute(cs, entry.layout, &build_result);

	xrCriticalSectionGuard guard(m_guard);
	auto existing = m_compute_cache.find(cs_id);
	if (existing != m_compute_cache.end())
	{
		if (entry.pipeline)
			vkDestroyPipeline(HWVK.device, entry.pipeline, nullptr);
		hits.fetch_add(1, std::memory_order_relaxed);
		return existing->second;
	}

	//	The module was purged (or the layout table cleared) while the build ran unlocked: publishing would resurrect a pipeline of a
	//	destroyed module, or an Entry pointing into a cleared layout table. It was never handed to anyone, so it can go now; the
	//	caller's memo sees the new epoch and asks again.
	if (!BuildStillValid(&cs_id, 1, purge_epoch0, reset_epoch0))
	{
		if (entry.pipeline)
			vkDestroyPipeline(HWVK.device, entry.pipeline, nullptr);
		return Entry();
	}

	//	Out of memory: hand back the null pipeline for this call only. Nothing is cached, so the next miss retries once the backoff
	//	has passed.
	if (!entry.pipeline && r5_pso_failure_is_transient(build_result))
	{
		failures.fetch_add(1, std::memory_order_relaxed);
		m_oom_retry_after_ms = ::GetTickCount64() + k_pso_oom_backoff_ms;
		return entry;
	}

	if (entry.pipeline)
		builds.fetch_add(1, std::memory_order_relaxed);
	else
		failures.fetch_add(1, std::memory_order_relaxed);

	m_compute_cache[cs_id] = entry;
	return entry;
}

VK_PipelineManager::Entry VK_PipelineManager::GetGraphics(const VK_PipelineKey& caller_key,
                                                          const VK_PipelineBuildInfo& info)
{
	//	Entered before ModuleUids and held through the driver create call (and through a wait for another thread's create of the
	//	same key), so no module the key names is destroyed under either (VUID-vkDestroyShaderModule-module-00697): a destroy that
	//	runs meanwhile cannot take the gate and stays queued, or it already dropped the record and the uid reads 0.
	BuildScope build_scope(m_build_gate);

	//	Epochs and module identities are read afresh on every pass: a pass ends in a return, in becoming the builder, or (after
	//	waiting for another thread's build of the same key) in running again against whatever that build left behind (its
	//	published entry, an OOM backoff, or nothing if it was discarded because a module of the key was purged).
	VK_PipelineKey key;
	u64 purge_epoch0, reset_epoch0;
	for (;;)
	{
		key = caller_key;
		//	Epochs first, then the module identities: a purge landing between the two then shows as a later epoch (BuildStillValid),
		//	instead of slipping in after the uids were read and before the snapshot.
		purge_epoch0 = m_purge_epoch.load(std::memory_order_acquire);
		reset_epoch0 = m_reset_epoch.load(std::memory_order_acquire);
		//	Stamp the monotonic module identities; the cache below is keyed on them, so a recycled VkShaderModule handle cannot reach a
		//	destroyed module's pipeline. One lock acquisition for all five, and only on a caller-memo miss (vkDraw.cpp) or prewarm,
		//	never once per draw.
		const VkShaderModule mods[5] = {key.vs, key.ps, key.gs, key.hs, key.ds};
		u64 ids[5];
		HWVK.ModuleUids(mods, ids, 5);
		key.vs_id = ids[0];
		key.ps_id = ids[1];
		key.gs_id = ids[2];
		key.hs_id = ids[3];
		key.ds_id = ids[4];
		//	A module that is present but has no identity was destroyed (or never made by CreateShaderModule). Its uid would be 0 and the
		//	pipeline would be keyed on nothing: refuse the build, as for a missing VS.
		for (u32 i = 0; i < 5; ++i)
			if (VK_NULL_HANDLE != mods[i] && 0 == ids[i])
			{
				r5_note_hard_failure("VK pipeline: shader module without identity (destroyed)");
				return Entry();
			}

		xrCriticalSectionGuard guard(m_guard);
		auto it = m_cache.find(key);
		if (it != m_cache.end())
		{
			hits.fetch_add(1, std::memory_order_relaxed);
			vkGpuProfiler::NotePsoHit();
			if (it->second.provisional)
				gpl_provisional_draws.fetch_add(1, std::memory_order_relaxed);
			return it->second;
		}

		if (m_oom_retry_after_ms && ::GetTickCount64() < m_oom_retry_after_ms)
			return Entry();	//	recent OOM, not memoised: see m_oom_retry_after_ms

		if (m_inflight.find(key) != m_inflight.end())
		{
			//	Another thread is compiling exactly this pipeline: wait for it rather than compile and destroy a second copy. The wait
			//	releases m_guard (a plain critical section, so it goes through a lockable adapter) and the builder always wakes it,
			//	whatever it did with the result.
			struct GuardLock
			{
				xrCriticalSection& cs;
				void lock() { cs.Enter(); }
				void unlock() { cs.Leave(); }
			} lk{m_guard};
			m_inflight_cv.wait(lk, [&] { return m_inflight.find(key) == m_inflight.end(); });
			continue;
		}

		//	Counted here, under the same lock as the hit above and before the unlocked build below (see the member in vkPipeline.h).
		misses.fetch_add(1, std::memory_order_relaxed);
		vkGpuProfiler::NotePsoMiss();
		m_inflight.insert(key);
		break;
	}
	//	This thread builds `key` (build_scope, top of function, is still live). Every way out erases the key from m_inflight and
	//	wakes the waiters, under m_guard (see FlightEnd).
	struct FlightEnd
	{
		VK_PipelineManager& m;
		const VK_PipelineKey& k;
		~FlightEnd()
		{
			m.m_inflight.erase(k);
			m.m_inflight_cv.notify_all();
		}
	};

	//	First touch: seed from disk (or cold-create). Outside the lock above, because LoadDiskCache takes it itself.
	const u64 t_miss0 = CPU::QPC();
	if (VK_NULL_HANDLE == m_pipeline_cache.load())
		LoadDiskCache();

	//	GetLayoutEntry takes the same lock, so it runs outside the block above. The driver compile below also runs without
	//	m_guard: it can take milliseconds, and m_inflight already keeps a second thread from compiling the same key.
	const LayoutEntry* le = GetLayoutEntry(info.ctable, info.stages);
	const u64 layout_ticks = CPU::QPC() - t_miss0;

	Entry entry;
	if (!le || VK_NULL_HANDLE == le->sig->pipeline_layout)
	{
		xrCriticalSectionGuard guard(m_guard);
		FlightEnd flight_end{*this, key};
		failures.fetch_add(1, std::memory_order_relaxed);
		CacheInsert(key, entry);
		return entry;
	}

	entry.layout = le->sig->pipeline_layout;
	entry.samplers = &le->samplers;
	entry.buffers = &le->buffer_binds;
	entry.canon_samplers = &le->canon_samplers;
	entry.set0 = le->sig->set0_allocated ? &le->sig->set0 : nullptr;
	entry.cb = le->sig->cb;
	VkResult build_result = VK_SUCCESS;
	BuildReport report;
	PsoPlan plan;
	bool prepared = false;
	//	-vkgpl: a render-thread miss whose pre-rasterization and fragment-shader libraries exist is answered by linking them (a
	//	provisional pipeline, replaced by the optimized one from the background worker). Otherwise, and when any library or the
	//	link fails, the monolithic build below, identical to a run without the flag. A link is a state miss by construction: its
	//	libraries come from an earlier build of the same stage set.
	std::shared_ptr<GplJob> upgrade_job;
	bool prepare_tried = false;
	if (HWVK.has_gpl && !info.warm && !info.require_optimized && vk_on_engine_thread())
		entry.pipeline = GplFastLink(plan, prepare_tried, prepared, key, info, entry.layout);
	if (entry.pipeline)
	{
		pso_state_misses.fetch_add(1, std::memory_order_relaxed);
		NoteFastLinkCensus(info, CPU::QPC() - t_miss0);
		upgrade_job = GplMakeJob(key, info, entry.layout, purge_epoch0, reset_epoch0);
	}
	else
	{
		if (!prepare_tried)
			prepared = Prepare(plan, key, info, entry.layout);
		if (prepared)
			entry.pipeline = CreateMonolithic(plan, key, info, entry.layout, &build_result, &report, true);
		if (entry.pipeline)
			NoteCensus(key, info, report, layout_ticks, CPU::QPC() - t_miss0);
	}

	//	The library keys read module facts under VK_HW's lock, which may not be taken while m_guard is held.
	R5_GplKeys gpl_keys;
	if (HWVK.has_gpl && entry.pipeline && !upgrade_job)
		gpl_keys = GplKeysFor(key, entry.layout);

	xrCriticalSectionGuard guard(m_guard);
	//	Declared after `guard`, so it runs first: the key leaves m_inflight in the same critical section that publishes (or
	//	discards) the result.
	FlightEnd flight_end{*this, key};

	//	A module the key names was purged (or the layout table cleared) while the build ran unlocked: publishing would resurrect a
	//	pipeline of a destroyed module, and PurgeModule has already run so nothing would ever retire it. It was never handed to
	//	anyone, so destroy it now; the caller's memo sees the new epoch and asks again.
	{
		const u64 ids[5] = {key.vs_id, key.ps_id, key.gs_id, key.hs_id, key.ds_id};
		if (!BuildStillValid(ids, 5, purge_epoch0, reset_epoch0))
		{
			if (entry.pipeline)
				vkDestroyPipeline(HWVK.device, entry.pipeline, nullptr);
			return Entry();
		}
	}

	//	Out of memory: hand back the null pipeline for this call only. Nothing is cached, so the next miss retries once the backoff
	//	has passed.
	if (!entry.pipeline && r5_pso_failure_is_transient(build_result))
	{
		failures.fetch_add(1, std::memory_order_relaxed);
		m_oom_retry_after_ms = ::GetTickCount64() + k_pso_oom_backoff_ms;
		return entry;
	}

	if (upgrade_job)
	{
		//	Not counted in `builds` yet: the optimized replacement is (GplPublishUpgrade).
		entry.provisional = true;
		gpl_links.fetch_add(1, std::memory_order_relaxed);
		gpl_provisional_draws.fetch_add(1, std::memory_order_relaxed);
		CacheInsert(key, entry);
		m_provisional_jobs[key] = upgrade_job;
		GplPush(upgrade_job, true);
		return entry;
	}

	if (entry.pipeline)
		builds.fetch_add(1, std::memory_order_relaxed);
	else
		failures.fetch_add(1, std::memory_order_relaxed);

	CacheInsert(key, entry);
	if (entry.pipeline && HWVK.has_gpl)
		GplEnqueueLibraries(gpl_keys, key, info, entry.layout, purge_epoch0, reset_epoch0);
	return entry;
}

void VK_PipelineManager::Invalidate()
{
	//	Level unload and device reset both land here. The pipelines are about to go, but the VkPipelineCache outlives them and holds
	//	what the driver compiled this session: write it now rather than only at Destroy(), which a crash or kill never reaches.
	SaveDiskCache();

	//	PSO-miss classification summary: level unload, device reset and shutdown all land here. Cumulative since start; a state miss
	//	is a pipeline whose stage set was already built under other state, what graphics-pipeline-library fast-linking would make
	//	a link.
	{
		const u32 state_misses = pso_state_misses.load(std::memory_order_relaxed);
		const u32 new_sets = pso_new_stage_sets.load(std::memory_order_relaxed);
		if (0 != state_misses || 0 != new_sets)
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK pipelines: %u state misses (stage set built before under other state), %u new stage sets",
			    state_misses, new_sets);
	}

	//	Post-prewarm build census (vkPipeline.h PsoCensus): what the render thread waited for in builds the prewarm did not cover.
	//	Printed on a plain run, since the decision it feeds (is a faster pipeline create worth building) needs the numbers from one.
	{
		const PsoCensus& c = census;
		u32 counted = 0, slow = 0;
		for (u32 sm = 0; sm < 2; ++sm)
			for (u32 hit = 0; hit < 2; ++hit)
				for (u32 b = 0; b < PsoCensus::kBuckets; ++b)
				{
					const u32 v = c.n[sm][hit][b].load(std::memory_order_relaxed);
					counted += v;
					if (b >= 3)
						slow += v;
				}
		const u32 worker = c.worker_builds.load(std::memory_order_relaxed);
		const u32 unarmed = c.unarmed_builds.load(std::memory_order_relaxed);
		const u32 fast = c.fast_links.load(std::memory_order_relaxed);
		if (0 != counted || 0 != worker || 0 != unarmed || 0 != fast)
		{
			auto hist = [&c](u32 sm, u32 hit, char (&out)[64])
			{
				xr_sprintf(out, sizeof(out), "%u/%u/%u/%u/%u/%u", c.n[sm][hit][0].load(std::memory_order_relaxed),
				    c.n[sm][hit][1].load(std::memory_order_relaxed), c.n[sm][hit][2].load(std::memory_order_relaxed),
				    c.n[sm][hit][3].load(std::memory_order_relaxed), c.n[sm][hit][4].load(std::memory_order_relaxed),
				    c.n[sm][hit][5].load(std::memory_order_relaxed));
			};
			char sm_miss[64], sm_hit[64], ns_miss[64], ns_hit[64];
			hist(0, 0, sm_miss);
			hist(0, 1, sm_hit);
			hist(1, 0, ns_miss);
			hist(1, 1, ns_hit);
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK pso census: %u render-thread builds after prewarm (%u >= 4 ms), total %.1f ms (layout %.1f, patch %.1f, "
			    "driver %.1f), max %.1f ms; histogram <1/<2/<4/<8/<16/>=16 ms: state-miss driver-miss %s, "
			    "state-miss driver-hit %s, new-set driver-miss %s, new-set driver-hit %s; fast links %u (%.1f ms, max %.1f); "
			    "not counted: %u worker/prewarm, %u before arm; %u spike lines",
			    counted, slow, double(c.sum_us.load(std::memory_order_relaxed)) / 1000.0,
			    double(c.layout_us.load(std::memory_order_relaxed)) / 1000.0,
			    double(c.patch_us.load(std::memory_order_relaxed)) / 1000.0,
			    double(c.driver_us.load(std::memory_order_relaxed)) / 1000.0,
			    double(c.max_us.load(std::memory_order_relaxed)) / 1000.0, sm_miss, sm_hit, ns_miss, ns_hit, fast,
			    double(c.fast_link_us.load(std::memory_order_relaxed)) / 1000.0,
			    double(c.fast_link_max_us.load(std::memory_order_relaxed)) / 1000.0, worker, unarmed,
			    std::min<u32>(c.spike_lines.load(std::memory_order_relaxed), 32u));
		}
	}

	//	-vkgpl summary: what the libraries and the background worker did this session.
	if (HWVK.has_gpl)
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK gpl: %u fast links, %u optimized replacements, %u provisional pipeline lookups, %u fallbacks to monolithic, "
		    "%u equal-depth syncs, %u libraries built, %u library jobs pending",
		    gpl_links.load(std::memory_order_relaxed), gpl_upgrades.load(std::memory_order_relaxed),
		    gpl_provisional_draws.load(std::memory_order_relaxed), gpl_fallback.load(std::memory_order_relaxed),
		    gpl_equal_denied.load(std::memory_order_relaxed), gpl_lib_builds.load(std::memory_order_relaxed),
		    gpl_lib_jobs_pending.load(std::memory_order_relaxed));

	//	Queued jobs name shader modules and layouts that die with this level; one already running is waited out by the gate below.
	DiscardGplJobs();

	//	Unique, before m_guard (the lock order at m_build_gate): a worker still inside GetGraphics/GetCompute would otherwise create
	//	a pipeline against a layout destroyed below. The prewarm joins its workers before returning, so this normally finds the
	//	gate free.
	std::unique_lock<std::shared_mutex> build_gate(m_build_gate);
	xrCriticalSectionGuard guard(m_guard);

	for (auto& kv : m_cache)
		if (kv.second.pipeline)
			vkDestroyPipeline(HWVK.device, kv.second.pipeline, nullptr);
	m_cache.clear();
	m_keys_by_module.clear();
	GplReleaseAll();
	{
		xrCriticalSectionGuard stage_set_guard(m_stage_set_guard);
		m_stage_sets.clear();
	}

	//	Pipelines of modules destroyed since the last Invalidate. Safe here as for the live ones above: level unload and device
	//	reset both run with the device idle.
	for (VkPipeline p : m_retired_pipelines)
		vkDestroyPipeline(HWVK.device, p, nullptr);
	m_retired_pipelines.clear();

	for (auto& kv : m_compute_cache)
		if (kv.second.pipeline)
			vkDestroyPipeline(HWVK.device, kv.second.pipeline, nullptr);
	m_compute_cache.clear();

	//	The Set-0 fallback pools were sized for layouts that are about to be destroyed (device idle here, as for every destroy above).
	FrameLoopVK.DestroySet0Pools();

	for (auto& kv : m_sig_layouts)
	{
		if (kv.second.pipeline_layout)
			vkDestroyPipelineLayout(HWVK.device, kv.second.pipeline_layout, nullptr);
		if (kv.second.set_layout)
			vkDestroyDescriptorSetLayout(HWVK.device, kv.second.set_layout, nullptr);
	}
	m_sig_layouts.clear();
	for (auto& kv : m_cb_layouts)
		if (kv.second.layout)
			vkDestroyDescriptorSetLayout(HWVK.device, kv.second.layout, nullptr);
	m_cb_layouts.clear();
	if (m_empty_set_layout)
	{
		vkDestroyDescriptorSetLayout(HWVK.device, m_empty_set_layout, nullptr);
		m_empty_set_layout = VK_NULL_HANDLE;
	}
	//	The persistent cb sets were allocated from layouts that are gone and are named by VK_CbLayout nodes that just died.
	ConstantRingVK.sets.OnLayoutsInvalidated();
	m_layouts.clear();

	//	After everything is gone, still under the lock: a memo that sees the new value re-enters GetGraphics, which waits on m_guard
	//	for this to finish. m_reset_epoch first: a build that straddled this call must see it the moment it can see the purge epoch
	//	move.
	m_reset_epoch.fetch_add(1, std::memory_order_release);
	{
		const u64 epoch = m_purge_epoch.load(std::memory_order_relaxed);
		m_recent_purges[epoch % k_recent_purges] = 0;
		m_purge_epoch.store(epoch + 1, std::memory_order_release);
	}
}

// ---------------------------------------------------------------------------
// Disk round-trip. Same directory as the SPIR-V cache. The file is named after vendor / device / pipelineCacheUUID, so a second
// GPU or a driver update gets its own file instead of overwriting the other's, and the blob's own header is checked here before
// the driver sees it: not every driver rejects a foreign or truncated blob gracefully. A mismatch degrades to a cold start.
// ---------------------------------------------------------------------------
//	Latched when even the cold vkCreatePipelineCache failed: GetGraphics / GetCompute call LoadDiskCache whenever
//	m_pipeline_cache is null, so without this every one of them, on every prewarm worker, would redo the file read and both
//	create attempts for a driver that keeps refusing. Builds then run with VK_NULL_HANDLE, which vkCreate*Pipelines accepts.
//	File-static because only this singleton's LoadDiskCache/Destroy touch it; Destroy clears it so a recreated device retries.
static std::atomic<bool> s_disk_cache_load_failed{false};
//	Serialises LoadDiskCache (file read + vkCreatePipelineCache) without holding m_guard: the read of a multi-MB blob must not
//	stall every GetGraphics / GetCompute lookup. Concurrent first-touch callers queue here, and all but the first find the cache
//	created on re-check.
static std::mutex s_disk_cache_load_mutex;

//	Current device's cache file. Keyed on vendor / device / pipelineCacheUUID.
static void r5_pipeline_cache_path(string_path& path)
{
	const VkPhysicalDeviceProperties& p = HWVK.physical_device_props;
	char name[96];
	xr_sprintf(name, sizeof(name), "pipeline_%04x_%04x_", p.vendorID, p.deviceID);
	for (u32 i = 0; i < VK_UUID_SIZE; ++i)
		xr_sprintf(name + xr_strlen(name), sizeof(name) - xr_strlen(name), "%02x", p.pipelineCacheUUID[i]);
	xr_strcat(name, sizeof(name), ".cache");

	FS.update_path(path, "$app_data_root$", "shaders_cache\\vk\\");
	xr_strcat(path, name);
}

//	True when `blob` opens with a VkPipelineCacheHeaderVersionOne naming this exact device and driver build. Layout per the
//	Vulkan spec: headerSize, headerVersion, vendorID, deviceID, pipelineCacheUUID[VK_UUID_SIZE].
static bool r5_pipeline_cache_header_ok(const u8* blob, size_t blob_size)
{
	if (blob_size < sizeof(VkPipelineCacheHeaderVersionOne))
		return false;
	VkPipelineCacheHeaderVersionOne h;
	memcpy(&h, blob, sizeof(h));
	const VkPhysicalDeviceProperties& p = HWVK.physical_device_props;
	return h.headerSize >= sizeof(h) && h.headerSize <= blob_size
	    && VK_PIPELINE_CACHE_HEADER_VERSION_ONE == h.headerVersion
	    && h.vendorID == p.vendorID && h.deviceID == p.deviceID
	    && 0 == memcmp(h.pipelineCacheUUID, p.pipelineCacheUUID, VK_UUID_SIZE);
}

void VK_PipelineManager::LoadDiskCache()
{
	if (s_disk_cache_load_failed.load(std::memory_order_relaxed))
		return;
	std::lock_guard<std::mutex> load_guard(s_disk_cache_load_mutex);
	if (m_pipeline_cache.load() || s_disk_cache_load_failed.load(std::memory_order_relaxed))
		return;

	string_path path;
	r5_pipeline_cache_path(path);

	//	A real cache is a few MB; the cap only keeps a corrupt or foreign file from sizing the allocation. Direct OS I/O, not
	//	FS.r_open, which only opens VFS-indexed files. xr_malloc returns null on failure, which reads as a cold start.
	static constexpr long R5_MaxPipelineCacheBytes = 512l * 1024l * 1024l;
	u8* blob = nullptr;
	size_t blob_size = 0;
	if (FILE* f = fopen(path, "rb"))
	{
		fseek(f, 0, SEEK_END);
		const long size = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (size > 0 && size <= R5_MaxPipelineCacheBytes)
		{
			blob = static_cast<u8*>(xr_malloc(size_t(size)));
			if (blob && 1 == fread(blob, size_t(size), 1, f))
				blob_size = size_t(size);
			else
				xr_free(blob);
		}
		fclose(f);
	}
	if (blob && !r5_pipeline_cache_header_ok(blob, blob_size))
	{
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK pipelines: ignoring %s (header does not match this device/driver)", path);
		xr_free(blob);
		blob_size = 0;
	}

	VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
	pcci.initialDataSize = blob_size;
	pcci.pInitialData = blob;
	VkPipelineCache created = VK_NULL_HANDLE;
	if (VK_SUCCESS != vkCreatePipelineCache(HWVK.device, &pcci, nullptr, &created))
	{
		//	A corrupt blob can fail creation outright on some drivers; retry cold rather than running without a cache all session.
		pcci.initialDataSize = 0;
		pcci.pInitialData = nullptr;
		created = VK_NULL_HANDLE;
		vkCreatePipelineCache(HWVK.device, &pcci, nullptr, &created);
		m_pipeline_cache.store(created);
		if (VK_NULL_HANDLE == created)
		{
			s_disk_cache_load_failed.store(true, std::memory_order_relaxed);
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK pipelines: vkCreatePipelineCache failed even cold - building without a pipeline cache");
		}
	}
	else
	{
		m_pipeline_cache.store(created);
		if (blob && RenderDebug::Enabled())
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK pipelines: warm cache, %u KB", u32(blob_size / 1024));
	}
	xr_free(blob);
}

void VK_PipelineManager::SaveDiskCache()
{
	VkPipelineCache cache;
	u32 builds_at_snapshot;
	{
		xrCriticalSectionGuard guard(m_guard);
		cache = m_pipeline_cache.load();
		if (!cache)
			return;
		//	Nothing new in the driver's cache since the last write. A library is a cache entry like a pipeline.
		const u32 total_builds = builds.load(std::memory_order_relaxed) + gpl_lib_builds.load(std::memory_order_relaxed);
		if (total_builds == m_saved_builds)
			return;
		builds_at_snapshot = total_builds;
	}

	//	The blob is read without m_guard: vkGetPipelineCacheData serialises the whole cache and would otherwise stall every
	//	GetGraphics/GetCompute miss behind it. m_cache_rw keeps the handle alive instead (shared here, unique in Destroy() around
	//	vkDestroyPipelineCache), so the cache cannot be destroyed under the read. Dropping m_guard alone would race Destroy: a
	//	use-after-free of the VkPipelineCache.
	xr_vector<u8> blob;
	size_t size = 0;
	{
		std::shared_lock<std::shared_mutex> cache_guard(m_cache_rw);
		if (m_pipeline_cache.load() != cache)
			return;	//	destroyed (and possibly recreated) since the snapshot

		//	Builds on other threads keep growing the cache between the size query and the read, so the read can answer VK_INCOMPLETE
		//	with a truncated blob. A truncated blob must never reach the file: re-query and retry.
		bool complete = false;
		for (u32 attempt = 0; attempt < 4 && !complete; ++attempt)
		{
			size = 0;
			if (VK_SUCCESS != vkGetPipelineCacheData(HWVK.device, cache, &size, nullptr) || 0 == size)
				return;
			blob.resize(size);
			const VkResult r = vkGetPipelineCacheData(HWVK.device, cache, &size, blob.data());
			if (VK_SUCCESS == r)
			{
				blob.resize(size);	//	may have shrunk, never grown, on success
				complete = true;
			}
			else if (VK_INCOMPLETE != r)
				return;
		}
		if (!complete)
			return;	//	still growing after every retry: the next save catches it
	}

	//	Temp file plus atomic rename (also creates shaders_cache\vk\): the previous pipeline.cache survives a kill mid-write instead
	//	of being truncated. The driver validates the blob's own header on load.
	string_path path;
	r5_pipeline_cache_path(path);
	if (VK_ShaderCache::WriteFileAtomic(path, nullptr, 0, blob.data(), u32(blob.size()), true))
	{
		//	The count read before the blob: builds that landed during the read may or may not be in it, so they stay "unsaved" until the
		//	next call.
		xrCriticalSectionGuard guard(m_guard);
		m_saved_builds = builds_at_snapshot;
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK pipelines: cache saved, %u KB", u32(blob.size() / 1024));
	}
	else
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
		    "VK pipelines: could not write %s", path);
}

void VK_PipelineManager::Destroy()
{
	//	Before anything the worker might be using goes away: it only ever holds the shared build gate while it works, so the join
	//	cannot wait on a lock this thread owns.
	StopWorker();
	SaveDiskCache();
	Invalidate();

	//	A LoadDiskCache still running on a worker would otherwise publish its cache handle after the one destroyed below. Taken
	//	before m_cache_rw, the order LoadDiskCache itself uses.
	std::lock_guard<std::mutex> load_guard(s_disk_cache_load_mutex);

	//	Unique: waits out any SaveDiskCache still inside vkGetPipelineCacheData. Lock order is m_cache_rw, then m_guard;
	//	SaveDiskCache never holds m_guard while taking m_cache_rw, so the two cannot invert.
	std::unique_lock<std::shared_mutex> cache_guard(m_cache_rw);
	xrCriticalSectionGuard guard(m_guard);
	if (const VkPipelineCache cache = m_pipeline_cache.exchange(VK_NULL_HANDLE))
		vkDestroyPipelineCache(HWVK.device, cache, nullptr);
	s_disk_cache_load_failed.store(false, std::memory_order_relaxed);
}
