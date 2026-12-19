// vkPipeline.cpp : PSO cache and descriptor set layout construction.

#include "stdafx.h"
#include <algorithm>
#include "vkPipeline.h"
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
#include <mutex>

VK_PipelineManager PipelineManagerVK;

//	Running Set-0 binding-count census, fed by GetLayoutEntry once per
//	layout it builds (-dxdebug only). A layout is keyed by constant table +
//	stages, so "pipelines" below means layouts: one per distinct merged
//	VS+PS (or CS) table, shared by every PSO that uses the table. `skin` is
//	the subset whose table reflects `sbones_array` in the vertex stage.
namespace
{
	struct R5Set0Probe
	{
		std::atomic<u32> skin_max{0}, skin_layouts{0}, skin_ge28{0}, skin_over_push{0};
		std::atomic<u32> all_max{0}, all_layouts{0}, all_ge28{0}, all_over_push{0};
	};
	R5Set0Probe s_set0_probe;

	void r5_atomic_max(std::atomic<u32>& a, u32 v)
	{
		u32 cur = a.load(std::memory_order_relaxed);
		while (cur < v && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed))
		{
		}
	}
}

VK_Set0BindingProbe vk_set0_binding_probe()
{
	VK_Set0BindingProbe p;
	p.skin_max = s_set0_probe.skin_max.load(std::memory_order_relaxed);
	p.skin_layouts = s_set0_probe.skin_layouts.load(std::memory_order_relaxed);
	p.skin_ge28 = s_set0_probe.skin_ge28.load(std::memory_order_relaxed);
	p.skin_over_push = s_set0_probe.skin_over_push.load(std::memory_order_relaxed);
	p.all_max = s_set0_probe.all_max.load(std::memory_order_relaxed);
	p.all_layouts = s_set0_probe.all_layouts.load(std::memory_order_relaxed);
	p.all_ge28 = s_set0_probe.all_ge28.load(std::memory_order_relaxed);
	p.all_over_push = s_set0_probe.all_over_push.load(std::memory_order_relaxed);
	return p;
}

//	A null pipeline caused by memory pressure is a fact about this moment, not
//	about the key: memoising it would leave the key without a pipeline for the
//	rest of the session.
static bool r5_pso_failure_is_transient(VkResult res)
{
	return VK_ERROR_OUT_OF_HOST_MEMORY == res || VK_ERROR_OUT_OF_DEVICE_MEMORY == res;
}

//	A fragment module built by VK_HW::CreateInterfaceFilledFragment for one
//	pipeline build: not in the module records, so nothing else will destroy it.
//	Vulkan allows destroying a module as soon as the create call that used it
//	has returned, and the pipeline cache keys on the key (which names the
//	original ps), so the patched copy never outlives Build.
namespace
{
	struct R5ScopedModule
	{
		VkShaderModule m = VK_NULL_HANDLE;
		R5ScopedModule() = default;
		R5ScopedModule(const R5ScopedModule&) = delete;
		R5ScopedModule& operator=(const R5ScopedModule&) = delete;
		~R5ScopedModule()
		{
			if (VK_NULL_HANDLE != m && VK_NULL_HANDLE != HWVK.device)
				vkDestroyShaderModule(HWVK.device, m, nullptr);
		}
	};

	//	Count + log each application once: one "VK interface zero-fill" line
	//	per (ps module, location), the running total of pipelines built with a
	//	filled module in each line. Pipeline builds are few and one-off per
	//	key, so a lock and a short linear list cost nothing.
	void r5_note_interface_fill(u64 ps_uid, const char* ps_name, const char* vs_name, u32 filled)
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
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				"VK interface zero-fill: ps='%s' location %u (vs='%s'; no VS output, D3D11 reads 0) "
				"[%u pipeline builds filled so far]",
				ps_name ? ps_name : "?", loc, vs_name ? vs_name : "?", s_pipelines);
		}
	}
}

static const ULONGLONG k_pso_oom_backoff_ms = 500;

// ---------------------------------------------------------------------------
// Engine resource index to descriptor binding.
//
// The inverse of what vkConstantTable.cpp does at reflection time: it turns
// the engine's class-and-stage-encoded resource index back into the SPIR-V
// binding. The round trip is exact because every (register class, stage) pair
// has its own 128-slot binding window, and the index carries the class.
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

    //	The declared class and the class window the index sits in must agree, or
    //	the two halves of the identity disagree and the recovered binding would
    //	name a slot in the wrong window. Only the UAV window is distinguishable
    //	from the index alone - sampled images and samplers share one by design.
    if (r5_vk_resource_index_is_uav(index) != (R5_VK_RESOURCE_UAV == resourceClass))
        return false;

    out_binding = r5_vk_resource_binding_base(resourceClass, stage) + local;
    return true;
}

// Same index decomposition as above, but as the (stage, slot) pair CBackend's
// resource arrays and vkState::samplers are indexed by. The pair is per-class:
// a t0 and a u0 in one stage both decompose to (stage, 0) and are told apart
// by the descriptor type, which routes them to different backend state.
// Only ever called for an index r5_resource_binding accepted, so the slot is
// in range by construction.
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
    //	VK_SamplerBind narrows both to u8; the decomposition's own range checks
    //	are what make that lossless, so they have to stay in step with it.
    static_assert(R5_VK_RESOURCE_SLOT_COUNT <= 256 && R5_VK_STAGE_COUNT <= 256,
                  "VK_SamplerBind stores stage and slot as u8");
    out_stage = u8(stage);
    out_slot = u8(slot);
    return true;
}

static bool r5_format_has_stencil(VkFormat f)
{
	return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
		f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}

// ---------------------------------------------------------------------------
// Table generation. R_constant_table carries no parse counter, and it is
// rewritten in place by parse_vk/merge/_copy/clear (vkConstantTable.cpp and
// friends), so the manager derives its generation from content: a 64-bit
// FNV-1a over precisely the fields GetLayoutEntry consumes, in walk order -
// every sampler-destination constant's destination/index/class/dim/name, then
// every constant block's key/size. Same address + same fingerprint = same
// layout by construction; same address after a re-parse or a free+reuse that
// changed any of them = a new generation, so a stale layout can never be
// returned. 0 for a null table.
// ---------------------------------------------------------------------------
static u64 r5_ctable_generation(const R_constant_table* t)
{
	if (!t)
		return 0;

	u64 h = 1469598103934665603ull;
	auto mix = [&h](u64 v)
	{
		for (u32 i = 0; i < 8; ++i)
		{
			h ^= (v >> (i * 8)) & 0xFFu;
			h *= 1099511628211ull;
		}
	};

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
			for (; *name; ++name)
			{
				h ^= u8(*name);
				h *= 1099511628211ull;
			}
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

	//	A graphics layout is [set 0 canonical samplers, set 1 per-draw push]
	//	(R5_SET_GRAPHICS_CANON / R5_SET_GRAPHICS_DRAW); compute is
	//	[set 0] alone, and its modules are never remapped (RemapGraphicsSets), so
	//	a compute table keeps every sampler in set 0.
	const bool graphics = 0 == (stages & VK_SHADER_STAGE_COMPUTE_BIT);

	//	Set when the table reflects the skinning palette in the vertex stage.
	bool skin_table = false;

	//	Every binding of a layout carries the full stage class of the pipeline
	//	kind, not the exact stage mask of this table: a layout may name more
	//	stages than a shader uses, and keeping the mask out of the layout makes
	//	its definition a function of the bindings alone, which is what lets
	//	tables with equal bindings share one VkPipelineLayout (GetSigLayout).
	const VkShaderStageFlags layout_stages =
		graphics ? VK_SHADER_STAGE_ALL_GRAPHICS : VK_SHADER_STAGE_COMPUTE_BIT;

	auto add = [&bindings, layout_stages](u32 binding, VkDescriptorType type)
	{
		for (VkDescriptorSetLayoutBinding& b : bindings)
			if (b.binding == binding)
			{
				//	Every (class, stage) pair owns a disjoint binding window, so
				//	a duplicate binding is one of two things: the same name
				//	declared in the same stage by both modules of a pass, which
				//	is the ordinary case and needs one layout entry, or two
				//	resources the compiler put on one register - which it would
				//	already have had to allow.
				if (b.descriptorType != type)
				{
					if (RenderDebug::Enabled())
						VkLog(ELogCategory::Descriptor, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
						    "VK layout: binding %u is both type %u and %u", binding, b.descriptorType, type);
				}
				return;
			}

		VkDescriptorSetLayoutBinding b{};
		b.binding = binding;
		b.descriptorType = type;
		b.descriptorCount = 1;
		//	Widened to every stage of the pipeline kind rather than tracked per
		//	stage: R_constant merges the stages of a name into one record, so
		//	the per-stage detail is gone by the time the layout is built. A
		//	layout may name more stages than a shader uses; the reverse is what
		//	Vulkan rejects.
		b.stageFlags = layout_stages;
		bindings.push_back(b);
	};

	if (ctable)
	{
		for (const ref_constant& rc : ctable->table)
		{
			const R_constant* C = &*rc;
			if (RenderDebug::Enabled() && C && (C->destination & RC_dest_vertex) && C->name.size() &&
			    0 == xr_strcmp(C->name.c_str(), "sbones_array"))
				skin_table = true;
			if (!C || 0 == (C->destination & RC_dest_sampler))
				continue;

			u32 binding;
			VkDescriptorType type;
			if (!r5_resource_binding(C->samp.index, C->samp.cls, binding, type))
				continue;

			//	StructuredBuffer / RWStructuredBuffer / Buffer<T> / RWBuffer<T>.
			//	r5_resource_binding only knows image descriptors, so the layout
			//	takes the buffer's own descriptor type from vk_dim (see
			//	r5_vk_dim_buffer). It must be declared or the pipeline layout
			//	would lack a binding the shader uses. It stays out of
			//	entry.samplers: the draw paths write the VK_BufferBind list below
			//	instead - a live shader bus texel buffer view when the registered
			//	resolver has one, else the dummy buffer, never an unwritten
			//	descriptor.
			if (r5_vk_dim_is_buffer(C->vk_dim))
			{
				const VkDescriptorType buffer_type = VkDescriptorType(r5_vk_dim_buffer_descriptor_type(C->vk_dim));
				add(binding, buffer_type);
				//	One entry per distinct binding, like add(): two names on one
				//	register need one descriptor, not two writes.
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
					VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
					    "VK layout: '%s' is a buffer resource (descriptor type %u) - declared in the layout; "
					    "the draw path binds a live shader bus buffer when one resolves, else a dummy zeroed buffer",
					    C->name.c_str(), r5_vk_dim_buffer_descriptor_type(C->vk_dim));
				continue;
			}
			//	A name in the canonical table is a sampler of a graphics module
			//	that VK_HW::CreateShaderModule left in set 0 at its table binding
			//	(every other resource moved to the per-draw set 1): it is
			//	neither declared in the per-draw set nor pushed. The module remap
			//	keys on the same two facts - the name and "not compute" - so the
			//	two sides cannot disagree about which samplers are canonical.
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

			//	The draw path's copy of this walk, resolved. add() dedupes by
			//	binding because a layout may not declare one twice; this list
			//	does not, because the descriptor push tolerates it - two
			//	constants on one binding push two writes, last one winning.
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

		//	Constant blocks. Non-dynamic UNIFORM_BUFFER: DXC reflects every
		//	X-Ray resource into set 0 (they declare no register space), so there
		//	is one set for everything and it is pushed per draw anyway - the
		//	ring slice is named by the VkDescriptorBufferInfo offset rather than
		//	by a dynamic offset.
		//	A zero-size block reflects when DXC keeps a cbuffer binding whose
		//	members were all eliminated; the draw path has no bytes to name for
		//	it, so it stays out of the layout too - the two walks must agree on
		//	which bindings exist or a pushed set leaves one unwritten.
		for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
			if (b.size)
				add((b.key & CB_BufferIndexMask) + r5_vk_b_base(b.key & CB_BufferTypeMask),
				    VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
	}

	//	Canonical binding order: the layout is keyed by its definition, not by
	//	the order a table happened to list its constants in.
	std::sort(bindings.begin(), bindings.end(),
	    [](const VkDescriptorSetLayoutBinding& a, const VkDescriptorSetLayoutBinding& b) { return a.binding < b.binding; });

	//	Push vs allocated Set 0 is decided from the binding count against the
	//	device limit (see GetSigLayout, which stores the answer with the shared
	//	layout). The count is a pure function of the layout key (table
	//	fingerprint + stages - r5_ctable_generation hashes every name and block
	//	the walk above consumes) and the limit is fixed for the device, which
	//	Invalidate clears this cache for, so one key can never map to both
	//	layout kinds and no extra key field is needed.
	//	<= limit: the push layout, exactly as before (same flag, no allocation).
	//	> limit: a normal layout whose sets VK_FrameLoop::AllocSet0 hands
	//	out per draw.
	const bool push_layout = bindings.size() <= HWVK.max_push_descriptors;
	if (RenderDebug::Enabled())
	{
		const u32 n = u32(bindings.size());
		++s_set0_probe.all_layouts;
		r5_atomic_max(s_set0_probe.all_max, n);
		if (n >= 28)
			++s_set0_probe.all_ge28;
		if (!push_layout)
			++s_set0_probe.all_over_push;
		if (skin_table)
		{
			++s_set0_probe.skin_layouts;
			r5_atomic_max(s_set0_probe.skin_max, n);
			if (n >= 28)
				++s_set0_probe.skin_ge28;
			if (!push_layout)
				++s_set0_probe.skin_over_push;
		}
	}
	entry.sig = GetSigLayout(bindings, graphics);
	if (!entry.sig)
		return nullptr;
	++layout_tables;
	if (RenderDebug::Enabled())
		VkLog(ELogCategory::Descriptor, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK layout: %u per-draw bindings, %u canonical samplers on set 0 (%s) | %u table layouts over %u signatures",
		    u32(bindings.size()), u32(entry.canon_samplers.size()), graphics ? "graphics" : "compute",
		    layout_tables.load(), layout_sigs.load());

	//	Address stability is what the Entry::samplers pointer rides on: an
	//	unordered_map is node-based, so a later insert can rehash without moving
	//	the element this returns.
	return &(m_layouts[layout_key] = std::move(entry));
}

// ---------------------------------------------------------------------------
// Shared layout objects, one per descriptor signature. Two constant tables that
// declare the same (binding, type) set - however differently they name or order
// them, and whichever stage mask they were built under - get the SAME
// VkDescriptorSetLayout and VkPipelineLayout. That is what makes a pipeline
// switch between them a no-op for descriptor state: same pipeline layout handle
// means "identically defined" layouts, so a push descriptor set already
// recorded stays valid across the bind (VK_DrawStateCache keeps its memo).
// ---------------------------------------------------------------------------
const VK_PipelineManager::SigLayout* VK_PipelineManager::GetSigLayout(
    const xr_vector<VkDescriptorSetLayoutBinding>& bindings, bool graphics)
{
	SigKey sig_key;
	sig_key.graphics = graphics;
	sig_key.bindings.reserve(bindings.size());
	for (const VkDescriptorSetLayoutBinding& b : bindings)
		sig_key.bindings.push_back((u64(b.binding) << 16) | u64(b.descriptorType));

	auto found = m_sig_layouts.find(sig_key);
	if (found != m_sig_layouts.end())
		return &found->second;

	//	Push vs allocated Set 0: a pure function of the signature (binding count)
	//	against the device limit, so every table of one signature agrees.
	//	<= limit: the push layout. > limit: a normal layout whose sets
	//	VK_FrameLoop::AllocSet0 hands out per draw; its descriptor needs are
	//	recorded per type so the pools can be sized exactly.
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
			//	The draw path assembles into R5_MaxDescriptorWrites-sized arrays,
			//	so a wider set could never be fully written; refuse it loudly
			//	instead of drawing with unwritten descriptors.
			r5_note_hard_failure("VK layout: too many set-0 descriptors");
			static volatile LONG s_reported_push_desc = 0;
			if (0 == ::InterlockedExchange(&s_reported_push_desc, 1))
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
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
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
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
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK layout: vkCreateDescriptorSetLayout failed (%u bindings)", u32(bindings.size()));
		return nullptr;
	}

	sig.set0_allocated = !push_layout;
	sig.set0.layout = push_layout ? VK_NULL_HANDLE : sig.set_layout;

	//	Graphics: [0] the canonical sampler set layout (the same object in every
	//	graphics layout, so set 0 stays compatible - and bound - across layout
	//	changes), [1] the per-draw set. Compute: the per-draw set alone, at 0.
	VkDescriptorSetLayout set_layouts[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
	if (graphics)
	{
		set_layouts[R5_SET_GRAPHICS_CANON] = SamplerCacheVK.CanonLayout();
		set_layouts[R5_SET_GRAPHICS_DRAW] = sig.set_layout;
		if (VK_NULL_HANDLE == set_layouts[R5_SET_GRAPHICS_CANON])
		{
			//	CanonLayout logged it. Without it a remapped module's canonical
			//	samplers would be declared by no layout, so no graphics pipeline
			//	can be built.
			vkDestroyDescriptorSetLayout(HWVK.device, sig.set_layout, nullptr);
			return nullptr;
		}
	}
	else
		set_layouts[R5_SET_COMPUTE_DRAW] = sig.set_layout;

	VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
	plci.setLayoutCount = graphics ? 2 : 1;
	plci.pSetLayouts = set_layouts;
	if (VK_SUCCESS != vkCreatePipelineLayout(HWVK.device, &plci, nullptr, &sig.pipeline_layout))
	{
		r5_note_hard_failure("VK layout: vkCreatePipelineLayout");
		static volatile LONG s_reported_pipeline_layout = 0;
		if (0 == ::InterlockedExchange(&s_reported_pipeline_layout, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK layout: vkCreatePipelineLayout failed");
		vkDestroyDescriptorSetLayout(HWVK.device, sig.set_layout, nullptr);
		return nullptr;
	}

	//	set0.layout names sig.set_layout by value, so the stored copy stays
	//	correct; the node's address is what LayoutEntry::sig keeps.
	++layout_sigs;
	return &(m_sig_layouts[std::move(sig_key)] = sig);
}

// ---------------------------------------------------------------------------
// Pipeline construction
// ---------------------------------------------------------------------------
VkPipeline VK_PipelineManager::Build(const VK_PipelineKey& key, const VK_PipelineBuildInfo& info,
                                     VkPipelineLayout layout, VkResult* out_result)
{
	if (out_result)
		*out_result = VK_SUCCESS;
	VkPipelineShaderStageCreateInfo stages[5]{};
	u32 stage_count = 0;

	auto add_stage = [&stages, &stage_count](VkShaderModule m, VkShaderStageFlagBits s)
	{
		if (VK_NULL_HANDLE == m)
			return;
		VkPipelineShaderStageCreateInfo& ci = stages[stage_count++];
		ci.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		ci.stage = s;
		ci.module = m;
		//	Every shader R5 compiles uses "main"; the entry point is fixed in
		//	the DXC invocation exactly as it is in R4's D3DCompile call.
		ci.pName = "main";
	};

	add_stage(key.vs, VK_SHADER_STAGE_VERTEX_BIT);
	add_stage(key.hs, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT);
	add_stage(key.ds, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT);
	add_stage(key.gs, VK_SHADER_STAGE_GEOMETRY_BIT);

	//	Depth-only scopes drop the fragment stage. The smap families
	//	(r5_set_single_RT(nullptr, zb) - sun cascade, rain, spot, point) open a
	//	zero-colour-attachment scope and draw opaque casters through the
	//	corpus's "dumb" PS, which is `return 0` into SV_Target. D3D tolerates a
	//	PS writing a target with no RTV bound; Vulkan's dynamic rendering
	//	validates the shader/attachment interface and reports every such draw.
	//	With zero colour attachments a non-discarding fragment stage has no
	//	observable effect - it cannot change which texels pass the depth test
	//	nor what depth they write - so omitting it is pixel-identical.
	//	Alpha-tested casters DO discard, and clip() is what stops a killed
	//	texel from writing depth, so ModuleHasDiscard keeps their fragment
	//	stage: dropping it would shadow foliage and detail casters as fully
	//	opaque. An SV_Depth writer (BuiltIn FragDepth, models_scope_zwrite.ps)
	//	is the depth output itself and is kept by the same answer.
	//	The alpha-tested caster PS that keeps its stage above had its SV_Target
	//	export stripped by the shader shim (rule 5): it is only valid with no
	//	colour attachment. A colour-attachment bind would write nothing, so say
	//	so once instead of rendering silently wrong.
	if (0 != key.color_count && CShaderShimVK::IsDepthOnlyCasterPs(info.debug_name))
	{
		static volatile LONG s_reported_stripped_ps_colour = 0;
		if (0 == ::InterlockedExchange(&s_reported_stripped_ps_colour, 1))
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' binds a pixel shader whose SV_Target export the shim strips (depth-only "
			    "caster) to %u colour attachment(s) - it writes no colour", info.debug_name, key.color_count);
	}
	const bool depth_only_no_discard = (0 == key.color_count) && !HWVK.ModuleHasDiscard(key.ps);
	//	D3D11 reads a pixel-shader input no vertex output feeds as zero; Vulkan
	//	leaves an unwritten Location undefined (and the layer reports
	//	VUID-RuntimeSpirv-OpEntryPoint-08743). The corpus pairs models_selflight
	//	(SV_Position only) with accum_emissive, which samples s_base at
	//	TEXCOORD0.xy, so the fragment stage is swapped for a copy whose
	//	unmatched inputs are zero-initialised Private variables. Only a plain
	//	VS->PS pair is judged: with a geometry or tessellation stage the
	//	fragment inputs come from that stage, whose interface is not modelled.
	R5ScopedModule ps_filled;
	VkShaderModule ps_module = depth_only_no_discard ? VK_NULL_HANDLE : key.ps;
	if (VK_NULL_HANDLE != ps_module && VK_NULL_HANDLE == key.gs && VK_NULL_HANDLE == key.ds)
	{
		u32 filled = 0;
		ps_filled.m = HWVK.CreateInterfaceFilledFragment(key.vs, key.ps, &filled);
		if (VK_NULL_HANDLE != ps_filled.m)
		{
			ps_module = ps_filled.m;
			r5_note_interface_fill(HWVK.ModuleUid(key.ps), info.ps_name, info.vs_name, filled);
		}
	}
	add_stage(ps_module, VK_SHADER_STAGE_FRAGMENT_BIT);

	//	The blend signature is the only carrier of the state's baked fields. A
	//	key that never went through SetBlend has none, and would otherwise build
	//	a pipeline that writes no colour: refuse instead.
	if (!(key.blend_sig & R5_BLEND_SIG_PRESENT))
	{
		r5_note_hard_failure("VK pipeline: key has no blend signature");
		static volatile LONG s_reported_no_blend_sig = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_blend_sig, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' key carries no blend signature (SetBlend never called) - pipeline skipped",
			    info.debug_name ? info.debug_name : "?");
		return VK_NULL_HANDLE;
	}

	if (VK_NULL_HANDLE == key.vs)
	{
		r5_note_hard_failure("VK pipeline: no vertex shader");
		static volatile LONG s_reported_no_vs = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_vs, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' has no vertex shader", info.debug_name ? info.debug_name : "?");
		return VK_NULL_HANDLE;
	}

	//	Vertex input. Vulkan matches by location, X-Ray declares by semantic, so
	//	this is the CreateInputLayout step with locations taken from reflection.
	xr_vector<VkVertexInputBindingDescription> vi_bindings;
	xr_vector<VkVertexInputAttributeDescription> vi_attribs;
	if (info.vs_inputs && info.vs_inputs->empty())
	{
		//	Procedural fullscreen VS: SV_VertexID-only signature reflects as a
		//	valid, empty input list and pairs with no declaration by design -
		//	an empty VkPipelineVertexInputStateCreateInfo is exactly correct
		//	here, not a gap.
	}
	else if (info.vs_inputs && info.d3d_elements)
	{
		const VK_VertexLayout::Result layout_result =
			VK_VertexLayout::BuildEx(*info.vs_inputs, info.d3d_elements, vi_bindings, vi_attribs, info.debug_name);
		if (VK_VertexLayout::Result::HardIncompatible == layout_result)
		{
			//	An unmapped declaration type, a float/int base-type mismatch or a
			//	location past maxVertexInputAttributes: the layout builder already
			//	logged which element. A pipeline built around it would read
			//	garbage (or be invalid Vulkan, VUID-08733 family), so refuse it
			//	here. The caller memoises the null pipeline and skips the draw.
			r5_note_hard_failure("VK pipeline: vertex layout hard-incompatible");
			return VK_NULL_HANDLE;
		}
		if (VK_VertexLayout::Result::Ok != layout_result)
		{
			//	Not fatal on its own: R4 tolerates a declaration that feeds only
			//	part of the signature, and so does this. Worth a line because an
			//	input the VS reads but nothing writes reads as garbage - geometry
			//	displaced off screen, with nothing in validation to say so, which
			//	is exactly how missing flora presents.
			if (RenderDebug::Enabled())
				VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				    "VK pipeline: '%s' vertex declaration does not feed every VS input",
				    info.debug_name ? info.debug_name : "?");
		}
	}
	else if (info.vs_inputs && !info.d3d_elements)
	{
		//	The VS reads vertex inputs and the draw names no declaration to feed
		//	them: every Location needs an attribute (VUID-07904) and there is none
		//	to describe them with. Refuse, as for an unbuildable layout above.
		r5_note_hard_failure("VK pipeline: vertex inputs without a vertex declaration");
		return VK_NULL_HANDLE;
	}
	else
	{
		//	Only reached with no VS input signature (every vs_inputs case is handled
		//	above). Build never runs, so nothing above can report it. The pipeline
		//	gets an empty vertex input state and every attribute reads zero - which
		//	draws a degenerate mesh, silently, exactly like the unfed-input case.
		if (RenderDebug::Enabled())
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' missing VS input signature - no vertex input bound",
			    info.debug_name ? info.debug_name : "?");
	}

	VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
	vi.vertexBindingDescriptionCount = u32(vi_bindings.size());
	vi.pVertexBindingDescriptions = vi_bindings.empty() ? nullptr : vi_bindings.data();
	vi.vertexAttributeDescriptionCount = u32(vi_attribs.size());
	vi.pVertexAttributeDescriptions = vi_attribs.empty() ? nullptr : vi_attribs.data();

	VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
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

	//	Choke point for both topology-class producers (vkDraw.cpp's in-frame
	//	path and r5_loader.cpp's prewarm path): either one drifting from the
	//	other would build a PATCH_LIST pipeline missing a stage, or a stage
	//	pair with no PATCH_LIST topology - exactly
	//	VUID-VkGraphicsPipelineCreateInfo-topology-08889. Refuse instead of
	//	creating an invalid pipeline; the draw path already handles a null one.
	const bool has_hs = (VK_NULL_HANDLE != key.hs);
	const bool has_ds = (VK_NULL_HANDLE != key.ds);
	//	tessellationShader is an optional feature (VUID-VkGraphicsPipelineCreateInfo-
	//	pStages-00705, -topology-08889): without it no HS/DS stage or PATCH_LIST
	//	topology may appear. CBackend::is_TessEnabled() already reports "off" so
	//	the draw path should never key these in; this is the choke point for any
	//	producer that does (prewarm, memo) so the failure is a skipped draw, not
	//	an invalid pipeline.
	if (!HWVK.has_tessellation && (has_hs || has_ds || R5_TOPO_PATCH == key.topology_class))
	{
		r5_note_hard_failure("VK pipeline: tessellation requested without tessellationShader");
		static volatile LONG s_reported_no_tess = 0;
		if (0 == ::InterlockedExchange(&s_reported_no_tess, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' needs tessellation (hs=%d, ds=%d, patch=%d) but the device has no "
			    "tessellationShader - pipeline skipped",
			    info.debug_name ? info.debug_name : "?", has_hs, has_ds,
			    R5_TOPO_PATCH == key.topology_class);
		return VK_NULL_HANDLE;
	}
	const bool is_patch = (R5_TOPO_PATCH == key.topology_class);
	if ((is_patch && !(has_hs && has_ds)) || (!is_patch && (has_hs || has_ds)))
	{
		r5_note_hard_failure("VK pipeline: topology/tess mismatch");
		static volatile LONG s_reported_topo_tess = 0;
		if (0 == ::InterlockedExchange(&s_reported_topo_tess, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK pipeline: '%s' topology/tessellation-stage mismatch (patch=%d, hs=%d, ds=%d)",
			    info.debug_name ? info.debug_name : "?", is_patch, has_hs, has_ds);
		return VK_NULL_HANDLE;
	}

	VkPipelineTessellationStateCreateInfo tess{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO};
	tess.patchControlPoints = key.patch_control_points;

	//	Counts only: the values are dynamic. Both must still be 1 here, because
	//	VK_DYNAMIC_STATE_VIEWPORT leaves the count static.
	VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
	vp.viewportCount = 1;
	vp.scissorCount = 1;

	VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
	//	LINE is fillModeNonSolid (VUID-VkPipelineRasterizationStateCreateInfo-
	//	polygonMode-01507); a device without it draws the wireframe override solid.
	rs.polygonMode = HWVK.has_fill_mode_non_solid ? r5_polygon_mode(key.fill_mode) : VK_POLYGON_MODE_FILL;
	//	Overwritten by vkCmdSetCullMode / vkCmdSetFrontFace before the draw;
	//	filled in with the common case so a pipeline is still valid if it is
	//	ever bound without them.
	rs.cullMode = VK_CULL_MODE_BACK_BIT;
	rs.frontFace = R5_FRONT_FACE;
	rs.lineWidth = 1.0f;
	rs.depthClampEnable = VK_FALSE;
	rs.rasterizerDiscardEnable = VK_FALSE;
	rs.depthBiasEnable = VK_FALSE;

	VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
	ms.rasterizationSamples = key.samples ? (VkSampleCountFlagBits)key.samples : VK_SAMPLE_COUNT_1_BIT;

	//	Alpha-to-coverage. R4 only ever asks for it from an MSAA>1x context: the
	//	ATOC rasterization state is set inside the deferred alpha-test blender
	//	path, and that path's own flag is non-zero only while MSAA is enabled.
	//	AND-ing with rasterizationSamples>1 reproduces that gate structurally,
	//	so a caller that sets a2c without MSAA cannot produce a rasterization
	//	state that is a hardware no-op and matches no R4 configuration.
	//
	//	samples stays pinned to 1x. R4's MSAA is a per-sample deferred
	//	technique, not merely alpha-to-coverage on alpha-tested draws: it
	//	changes the G-buffer target types themselves, every accumulation-
	//	lighting shader reads the G-buffer through Texture2DMS.Load(pos2d,
	//	iSample) once USE_MSAA is defined, and edge pixels take SV_SAMPLEINDEX-
	//	driven per-sample invocation off a stencil-marked pre-pass. The R5
	//	shader corpus has no multisample sampling path, so requesting samples>1
	//	on the G-buffer targets would resolve or discard per-sample data before
	//	lighting - silently wrong output, not anti-aliasing. This gate is inert
	//	at 1x and stays correct unchanged if that shader support ever lands.
	ms.alphaToCoverageEnable =
		(r5_blend_sig_a2c(key.blend_sig) && ms.rasterizationSamples > VK_SAMPLE_COUNT_1_BIT) ? VK_TRUE : VK_FALSE;

	//	All of this is dynamic state; the struct exists because Vulkan requires
	//	one whenever the pipeline has a depth or stencil attachment.
	VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
	dss.depthTestEnable = VK_TRUE;
	dss.depthWriteEnable = VK_TRUE;
	dss.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
	dss.minDepthBounds = 0.0f;
	dss.maxDepthBounds = 1.0f;

	//	R4 applies one canonical OM blend/write state across every color
	//	attachment (Blender_Recorder_R2::r_ColorWriteEnable stamps the same
	//	mask onto all four RenderTargetWriteMask slots); independentBlend
	//	stays disabled here, so VUID-VkPipelineColorBlendStateCreateInfo-
	//	pAttachments-00605 requires every blend[0..color_count) entry to be
	//	byte-identical, including interior VK_RenderScope holes that carry
	//	no view (an undefined hole gets the same state; with no view bound
	//	it writes nothing regardless).
	//	The signature already holds the translated equation and the effective
	//	write mask (the CBackend override folded in by VK_PipelineKey::SetBlend).
	const VkPipelineColorBlendAttachmentState canonical = r5_blend_sig_attachment(key.blend_sig);

	VkPipelineColorBlendAttachmentState blend[4]{};
	for (u32 i = 0; i < key.color_count && i < 4; ++i)
		blend[i] = canonical;

	//	Attachments the fragment stage never writes. D3D leaves an RTV the PS
	//	declares no SV_Target for untouched; Vulkan hands a write-enabled
	//	attachment undefined values when the stage exports nothing to that
	//	location (rt_Heat at slot 1 under a PS that writes only
	//	SV_Target0, the motion-vector slot 2 likewise), so the write mask of
	//	such an attachment is zeroed. The mask is a pure function of the PS
	//	module the key already names (ps_id): the module's Output Locations
	//	were read from its words at creation, so no new key field is needed
	//	and the prewarm path - which reaches this same Build - agrees by
	//	construction. A missing fragment stage (null ps, or dropped above)
	//	writes nothing at all. ~0u = interface not modelled / unknown module:
	//	leave the canonical mask, the behaviour before this existed.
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
		//	Without independentBlend every entry must be byte-identical
		//	(VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605): a
		//	mask that is not uniform cannot be expressed, so the canonical
		//	state stays and the gap is reported once.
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
					VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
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
				VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK pipeline: '%s' writes colour outputs 0x%X of %u attachments - the rest are write-masked",
				    info.debug_name ? info.debug_name : "?", ps_outputs, key.color_count);
		}
	}

	VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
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

	VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
	dyn.dynamicStateCount = sizeof(dynamic_states) / sizeof(dynamic_states[0]);
	dyn.pDynamicStates = dynamic_states;

	//	Dynamic rendering: no VkRenderPass, the attachment formats travel with
	//	the pipeline instead.
	VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
	rendering.colorAttachmentCount = key.color_count;
	rendering.pColorAttachmentFormats = key.color_count ? key.color : nullptr;
	rendering.depthAttachmentFormat = key.depth;
	rendering.stencilAttachmentFormat = r5_format_has_stencil(key.depth) ? key.depth : VK_FORMAT_UNDEFINED;

	//	Core 1.3 VkPipelineCreationFeedback: the one per-create signal for whether
	//	the VkPipelineCache served the compile. Chained only on a 1.3+ device
	//	(the struct is core there, no extension to enable). The per-stage array
	//	must be exactly stageCount long (VUID-...-pipelineStageCreationFeedbackCount-02668).
	VkPipelineCreationFeedback feedback{};
	VkPipelineCreationFeedback stage_feedback[5]{};
	VkPipelineCreationFeedbackCreateInfo feedback_ci{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
	const bool want_feedback = HWVK.physical_device_props.apiVersion >= VK_API_VERSION_1_3;
	if (want_feedback)
	{
		feedback_ci.pPipelineCreationFeedback = &feedback;
		feedback_ci.pipelineStageCreationFeedbackCount = stage_count;
		feedback_ci.pPipelineStageCreationFeedbacks = stage_feedback;
		rendering.pNext = &feedback_ci;
	}

	VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
	gp.pNext = &rendering;
	//	A shader that writes SV_ShadingRate sets the shading rate of its
	//	triangles, and REPLACE is what makes the pipeline take it. Every other
	//	pipeline is built without this state and shades each pixel. The value
	//	that counts is the one the last pre-rasterization stage writes: the
	//	geometry shader when there is one, else the vertex shader. A
	//	tessellation evaluation shader cannot write it, so a vertex shader
	//	followed by one is left alone.
	VkPipelineFragmentShadingRateStateCreateInfoKHR shading_rate{
		VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR};
	const VkShaderModule rate_writer = (VK_NULL_HANDLE != key.gs) ? key.gs : (VK_NULL_HANDLE != key.ds ? VK_NULL_HANDLE : key.vs);
	if (HWVK.ModuleWritesShadingRate(rate_writer))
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
	//	Supplied even with no depth attachment. It is legal to omit it then, but
	//	the depth and stencil dynamic states are declared unconditionally, and
	//	handing the validation layers a null pointer alongside them invites a
	//	false positive for no gain.
	gp.pDepthStencilState = &dss;
	gp.pColorBlendState = &cb;
	gp.pDynamicState = &dyn;
	gp.layout = layout;
	gp.renderPass = VK_NULL_HANDLE;

	VkPipeline pipeline = VK_NULL_HANDLE;
	//	With the validation layer live, name the exact VS/PS pair BEFORE the
	//	call so a creation-time VUID (stage-interface mismatches such as 08743)
	//	lands directly after the pair it is about. Outside the creation-context
	//	window on purpose: the identity record below carries the ctx number.
	if (RenderDebug::ValidationEnabled())
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "VK pipeline: building vs='%s' ps='%s'",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?");
	//	Same one-call creation-context window as VK_HW::CreateShaderModule: the
	//	VUID-RuntimeSpirv-* family is reported from inside this call and names
	//	no object a message text can be joined to, so r5_debug_callback tags
	//	those reports with this number and the identity record below is what
	//	the number resolves to. Nothing else may run inside the window.
	const u32 ctx = r5_creation_context_open("graphics pipeline");
	const VkResult res = vkCreateGraphicsPipelines(HWVK.device, m_pipeline_cache.load(), 1, &gp, nullptr, &pipeline);
	r5_creation_context_close();
	if (out_result)
		*out_result = res;
	const bool cache_hit = want_feedback && VK_SUCCESS == res && NoteCreationFeedback(feedback);

	//	The VS/PS identities as minted at module creation, carried through
	//	rather than re-derived from a name: a corpus name is not unique across
	//	option sets, and a report against a stage interface has to name the
	//	exact modules that were linked here. 0 means the handle is not one this
	//	device created, which for key.ps is also the legitimate depth-only case
	//	where no fragment stage was added at all.
	const u32 vs_id = HWVK.ModuleId(key.vs);
	const u32 ps_id = HWVK.ModuleId(key.ps);
	const unsigned long long key_hash = (unsigned long long)VK_PipelineKeyHash()(key);
	//	Elements the declaration DECLARES, terminator excluded - not the same
	//	number as the attributes the layout kept: an input no reflected VS
	//	signature consumes is dropped from vi_attribs while still being
	//	declared, and the gap between the two is exactly what an unfed-input
	//	report is about. 0 when there is no declaration at all, which is the
	//	procedural SV_VertexID-only VS and a true zero rather than a missing
	//	measurement.
	const u32 decl_elements = info.d3d_elements ? r5_decl_length(info.d3d_elements) : 0;

	if (VK_SUCCESS != res)
	{
		//	An out-of-memory failure is retried rather than memoised, so the same
		//	key can fail again; cap its reports instead of logging each retry.
		static volatile LONG s_transient_reports = 0;
		if (r5_pso_failure_is_transient(res) && ::InterlockedIncrement(&s_transient_reports) > 8)
			return VK_NULL_HANDLE;

		r5_note_hard_failure("VK pipeline: vkCreateGraphicsPipelines");
		//	Every permanent failure, not the first only: the manager memoises
		//	it, so no key can fail twice and this is bounded by the number of
		//	distinct broken pipelines. A one-shot line would name one of them
		//	and hide the rest, which defeats the identity fields it carries.
		//	Ungated - a plain run needs to know which pipeline died.
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK pipeline: creation FAILED ctx %u '%s' vs='%s' ps='%s' key %016llX vs ctx %u ps ctx %u, "
		    "%u stages, %u decl elements, %u attribs, %u colour attachments, VkResult %d",
		    ctx, info.debug_name ? info.debug_name : "?",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?", key_hash, vs_id, ps_id,
		    stage_count, decl_elements, u32(vi_attribs.size()), key.color_count, int(res));
		return VK_NULL_HANDLE;
	}

	//	Capture-tool / validation name for the pipeline: the same identity the
	//	record below carries, so a RenderDoc object or a layer message joins to
	//	the log by name. Formatted only when something can show it.
	if (HWVK.ext_debug_utils && RenderDebug::MarkersEnabled())
	{
		string256 pso_name;
		xr_sprintf(pso_name, sizeof(pso_name), "pso '%s' vs=%s ps=%s",
		    info.debug_name ? info.debug_name : "?",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?");
		HWVK.SetObjectName(VK_OBJECT_TYPE_PIPELINE, u64(uintptr_t(pipeline)), pso_name);
	}

	//	Identity record: one line per pipeline actually built - the manager
	//	memoises, so this is per distinct key over the run, never per draw.
	//	Emitted when EITHER debug logging is on OR the validation layer is
	//	live, because the record exists to resolve a creation-time VUID's
	//	context number back to a shader pair and those VUIDs only arrive in a
	//	validation run, which is a separate flag from the debug one. And the
	//	visibility follows VkLogSinkEnabled(): diagnostic records are on only
	//	under debug logging, and VkLog drops a DedicatedOnly record when they
	//	are off. Route on it.
	if (RenderDebug::Enabled() || RenderDebug::ValidationEnabled())
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info,
		    VkLogSinkEnabled() ? EVkLogVisibility::DedicatedOnly
		                       : EVkLogVisibility::MainAndDedicated,
		    "VK pipeline: ctx %u '%s' vs='%s' ps='%s' key %016llX vs ctx %u ps ctx %u, "
		    "%u stages, %u decl elements, %u attribs, %u colour attachments, VkResult %d, cache %s %llu us",
		    ctx, info.debug_name ? info.debug_name : "?",
		    info.vs_name ? info.vs_name : "?", info.ps_name ? info.ps_name : "?", key_hash, vs_id, ps_id,
		    stage_count, decl_elements, u32(vi_attribs.size()), key.color_count, int(res),
		    !want_feedback ? "n/a" : (cache_hit ? "hit" : "miss"),
		    (unsigned long long)(feedback.duration / 1000));
	return pipeline;
}

//	Folds one create's feedback into the public counters. True when the driver
//	reported a valid result AND it says the VkPipelineCache served the compile.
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
// Compute pipeline construction. One stage, no rasterizer/blend/vertex-input
// state, no attachment formats - everything Build() above assembles for those
// is graphics-only, so this is not a Build() overload, it's the whole other
// half of VkPipelineCreateInfo's world.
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

	//	See Build(): core 1.3 creation feedback; a compute pipeline has exactly
	//	one stage.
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
	//	Context window only, no identity record: the record schema Build()
	//	emits is VS/PS/declaration and none of those exist here. The window
	//	still has to be opened, because without it a creation-time VUID raised
	//	by a compute create resolves to "n/a" in the validation census, which
	//	reads as "no attribution available" rather than "compute creation" and
	//	would leave compute un-excludable.
	r5_creation_context_open("compute pipeline");
	const VkResult res = vkCreateComputePipelines(HWVK.device, m_pipeline_cache.load(), 1, &cp, nullptr, &pipeline);
	r5_creation_context_close();
	if (out_result)
		*out_result = res;
	if (want_feedback && VK_SUCCESS == res)
		NoteCreationFeedback(feedback);
	if (VK_SUCCESS != res)
	{
		r5_note_hard_failure("VK pipeline: vkCreateComputePipelines");
		static volatile LONG s_reported_compute_pso = 0;
		if (0 == ::InterlockedExchange(&s_reported_compute_pso, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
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
			auto it = m_cache.find(k);
			if (it == m_cache.end())
				continue;
			if (it->second.pipeline)
				m_retired_pipelines.push_back(it->second.pipeline);
			m_cache.erase(it);
		}
		m_keys_by_module.erase(idx);
	}

	//	The compute cache is keyed on the uid itself. The handle-tagged
	//	fallback ids never reach here (no record, so no uid to purge).
	auto cit = m_compute_cache.find(module_uid);
	if (cit != m_compute_cache.end())
	{
		if (cit->second.pipeline)
			m_retired_pipelines.push_back(cit->second.pipeline);
		m_compute_cache.erase(cit);
	}

	//	Every writer of the epoch holds m_guard, so the slot write and the bump
	//	are one step as far as BuildStillValid (also under m_guard) can tell.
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
	//	Entered BEFORE the module identity is read: a module destroy cannot take
	//	the build gate while this shared hold is live, so the module outlives
	//	the driver create below.
	BuildScope build_scope(m_build_gate);
	//	Epochs first, then the module identity: a purge landing between the two
	//	then shows as a later epoch (BuildStillValid), instead of slipping in
	//	after the uid was read and before the snapshot.
	const u64 purge_epoch0 = m_purge_epoch.load(std::memory_order_acquire);
	const u64 reset_epoch0 = m_reset_epoch.load(std::memory_order_acquire);
	//	A null or destroyed module has no identity to key on (uid 0). Nothing
	//	may build against it, so the caller gets the same null Entry as a
	//	backoff miss.
	const u64 cs_id = HWVK.ModuleUid(cs);
	if (0 == cs_id)
		return Entry();
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_compute_cache.find(cs_id);
		if (it != m_compute_cache.end())
		{
			hits.fetch_add(1, std::memory_order_relaxed);
			return it->second;
		}
		if (m_oom_retry_after_ms && ::GetTickCount64() < m_oom_retry_after_ms)
			return Entry();
	}
	//	Lock-free build ahead; build_scope (top of function) keeps the module
	//	alive through it.

	//	Same warm-start and same layout cache as GetGraphics - one
	//	one VkPipelineCache and one m_layouts table serve both stages.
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

	//	The module was purged (or the layout table cleared) while the build ran
	//	unlocked: publishing would resurrect a pipeline of a destroyed module,
	//	or an Entry pointing into a cleared layout table. It was never handed to
	//	anyone, so it can go now; the caller's memo sees the new epoch and asks
	//	again.
	if (!BuildStillValid(&cs_id, 1, purge_epoch0, reset_epoch0))
	{
		if (entry.pipeline)
			vkDestroyPipeline(HWVK.device, entry.pipeline, nullptr);
		return Entry();
	}

	//	Out of memory: hand back the null pipeline for this call only. Nothing is
	//	cached, so the next miss retries once the backoff has passed.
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
	//	Entered BEFORE ModuleUids and held through the driver create call (and
	//	through a wait for another thread's create of the same key), so no module
	//	the key names is destroyed under either
	//	(VUID-vkDestroyShaderModule-module-00697): a destroy that runs meanwhile
	//	cannot take the gate, so it stays queued; or it already dropped the
	//	record and the uid reads 0.
	BuildScope build_scope(m_build_gate);

	//	Epochs and module identities are read afresh on every pass: a pass ends
	//	in a return, in becoming the builder, or - after waiting for another
	//	thread's build of the same key - in running again against whatever that
	//	build left behind (its published entry, an OOM backoff, or nothing if it
	//	was discarded because a module of the key was purged).
	VK_PipelineKey key;
	u64 purge_epoch0, reset_epoch0;
	for (;;)
	{
		key = caller_key;
		//	Epochs first, then the module identities: a purge landing between the
		//	two then shows as a later epoch (BuildStillValid), instead of slipping
		//	in after the uids were read and before the snapshot.
		purge_epoch0 = m_purge_epoch.load(std::memory_order_acquire);
		reset_epoch0 = m_reset_epoch.load(std::memory_order_acquire);
		//	Stamp the monotonic module identities; the cache below is keyed on
		//	them, so a recycled VkShaderModule handle cannot reach a destroyed
		//	module's pipeline. One lock acquisition for all five, and only on a
		//	caller-memo miss (vkDraw.cpp) or prewarm - never once per draw.
		const VkShaderModule mods[5] = {key.vs, key.ps, key.gs, key.hs, key.ds};
		u64 ids[5];
		HWVK.ModuleUids(mods, ids, 5);
		key.vs_id = ids[0];
		key.ps_id = ids[1];
		key.gs_id = ids[2];
		key.hs_id = ids[3];
		key.ds_id = ids[4];
		//	A module that is present but has no identity was destroyed (or never
		//	made by CreateShaderModule). Its uid would be 0 and the pipeline would
		//	be keyed on nothing: refuse the build, as for a missing VS.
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
			return it->second;
		}

		if (m_oom_retry_after_ms && ::GetTickCount64() < m_oom_retry_after_ms)
			return Entry();	//	recent OOM, not memoised: see m_oom_retry_after_ms

		if (m_inflight.find(key) != m_inflight.end())
		{
			//	Another thread is compiling exactly this pipeline: wait for it
			//	rather than compile and destroy a second copy. The wait releases
			//	m_guard (m_guard is a plain critical section, so it goes through
			//	a lockable adapter) and the builder always wakes it, whatever it
			//	did with the result.
			struct GuardLock
			{
				xrCriticalSection& cs;
				void lock() { cs.Enter(); }
				void unlock() { cs.Leave(); }
			} lk{m_guard};
			m_inflight_cv.wait(lk, [&] { return m_inflight.find(key) == m_inflight.end(); });
			continue;
		}

		//	Counted here, under the same lock as the hit above and before the
		//	unlocked build below - see the member's own comment (vkPipeline.h).
		misses.fetch_add(1, std::memory_order_relaxed);
		m_inflight.insert(key);
		break;
	}
	//	This thread builds `key` (build_scope, top of function, is still live).
	//	From here every way out erases the key from m_inflight and wakes the
	//	waiters, under m_guard: see FlightEnd below.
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

	//	First-touch: seed from disk (or cold-create). Outside the lock above -
	//	LoadDiskCache takes it itself.
	if (VK_NULL_HANDLE == m_pipeline_cache.load())
		LoadDiskCache();

	//	GetLayoutEntry takes the same lock, so it runs outside the block above.
	//	The driver compile below also runs without m_guard: it can take
	//	milliseconds, and m_inflight already keeps a second thread from
	//	compiling the same key meanwhile.
	const LayoutEntry* le = GetLayoutEntry(info.ctable, info.stages);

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
	VkResult build_result = VK_SUCCESS;
	entry.pipeline = Build(key, info, entry.layout, &build_result);

	xrCriticalSectionGuard guard(m_guard);
	//	Declared after `guard`, so it runs first: the key leaves m_inflight in the
	//	same critical section that publishes (or discards) the result.
	FlightEnd flight_end{*this, key};

	//	A module the key names was purged (or the layout table cleared) while the
	//	build ran unlocked: publishing would resurrect a pipeline of a destroyed
	//	module, and PurgeModule has already run so nothing would ever retire it.
	//	It was never handed to anyone, so destroy it now; the caller's memo sees
	//	the new epoch and asks again.
	{
		const u64 ids[5] = {key.vs_id, key.ps_id, key.gs_id, key.hs_id, key.ds_id};
		if (!BuildStillValid(ids, 5, purge_epoch0, reset_epoch0))
		{
			if (entry.pipeline)
				vkDestroyPipeline(HWVK.device, entry.pipeline, nullptr);
			return Entry();
		}
	}

	//	Out of memory: hand back the null pipeline for this call only. Nothing is
	//	cached, so the next miss retries once the backoff has passed.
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

	CacheInsert(key, entry);
	return entry;
}

void VK_PipelineManager::Invalidate()
{
	//	Level unload and device reset both land here. The pipelines are about to
	//	go, but the VkPipelineCache outlives them and holds what the driver
	//	compiled this session: write it now rather than only at Destroy(), which
	//	a crash or kill never reaches.
	SaveDiskCache();

	//	Unique, before m_guard (the lock order at m_build_gate): a worker still
	//	inside GetGraphics/GetCompute would otherwise create a pipeline against a
	//	layout destroyed below. The prewarm joins its workers before returning, so
	//	this normally finds the gate free.
	std::unique_lock<std::shared_mutex> build_gate(m_build_gate);
	xrCriticalSectionGuard guard(m_guard);

	for (auto& kv : m_cache)
		if (kv.second.pipeline)
			vkDestroyPipeline(HWVK.device, kv.second.pipeline, nullptr);
	m_cache.clear();
	m_keys_by_module.clear();

	//	Pipelines of modules destroyed since the last Invalidate. Safe here for
	//	the same reason the live ones above are: level unload and device reset
	//	both run with the device idle.
	for (VkPipeline p : m_retired_pipelines)
		vkDestroyPipeline(HWVK.device, p, nullptr);
	m_retired_pipelines.clear();

	for (auto& kv : m_compute_cache)
		if (kv.second.pipeline)
			vkDestroyPipeline(HWVK.device, kv.second.pipeline, nullptr);
	m_compute_cache.clear();

	//	The Set-0 fallback pools were sized for layouts that are about to be
	//	destroyed (device idle here, same as every destroy above).
	FrameLoopVK.DestroySet0Pools();

	for (auto& kv : m_sig_layouts)
	{
		if (kv.second.pipeline_layout)
			vkDestroyPipelineLayout(HWVK.device, kv.second.pipeline_layout, nullptr);
		if (kv.second.set_layout)
			vkDestroyDescriptorSetLayout(HWVK.device, kv.second.set_layout, nullptr);
	}
	m_sig_layouts.clear();
	m_layouts.clear();

	//	After everything is gone, still under the lock: a memo that sees the new
	//	value re-enters GetGraphics, which waits on m_guard for this to finish.
	//	m_reset_epoch first: a build that straddled this call must see it the
	//	moment it can see the purge epoch move.
	m_reset_epoch.fetch_add(1, std::memory_order_release);
	{
		const u64 epoch = m_purge_epoch.load(std::memory_order_relaxed);
		m_recent_purges[epoch % k_recent_purges] = 0;
		m_purge_epoch.store(epoch + 1, std::memory_order_release);
	}
}

// ---------------------------------------------------------------------------
// Disk round-trip. Same directory as the SPIR-V cache; the two age together.
// The file is named after vendor / device / pipelineCacheUUID, so a second GPU
// or a driver update gets its own file instead of overwriting the other's, and
// the blob's own header is checked here before the driver sees it: not every
// driver rejects a foreign or truncated blob gracefully. A mismatch degrades
// to a cold start.
// ---------------------------------------------------------------------------
//	Latched when even the cold vkCreatePipelineCache failed: GetGraphics /
//	GetCompute call LoadDiskCache whenever m_pipeline_cache is null, so without
//	this every one of them - on every prewarm worker - would redo the file read
//	and both create attempts for a driver that keeps refusing. Builds then run
//	with VK_NULL_HANDLE, which vkCreate*Pipelines accepts. File-static rather
//	than a member because it is only ever read and written by this singleton's
//	LoadDiskCache/Destroy; Destroy clears it so a recreated device retries.
static std::atomic<bool> s_disk_cache_load_failed{false};
//	Serialises LoadDiskCache (file read + vkCreatePipelineCache) without holding
//	m_guard: the read of a multi-MB blob must not stall every GetGraphics /
//	GetCompute lookup. Concurrent first-touch callers queue here, and all but
//	the first find the cache created on re-check.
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

//	True when `blob` opens with a VkPipelineCacheHeaderVersionOne naming this
//	exact device and driver build. Layout per the Vulkan spec: headerSize,
//	headerVersion, vendorID, deviceID, pipelineCacheUUID[VK_UUID_SIZE].
static bool r5_pipeline_cache_header_ok(const xr_vector<u8>& blob)
{
	if (blob.size() < sizeof(VkPipelineCacheHeaderVersionOne))
		return false;
	VkPipelineCacheHeaderVersionOne h;
	memcpy(&h, blob.data(), sizeof(h));
	const VkPhysicalDeviceProperties& p = HWVK.physical_device_props;
	return h.headerSize >= sizeof(h) && h.headerSize <= blob.size()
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

	xr_vector<u8> blob;
	if (FILE* f = fopen(path, "rb"))
	{
		fseek(f, 0, SEEK_END);
		const long size = ftell(f);
		fseek(f, 0, SEEK_SET);
		if (size > 0)
		{
			blob.resize(size_t(size));
			if (1 != fread(blob.data(), size_t(size), 1, f))
				blob.clear();
		}
		fclose(f);
	}
	if (!blob.empty() && !r5_pipeline_cache_header_ok(blob))
	{
		if (RenderDebug::Enabled())
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK pipelines: ignoring %s (header does not match this device/driver)", path);
		blob.clear();
	}

	VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
	pcci.initialDataSize = blob.size();
	pcci.pInitialData = blob.empty() ? nullptr : blob.data();
	VkPipelineCache created = VK_NULL_HANDLE;
	if (VK_SUCCESS != vkCreatePipelineCache(HWVK.device, &pcci, nullptr, &created))
	{
		//	A corrupt blob can fail creation outright on some drivers; retry
		//	cold rather than running without a cache all session.
		pcci.initialDataSize = 0;
		pcci.pInitialData = nullptr;
		created = VK_NULL_HANDLE;
		vkCreatePipelineCache(HWVK.device, &pcci, nullptr, &created);
		m_pipeline_cache.store(created);
		if (VK_NULL_HANDLE == created)
		{
			s_disk_cache_load_failed.store(true, std::memory_order_relaxed);
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK pipelines: vkCreatePipelineCache failed even cold - building without a pipeline cache");
		}
	}
	else
	{
		m_pipeline_cache.store(created);
		if (!blob.empty() && RenderDebug::Enabled())
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK pipelines: warm cache, %u KB", u32(blob.size() / 1024));
	}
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
		//	Nothing new in the driver's cache since the last write.
		if (builds == m_saved_builds)
			return;
		builds_at_snapshot = builds;
	}

	//	The blob is read WITHOUT m_guard: vkGetPipelineCacheData serialises the
	//	whole cache and would otherwise stall every GetGraphics/GetCompute miss
	//	behind it. What keeps the handle alive instead is m_cache_rw - shared
	//	here, unique in Destroy() around vkDestroyPipelineCache - so the cache
	//	cannot be destroyed under the read. (Dropping m_guard alone would race
	//	Destroy: a use-after-free of the VkPipelineCache.)
	xr_vector<u8> blob;
	size_t size = 0;
	{
		std::shared_lock<std::shared_mutex> cache_guard(m_cache_rw);
		if (m_pipeline_cache.load() != cache)
			return;	//	destroyed (and possibly recreated) since the snapshot

		//	Builds on other threads keep growing the cache between the size query
		//	and the read, so the read can answer VK_INCOMPLETE with a truncated
		//	blob. A truncated blob must never reach the file: re-query and retry.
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

	//	Temp file plus atomic rename (also creates shaders_cache\vk\): the
	//	previous pipeline.cache survives a kill mid-write instead of being
	//	truncated. The driver validates the blob's own header on load.
	string_path path;
	r5_pipeline_cache_path(path);
	if (VK_ShaderCache::WriteFileAtomic(path, nullptr, 0, blob.data(), u32(blob.size()), true))
	{
		//	The count read BEFORE the blob: builds that landed during the read may
		//	or may not be in it, so they stay "unsaved" until the next call.
		xrCriticalSectionGuard guard(m_guard);
		m_saved_builds = builds_at_snapshot;
		if (RenderDebug::Enabled())
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK pipelines: cache saved, %u KB", u32(blob.size() / 1024));
	}
	else
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
		    "VK pipelines: could not write %s", path);
}

void VK_PipelineManager::Destroy()
{
	SaveDiskCache();
	Invalidate();

	//	A LoadDiskCache still running on a worker would otherwise publish its
	//	cache handle after the one destroyed below. Taken before m_cache_rw,
	//	the order LoadDiskCache itself uses.
	std::lock_guard<std::mutex> load_guard(s_disk_cache_load_mutex);

	//	Unique: waits out any SaveDiskCache still inside vkGetPipelineCacheData.
	//	Lock order is m_cache_rw, then m_guard; SaveDiskCache never holds m_guard
	//	while taking m_cache_rw, so the two cannot invert.
	std::unique_lock<std::shared_mutex> cache_guard(m_cache_rw);
	xrCriticalSectionGuard guard(m_guard);
	if (const VkPipelineCache cache = m_pipeline_cache.exchange(VK_NULL_HANDLE))
		vkDestroyPipelineCache(HWVK.device, cache, nullptr);
	s_disk_cache_load_failed.store(false, std::memory_order_relaxed);
}
