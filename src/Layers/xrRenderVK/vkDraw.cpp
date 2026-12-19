// vkDraw.cpp : draw submission - pipeline bind, descriptor writes, dynamic state.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkDraw.h"
//	The injected CResourceManager (VK_SetResourceManager) + FindTexture, for the name-driven
//	unbound-slot resolution below.
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "vkPipeline.h"
#include "vkState.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkConstantBuffer.h"
#include "vkSkinBones.h"
#include "vkSH_Texture.h" // MarkUsedThisFrame

//	Viewport depth range, [0,1] except while the HUD draws - see the note at
//	the viewport below. Written by CRender::rmNear/rmNormal.
float r5_vp_depth_min = 0.f;
float r5_vp_depth_max = 1.f;
// R5_VK_SHIFT_B: the b-register shift the descriptor set layout is built with.
#include "vkConstantTable.h"
#include "vkTexture.h"
#include "vkResidency.h"
#include "vkRenderTarget.h"
#include "vkLog.h"

VK_DrawStats DrawStatsVK;

static CResourceManager* s_resource_manager = nullptr;

void VK_SetResourceManager(CResourceManager* rm)
{
	s_resource_manager = rm;
}


// ---------------------------------------------------------------------------
// Per-command-buffer record memo.
//
// Consecutive draws are byte-identical in nearly everything PrepareDrawVK
// records - the same pipeline, the same fourteen dynamic states, the same
// vertex and index binding - and R5 is CPU-bound at level scale, so every one
// of those re-records is pure cost. This remembers what was last recorded and
// skips the command whenever the value it would set is identical.
//
// Two Vulkan rules make that safe. Dynamic state, the bound pipeline and the
// vertex/index bindings are command-buffer state: they persist until changed or
// until the buffer is reset. And a pipeline bind only clobbers dynamic state
// that the newly bound pipeline declares STATIC - every R5 pipeline is built
// from the single dynamic_states list in VK_PipelineManager::Build, so no bind
// can clobber any of it.
//
// The memo is dropped whenever the recording context changes: a different
// command buffer, or a different rendering scope. Scope changes do not strictly
// require it - that state survives vkCmdBeginRendering - but the cost is a few
// dozen full re-records a frame against thousands of draws, and taking it makes
// every scope switch self-invalidating: u_setrt, the frame loop, and
// r5_rendertarget.cpp's own End+SetFrameTarget pair around the PDA screen all
// bump VK_RenderScope::Generation without knowing this memo exists. Command
// buffer begin is covered twice over: by the handle compare, and by
// VK_FrameLoop::BeginFrame opening the swapchain scope immediately after
// vkBeginCommandBuffer.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// The descriptor set is the one per-draw cost the memo above does not touch:
// the write list is rebuilt and pushed per draw, the structural difference
// against D3D11 (which binds a constant buffer once and leaves it bound).
// Within a state-sorted run of static draws that list is identical draw after
// draw: the run hoists set_Textures/apply_lmaterial, the static arm of
// r_dsgraph_render_graph does not call set_xform_world/apply_object per item,
// and Fvisual::Render only does set_Geometry + Render, so no constant is
// written between draws, the upload gate below does not fire and the ring
// offset does not move.
//
// Two layers. VK_DrawStateCache::DescriptorDelta below compares the assembled
// list BY VALUE against what the last push recorded into THIS command buffer
// (pBufferInfo/pImageInfo name storage rebuilt every assembly, so those
// pointers compare equal while naming different contents) and skips the push
// when they agree, or pushes only the leading uniform-buffer writes when
// nothing else changed. VK_DescAssemblyCache (just
// above PrepareDrawVK) sits in FRONT of that and skips the ASSEMBLY itself
// (the two walks that build the list, with their texture-view/sampler
// resolution and constant-ring upload decisions) when a per-entry fingerprint
// proves none of the shader's declared inputs changed since the cached list
// was built (see that struct's comment for the exhaustive list). A clean
// assembly still owes the constant shadows their upload bookkeeping exactly
// once; it gets that from whichever draw last rebuilt the list. See
// PrepareDrawVK's clean-check for why that is sound.
// ---------------------------------------------------------------------------

//	Storage for one draw's writes: R5_MaxDescriptorWrites (vkPipeline.h), 64
//	slots for at most maxPushDescriptors (32 on the desktop vendors) actual
//	writes on the push path; see the note at the assembly site.

//	The four values vkCmdSetStencilOp takes, as one unit: one command records
//	them, so one comparison decides whether to record them.
struct VK_StencilOps
{
	VkStencilOp fail, pass, zfail;
	VkCompareOp func;
};

//	The blend constants (r5_set_blend_constants, vkDraw.h). A struct rather than float[4] so the
//	state cache's ChangedBytes can assign it. The stamp is the engine frame the value was set in;
//	a stale stamp reads as zeros, which is this slot's frame-begin reset: no per-frame hook in
//	this file runs unconditionally, and resetting with the
//	draw cache would wipe a live value when a frame splits its command buffer), and the stamp needs
//	none.
struct VK_BlendConstants
{
	float v[4];
};
static VK_BlendConstants s_blend_constants = {{0.0f, 0.0f, 0.0f, 0.0f}};
static u32 s_blend_constants_frame = 0;

void r5_set_blend_constants(const float rgba[4])
{
	memcpy(s_blend_constants.v, rgba, sizeof(s_blend_constants.v));
	s_blend_constants_frame = Device.dwFrame;
}

void r5_blend_constants_reset()
{
	memset(s_blend_constants.v, 0, sizeof(s_blend_constants.v));
	s_blend_constants_frame = Device.dwFrame;
}

static VK_BlendConstants r5_blend_constants_current()
{
	static const VK_BlendConstants zero = {{0.0f, 0.0f, 0.0f, 0.0f}};
	return s_blend_constants_frame == Device.dwFrame ? s_blend_constants : zero;
}

struct VK_DrawStateCache
{
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	//	FrameLoopVK.record_serial of the recording the slots below describe. The handle alone
	//	cannot tell recordings apart: BeginFrame resets and re-begins the slot's buffer every
	//	round, and a frame loop rebuilt by a device reset allocates new buffers that may reuse a
	//	freed handle - an equal handle with a stale `primed` skips every vkCmdSet* on a command
	//	buffer that holds none (VUID-vkCmdDraw-None-07831 and friends).
	u64 record_serial = 0;
	u32 scope_generation = 0;
	//	PipelineManagerVK.PurgeEpoch() as last seen by this memo. A change means
	//	a module was destroyed/replaced or the pipelines were dropped, so the
	//	key/entry/pipeline/descriptor memos below describe objects that may be
	//	gone - and a recycled module or pipeline handle would still compare
	//	equal. Checked per draw, independent of the scope/cmd reset.
	u64 purge_epoch = 0;
	//	FALSE until a draw has recorded the whole dynamic-state block into this
	//	command buffer. The value slots below mean nothing until then - the
	//	command buffer's real state is simply unknown - so nothing may be
	//	skipped on the strength of them. The handle slots need no such flag:
	//	VK_NULL_HANDLE never matches anything a draw binds.
	BOOL primed = FALSE;
	//	Same contract for the four stencil value slots, which are only recorded
	//	while the stencil test is on: `primed` can already be TRUE (an earlier
	//	draw had the test off) while this command buffer has never been handed a
	//	stencil op/mask/reference, and the slots then hold a previous command
	//	buffer's values.
	BOOL stencil_primed = FALSE;

	//	Pipeline lookup memo. VK_PipelineKey is memcmp-comparable by
	//	construction, so an unchanged key skips the FNV hash over its ~100
	//	bytes, the manager's lock and the map probe, not just the bind.
	VK_PipelineKey key;
	VK_PipelineManager::Entry entry;
	BOOL key_valid = FALSE;

	VkPipeline pipeline = VK_NULL_HANDLE;
	VkViewport vp{};
	VkRect2D scissor{};
	VkCullModeFlags cull = 0;
	VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
	VkCompareOp depth_op = VK_COMPARE_OP_NEVER;
	VkBool32 stencil_test = VK_FALSE;
	VK_StencilOps stencil_ops{};
	u32 stencil_mask = 0, stencil_writemask = 0, stencil_ref = 0;
	VK_BlendConstants blend_const = {{0.0f, 0.0f, 0.0f, 0.0f}};

	VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE;
	VkDeviceSize vb_offset = 0, ib_offset = 0;

	//	The write list the last push recorded into this command buffer, by value.
	//	FALSE means the buffer's per-draw set contents are unknown and nothing may be
	//	skipped on the strength of the slots below - same contract as `primed`.
	BOOL desc_valid = FALSE;
	VkPipelineLayout desc_layout = VK_NULL_HANDLE;
	u32 desc_count = 0;
	//	How many of the leading writes are uniform-buffer writes (assemble() walks
	//	the cbuffers before anything else). Part of the shape: a partial push is
	//	only taken when it names the same leading run it recorded.
	u32 desc_buffer_count = 0;
	u32 desc_binding[R5_MaxDescriptorWrites];
	VkDescriptorType desc_type[R5_MaxDescriptorWrites];
	VkDescriptorBufferInfo desc_buffer[R5_MaxDescriptorWrites];
	VkDescriptorImageInfo desc_image[R5_MaxDescriptorWrites];
	VkBufferView desc_texel[R5_MaxDescriptorWrites]; // the one view of a texel-buffer write

	//	Set 0 (the canonical samplers, SamplerCacheVK.CanonSet()) as this command
	//	buffer last bound it, or VK_NULL_HANDLE when unknown. The set layout is
	//	the same VkDescriptorSetLayout in every graphics pipeline layout and
	//	set 0 is the lowest set, so a bind of it is never disturbed by a pipeline
	//	bind or by a push/bind of set 1 through any graphics layout (Vulkan's
	//	descriptor-set binding rule only disturbs HIGHER sets). One bind per
	//	command buffer therefore suffices; the handle changes when a console
	//	aniso/bias change rebuilds the set. Reset() and the PurgeEpoch
	//	reset in PrepareDrawVK clear it, like desc_valid.
	VkDescriptorSet canon_set = VK_NULL_HANDLE;

	//	Full re-arm: a new command buffer. Only the handles need clearing; `primed`
	//	covers every value slot at once. A scope switch on the SAME command
	//	buffer does NOT come here - vkCmdEndRendering/
	//	vkCmdBeginRendering leave pipeline, dynamic state, vertex/index and push
	//	descriptor bindings alone, so only scope_generation moves.
	void Reset(VkCommandBuffer c, u32 generation, u64 serial)
	{
		cmd = c;
		record_serial = serial;
		scope_generation = generation;
		primed = FALSE;
		stencil_primed = FALSE;
		key_valid = FALSE;
		entry = VK_PipelineManager::Entry();
		pipeline = VK_NULL_HANDLE;
		vb = ib = VK_NULL_HANDLE;
		vb_offset = ib_offset = 0;
		desc_valid = FALSE;
		canon_set = VK_NULL_HANDLE;
	}

	//	What a draw has to record so set 1 holds the list `w` (n writes, the first
	//	`buffers` of them uniform-buffer writes).
	//	  None    - this command buffer's set 1 already holds exactly this list.
	//	  Buffers - it holds this list except for the leading uniform-buffer
	//	            values; pushing just those writes completes it, because a push
	//	            descriptor set is updated incrementally and the writes after
	//	            them are still in place. This is the per-object constant change
	//	            (a new ring offset) with every texture and sampler unchanged.
	//	  All     - anything else.
	//	The layout is part of the identity because a push descriptor set is
	//	invalidated by binding a pipeline whose layout is not compatible with the
	//	one it was pushed with. PrepareDrawVK drops the memo on a pipeline bind
	//	whose VkPipelineLayout handle differs from desc_layout and keeps it when
	//	the handle is the same: layouts are deduplicated by binding signature, so
	//	one handle means identically defined set layouts, i.e. compatible. See
	//	the pipeline-bind site.
	enum DescPush { DescPush_None, DescPush_Buffers, DescPush_All };

	DescPush DescriptorDelta(VkPipelineLayout layout, const VkWriteDescriptorSet* w, u32 n, u32 buffers) const
	{
		if (!desc_valid || desc_layout != layout || desc_count != n || desc_buffer_count != buffers)
			return DescPush_All;
		for (u32 i = buffers; i < n; ++i)
			if (!SameShape(i, w[i]) || !SamePayload(i, w[i]))
				return DescPush_All;
		BOOL buffers_differ = FALSE;
		for (u32 i = 0; i < buffers; ++i)
		{
			//	The partial push writes the new list's own bindings, so they must be
			//	the ones the memo holds; only their values may move.
			if (!SameShape(i, w[i]))
				return DescPush_All;
			if (!SamePayload(i, w[i]))
				buffers_differ = TRUE;
		}
		return buffers_differ ? DescPush_Buffers : DescPush_None;
	}

	//	Called only where the push is actually issued, so the memo always names
	//	what the command buffer holds - a draw that returns early (no pipeline,
	//	ring full) leaves it describing the last real push, which is still true.
	void DescriptorsRecorded(VkPipelineLayout layout, const VkWriteDescriptorSet* w, u32 n, u32 buffers)
	{
		desc_layout = layout;
		desc_count = n;
		desc_buffer_count = buffers;
		for (u32 i = 0; i < n; ++i)
			RecordWrite(i, w[i]);
		desc_valid = TRUE;
	}

	//	The partial push of DescPush_Buffers: only the leading writes changed
	//	under the layout and shape already recorded.
	void BuffersRecorded(const VkWriteDescriptorSet* w, u32 buffers)
	{
		for (u32 i = 0; i < buffers; ++i)
			RecordWrite(i, w[i]);
	}

	//	Binding and type first: they decide which of the payload arrays is the
	//	live one, so a type change must be seen before any payload is read.
	BOOL SameShape(u32 i, const VkWriteDescriptorSet& w) const
	{
		return desc_binding[i] == w.dstBinding && desc_type[i] == w.descriptorType;
	}

	BOOL SamePayload(u32 i, const VkWriteDescriptorSet& w) const
	{
		if (w.pBufferInfo)
		{
			const VkDescriptorBufferInfo& b = *w.pBufferInfo;
			return desc_buffer[i].buffer == b.buffer && desc_buffer[i].offset == b.offset &&
			       desc_buffer[i].range == b.range;
		}
		if (w.pImageInfo)
		{
			const VkDescriptorImageInfo& m = *w.pImageInfo;
			return desc_image[i].sampler == m.sampler && desc_image[i].imageView == m.imageView &&
			       desc_image[i].imageLayout == m.imageLayout;
		}
		if (w.pTexelBufferView)
			return desc_texel[i] == *w.pTexelBufferView;
		//	Neither payload: a write shape this compare does not model.
		//	Record it rather than guess.
		return FALSE;
	}

	void RecordWrite(u32 i, const VkWriteDescriptorSet& w)
	{
		desc_binding[i] = w.dstBinding;
		desc_type[i] = w.descriptorType;
		if (w.pBufferInfo)
			desc_buffer[i] = *w.pBufferInfo;
		else if (w.pImageInfo)
			desc_image[i] = *w.pImageInfo;
		else if (w.pTexelBufferView)
			desc_texel[i] = *w.pTexelBufferView;
	}

	//	TRUE when the command must be recorded - the value differs from the one
	//	recorded last, or nothing has been recorded into this buffer yet.
	template <class T>
	BOOL Changed(T& slot, const T& value)
	{
		return Changed(slot, value, primed);
	}

	//	`armed` is the flag that vouches for this slot: `primed` for the
	//	always-recorded states, `stencil_primed` for the stencil values.
	template <class T>
	BOOL Changed(T& slot, const T& value, BOOL armed)
	{
		if (armed && slot == value)
			return FALSE;
		slot = value;
		return TRUE;
	}

	//	Same, for the C structs Vulkan gives no operator== : all of them are
	//	trivially copyable and padding-free (VkViewport is six floats, VkRect2D
	//	four int32, VK_StencilOps four enums), so a byte compare is the whole
	//	comparison. Floats compare bitwise on purpose - each draw recomputes
	//	them from the same inputs, so equal inputs give identical bits.
	template <class T>
	BOOL ChangedBytes(T& slot, const T& value)
	{
		return ChangedBytes(slot, value, primed);
	}

	template <class T>
	BOOL ChangedBytes(T& slot, const T& value, BOOL armed)
	{
		if (armed && 0 == memcmp(&slot, &value, sizeof(T)))
			return FALSE;
		slot = value;
		return TRUE;
	}
};

static VK_DrawStateCache s_draw_cache;

void vk_draw_state_invalidate()
{
	//	No live command buffer is VK_NULL_HANDLE, so the next draw takes the cmd_changed path in PrepareDrawVK.
	s_draw_cache.cmd = VK_NULL_HANDLE;
}

// ---------------------------------------------------------------------------
// CTexture's resolved-view cache (SH_Texture.h m_vk_view*), as used by the
// descriptor walk. A view type satisfies a slot's declared dim the way
// TexturesVK.ViewFor does: 2D takes whatever the record carries (2D or
// 2D_ARRAY here - cube/3D never match a 2D slot and so are never cached,
// leaving that rare case on the unchanged slow path), cube and 3D need their
// own type.
// ---------------------------------------------------------------------------
// Fills `w` (and `info`, for a non-texel type) with a write of HWVK's 16-byte
// zeroed dummy for one buffer resource the draw/dispatch paths have no binder
// for. False when the dummy (or the view that type needs) failed to create.
// pTexelBufferView names the HWVK member, whose address is stable.
static bool r5_write_dummy_buffer(const VK_BufferBind& bb, VkDescriptorBufferInfo& info, VkWriteDescriptorSet& w)
{
	w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstBinding = bb.binding;
	w.descriptorCount = 1;
	w.descriptorType = bb.type;
	switch (bb.type)
	{
	case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
	case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
	{
		//	The view's format numeric type must match the shader's Sampled Type
		//	(bb.elem, from reflection): one float view for Buffer<float*>, an
		//	R32_UINT view for Buffer<uint*>, an R32_SINT one for Buffer<int*>.
		//	The same view serves the uniform and the storage descriptor type -
		//	the buffer carries both usages.
		const VkBufferView* view;
		switch (bb.elem)
		{
		case R5_VK_ELEM_UINT: view = &HWVK.dummy_texel_view_uint; break;
		case R5_VK_ELEM_SINT: view = &HWVK.dummy_texel_view_sint; break;
		default:
			view = (VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER == bb.type) ? &HWVK.dummy_texel_view_uniform
			                                                              : &HWVK.dummy_texel_view_storage;
			break;
		}
		w.pTexelBufferView = view;
		return VK_NULL_HANDLE != *view;
	}
	default:
		info = {HWVK.dummy_buffer, 0, VK_WHOLE_SIZE};
		w.pBufferInfo = &info;
		return VK_NULL_HANDLE != HWVK.dummy_buffer;
	}
}

// ---------------------------------------------------------------------------
// Live texel buffers. The shader bus (r5_bus_buffers.cpp, xrRenderPC_R5, which
// this layer cannot include) registers a resolver; the draw and dispatch paths
// ask it for the VkBufferView behind each Buffer<T> / RWBuffer<T> binding
// before falling back to HWVK's dummy view. The answer is a function of the
// bound alias CTexture's name, the declaring name and the binding's shape, so
// the resolver owns every naming rule ($user$busbuf_<id>, $user$busbufu_<id>,
// bus_<id>).
// ---------------------------------------------------------------------------
static VK_TexelBufferResolver s_texel_resolver = nullptr;

void vk_set_texel_buffer_resolver(VK_TexelBufferResolver fn)
{
	s_texel_resolver = fn;
}

// TRUE with `out` filled when the resolver has a live view for this binding.
// `bound` is the CTexture the blender recorded at the binding's slot (null for
// none); a name-only lookup still runs when it is null.
static bool r5_resolve_texel_bind(const VK_BufferBind& bb, const CTexture* bound, VK_TexelBufferBinding& out)
{
	out = VK_TexelBufferBinding();
	if (!s_texel_resolver ||
	    (VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER != bb.type && VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER != bb.type))
		return false;
	if (!s_texel_resolver(bound ? bound->cName.c_str() : nullptr, bb.name.c_str(), bb.type, bb.elem,
	                      bb.components, out) ||
	    VK_NULL_HANDLE == out.view)
	{
		out = VK_TexelBufferBinding();
		return false;
	}
	return true;
}

// TRUE for a binding the shader bus owns: the lane alias the blender bound
// ($user$busbuf_<id> / $user$busbufu_<id>) or the declaring name bus_<id>, the
// two spellings the resolver (r5_bus_buffers.cpp bus_buffer_resolve) accepts.
// Such a binding that resolves to nothing is an empty lane, not a missing binder.
static bool r5_is_bus_buffer_bind(const VK_BufferBind& bb, const CTexture* bound)
{
	return (bound && 0 == strncmp(bound->cName.c_str(), "$user$busbuf", 12)) ||
	       0 == strncmp(bb.name.c_str(), "bus_", 4);
}

// Fills `w` for one buffer bind with the live view when the resolver has one
// (the view is copied into `view_slot`, whose address the write names), else
// with the dummy. `live` carries the fingerprint (zero for the dummy).
static bool r5_write_buffer_bind(const VK_BufferBind& bb, const CTexture* bound, VkDescriptorBufferInfo& info,
                                 VkBufferView& view_slot, VkWriteDescriptorSet& w, VK_TexelBufferBinding& live)
{
	if (r5_resolve_texel_bind(bb, bound, live))
	{
		w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
		w.dstBinding = bb.binding;
		w.descriptorCount = 1;
		w.descriptorType = bb.type;
		view_slot = live.view;
		w.pTexelBufferView = &view_slot;
		return true;
	}
	return r5_write_dummy_buffer(bb, info, w);
}

// ---------------------------------------------------------------------------
// StructuredBuffer SRVs (vk_bind_structured_srv, vkDraw.h).
// ---------------------------------------------------------------------------
static struct
{
	u32 index = 0;
	VkDescriptorBufferInfo info = {VK_NULL_HANDLE, 0, 0};
} s_structured_srv;

void vk_bind_structured_srv(u32 resource_index, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range)
{
	s_structured_srv.index = resource_index;
	s_structured_srv.info = {buffer, offset, range};
}

void vk_unbind_structured_srv()
{
	s_structured_srv.info.buffer = VK_NULL_HANDLE;
}

static bool r5_is_structured_srv(const VK_BufferBind& bb)
{
	return !bb.uav && VK_DESCRIPTOR_TYPE_STORAGE_BUFFER == bb.type;
}

// The slice bound for this structured buffer, or null when it reads the dummy.
static const VkDescriptorBufferInfo* r5_structured_srv_slice(const VK_BufferBind& bb)
{
	return (VK_NULL_HANDLE != s_structured_srv.info.buffer && s_structured_srv.index == bb.index)
		? &s_structured_srv.info : nullptr;
}

static bool r5_view_type_fits_dim(u32 view_type, u16 dim)
{
	switch (dim)
	{
	case R_constant::VK_DIM_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE == view_type;
	case R_constant::VK_DIM_3D: return VK_IMAGE_VIEW_TYPE_3D == view_type;
	default: return VK_IMAGE_VIEW_TYPE_2D == view_type || VK_IMAGE_VIEW_TYPE_2D_ARRAY == view_type;
	}
}

//	Fast-hit count: paces the -dxdebug view-cache audit (every 16th hit).
static u32 s_view_cache_hits = 0;

// ---------------------------------------------------------------------------
// Descriptor ASSEMBLY cache. VK_DrawStateCache above elides the PUSH when an
// assembled list matches what is already recorded into this command buffer,
// but only after rebuilding the list to know that. This cache sits in FRONT of
// that: it remembers the list the last walk built (PrepareDrawVK's constants
// block, then its textures-and-samplers block) and, when every input the walk
// reads is proven unchanged, hands it back without re-running either walk
// (skipping the constant-ring upload decision, texture-view/sampler resolution
// and struct building, not merely the push).
//
// Correctness argument: these are every input the two walks (the `assemble`
// lambda in PrepareDrawVK) read. Nothing may claim "unchanged" without
// re-checking each of them on every draw:
//   1. ctable->m_VKBlocks - which cbuffer slots the bound shader declares. A
//      pure function of the ctable pointer: CBackend::set_Constants
//      (vkR_Backend_Runtime.h) early-returns when the same ctable rebinds, so
//      this list and each block's ActiveSize() (dep. 2) cannot change while
//      `ctable` holds the same pointer.
//   2. m_aStageConstants[bt][index] .Changed()/.RingFrame()/.RingSize()/
//      .ActiveSize()/.RingBuffer()/.RingOffset() - CBackend's active pointer
//      for one declared cbuffer slot, reseated by set_Constants onto the
//      bound table's OWN vk_block_record::shadow (r_constants.h), never shared
//      with another table. Dependency 1 proves the pointer cannot move while
//      `ctable` is unchanged, so the clean-check re-tests the shadow's own
//      Changed()/RingFrame()/RingSize() triple (a redraw of the same shader
//      can have re-set a constant, or lost its ring slice to a new frame) and
//      also compares the live (buffer, offset, size) against the cached
//      VkDescriptorBufferInfo byte for byte.
//   3. pso.samplers (*VK_SamplerBind) - which texture/sampler slots the shader
//      declares and their (stage, slot, type) triples. A pure function of the
//      ctable, resolved once in VK_PipelineManager and handed back by pointer;
//      part of the cache key (way.samplers == pso.samplers).
//   4. textures_ps/vs/gs/hs/ds/cs[slot] - the CTexture* each SAMPLED_IMAGE
//      binding resolves to. Written by CBackend::set_Texture (real changes
//      only) and zeroed by CBackend::Invalidate (OnFrameBegin/OnFrameEnd), all
//      in shared backend code this cache cannot hook, so it RE-READS the live
//      slot every draw through the walk's own find_texture lookup and compares
//      it with the value the entry was built from: a fingerprint, not a
//      notified generation, so there is nothing to miss.
//   5. CTexture::surface_get_for_bind() - the slot's VkImage, re-read every
//      draw even when the CTexture* (4) is unchanged, so a texture mutated in
//      place (stream/resize keeping the same object) still invalidates the
//      entry. The handle alone is not enough: the allocator may hand a
//      recreated target its predecessor's VkImage value, so the entry also
//      keeps the texture's vk_view_token(), which every pSurface write
//      (surface_set, hence every render-target recreate) moves.
//   6. state->samplers[stage][slot] - the VkSampler each SAMPLER binding
//      resolves to (state == CBackend::state cast to vkState*). Not re-read:
//      `state` is part of the cache key (way.state_uid == draw_state->uid), and a
//      vkState's sampler array is filled once by InitSamplers and rewritten
//      only by VK_RefreshStateSamplers (vkState.cpp), which
//      r5_sync_sampler_generation runs on an r__tf_aniso/r__tf_mipbias change
//      and which invalidates this whole cache via sampler_generation. An
//      unchanged pointer plus generation proves an unchanged handle.
//   7. pso.layout - the descriptor set layout the writes are pushed against;
//      part of the cache key with ctable and samplers (both imply it, as
//      GetLayout builds all three from the same ctable). The rule that a
//      pipeline bind drops the push memo is VK_DrawStateCache::desc_valid
//      above; this cache only has to agree with it.
//   8. The two name-driven fallbacks (s_resource_manager->FindTexture and the
//      s_tonemap hack) - find_texture returning null falls back to
//      FindTexture(s.name) / "$user$tonemap", which consult the resource
//      manager's registry. A texture can register under a watched name between
//      two draws while the CBackend slot stays null, so the registry carries a
//      generation (CResourceManager::TextureRegistryGen, bumped under
//      creationGuard on every insert and erase). An entry that took this path
//      is marked `name_fallback` with the generation read BEFORE its lookup;
//      the cached result (a texture or null) stays valid only while the slot
//      is still null, the generation is unchanged and the resolved texture's
//      surface is unchanged.
//
// Not a dependency: dynamic state (VK_DrawStateCache's own slots), vertex/index
// buffer bindings and the pipeline HANDLE itself; none feed a
// VkWriteDescriptorSet.
//
// PER-PART VALIDITY: every fingerprint above is still re-checked, but a MISS
// invalidates only its own half of the list. Ring offsets (dep. 2) move on
// most draws (the constant ring restarts every frame), so one flag covering
// both halves would cap the cache at the push-elision rate. The halves
// validate independently:
//   - A buffer entry (dep. 2) is refreshed from its live shadow every draw and
//     never fingerprint-compared against a cached value, so it cannot itself
//     force a rebuild. This yields the exact bytes a full assemble() would:
//     the write's pBufferInfo already points at the entry's slot in the
//     persistent `buffers` array, so overwriting that slot (buffer/offset/
//     range read fresh through assemble()'s own upload-or-not branch) equals
//     rebuilding from nothing. Only a BINDING (shadow pointer, dstBinding,
//     descriptorType) is cached, and dep. 1 proves it cannot change while
//     `same_shader` holds.
//   - An image/sampler entry (deps 3-8) is validated in full. On a
//     `same_shader` draw a miss (texture identity, surface, stale
//     name-fallback) re-resolves ONLY the missed SAMPLED_IMAGE entries in
//     place (assemble()'s PARTIAL MODE: the same per-entry code as a full
//     walk, so the view lookup and dim check are unchanged, MarkUsedThisFrame
//     still fires and dc.writes[i].pImageInfo keeps pointing at dc.images[i]).
//     A shader change, or a partial walk that does not land on the cached
//     entry count, falls back to a full assemble().
//
// dxdebug VERIFICATION MODE, SAMPLED: a draw that avoided a full assemble()
// may re-run the real walk into scratch storage and memcmp it against the list
// about to be reused. Doing that on every such draw would cost what the cache
// saves, so it is sampled at 1-in-64 (R5_DescAuditSampleMask); a systematic
// fingerprint miss still surfaces within seconds. Compare-only: it changes no
// CBackend or GPU state. No `STALE` line across a capture is this cache's
// evidence that deps 1-8 are the complete list; one means they are not, and
// that draw is wrong for as long as the bad entry survives.
//
// WAYS. What is cached is the HOST-SIDE write list (the VkWriteDescriptorSet
// array plus the buffer/image infos it points into), not a VkDescriptorSet: a
// shader of <= maxPushDescriptors bindings is pushed (vkCmdPushDescriptorSet
// copies the writes at record time), and a Set-0 fallback layout (pso.set0)
// takes a FRESH set from FrameLoopVK.AllocSet0 on every push-memo miss and
// rewrites dstSet in the list in place. So no cached object outlives a frame
// slot's descriptor pool or is read by the GPU while rewritten.
// A single slot thrashes when draw order alternates between a few shaders
// (A B A B ...), so the cache is R5_DescWays self-contained ways (s_desc_ways),
// true-LRU, each exactly the single-slot structure (own arrays, own
// pBufferInfo/pImageInfo targets, so switching ways moves no data). A key hit
// on the most recently used way behaves as the single slot did. A key hit on
// another way (a "restore") runs the same per-entry validation on that way's
// list, so deps 2/4/5/8 are re-read live; three more guards cover what a
// longer-dormant list could miss:
//   - Pointer/handle recycling: entries hold CBackend shadow pointers into the
//     ctable, so the key names the ctable and the state by identity
//     (R_constant_table::vk_uid, vkState::uid), not by address: those are
//     never reused, and the ctable's moves again whenever its blocks are
//     rebuilt, so a freed object's address coming back, or a table cleared and
//     filled again in place, can never match an older list. The key also holds
//     the samplers list pointer and a VkPipelineLayout.
//     PipelineManagerVK.PurgeEpoch() moves when a module is retired
//     or the layout table is cleared (level unload, which destroys the
//     pipeline layouts and textures); every way is dropped when it
//     moves. A way unused for more than R5_DescWayMaxAgeFrames frames is also
//     dropped, bounding how long a recycled texture/view handle could be
//     compared against an old list.
//   - Dep. 6 on a restore: the VkSampler of every SAMPLER entry is re-read
//     from the live state (a handful of array reads, restores only) instead of
//     trusting pointer identity of `state` across draws that touched other
//     states in between.
//   - The audit samples restores at 1-in-8 (on top of the ordinary 1-in-64); a
//     restore whose audit disagrees is logged as an error
//     (the `VK desc cache: STALE list` line).
// Ring offsets are never cached (refreshed every draw).
// ---------------------------------------------------------------------------
//	Way headers, split out of VK_DescAssemblyCache. A lookup probes every way's
//	key, LRU stamp and age; with those inside the multi-KB payload each probe
//	landed on another cache line. Here they are one contiguous array under 1 KB,
//	so a full probe touches a few lines. Index k describes s_desc_ways[k]; the two
//	are always used together.
struct VK_DescWayHeader
{
	//	Cache key: which shader (and pipeline layout) the list below was
	//	built for. A miss on any of the four is a different shader by
	//	construction, and the list is rebuilt from nothing. The table and the
	//	state are named by identity, 0 for none; see "Pointer/handle recycling"
	//	above.
	u64 ctable_uid = 0;
	const xr_vector<VK_SamplerBind>* samplers = nullptr;
	u64 state_uid = 0;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	//	s_sampler_sweep_gen at build time. A sampler entry is never re-read
	//	(dependency 6), so a sweep that rewrote state->samplers in place has to
	//	invalidate the whole list instead.
	u32 sampler_generation = 0;
	//	FALSE until the first successful assembly - same "nothing may be
	//	trusted yet" contract VK_DrawStateCache::primed/desc_valid use.
	BOOL valid = FALSE;
	//	LRU stamp (s_desc_hdr): written when this way stops being the most
	//	recently used one.
	u64 stamp = 0;
	//	Age: the frame this way last served a draw.
	u32 last_frame = 0;
};

//	Field-wise VkDescriptorImageInfo compare (the struct has 4 padding bytes).
static inline bool r5_image_info_equal(const VkDescriptorImageInfo& a, const VkDescriptorImageInfo& b)
{
	return a.imageView == b.imageView && a.sampler == b.sampler && a.imageLayout == b.imageLayout;
}

struct VK_DescAssemblyCache
{
	//	The list itself: storage the cached VkWriteDescriptorSet entries'
	//	pBufferInfo/pImageInfo point into. It has to outlive the draw that
	//	built it, since a later clean draw reuses it untouched.
	u32 write_count = 0;
	VkDescriptorBufferInfo buffers[R5_MaxDescriptorWrites];
	VkDescriptorImageInfo images[R5_MaxDescriptorWrites];
	//	Storage for the VkBufferView a live texel-buffer write names
	//	(pTexelBufferView == &views[i]); set once with the entry, like images.
	VkBufferView views[R5_MaxDescriptorWrites];
	VkWriteDescriptorSet writes[R5_MaxDescriptorWrites];

	//	One fingerprint per entry in writes[0..write_count), same order,
	//	naming exactly the live inputs that produced it - dependencies 2 and
	//	4/5/6/8 above. Re-checked in full every draw before an image/sampler
	//	entry is trusted, or refreshed unconditionally for a buffer entry;
	//	see PrepareDrawVK's per-part validity block.
	struct Entry
	{
		BOOL is_buffer = FALSE;
		//	--- constant-buffer entry (dependency 2) ---
		//	Stable for as long as `ctable` (the cache key) is cached: this IS
		//	the currently bound table's own vk_block_record::shadow address
		//	(r_constants.h), which does not move while that table stays
		//	alive and bound - m_VKBlocks is only ever appended to during
		//	parse_vk/merge, both long finished by the time a table is handed
		//	to set_Constants for drawing.
		VK_ConstantBufferShadow* shadow = nullptr;
		//	--- texture/sampler entry (dependencies 3/4/5/6/8) ---
		u8 stage = 0;
		u8 slot = 0;
		VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
		CTexture* texture = nullptr;      // raw find_texture() result at build time; SAMPLED_IMAGE only
		VkImage surface = VK_NULL_HANDLE; // resolved from `texture` at build time; SAMPLED_IMAGE only
		//	CTexture::vk_view_token() as of this entry's build, read BEFORE the surface
		//	(texture non-null only). A recycled VkImage value cannot hide a surface write:
		//	every one moves the token. The token this entry's own view-cache fill produces
		//	is folded in at build time (assemble), so only a later write mismatches.
		u32 view_token = 0;
		BOOL name_fallback = FALSE;       // dependency 8 fired for this entry (slot was null at build; see below)
		//	s_resource_manager->TextureRegistryGen() read BEFORE the name lookup that
		//	produced `texture`/`surface` (only meaningful when name_fallback). The
		//	fallback result stays valid while the CBackend slot is still null AND the
		//	registry generation still matches this AND the resolved texture's surface
		//	is unchanged. A null `texture` is a cached "no such registered texture".
		u64 name_fallback_reg_gen = 0;
		//	--- texel-buffer SRV entry (dependency 9) ---
		//	The VK_BufferBind of a graphics Buffer<T> binding (null for every
		//	other entry), with the view and creation token the resolver answered
		//	at build time. A buffer's create, resize and recreate each move the
		//	token (a recycled VkBufferView handle compares equal otherwise), so
		//	the clean-check re-resolves and compares both every draw; (stage,
		//	slot) above name the CBackend slot whose alias CTexture it reads.
		//	Also set for a StructuredBuffer SRV, which carries no token: its
		//	cached buffer info is compared with the slice bound for it now.
		const VK_BufferBind* bind = nullptr;
		VkBufferView texel_view = VK_NULL_HANDLE;
		u64 texel_token = 0;
	};
	Entry entries[R5_MaxDescriptorWrites];
};
//	Way count. Fewer ways thrash: when the per-frame set of distinct (ctable,
//	samplers, state, layout) keys exceeds the ways, every miss evicts a
//	still-usable way. Cost of a way: ~14 KB of static storage
//	(R5_MaxDescriptorWrites writes + buffer/image/view infos + entry
//	fingerprints; ~0.9 MB at 64 ways, default-initialised at startup) and 56
//	bytes of header. Lookup: the probe loop runs only when the most recently
//	used way did not match, walks the contiguous 56-byte headers (3.5 KB at 64)
//	and stops at the first key match; a miss walks all of them (~64 compares,
//	well under 1 us) and is followed by a full assemble that costs far more.
//	Nothing else depends on the count: the key, LRU stamps, age cut-off and
//	purge-epoch invalidation are per way.
static constexpr u32 R5_DescWays = 64;
//	A way unused for more than this many frames is dropped at lookup. Texture and
//	view retirement is frame-delayed, and a dormant list names handles that were
//	live when it was built: this bounds the window in which a recycled handle
//	could be compared against it. Ways of the working set are touched every frame.
static constexpr u32 R5_DescWayMaxAgeFrames = 2;
static VK_DescAssemblyCache s_desc_ways[R5_DescWays];
static VK_DescWayHeader s_desc_hdr[R5_DescWays];
static u32 s_desc_mru = 0;               // way that served the previous draw
static u64 s_desc_way_clock = 0;         // LRU clock, ticks on every most-recently-used change
static u64 s_desc_ways_purge_epoch = 0;  // PipelineManagerVK.PurgeEpoch() the ways were built under

static void r5_desc_ways_invalidate()
{
	for (VK_DescWayHeader& w : s_desc_hdr)
		w.valid = FALSE;
}

//	Audit sampling: free-running, persists across draws - see PrepareDrawVK's
//	dxdebug verification block for why 1-in-64 still catches a real dependency
//	miss within seconds against millions of draws a session.
enum { R5_DescAuditSampleMask = 63 }; // 1 in 64 (2^6) of the draws that avoid a full assemble()
static u32 s_desc_audit_counter = 0;


//	Console r__tf_aniso / r__tf_mipbias change: SamplerCacheVK bumps its
//	generation, and the next draw or dispatch rewrites every live vkState's
//	samplers against the new values before anything reads them. The superseded
//	VkSamplers are retired against the open frame's timeline value inside
//	VK_RefreshStateSamplers and freed here once the GPU passed it. Render
//	thread only, like every other state in this file.
static u32 s_sampler_sweep_gen = 0;
static void r5_sync_sampler_generation()
{
	const u32 gen = SamplerCacheVK.Generation();
	if (gen != s_sampler_sweep_gen)
	{
		VK_RefreshStateSamplers(gen);
		s_sampler_sweep_gen = gen;
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK samplers: states re-resolved for aniso %u bias %.2f (generation %u) | live %u",
		    SamplerCacheVK.GetMaxAnisotropy(), SamplerCacheVK.GetMipLodBias(), gen,
		    SamplerCacheVK.LiveCount());
	}
	//	Set 0 follows the same generation the sweep above just consumed: a console
	//	aniso/bias change swaps in a set whose samplers carry the new value, so the
	//	canonical samplers move with every other sampler instead of freezing at the
	//	value they were built with. One compare when nothing changed.
	SamplerCacheVK.SyncCanon(gen);
	if (SamplerCacheVK.HasRetired())
	{
		static u32 s_last_collect_frame = 0xFFFFFFFFu;
		if (Device.dwFrame != s_last_collect_frame)
		{
			s_last_collect_frame = Device.dwFrame;
			SamplerCacheVK.CollectGarbage();
		}
	}
}

void vk_sync_sampler_generation()
{
	r5_sync_sampler_generation();
}

//	-dxdebug audit of the canonical samplers (smp_nofilter / smp_rtlinear,
//	set 0). A shader's canonical sampler is supplied by the canonical set,
//	whatever its blender or R5 pass programmed into the state; this prints, once
//	per (state, sampler), every case where that is not a no-op: a state that
//	never programmed the slot (the per-draw set used to feed the 1x
//	trilinear-wrap fallback there) or one whose min/mag/mip filter, addresses,
//	comparison, LOD range or border colour differ. W is not compared: both
//	canonical samplers sample 2D images, where it is unobservable and the R5
//	passes leave it defaulted.
//	mipLodBias and anisotropy are the console-folded values and never part of
//	the comparison. The provenance table in vkSamplerCache.cpp is the static
//	half of this; an empty log here is the live half.
static void r5_audit_canon_samplers(const VK_PipelineManager::Entry& pso, const vkState* state,
                                   LPCSTR vs_name, LPCSTR ps_name)
{
	if (!pso.canon_samplers)
		return;
	static struct { const vkState* state; u32 binding; } s_seen[96];
	static u32 s_seen_count = 0;
	for (const VK_SamplerBind& s : *pso.canon_samplers)
	{
		const VK_SamplerDesc want = r5_canon_sampler_desc(s.binding);
		const VkSampler held = (state && s.stage < R5_SS_COUNT && s.slot < R5_MAX_SAMPLER_SLOTS)
		    ? state->samplers[s.stage][s.slot] : VK_NULL_HANDLE;
		VK_SamplerDesc got;
		LPCSTR why = nullptr;
		if (VK_NULL_HANDLE == held)
			why = "its state never programmed the slot (the per-draw set fed the fallback sampler there)";
		else if (!SamplerCacheVK.Find(held, got))
			why = "its state holds a sampler the cache does not own";
		else if (got.filter != want.filter || got.addressU != want.addressU || got.addressV != want.addressV ||
		         got.comparisonFunc != want.comparisonFunc || got.minLod != want.minLod ||
		         got.maxLod != want.maxLod || got.borderColor != want.borderColor)
			why = "its state differs from the canonical sampler";
		if (!why)
			continue;
		bool seen = false;
		for (u32 i = 0; i < s_seen_count && !seen; ++i)
			seen = s_seen[i].state == state && s_seen[i].binding == s.binding;
		if (seen)
			continue;
		if (s_seen_count < u32(std::size(s_seen)))
			s_seen[s_seen_count++] = {state, s.binding};
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK canon set: '%s' (set 0 binding %u) in shader '%s': %s - the canonical sampler replaces it "
		    "[canonical filter 0x%02X addr %u/%u/%u; state filter 0x%02X addr %u/%u/%u]",
		    s.name.c_str(), s.binding, ps_name ? ps_name : (vs_name ? vs_name : "?"), why,
		    want.filter, want.addressU, want.addressV, want.addressW,
		    held ? got.filter : 0u, held ? got.addressU : 0u, held ? got.addressV : 0u, held ? got.addressW : 0u);
	}
}

//	Render-thread L1 in front of PipelineManagerVK.GetGraphics(). The per-draw
//	memo in PrepareDrawVK holds one key, so a batch alternating between shaders
//	missed it on most switches and took the manager's mutex and hash probe each
//	time. These direct-mapped slots answer those misses locally; there are
//	enough of them that a scene's few hundred distinct pipelines rarely share
//	one. All of them are
//	dropped when the manager's purge epoch moves: a retired module or layout can
//	come back under the same handle, and the key compares equal by value.
struct R5_PsoL1Slot
{
	VK_PipelineKey key;
	VK_PipelineManager::Entry entry;
	BOOL valid = FALSE;
};
static constexpr u32 R5_PsoL1Bits = 8;
static constexpr u32 R5_PsoL1Slots = 1u << R5_PsoL1Bits;
static R5_PsoL1Slot s_pso_l1[R5_PsoL1Slots];
static u64 s_pso_l1_epoch = 0;

static u32 r5_pso_l1_index(const VK_PipelineKey& k)
{
	//	Module/declaration identities, then the scalar fields that separate
	//	pipelines sharing those. A collision only costs one GetGraphics call; the
	//	full key compare in r5_pso_l1_get keeps it correct.
	u64 h = u64(uintptr_t(k.vs));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.ps));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.gs));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.hs));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.ds));
	h = h * 0x9E3779B97F4A7C15ull + k.decl_uid;
	h = h * 0x9E3779B97F4A7C15ull + (u64(k.blend_sig) | (u64(k.fill_mode) << 32));
	h = h * 0x9E3779B97F4A7C15ull + (u64(k.color_count) | (u64(k.samples) << 8) |
	                                 (u64(k.color[0]) << 16) | (u64(k.depth) << 40));
	return u32((h * 0x9E3779B97F4A7C15ull) >> (64 - R5_PsoL1Bits));
}

static VK_PipelineManager::Entry r5_pso_l1_get(const VK_PipelineKey& key, u64 purge_epoch, const VK_PipelineBuildInfo& info)
{
	if (s_pso_l1_epoch != purge_epoch)
	{
		s_pso_l1_epoch = purge_epoch;
		for (R5_PsoL1Slot& s : s_pso_l1)
			s.valid = FALSE;
	}
	R5_PsoL1Slot& slot = s_pso_l1[r5_pso_l1_index(key)];
	if (slot.valid && slot.key == key)
		return slot.entry;
	slot.entry = PipelineManagerVK.GetGraphics(key, info);
	slot.key = key;
	//	A VK_NULL_HANDLE is either a permanent failure, which the manager caches
	//	itself, or a transient OOM that must be retried after its backoff; only
	//	a real pipeline is worth memoising here.
	slot.valid = (VK_NULL_HANDLE != slot.entry.pipeline) ? TRUE : FALSE;
	return slot.entry;
}

//	One draw's locals that PrepareDrawVK hands between its steps. A friend of CBackend
//	(R_Backend.h) so the steps can read the recorded draw state; the steps are static,
//	forced inline, and move no data - they only split the function.
struct R5_DescWaySel
{
	u32 way_index;
	BOOL restored;
	BOOL same_shader;
	VK_DescWayHeader& dh;
	VK_DescAssemblyCache& dc;
};

struct R5_DrawPrep
{
	CBackend& be;
	VK_DrawStateCache& c;
	VkCommandBuffer cmd;
	u64 purge_epoch;
	VK_PipelineManager::Entry pso;
	bool tessellated;

	static BOOL ResolveGraphicsPipeline(R5_DrawPrep& p);
	static void RecordDynamicState(R5_DrawPrep& p);
	static R5_DescWaySel SelectDescriptorWay(const R5_DrawPrep& p, const vkState* draw_state, u32 frame_now);
	static void BindGeometry(R5_DrawPrep& p, BOOL indexed);
};


// Pipeline for the recorded state: memo / L1 / manager lookup, then bind. FALSE = skip the draw.
BOOL R5_DrawPrep::ResolveGraphicsPipeline(R5_DrawPrep& p)
{
	VK_DrawStateCache& c = p.c;
	const VkCommandBuffer cmd = p.cmd;
	const u64 purge_epoch = p.purge_epoch;
	VK_PipelineManager::Entry& pso = p.pso;
	const auto& hs = p.be.hs;
	const auto& ds = p.be.ds;
	const auto& gs = p.be.gs;
	const auto& vs = p.be.vs;
	const auto& ps = p.be.ps;
	const auto& state = p.be.state;
	const auto& decl = p.be.decl;
	const auto& ctable = p.be.ctable;
	const auto& ps_compile_failed = p.be.ps_compile_failed;
	const auto& vs_name = p.be.vs_name;
	const auto& ps_name = p.be.ps_name;
	const auto& colorwrite_mask = p.be.colorwrite_mask;
	const auto& colorwrite_override = p.be.colorwrite_override;
	const auto& fill_mode = p.be.fill_mode;
	const auto& m_PrimitiveTopology = p.be.m_PrimitiveTopology;
	const auto& m_pVSSignature = p.be.m_pVSSignature;
	const bool tessellated = hs != nullptr && ds != nullptr;
	p.tessellated = tessellated;
	if ((hs != nullptr) != (ds != nullptr))
	{
		r5_report_gap("draw has only one tessellation stage bound - skipped");
		return FALSE;
	}

	//	A pixel shader the compiler rejected has no module (SPS::vk_compile_failed,
	//	set through set_PS(ref_ps&)). Without this the null module would build a
	//	VS-only depth pipeline and draw into the G-buffer. The caller counts the
	//	skip in draws_skipped.
	if (ps_compile_failed)
	{
		r5_report_gap("bound pixel shader failed to compile - draw skipped");
		return FALSE;
	}

	VK_PipelineKey key;
	key.vs = (VkShaderModule)vs;
	key.ps = (VkShaderModule)ps;
	key.gs = (VkShaderModule)gs;
	key.hs = (VkShaderModule)hs;
	key.ds = (VkShaderModule)ds;
	const vkState* vk_st = (const vkState*)state;
	key.SetDecl(decl);
	//	The state object enters the key only as what a pipeline bakes from it
	//	(blend equation, alpha to coverage, write mask), with the CBackend
	//	write-mask override folded in: an override equal to the state's own mask
	//	is the same signature as none.
	key.SetBlend(vk_st, 0 != colorwrite_override, colorwrite_mask);
	key.fill_mode = fill_mode;

	key.topology_class = r5_topology_class(m_PrimitiveTopology, tessellated);
	//	Every tessellated path in the r3 corpus feeds triangle patches; the hull
	//	shader's [outputcontrolpoints] would be the authority if one ever did
	//	otherwise, and reflection can supply it.
	key.patch_control_points = tessellated ? 3 : 0;

	//	Attachment formats come from the scope that is actually open, because a
	//	pipeline bakes them and they must match what vkCmdBeginRendering was
	//	handed - a mismatch builds a valid pipeline and an invalid draw. Same
	//	reasoning for samples: rasterizationSamples must match the attachments'
	//	real sample count or the draw is invalid the same way a format mismatch
	//	is. VK_SAMPLE_COUNT_1_BIT for every scope - see VK_RenderScope::Samples()
	//	for why.
	key.color_count = RenderScopeVK.ColorCount();
	for (u32 i = 0; i < 4; ++i)
		key.color[i] = RenderScopeVK.ColorFormat(i);
	key.depth = RenderScopeVK.DepthFormat();
	key.samples = RenderScopeVK.Samples();

	//	A batch's draws all carry the same key, and the manager's answer is a
	//	pure function of it, so the previous answer stands. Worth memoising for
	//	the lookup rather than the bind: the key is hashed byte by byte and
	//	probed under a lock, which is more work than the memcmp that replaces it.
	if (c.key_valid && c.key == key)
	{
		pso = c.entry;
	}
	else
	{
		VK_PipelineBuildInfo info;
		info.vs_inputs = m_pVSSignature;
		info.d3d_elements = (decl && !decl->dcl_code.empty()) ? decl->dcl_code.data() : nullptr;
		//	ps_name is the shader's file name (SPS::cName) and is available in
		//	release under VK on purpose - see the note in R_Backend.h.
		info.debug_name = ps_name ? ps_name : vs_name;
		info.vs_name = vs_name;
		info.ps_name = ps_name;
		info.ctable = ctable;
		info.stages = VK_SHADER_STAGE_VERTEX_BIT;
		if (ps) info.stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
		if (gs) info.stages |= VK_SHADER_STAGE_GEOMETRY_BIT;
		if (hs) info.stages |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
		if (ds) info.stages |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;

		pso = r5_pso_l1_get(key, purge_epoch, info);
		//	Same rule as r5_pso_l1_get: a failed build is looked up again, so a
		//	transient OOM recovers once its backoff passes.
		c.key = key;
		c.entry = pso;
		c.key_valid = (VK_NULL_HANDLE != pso.pipeline) ? TRUE : FALSE;
	}

	if (VK_NULL_HANDLE == pso.pipeline)
	{
		r5_report_gap("no pipeline for the recorded state - draw skipped");
		return FALSE;
	}

	//	Every graphics pipeline layout names the canonical set at set 0, and a
	//	remapped module reads its canonical samplers from it: with no set to bind
	//	the draw would read unwritten descriptors, so it is dropped (SyncCanon
	//	already logged why).
	if (VK_NULL_HANDLE == SamplerCacheVK.CanonSet())
	{
		r5_report_gap("canonical sampler set unavailable - draw skipped");
		return FALSE;
	}

	if (c.pipeline != pso.pipeline)
	{
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.pipeline);
		c.pipeline = pso.pipeline;
		if (RenderDebug::Enabled())
			r5_audit_canon_samplers(pso, (const vkState*)state, vs_name, ps_name);
		//	A bound descriptor set (push or allocated) survives a pipeline bind
		//	exactly when the new pipeline's layout is compatible with the layout
		//	it was recorded under. Layouts are deduplicated by their binding
		//	signature (VK_PipelineManager::GetSigLayout), so an identical
		//	VkPipelineLayout handle IS the compatibility proof: the same
		//	VkDescriptorSetLayout objects in every set. The memo therefore stays
		//	across a shader change that keeps the layout, and DescriptorDelta
		//	still compares the new draw's write list by value against what was
		//	last recorded, so a different shader or resource pushes as before.
		//	Why it cannot be stale:
		//	- a push descriptor set is only disturbed by a push/bind through a
		//	  layout incompatible for that set, never by vkCmdBindPipeline
		//	  itself, and the set-1 bind and the push below drop the memo
		//	  themselves when they go through another layout;
		//	- an allocated set (pso.set0) is written once before it is
		//	  bound and never rewritten (AllocSet0 hands out a fresh set per
		//	  miss; the pool is reset only after the slot's timeline wait), so
		//	  what the memo's write list names IS the set's content;
		//	- a layout this memo does not name, any new command buffer, scope
		//	  bisect or PurgeEpoch move clears it (Reset/PrepareDrawVK above).
		//	The stale-descriptor audit checks the assembled
		//	write list against a fresh walk, which this does not touch.
		if (c.desc_layout != pso.layout)
			c.desc_valid = FALSE;
	}
	return TRUE;
}

// All dynamic state, recorded only where it differs from what the command buffer holds.
void R5_DrawPrep::RecordDynamicState(R5_DrawPrep& p)
{
	VK_DrawStateCache& c = p.c;
	const VkCommandBuffer cmd = p.cmd;
	const bool tessellated = p.tessellated;
	const auto& state = p.be.state;
	const auto& cull_mode = p.be.cull_mode;
	const auto& z_enable = p.be.z_enable;
	const auto& z_func = p.be.z_func;
	const auto& stencil_enable = p.be.stencil_enable;
	const auto& stencil_func = p.be.stencil_func;
	const auto& stencil_ref = p.be.stencil_ref;
	const auto& stencil_mask = p.be.stencil_mask;
	const auto& stencil_writemask = p.be.stencil_writemask;
	const auto& stencil_fail = p.be.stencil_fail;
	const auto& stencil_pass = p.be.stencil_pass;
	const auto& stencil_zfail = p.be.stencil_zfail;
	const auto& m_PrimitiveTopology = p.be.m_PrimitiveTopology;
	const auto& m_viewport_size_override = p.be.m_viewport_size_override;
	const auto& m_scissor = p.be.m_scissor;
	const auto& m_scissor_enabled = p.be.m_scissor_enabled;
	const auto& m_scissor_who = p.be.m_scissor_who;
	//	Negative height flips NDC Y to where D3D has it; the origin moves to the
	//	bottom edge to compensate. See R5_FRONT_FACE for the winding half of the
	//	same convention.
	const VkExtent2D scope_extent = RenderScopeVK.Extent();
	//	Depth range set by rmNear/rmFar/rmNormal. HUD weapons draw compressed
	//	into the nearest slice so they cannot z-fight the world geometry the
	//	scene pass already wrote - without it a gun clips into any grass or
	//	wall the camera stands close to (dx10 does this via RSSetViewports'
	//	MinZ/MaxZ, r4.cpp's CRender::rmNear, 0/0.02f viewport).
	extern float r5_vp_depth_min, r5_vp_depth_max;
	//	Reduced-resolution parity (AO/IL/SSR): a caller that armed
	//	CBackend::set_ViewportSizeOverride wants this draw rasterized into only
	//	the top-left override.x x override.y of the bound scope, not the scope's
	//	own full extent - see that member's declaration for the contract. (0,0),
	//	the default, means the full scope extent.
	const Fvector2& vp_override = m_viewport_size_override;
	const bool vp_overridden = vp_override.x > 0.f && vp_override.y > 0.f;
	const float vp_w = vp_overridden ? vp_override.x : float(scope_extent.width);
	const float vp_h = vp_overridden ? vp_override.y : float(scope_extent.height);
	VkViewport vp{};
	vp.x = 0.0f;
	vp.y = vp_h;
	vp.width = vp_w;
	vp.height = -vp_h;
	vp.minDepth = r5_vp_depth_min;
	vp.maxDepth = r5_vp_depth_max;
	if (c.ChangedBytes(c.vp, vp))
		vkCmdSetViewport(cmd, 0, 1, &vp);

	VkRect2D sc{};
	//	The raw rect the producer handed set_Scissor, kept only for the
	//	clamp-arm report below: the rescale runs before the clamp, so this and
	//	the rescaled corners can disagree about which side is out of range.
	const Irect scissor_producer_rect = m_scissor;
	s32 diag_dw = 0, diag_dh = 0;
	//	Rescaled corners in s64, pre-clamp, kept for the report below. s64 is
	//	required, not cosmetic: the multiply below would overflow in s32 - signed
	//	overflow being UB, not merely a wrong answer - the moment a producer rect
	//	holds garbage, which is exactly the case this diagnostic exists to catch.
	//	scissor_producer_rect above is a direct copy of m_scissor with no
	//	arithmetic, so it stays trustworthy whatever these corners hold.
	s64 raw_x1 = 0, raw_x2 = 0, raw_y1 = 0, raw_y2 = 0;
	bool scissor_out_of_range = false;
	if (m_scissor_enabled)
	{
		//	Scissor rects arrive in DEVICE pixels from both producers - the UI
		//	(ui_core::PushScissor -> dxUIRender::SetScissor, rects scaled by
		//	Device.dwWidth/UI_BASE_WIDTH) and the light bounds
		//	(CRenderTarget::phase_accumulate, off m_width/m_height). The scope
		//	is not always Device-sized: under borderless render-scale the
		//	swapchain is the monitor while Device is the vid_mode, and the UI
		//	stretches across it, so a raw rect would clip that stretched UI to a
		//	Device-sized corner - a 2x-and-cropped menu, the same shape the
		//	boot-path extent mismatch produced. Every Device-sized scope divides
		//	out to 1, so this is identity everywhere else.
		const s32 dw = s32(Device.dwWidth ? Device.dwWidth : scope_extent.width);
		const s32 dh = s32(Device.dwHeight ? Device.dwHeight : scope_extent.height);
		diag_dw = dw;
		diag_dh = dh;
		//	m_scissor.x1*width overflows s32 the moment a producer's rect is
		//	garbage (float bits reinterpreted as int32 land around 1e9 in
		//	magnitude), and signed overflow is UB rather than merely a wrong
		//	answer, so the multiply MUST happen in s64. Both corners are then
		//	clamped into [0,extent] in s64 BEFORE narrowing to s32: clamping the
		//	corners, not a separately-computed extent, is what keeps a
		//	deeply-negative x1 from yielding a huge positive (x2-x1) extent.
		const s64 sw64 = s64(scope_extent.width);
		const s64 sh64 = s64(scope_extent.height);
		//	Device-sized scope (the ordinary case): the rescale factor is exactly 1,
		//	so the four s64 multiply+divide pairs are an identity - skip them.
		if (sw64 == s64(dw) && sh64 == s64(dh))
		{
			raw_x1 = s64(m_scissor.x1);
			raw_x2 = s64(m_scissor.x2);
			raw_y1 = s64(m_scissor.y1);
			raw_y2 = s64(m_scissor.y2);
		}
		else
		{
			raw_x1 = s64(m_scissor.x1) * sw64 / s64(dw);
			raw_x2 = s64(m_scissor.x2) * sw64 / s64(dw);
			raw_y1 = s64(m_scissor.y1) * sh64 / s64(dh);
			raw_y2 = s64(m_scissor.y2) * sh64 / s64(dh);
		}
		//	Defense in depth: every producer above is expected to hand back a
		//	rect already inside [0,extent) - r5_light_scissor clamps both bounds
		//	of every side for exactly this reason. A rect out of range reaching
		//	here means a producer's contract broke (a numerically unstable
		//	projection, an unclamped UI/ImGui clip rect, or uninitialised memory
		//	landing in an Irect), and VUID-vkCmdSetScissor-x-00595 fails the
		//	whole draw - which for a light accumulation pass is a light silently
		//	missing that frame, worse than the clamped rect this settles for.
		//	Both corners are clamped into [0,extent] in s64 BEFORE narrowing to
		//	s32/u32, and the extent is derived from the CLAMPED corners rather
		//	than clamped separately.
		const s64 x1 = std::clamp<s64>(raw_x1, 0, sw64);
		const s64 x2 = std::clamp<s64>(raw_x2, 0, sw64);
		const s64 y1 = std::clamp<s64>(raw_y1, 0, sh64);
		const s64 y2 = std::clamp<s64>(raw_y2, 0, sh64);
		if (x1 != raw_x1 || x2 != raw_x2 || y1 != raw_y1 || y2 != raw_y2)
		{
			scissor_out_of_range = true;
		}
		sc.offset = {s32(x1), s32(y1)};
		sc.extent = {u32(_max(x2 - x1, s64(0))), u32(_max(y2 - y1, s64(0)))};
	}
	else
	{
		//	Vulkan has no scissor-off switch; the full render area is what
		//	D3D's SCISSORTESTENABLE FALSE amounts to.
		sc.offset = {0, 0};
		sc.extent = scope_extent;
	}
	//	Attribute the clamp to its producer rather than absorbing it silently:
	//	`who` names the CBackend::set_Scissor call site that wrote m_scissor, so
	//	the producer never has to be inferred from the rect's shape after the
	//	fact.
	if (RenderDebug::Enabled() && scissor_out_of_range &&
	    r5_report_once("VK scissor clamp: rect out of range from producer", 8))
	{
		RendererLog(ELogCategory::Gap, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK scissor clamp: producer rect [%d,%d]-[%d,%d] (m_scissor, device px), who=%s, "
		    "scope %ux%u, device %ux%u, rescaled pre-clamp corners (%lld,%lld)-(%lld,%lld), "
		    "post-clamp offset (%d,%d) extent %ux%u",
		    scissor_producer_rect.x1, scissor_producer_rect.y1, scissor_producer_rect.x2,
		    scissor_producer_rect.y2, m_scissor_who ? m_scissor_who : "?", scope_extent.width,
		    scope_extent.height, diag_dw, diag_dh, s64(raw_x1), s64(raw_y1), s64(raw_x2), s64(raw_y2),
		    sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height);
	}

	if (c.ChangedBytes(c.scissor, sc))
		vkCmdSetScissor(cmd, 0, 1, &sc);

	const VkCullModeFlags cull = r5_cull_mode(cull_mode);
	if (c.Changed(c.cull, cull))
		vkCmdSetCullMode(cmd, cull);

	//	vkCmdSetPrimitiveTopology may only move within the topology class the
	//	bound pipeline was built with (VUID-vkCmdDraw-primitiveTopology-03420 -
	//	dynamicPrimitiveTopologyUnrestricted, which would lift this, is not one
	//	of R5's required features). key.topology_class above already forces
	//	PATCH_LIST into the pipeline for a tessellated draw, but D3D_PRIMITIVE_
	//	TOPOLOGY (vkCommonTypes.h) has no patch member for m_PrimitiveTopology
	//	to hold, so r5_topology() alone can never produce it - every tessellated
	//	draw would dynamically set TRIANGLE_LIST against a PATCH_LIST pipeline
	//	and fail validation (or draw nothing) on any driver that checks. Mirror
	//	the pipeline key's own "tessellated" test here instead of trusting the
	//	D3D value.
	const VkPrimitiveTopology topology = tessellated ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST
	                                                  : r5_topology(m_PrimitiveTopology);
	if (c.Changed(c.topology, topology))
		vkCmdSetPrimitiveTopology(cmd, topology);

	//	D3D semantics: with no DSV bound, depth test and write silently no-op.
	//	Vulkan makes them invalid instead - depthTestEnable against a scope with
	//	no depth attachment is undefined and drivers drop the draw. A pass such
	//	as the sky2 dome carries z_enable into the depth-less rt_Sky layer scope
	//	while the same draw is legal in the depth-attached rt_Color pass, so any
	//	state reaching a depth-less scope gets the D3D behaviour instead.
	const bool scope_has_depth = (VK_FORMAT_UNDEFINED != RenderScopeVK.DepthFormat());
	const VkBool32 depth_test = (z_enable && scope_has_depth) ? VK_TRUE : VK_FALSE;
	if (c.Changed(c.depth_test, depth_test))
		vkCmdSetDepthTestEnable(cmd, depth_test);
	//	Depth write is the one depth state CBackend has no override field for -
	//	nothing calls a set_ZWrite - so it comes straight off the state block.
	const vkState* const draw_vk_state = (const vkState*)state;
	const VkBool32 depth_write = (draw_vk_state && draw_vk_state->z_write && scope_has_depth) ? VK_TRUE : VK_FALSE;
	if (c.Changed(c.depth_write, depth_write))
		vkCmdSetDepthWriteEnable(cmd, depth_write);
	const VkCompareOp depth_op = r5_compare_op(z_func);
	if (c.Changed(c.depth_op, depth_op))
		vkCmdSetDepthCompareOp(cmd, depth_op);

	//	Stencil gets the same treatment as depth above: D3D no-ops the stencil
	//	test with no DSV bound, and every vkState defaults stencil_enable TRUE
	//	(mirroring dx10's ResetDescription), so nearly every draw that reaches a
	//	depth-less scope carries it. A depth-only scope (a D32_SFLOAT shadow
	//	map) has no stencil aspect to test either, so it needs the format to
	//	carry one, not merely a depth attachment to exist.
	const VkBool32 stencil_test =
		(stencil_enable && scope_has_depth && RenderScopeVK.DepthHasStencil()) ? VK_TRUE : VK_FALSE;
	if (c.Changed(c.stencil_test, stencil_test))
		vkCmdSetStencilTestEnable(cmd, stencil_test);
	if (stencil_test)
	{
		//	One set for both faces: the blender records separate CCW ops, but
		//	dx10StateManager::SetStencil writes front and back identically and
		//	every r3 blender is written against that.
		//	Only recorded while the test is on, as before - the stencil VUIDs
		//	that demand these commands are all conditioned on stencilTestEnable.
		//	A draw with the test off therefore leaves both the command buffer's
		//	stencil state and the cached copy of it untouched, which is why they
		//	still agree when the next draw turns the test back on.
		const VK_StencilOps ops = {r5_stencil_op(stencil_fail), r5_stencil_op(stencil_pass),
		                           r5_stencil_op(stencil_zfail), r5_compare_op(stencil_func)};
		//	Gated on stencil_primed, not primed: an earlier draw in this
		//	command buffer may have run with the test off, leaving the slots
		//	holding values this buffer never recorded.
		if (c.ChangedBytes(c.stencil_ops, ops, c.stencil_primed))
			vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
			                  ops.fail, ops.pass, ops.zfail, ops.func);
		if (c.Changed(c.stencil_mask, stencil_mask, c.stencil_primed))
			vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_mask);
		if (c.Changed(c.stencil_writemask, stencil_writemask, c.stencil_primed))
			vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_writemask);
		if (c.Changed(c.stencil_ref, stencil_ref, c.stencil_primed))
			vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref);
		c.stencil_primed = TRUE;
	}

	//	Front face is a compile-time constant (R5_FRONT_FACE), recorded once per
	//	command buffer. The blend constants are {0,0,0,0} unless a bus object mask
	//	replay set a factor (r5_set_blend_constants); VK_DYNAMIC_STATE_BLEND_CONSTANTS
	//	is in every pipeline, so they are recorded on the first draw of a command
	//	buffer even when nothing set them, and afterwards only when the value
	//	changes. This sits outside `!c.primed` so a mask draw records its factor
	//	mid-buffer, and before `c.primed = TRUE` so ChangedBytes sees the
	//	pre-record flag (unprimed: always issues).
	if (!c.primed)
		vkCmdSetFrontFace(cmd, R5_FRONT_FACE);
	{
		const VK_BlendConstants bc = r5_blend_constants_current();
		if (c.ChangedBytes(c.blend_const, bc))
			vkCmdSetBlendConstants(cmd, c.blend_const.v);
	}
	//	Last statement of the block on purpose: every Changed() above has to see
	//	the pre-record value of this flag.
	c.primed = TRUE;
}

// Way of the descriptor assembly cache this draw reads and rewrites.
R5_DescWaySel R5_DrawPrep::SelectDescriptorWay(const R5_DrawPrep& p, const vkState* draw_state, u32 frame_now)
{
	const u64 purge_epoch = p.purge_epoch;
	const VK_PipelineManager::Entry& pso = p.pso;
	const auto& ctable = p.be.ctable;
	//	Way selection (see "WAYS" in the cache's comment). `mru_hit` is the old
	//	single-slot `same_shader`; `restored` is a key hit on a different way.
	//	Retired pipeline layouts/modules (level unload) invalidate every way: the
	//	key's pointers and handles may be recycled by whatever comes next.
	if (s_desc_ways_purge_epoch != purge_epoch)
	{
		s_desc_ways_purge_epoch = purge_epoch;
		r5_desc_ways_invalidate();
	}
	auto way_usable = [frame_now](const VK_DescWayHeader& w) -> bool
	{
		return w.valid && (frame_now - w.last_frame) <= R5_DescWayMaxAgeFrames;
	};
	const u64 ctable_uid = ctable ? ctable->vk_uid.value : 0;
	const u64 state_uid = draw_state ? draw_state->uid : 0;
	auto way_matches = [&](const VK_DescWayHeader& w) -> bool
	{
		return way_usable(w) && w.ctable_uid == ctable_uid && w.samplers == pso.samplers &&
		       w.state_uid == state_uid && w.layout == pso.layout && w.sampler_generation == s_sampler_sweep_gen;
	};
	u32 way_index = s_desc_mru;
	const BOOL mru_hit = way_matches(s_desc_hdr[way_index]);
	BOOL restored = FALSE;
	if (!mru_hit)
	{
		//	The way that just stopped being the most recently used one is now the
		//	newest entry of the LRU order; the lowest stamp (unusable ways first,
		//	stamp 0 never having been used) is the victim of a miss.
		s_desc_hdr[way_index].stamp = ++s_desc_way_clock;
		u32 found = R5_DescWays;
		//	An unusable most recently used way (an assemble failure dropped it) is free: take it first.
		u32 victim = way_usable(s_desc_hdr[way_index]) ? R5_DescWays : way_index;
		for (u32 k = 0; k < R5_DescWays; ++k)
		{
			if (k == way_index)
				continue;
			const VK_DescWayHeader& w = s_desc_hdr[k];
			if (way_matches(w))
			{
				found = k;
				break;
			}
			if (R5_DescWays == victim)
				victim = k;
			else
			{
				const VK_DescWayHeader& v = s_desc_hdr[victim];
				const bool w_free = !way_usable(w), v_free = !way_usable(v);
				if ((w_free && !v_free) || (w_free == v_free && w.stamp < v.stamp))
					victim = k;
			}
		}
		if (R5_DescWays != found)
		{
			way_index = found;
			restored = TRUE;
		}
		else
			way_index = victim;
		s_desc_mru = way_index;
	}
	VK_DescWayHeader& dh = s_desc_hdr[way_index];
	dh.last_frame = frame_now;
	VK_DescAssemblyCache& dc = s_desc_ways[way_index];
	const BOOL same_shader = mru_hit || restored;
	return R5_DescWaySel{way_index, restored, same_shader, dh, dc};
}

// Vertex and index buffer binds.
void R5_DrawPrep::BindGeometry(R5_DrawPrep& p, BOOL indexed)
{
	VK_DrawStateCache& c = p.c;
	const VkCommandBuffer cmd = p.cmd;
	const auto& vb = p.be.vb;
	const auto& ib = p.be.ib;
	auto& Vertex = p.be.Vertex;
	auto& Index = p.be.Index;

	//	The dynamic streams slice their allocation per frame in flight and hand
	//	out offsets relative to the current slice, so the slice base goes on the
	//	bind. It cannot be folded into the base-vertex value instead: a byte
	//	base is not generally a multiple of the stride.
	if (vb)
	{
		VkBuffer buf = (VkBuffer)vb->handle;
		VkDeviceSize offset = (vb == Vertex.vk.Buffer()) ? Vertex.vk.FrameBase() : 0;
		//	A batch draws out of one buffer at one slice base, so this is the
		//	same handle and offset draw after draw. A draw with no vertex buffer
		//	rebinds nothing and leaves the cache alone, which stays true because
		//	the binding it describes is still what the buffer holds.
		if (buf != c.vb || offset != c.vb_offset)
		{
			c.vb = buf;
			c.vb_offset = offset;
			vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &offset);
		}
	}

	if (indexed && ib)
	{
		VkBuffer buf = (VkBuffer)ib->handle;
		VkDeviceSize offset = (ib == Index.vk.Buffer()) ? Index.vk.FrameBase() : 0;
		//	16-bit throughout: _IndexStream and every static index buffer the
		//	engine builds are u16 - so the index type is not part of the
		//	identity, the handle and offset are the whole binding.
		if (buf != c.ib || offset != c.ib_offset)
		{
			c.ib = buf;
			c.ib_offset = offset;
			vkCmdBindIndexBuffer(cmd, buf, offset, VK_INDEX_TYPE_UINT16);
		}
	}
}

BOOL CBackend::PrepareDrawVK(BOOL indexed)
{
	//	A palette set by vk_skin_bones_begin is for this draw only: cleared on every
	//	return path, so it can never reach the draw after this one.
	struct R5_SkinPendingGuard
	{
		~R5_SkinPendingGuard() { vk_skin_clear_pending(); }
	} skin_pending_guard;
	r5_sync_sampler_generation();

	//	The scope object is the authority now, not the frame-loop flag: u_setrt
	//	can legitimately leave no scope open (all targets unbound), and a draw
	//	recorded outside one is invalid.
	//	BeginFrame does not open the frame-target scope: a draw that never switched
	//	targets (menu, loading, UI-only frames) opens the deferred one here.
	if (!RenderScopeVK.IsOpen() && !FrameLoopVK.OpenPendingFrameScope())
	{
		r5_report_gap("draw reached the backend with no rendering scope open - skipped");
		//	WHICH draw. The tally above proves skipped draws are recurring but
		//	not what they are, and "a draw was skipped" is only actionable once
		//	the pass is named - a skipped post-process blit is harmless, a
		//	skipped light accumulation is a light missing for that frame.
		//	Deduped per distinct shader name, so one line per offender rather
		//	than one per occurrence.
		{
			LPCSTR who = ps_name ? ps_name : (vs_name ? vs_name : "?");
			if (RenderDebug::Enabled() && r5_slot_once(who))
				RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
					"VK: skipped-draw shader was '%s'", who);
		}
		return FALSE;
	}

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;

	//	Everything below is recorded against what this command buffer already
	//	holds; a different buffer or a scope switch means it holds something
	//	else. See the note on VK_DrawStateCache.
	VK_DrawStateCache& c = s_draw_cache;
	//	cmd only changes at most once a frame (FrameLoopVK.current() is keyed by
	//	frame_index, bumped once per frame). scope only changes on a
	//	VK_RenderScope::Set/End/SetFrameTarget that actually altered the bound
	//	targets (Set guards redundant rebinds; SetFrameTarget has no such guard,
	//	see the note there).
	const u64 record_serial = FrameLoopVK.record_serial;
	const bool cmd_changed = (c.cmd != cmd) || (c.record_serial != record_serial);
	const bool scope_changed = (c.scope_generation != RenderScopeVK.Generation());
	//	A scope switch on the same command buffer keeps everything the cache
	//	holds (Vulkan 1.3 dynamic rendering does not touch pipeline, dynamic
	//	state, vertex/index or push-descriptor bindings). What the new scope can
	//	change is recomputed per draw from the live scope below (extent, depth
	//	format, key attachment formats).
	if (cmd_changed)
		c.Reset(cmd, RenderScopeVK.Generation(), record_serial);
	else if (scope_changed)
		c.scope_generation = RenderScopeVK.Generation();
	//	Pipelines/modules retired since this memo last looked: the key, entry,
	//	bound pipeline and pushed descriptors may name freed objects, and a
	//	recycled module or pipeline handle would still compare equal.
	const u64 purge_epoch = PipelineManagerVK.PurgeEpoch();
	if (c.purge_epoch != purge_epoch)
	{
		c.purge_epoch = purge_epoch;
		c.key_valid = FALSE;
		c.entry = VK_PipelineManager::Entry();
		c.pipeline = VK_NULL_HANDLE;
		c.desc_valid = FALSE;
		//	Rebinding the canonical set is free insurance across a purge (the
		//	layouts it was bound through may have been destroyed).
		c.canon_set = VK_NULL_HANDLE;
	}
	// --- pipeline ----------------------------------------------------------
	R5_DrawPrep dp{*this, c, cmd, purge_epoch, {}, false};
	if (!R5_DrawPrep::ResolveGraphicsPipeline(dp))
		return FALSE;
	VK_PipelineManager::Entry& pso = dp.pso;

	// --- dynamic state -----------------------------------------------------
	R5_DrawPrep::RecordDynamicState(dp);

	// --- descriptor assembly (constants + textures/samplers) ---------------
	//	See VK_DescAssemblyCache above (declared next to VK_DrawStateCache,
	//	with the full dependency list and dxdebug verification contract) for
	//	the correctness argument this section rests on. Short version: `dc`
	//	remembers the list assembled for whichever shader last built one. A
	//	draw whose shader is unchanged (`same_shader`) validates each entry
	//	independently below - a buffer entry is refreshed from its live
	//	shadow unconditionally, an image/sampler entry is reused untouched
	//	when its fingerprint still matches - and falls back to the full walks
	//	only when the shader changed or an image/sampler entry did not validate.
	const vkState* draw_state = (const vkState*)state;
	const u32 frame_now = Device.dwFrame;
	const R5_DescWaySel way = R5_DrawPrep::SelectDescriptorWay(dp, draw_state, frame_now);
	VK_DescWayHeader& dh = way.dh;
	VK_DescAssemblyCache& dc = way.dc;
	const BOOL restored = way.restored;
	const BOOL same_shader = way.same_shader;
	const u32 way_index = way.way_index;

	//	Resolves one binding's raw inputs off CBackend - shared by the real
	//	walk below and the clean-check, which is the whole point: both must
	//	read the exact same thing or the cache could trust a value the walk
	//	would not itself have produced.
	auto find_texture = [this](u8 stage, u32 slot) -> CTexture*
	{
		if (slot >= mtMaxPixelShaderTextures)
			return nullptr;
		switch (stage)
		{
		case R5_SS_PIXEL: return textures_ps[slot];
		case R5_SS_VERTEX: return textures_vs[slot];
		case R5_SS_GEOMETRY: return textures_gs[slot];
		case R5_SS_HULL: return textures_hs[slot];
		case R5_SS_DOMAIN: return textures_ds[slot];
		default: return textures_cs[slot];
		}
	};
	auto find_sampler = [draw_state](u8 stage, u32 slot) -> VkSampler
	{
		if (!draw_state || slot >= R5_MAX_SAMPLER_SLOTS)
			return VK_NULL_HANDLE;
		return draw_state->samplers[stage][slot];
	};

	//	The real walk. Writes through the caller's output pointers and records
	//	one VK_DescAssemblyCache::Entry fingerprint per write when `out_entries`
	//	is non-null. Two callers: rebuilding `dc` on a dirty draw, and the
	//	dxdebug verification pass's scratch copy (out_entries == nullptr - a
	//	verify pass is never itself reused). A draw that is both clean and not
	//	under dxdebug never calls this at all, which is the entire saving.
	//	Returns FALSE only when the constant ring is genuinely full - the one
	//	failure PrepareDrawVK answers by dropping the whole draw.
	//	PARTIAL MODE (partial_mask != 0, only ever with out_* == dc's own storage and
	//	out_entries == dc.entries): re-walks ONLY the texture/sampler half and
	//	re-resolves just the SAMPLED_IMAGE entries whose bit is set in partial_mask
	//	(bit i = write/entry index i), through exactly the code a full walk runs for
	//	them - same name fallback, same view lookup/dim check, same MarkUsedThisFrame.
	//	The first `partial_buffer_count` entries are the constant-buffer entries a full
	//	walk emitted first; they are left untouched (the refresh below handles them),
	//	as is every image/sampler entry whose bit is clear. Each rewritten entry keeps
	//	pImageInfo == &out_images[i]: the arrays are never reallocated or reordered.
	//	The caller checks that out_count lands on the old write_count, which is what
	//	proves the walk and the cached list still agree.
	auto assemble = [this, &pso, find_texture, find_sampler](
	    VkDescriptorBufferInfo* out_buffers, VkDescriptorImageInfo* out_images, VkBufferView* out_views,
	    VkWriteDescriptorSet* out_writes, VK_DescAssemblyCache::Entry* out_entries, u32& out_count,
	    u64 partial_mask, u32 partial_buffer_count) -> BOOL
	{
		const bool partial = 0 != partial_mask;
		out_count = partial ? partial_buffer_count : 0;

		// --- constants -------------------------------------------------
		//	Every shadow the bound table declares is appended to this frame's
		//	ring slice and named by a descriptor write. Upload and push are
		//	not separable: a slice written now and pushed later would be
		//	overwritten by the next draw's constants before the GPU ever
		//	read it.
		if (!partial && ctable && ConstantRingVK.buffer)
		{
			for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
			{
				if (out_count >= R5_MaxDescriptorWrites)
				{
					r5_report_gap("cbuffer descriptor writes exceed storage - walks diverged from GetLayout");
					break;
				}

				const u32 index = b.key & CB_BufferIndexMask;
				if (index >= MaxCBuffers)
					continue;

				R_constants::BufferType bt;
				switch (b.key & CB_BufferTypeMask)
				{
				case CB_BufferPixelShader: bt = R_constants::BT_PixelBuffer; break;
				case CB_BufferVertexShader: bt = R_constants::BT_VertexBuffer; break;
				case CB_BufferGeometryShader: bt = R_constants::BT_GeometryBuffer; break;
				case CB_BufferHullShader: bt = R_constants::BT_HullBuffer; break;
				case CB_BufferDomainShader: bt = R_constants::BT_DomainBuffer; break;
				case CB_BufferComputeShader: bt = R_constants::BT_Compute; break;
				default: continue;
				}

				//	Per-stage window: a VS b0 and a PS b0 are DIFFERENT blocks
				//	with different members, and each has its own binding. The
				//	dedup below stays only as a guard against a genuinely
				//	duplicated record, which would otherwise burn a second
				//	write slot.
				const u32 binding = index + r5_vk_b_base(b.key & CB_BufferTypeMask);
				bool seen = false;
				for (u32 i = 0; i < out_count; ++i)
					if (out_writes[i].dstBinding == binding)
					{
						seen = true;
						break;
					}
				if (seen)
					continue;

				VK_ConstantBufferShadow* shadow_ptr = m_aStageConstants[bt][index];
				if (!shadow_ptr || 0 == shadow_ptr->ActiveSize())
					continue;
				VK_ConstantBufferShadow& shadow = *shadow_ptr;

				//	A palette set for this draw (vkSkinBones.h) already sits in its ring
				//	slice: bind that and leave the shadow alone.
				const VK_SkinBind* skin = vk_skin_pending_for(&shadow);
				u32 offset = shadow.RingOffset();
				VkBuffer offset_buffer = shadow.RingBuffer();
				VkDeviceSize range = shadow.ActiveSize();
				if (skin)
				{
					offset = skin->offset;
					offset_buffer = skin->buffer;
					range = R5_SKIN_BLOCK_BYTES;
				}
				//	Only re-upload a block whose bytes actually changed, or
				//	whose cached offset does not survive into this frame.
				else if (shadow.Changed() || shadow.RingFrame() != Device.dwFrame ||
				    shadow.RingSize() < shadow.ActiveSize())
				{
					void* dst = ConstantRingVK.Alloc(shadow.ActiveSize(), offset, offset_buffer);
					if (!dst)
					{
						r5_report_gap("constant ring slice full - draw skipped");
						out_count = 0;
						return FALSE;
					}
					memcpy(dst, shadow.Data(), shadow.ActiveSize());
					shadow.MarkUploaded(offset_buffer, offset, Device.dwFrame, shadow.ActiveSize());
				}

				out_buffers[out_count] = {offset_buffer, offset, range};

				VkWriteDescriptorSet& w = out_writes[out_count];
				w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
				w.dstBinding = binding;
				w.descriptorCount = 1;
				w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
				w.pBufferInfo = &out_buffers[out_count];

				if (out_entries)
				{
					out_entries[out_count] = VK_DescAssemblyCache::Entry();
					out_entries[out_count].is_buffer = TRUE;
					out_entries[out_count].shadow = &shadow;
				}
				++out_count;
			}
		}

		// --- textures and samplers --------------------------------------
		//	Every binding the layout has must be written or the shader reads
		//	an unwritten push descriptor, so a missing texture becomes the
		//	1x1 transparent-black fallback and a missing sampler becomes the
		//	default trilinear-wrap one, rather than either being skipped.
		if (pso.samplers)
		{
			for (const VK_SamplerBind& s : *pso.samplers)
			{
				if (out_count >= R5_MaxDescriptorWrites)
				{
					r5_report_gap("descriptor writes exceed storage - walks diverged from GetLayout");
					break;
				}

				const u32 binding = s.binding;
				const VkDescriptorType type = s.type;

				if (partial && (VK_DESCRIPTOR_TYPE_SAMPLER == type || VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == type) &&
				    0 == ((partial_mask >> out_count) & 1))
				{
					++out_count; // untouched cached entry
					continue;
				}

				VkDescriptorImageInfo& img = out_images[out_count];
				img = {};
				//	Fingerprint payload for a SAMPLED_IMAGE entry; left at
				//	their defaults (unused) for a SAMPLER entry, which the
				//	clean-check never reads - see dependency 6's note above.
				CTexture* fp_texture = nullptr;
				VkImage fp_surface = VK_NULL_HANDLE;
				bool fp_name_fallback = false;
				u64 fp_reg_gen = 0;
				u32 fp_view_token = 0;

				if (VK_DESCRIPTOR_TYPE_SAMPLER == type)
				{
					img.sampler = find_sampler(s.stage, s.slot);
					if (VK_NULL_HANDLE == img.sampler)
						img.sampler = TexturesVK.FallbackSampler();
				}
				else if (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == type)
				{
					//	DX11 resolves every shader-declared texture NAME through
					//	the resource registry even when the blender's list never
					//	bound the slot - that is how a registered $user$ target
					//	reaches a shader whose blender predates it. Find-only: a
					//	draw-time miss must never trigger a disk load.
					CTexture* t = find_texture(s.stage, s.slot);
					if (!t)
					{
						fp_name_fallback = true;
						//	Generation FIRST, lookup second: an insert/erase landing between
						//	the two leaves fp_reg_gen behind the live value, so the cached
						//	result fails its next check instead of being trusted.
						if (s_resource_manager)
						{
							fp_reg_gen = s_resource_manager->TextureRegistryGen();
							t = s_resource_manager->FindTexture(s.name.c_str());
						}
						//	A shader-bus lane declared `Texture2D bus_<id>` that no
						//	blender list bound reads its `$user$bus_<id>` alias.
						if (!t)
							t = r5_bus_alias_texture(s.name.c_str());
					}
					if (!t && s_resource_manager && 0 == xr_strcmp(s.name.c_str(), "s_tonemap"))
						t = s_resource_manager->FindTexture("$user$tonemap");
					fp_texture = t;
					//	Token before the surface read: a surface write landing after it leaves
					//	the fingerprint behind the live token, so it can only read as stale.
					fp_view_token = t ? t->vk_view_token() : 0;
					if (t)
						MarkUsedThisFrame(t); // evaluated for this draw's descriptors - see vkSH_Texture.h
					fp_surface = t ? (VkImage)t->surface_get_for_bind() : VK_NULL_HANDLE;
					// Static GAMMA materials source packed hemi from a named lmap*.
					// Capture a bounded unique sample; once full this adds no scan.
					if (RenderDebug::Enabled() && t && fp_surface && 0 == xr_strcmp(s.name.c_str(), "s_hemi"))
					{
						static CTexture* seen[32] = {};
						static u32 seen_count = 0;
						bool known = seen_count >= u32(std::size(seen));
						for (u32 i = 0; !known && i < seen_count; ++i)
							known = seen[i] == t;
						if (!known)
						{
							seen[seen_count++] = t;
							u32 w = 0, h = 0, mips = 0, layers = 0, depth = 0;
							const BOOL shaped = TexturesVK.Shape(fp_surface, w, h, mips, layers, depth);
							RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
							    "VK s_hemi: '%s' image %p | shape %s %ux%u mips %u layers %u depth %u%s",
							    t->cName.c_str(), fp_surface, shaped ? "ok" : "missing", w, h, mips, layers, depth,
							    fp_name_fallback ? " [shader-name fallback]" : "");
						}
					}
					//	An unbound slot takes the stand-in whose view type
					//	matches what the shader declared; a bound one is
					//	checked the same way now - ViewFor substitutes the
					//	dim-correct stand-in instead of a real but wrong-typed
					//	view (VUID-vkCmdDrawIndexed-viewType-07752), and names
					//	the pass, stage, constant and slot when it does. This
					//	descriptor walk is the only place all four are in hand
					//	at once, which is why the attribution is filled here
					//	rather than instrumented per pass.
					//	CTexture's own cache of the answer first: it spares the
					//	registry lock and record probe on every rebuilt slot. A
					//	texture mid-load (vk_is_loading) or whose surface moved since
					//	the fill misses by construction - every pSurface write
					//	invalidates it (vkSH_Texture.cpp).
					//	vk_view_try_get is a seqlock read (loader workers invalidate the
					//	entry concurrently): it fails on a torn read, a mid-load texture
					//	or a surface mismatch, and the registry answers instead.
					u64 cached_view = 0;
					u32 cached_type = 0;
					if (fp_surface && t->vk_view_try_get((ID3DBaseTexture*)fp_surface, cached_view, cached_type) &&
					    r5_view_type_fits_dim(cached_type, s.dim))
					{
						img.imageView = (VkImageView)(uintptr_t)cached_view;
						++s_view_cache_hits;
						//	desc audit: every 16th hit, re-resolve through the
						//	registry and compare. A mismatch means a pSurface
						//	write missed invalidate_vk_view_cache() - heal it
						//	and say so, once per texture.
						if (RenderDebug::Enabled() && 0 == (s_view_cache_hits & 15))
						{
							const VkImageView truth = TexturesVK.ViewFor(fp_surface, s.dim);
							if (truth != img.imageView)
							{
								if (r5_slot_once(t->cName.c_str()))
									RendererLog(ELogCategory::Resource, ELogSeverity::Error,
									    ERendererLogVisibility::MainAndDedicated,
									    "VK desc audit: texture '%s' cached view %p != registry view %p "
									    "for image %p - a pSurface write skipped invalidate_vk_view_cache",
									    t->cName.c_str(), (void*)img.imageView, (void*)truth, (void*)fp_surface);
								t->invalidate_vk_view_cache();
								img.imageView = truth;
							}
						}
					}
					else
					{
						VK_ViewSlot who;
						who.pass = RenderScopeVK.PassName();
						//	Only these two stages carry a name outside DEBUG (see
						//	R_Backend.h); the rest report the stage alone.
						who.shader = (R5_SS_PIXEL == s.stage) ? ps_name
						    : (R5_SS_VERTEX == s.stage) ? vs_name : nullptr;
						who.resource = s.name.c_str();
						who.texture = t ? t->cName.c_str() : nullptr;
						who.slot = s.slot;
						who.stage = s.stage;
						VkImageViewType resolved_type = VK_IMAGE_VIEW_TYPE_MAX_ENUM;
						//	Token BEFORE the registry resolve: vk_view_publish drops the fill if
						//	anything wrote the entry (invalidate / another fill) since.
						const u32 view_token = fp_surface ? t->vk_view_token() : 0;
						img.imageView = fp_surface ? TexturesVK.ViewFor(fp_surface, s.dim, &who, &resolved_type)
						                            : TexturesVK.FallbackViewFor(s.dim);
						//	Fill only with a real view: resolved_type is MAX_ENUM
						//	for every stand-in (unknown image, dim mismatch), so
						//	those keep going through ViewFor and keep logging.
						//	publish re-checks loading and pSurface under the seqlock, so a
						//	Load/Unload/seq repoint that started while the view resolved
						//	never leaves a fill for the old surface behind.
						u32 published_token = 0;
						const bool published = fp_surface && VK_NULL_HANDLE != img.imageView &&
						    VK_IMAGE_VIEW_TYPE_MAX_ENUM != resolved_type &&
						    r5_view_type_fits_dim(resolved_type, s.dim) &&
						    t->vk_view_publish((ID3DBaseTexture*)fp_surface, u32(resolved_type),
						                       (u64)(uintptr_t)img.imageView, view_token, &published_token);
						//	A winning publish stores exactly the token it reports; fold that in
						//	only when nothing else wrote since the build-time read
						//	(view_token == fp_view_token). Any other write leaves the
						//	fingerprint behind, so the next draw re-resolves.
						if (published && view_token == fp_view_token)
							fp_view_token = published_token;
					}
					img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

					//	Two different silent failures end in the same stand-in:
					//	a slot the blender bound whose texture has no surface,
					//	and a slot the shader declares that the blender never
					//	bound at all. Deduped per distinct slot; see r5_slot_once.
					if (RenderDebug::Enabled() && t && VK_NULL_HANDLE == fp_surface && r5_slot_once(s.name.c_str()))
					{
						RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
							"VK slot: '%s' t%u is bound to texture '%s' with no surface (shader '%s')",
						    s.name.c_str(), s.index, t->cName.c_str(),
						    ps_name ? ps_name : (vs_name ? vs_name : "?"));
					}
					else if (RenderDebug::Enabled() && !t && r5_slot_once(s.name.c_str()))
					{
						RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
							"VK slot: '%s' t%u is declared by the shader but the "
						    "blender bound no texture there - reads as the %s stand-in "
						    "(shader '%s')",
						    s.name.c_str(), s.index,
						    (R_constant::VK_DIM_CUBE == s.dim) ? "cube" : "2D",
						    ps_name ? ps_name : (vs_name ? vs_name : "?"));
					}
				}
				else if (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == type)
				{
					//	Storage images belong to the compute path; no graphics
					//	shader in the r3 corpus declares one. The engine state
					//	for one exists (CBackend::textures_uav is per stage),
					//	but nothing here performs the GENERAL transition and the
					//	post-draw restore that a storage-image bind needs (and a
					//	transition cannot be recorded inside the open scope), so a
					//	real UAV is not bound. The binding is still statically
					//	used by the shader, so leaving it unwritten is
					//	VUID-vkCmdDraw-None-08114: it takes the storage-capable
					//	stand-in (resting in GENERAL permanently), which keeps the
					//	draw legal - writes land in the stand-in, reads see zero.
					r5_report_gap("graphics shader declares a UAV - bound to the storage stand-in");
					img.imageView = TexturesVK.FallbackViewForStorage(s.dim);
					img.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
					if (VK_NULL_HANDLE == img.imageView)
					{
						r5_report_gap("graphics UAV has no storage stand-in - draw skipped");
						out_count = 0;
						return FALSE;
					}
				}
				else
					continue;

				VkWriteDescriptorSet& w = out_writes[out_count];
				w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
				w.dstBinding = binding;
				w.descriptorCount = 1;
				w.descriptorType = type;
				w.pImageInfo = &img;

				if (out_entries)
				{
					out_entries[out_count] = VK_DescAssemblyCache::Entry();
					out_entries[out_count].is_buffer = FALSE;
					out_entries[out_count].stage = s.stage;
					out_entries[out_count].slot = s.slot;
					out_entries[out_count].type = type;
					out_entries[out_count].texture = fp_texture;
					out_entries[out_count].surface = fp_surface;
					out_entries[out_count].view_token = fp_view_token;
					out_entries[out_count].name_fallback = fp_name_fallback;
					out_entries[out_count].name_fallback_reg_gen = fp_reg_gen;
				}
				++out_count;
			}
		}

		// --- buffer resources -------------------------------------------
		//	StructuredBuffer / RWStructuredBuffer / Buffer<T> / RWBuffer<T> are
		//	declared in the layout (pso.buffers). A statically used binding left
		//	unwritten is VUID-vkCmdDraw-None-08114, so each takes either the live
		//	shader bus view the resolver answers for a Buffer<T> SRV (named by the
		//	alias CTexture the blender bound at the binding's slot, or by the
		//	declaring name) or HWVK's 16-byte zeroed dummy (reads zero, writes
		//	land in the dummy). A graphics-stage UAV never takes a live buffer:
		//	the bus writes its lanes from compute only, and a pixel-stage write
		//	would have no barrier. The list's shape never changes while this
		//	cache way is valid (it is keyed on the layout), but a live SRV's view
		//	does, so a partial walk re-resolves exactly the entries whose bit is
		//	set in partial_mask and only counts the rest. A missing dummy skips
		//	the draw.
		if (pso.buffers)
		{
			for (const VK_BufferBind& bb : *pso.buffers)
			{
				if (out_count >= R5_MaxDescriptorWrites)
				{
					r5_report_gap("buffer descriptor writes exceed storage - walks diverged from GetLayout");
					break;
				}
				if (partial && 0 == ((partial_mask >> out_count) & 1))
				{
					++out_count; // untouched cached entry
					continue;
				}

				const bool live_srv = !bb.uav && VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER == bb.type;
				VK_TexelBufferBinding live;
				const BOOL written = live_srv
					? r5_write_buffer_bind(bb, find_texture(bb.stage, bb.slot), out_buffers[out_count],
					                       out_views[out_count], out_writes[out_count], live)
					: r5_write_dummy_buffer(bb, out_buffers[out_count], out_writes[out_count]);
				if (!written)
				{
					r5_report_gap("buffer resource has no dummy buffer/view - draw skipped");
					out_count = 0;
					return FALSE;
				}
				//	A StructuredBuffer SRV reads the slice bound for it; the dummy write above
				//	already names out_buffers[out_count], so only the info changes.
				const bool structured_srv = r5_is_structured_srv(bb);
				const VkDescriptorBufferInfo* const slice = structured_srv ? r5_structured_srv_slice(bb) : nullptr;
				if (slice)
					out_buffers[out_count] = *slice;
				// a bus lane the script has not populated yet (or an optional mod is off) is the normal
				// dummy case; every other unresolved buffer is a missing binder
				else if (VK_NULL_HANDLE == live.view && !(live_srv && r5_is_bus_buffer_bind(bb, find_texture(bb.stage, bb.slot))))
					r5_report_gap("buffer resource has no draw-path binder - bound to the dummy buffer");

				if (out_entries)
				{
					out_entries[out_count] = VK_DescAssemblyCache::Entry();
					out_entries[out_count].is_buffer = FALSE;
					out_entries[out_count].type = bb.type;
					out_entries[out_count].stage = bb.stage;
					out_entries[out_count].slot = bb.slot;
					out_entries[out_count].bind = (live_srv || structured_srv) ? &bb : nullptr;
					out_entries[out_count].texel_view = live.view;
					out_entries[out_count].texel_token = live.token;
				}
				++out_count;
			}
		}
		return TRUE;
	};

	//	PER-PART VALIDITY: a buffer entry is refreshed from its live shadow
	//	unconditionally below and can never by itself force `full_rebuild` - see
	//	VK_DescAssemblyCache's PER-PART note above for why that still keeps the
	//	pushed list byte-identical to a full assemble(). An image/sampler entry
	//	is validated in full, and only a failed validation or a shader change
	//	forces the full walks below.
	BOOL full_rebuild = !same_shader;
	//	Image entries whose fingerprint failed this draw: bit i = dc.entries[i]
	//	(R5_MaxDescriptorWrites is 64, so a u64 covers every entry). Instead of
	//	the first failure forcing a whole-list assemble(), every failed entry is
	//	re-resolved on its own below - see assemble()'s PARTIAL MODE.
	u64 stale_mask = 0;
	u32 stale_count = 0;
	u32 buffer_entry_count = 0;
	if (!full_rebuild)
	{
		u64 reg_gen = 0;
		bool reg_gen_read = false;
		for (u32 i = 0; i < dc.write_count; ++i)
		{
			const VK_DescAssemblyCache::Entry& e = dc.entries[i];
			if (e.is_buffer)
			{
				++buffer_entry_count; // buffer entries are always the leading run of the list
				continue; // refreshed below regardless of validity - never forces a rebuild
			}
			if (e.bind && r5_is_structured_srv(*e.bind))
			{
				//	A StructuredBuffer SRV: the entry holds the slice bound when it was
				//	built, or the dummy. Either can change from one draw to the next.
				const VkDescriptorBufferInfo* const slice = r5_structured_srv_slice(*e.bind);
				const VkDescriptorBufferInfo& have = dc.buffers[i];
				const bool same = slice
					? (have.buffer == slice->buffer && have.offset == slice->offset && have.range == slice->range)
					: (have.buffer == HWVK.dummy_buffer);
				if (!same)
				{
					stale_mask |= u64(1) << i;
					++stale_count;
				}
				continue;
			}
			if (e.bind)
			{
				//	Dependency 9: a graphics Buffer<T> SRV. Re-resolve through the same
				//	call the walk makes; the view and the creation token must both
				//	match what the entry was built from (a buffer recreated under a
				//	recycled VkBufferView handle moves the token).
				VK_TexelBufferBinding lb;
				r5_resolve_texel_bind(*e.bind, find_texture(e.stage, e.slot), lb);
				if (lb.view != e.texel_view || lb.token != e.texel_token)
				{
					stale_mask |= u64(1) << i;
					++stale_count;
				}
				continue;
			}
			if (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE != e.type)
			{
				//	VK_DESCRIPTOR_TYPE_SAMPLER: nothing to re-check on the most recently used
				//	way - dependency 6. A restored way re-reads the live VkSampler instead of
				//	trusting `state`'s pointer identity across draws that used other states.
				if (restored && VK_DESCRIPTOR_TYPE_SAMPLER == e.type)
				{
					VkSampler live = find_sampler(e.stage, e.slot);
					if (VK_NULL_HANDLE == live)
						live = TexturesVK.FallbackSampler();
					if (live != dc.images[i].sampler)
					{
						stale_mask |= u64(1) << i;
						++stale_count;
					}
				}
				continue;
			}

			CTexture* slot_t = find_texture(e.stage, e.slot);
			CTexture* t = nullptr; // the texture this entry's descriptor names, if it is still valid
			bool stale = false;
			if (e.name_fallback)
			{
				//	Dependency 8. The slot was null when this entry was built and the
				//	name lookup (find-only, registry-backed) resolved `e.texture`
				//	(possibly null). That result stays valid while: the slot is STILL
				//	null (a bound slot wins over the name), the registry generation is
				//	unchanged (no texture registered or died since - the only way the
				//	lookup could answer differently), and, below, the resolved
				//	texture's surface is unchanged.
				if (!reg_gen_read)
				{
					reg_gen = s_resource_manager ? s_resource_manager->TextureRegistryGen() : 0;
					reg_gen_read = true;
				}
				if (slot_t || e.name_fallback_reg_gen != reg_gen)
					stale = true;
				else
					t = e.texture;
			}
			else if (!slot_t || slot_t != e.texture)
				stale = true;
			else
				t = slot_t;

			if (!stale && t)
			{
				const VkImage new_surface = (VkImage)t->surface_get_for_bind();
				if (new_surface != e.surface || t->vk_view_token() != e.view_token)
					stale = true;
				else
				{
					//	Entry validated: this exact texture is reused for this
					//	draw without a full assemble() - still evaluated for the
					//	descriptor, so it must not read as stale (see
					//	vkSH_Texture.h's MarkUsedThisFrame comment).
					MarkUsedThisFrame(t);
				}
			}
			if (stale)
			{
				stale_mask |= u64(1) << i;
				++stale_count;
			}
		}

		if (stale_count)
		{
			//	Same shader (ctable/layout/samplers/state/sampler generation), so the
			//	write list's shape is unchanged and only texture slots moved: re-resolve
			//	just the failed SAMPLED_IMAGE entries in place. Anything that does not
			//	line up (the walk ends somewhere other than the cached count) falls back
			//	to the full rebuild below, which rewrites everything.
			u32 walked = 0;
			const BOOL ok = assemble(dc.buffers, dc.images, dc.views, dc.writes, dc.entries, walked, stale_mask,
			    buffer_entry_count);
			if (!ok || walked != dc.write_count)
				full_rebuild = TRUE;
		}
	}

	if (full_rebuild)
	{
		if (!assemble(dc.buffers, dc.images, dc.views, dc.writes, dc.entries, dc.write_count, 0, 0))
		{
			dh.valid = FALSE;
			return FALSE;
		}
		dh.ctable_uid = ctable ? ctable->vk_uid.value : 0;
		dh.samplers = pso.samplers;
		dh.state_uid = draw_state ? draw_state->uid : 0;
		dh.layout = pso.layout;
		dh.sampler_generation = s_sampler_sweep_gen;
		dh.valid = TRUE;
	}
	else
	{
		//	Image entries need no refresh on a hit: each was validated above (a stale one
		//	was re-resolved or forced the full rebuild), so only the reused count moves.
		//	Refresh every buffer entry in place. dc.writes[i].pBufferInfo
		//	already points at dc.buffers[i] - set once, the draw this entry
		//	was first appended - so overwriting this struct's contents is
		//	sufficient; the write itself names the same binding/type it
		//	always did (dependency 1: unchanged while `same_shader` holds)
		//	and does not need touching. Mirrors assemble()'s own buffer loop
		//	exactly - same upload-or-not branch - so
		//	a refreshed entry is byte-identical to what a full assemble() of
		//	this same live state would have produced.
		for (u32 i = 0; i < buffer_entry_count; ++i)
		{
			VK_DescAssemblyCache::Entry& e = dc.entries[i];
			//	A palette set for this draw (vkSkinBones.h) is bound in place of the shadow.
			if (const VK_SkinBind* skin = vk_skin_pending_for(e.shadow))
			{
				dc.buffers[i] = {skin->buffer, skin->offset, R5_SKIN_BLOCK_BYTES};
				continue;
			}
			VK_ConstantBufferShadow& shadow = *e.shadow;
			u32 offset = shadow.RingOffset();
			VkBuffer offset_buffer = shadow.RingBuffer();
			if (shadow.Changed() || shadow.RingFrame() != Device.dwFrame ||
			    shadow.RingSize() < shadow.ActiveSize())
			{
				void* dst = ConstantRingVK.Alloc(shadow.ActiveSize(), offset, offset_buffer);
				if (!dst)
				{
					//	Ring genuinely full - the same failure assemble()
					//	itself would hit walking this slot, and the same
					//	response: drop the draw.
					r5_report_gap("constant ring slice full - draw skipped");
					dh.valid = FALSE;
					return FALSE;
				}
				memcpy(dst, shadow.Data(), shadow.ActiveSize());
				shadow.MarkUploaded(offset_buffer, offset, Device.dwFrame, shadow.ActiveSize());
			}
			dc.buffers[i] = {offset_buffer, offset, shadow.ActiveSize()};
		}
	}

	//	VERIFICATION MODE (dxdebug only, compare-only, SAMPLED 1-in-64 -
	//	R5_DescAuditSampleMask): only reachable when the fast path above
	//	avoided a full assemble() - the `if (full_rebuild)` branch already IS
	//	the real walk, comparing it against itself would only prove memcpy
	//	works. Re-runs it into scratch storage and diffs the result against
	//	what the fast path is about to let the push section below reuse.
	//	None of assemble()'s Alloc()/memcpy/MarkUploaded side effects can
	//	fire here for a buffer entry: the refresh above already re-tested
	//	and, if needed, acted on the exact same condition against the exact
	//	same live shadow a few lines up, so MarkUploaded already cleared
	//	Changed() and this rerun takes the no-reupload branch.
	//	A draw that took the partial path is audited at 1-in-8 of such draws on top of
	//	the ordinary 1-in-64 of every non-full draw: the partial rewrite is the newest
	//	way an entry can end up wrong, and its draws are far rarer than clean ones.
	static u32 s_desc_partial_audit_counter = 0;
	const bool partial_audit = RenderDebug::Enabled() && stale_count && !full_rebuild && 0 == (s_desc_partial_audit_counter++ & 7);
	//	A restored way (cache hit on a non-MRU way) is audited at 1-in-8 as well: it is the
	//	newest way a list can be reused, and restores are a small fraction of draws.
	static u32 s_desc_hit_audit_counter = 0;
	const bool hit_audit = RenderDebug::Enabled() && restored && !full_rebuild && 0 == (s_desc_hit_audit_counter++ & 7);
	//	Hoisted out of the condition so the STALE line below can say which sampling rule fired.
	//	The counter still ticks exactly once per (dxdebug && !full_rebuild) draw; partial_audit
	//	and hit_audit already carry both of those operands.
	const bool audit_sampled =
	    RenderDebug::Enabled() && !full_rebuild && 0 == (s_desc_audit_counter++ & R5_DescAuditSampleMask);
	if (audit_sampled || partial_audit || hit_audit)
	{
		static VkDescriptorBufferInfo s_verify_buffers[R5_MaxDescriptorWrites];
		static VkDescriptorImageInfo s_verify_images[R5_MaxDescriptorWrites];
		static VkBufferView s_verify_views[R5_MaxDescriptorWrites];
		static VkWriteDescriptorSet s_verify_writes[R5_MaxDescriptorWrites];
		//	Fingerprints of the live re-resolve, recorded only so the STALE line can say what the
		//	walk saw (texture, surface, name-fallback); assemble() writes them and reads nothing back.
		static VK_DescAssemblyCache::Entry s_verify_entries[R5_MaxDescriptorWrites];
		u32 verify_count = 0;
		const BOOL verify_ok = assemble(s_verify_buffers, s_verify_images, s_verify_views, s_verify_writes, s_verify_entries, verify_count, 0, 0);

		BOOL mismatch = !verify_ok || (verify_count != dc.write_count);
		u32 bad_index = ~0u;
		for (u32 i = 0; !mismatch && i < verify_count; ++i)
		{
			if (s_verify_writes[i].dstBinding != dc.writes[i].dstBinding ||
			    s_verify_writes[i].descriptorType != dc.writes[i].descriptorType)
			{
				mismatch = TRUE;
				bad_index = i;
				break;
			}
			if (s_verify_writes[i].pBufferInfo)
			{
				if (0 != memcmp(&s_verify_buffers[i], &dc.buffers[i], sizeof(VkDescriptorBufferInfo)))
				{
					mismatch = TRUE;
					bad_index = i;
					break;
				}
			}
			else if (s_verify_writes[i].pImageInfo)
			{
				if (!r5_image_info_equal(s_verify_images[i], dc.images[i]))
				{
					mismatch = TRUE;
					bad_index = i;
					break;
				}
			}
			else if (s_verify_writes[i].pTexelBufferView)
			{
				//	Compared by value: the dummy's write names an HWVK member, a live one names
				//	views[i], and a stale cached view is the fault this audit exists to catch.
				if (!dc.writes[i].pTexelBufferView || *s_verify_writes[i].pTexelBufferView != *dc.writes[i].pTexelBufferView)
				{
					mismatch = TRUE;
					bad_index = i;
					break;
				}
			}
		}
		//	Stream-race classification. Every differing entry must be a SAMPLED_IMAGE
		//	whose cached side is the stand-in for a texture that had NO surface when this draw
		//	resolved it, and whose live side is that same texture's real surface, now loaded:
		//	the texture finished streaming between this draw's validation (which re-reads
		//	surface_get_for_bind() for every non-fallback image entry, every draw) and the audit's
		//	second resolve. Anything else - a buffer, a binding/type/count change, a name-fallback
		//	entry, a different texture, a nonzero cached surface, a layout or sampler difference, a
		//	texture not yet loaded - keeps the STALE error path below.
		if (mismatch && verify_ok && verify_count == dc.write_count)
		{
			BOOL stream_race = TRUE, any_image_diff = FALSE;
			for (u32 i = 0; stream_race && i < verify_count; ++i)
			{
				const VkWriteDescriptorSet& cw = dc.writes[i];
				const VkWriteDescriptorSet& lw = s_verify_writes[i];
				if (lw.dstBinding != cw.dstBinding || lw.descriptorType != cw.descriptorType)
				{
					stream_race = FALSE;
					break;
				}
				if (lw.pBufferInfo)
				{
					if (0 != memcmp(&s_verify_buffers[i], &dc.buffers[i], sizeof(VkDescriptorBufferInfo)))
						stream_race = FALSE;
					continue;
				}
				if (!lw.pImageInfo || r5_image_info_equal(s_verify_images[i], dc.images[i]))
					continue;
				any_image_diff = TRUE;
				const VkDescriptorImageInfo& ci = dc.images[i];
				const VkDescriptorImageInfo& li = s_verify_images[i];
				const VK_DescAssemblyCache::Entry& ce = dc.entries[i];
				const VK_DescAssemblyCache::Entry& le = s_verify_entries[i];
				CTexture* lt = le.texture;
				const VK_SamplerBind* sb = nullptr;
				if (pso.samplers)
					for (const VK_SamplerBind& s : *pso.samplers)
						if (s.binding == cw.dstBinding && s.type == cw.descriptorType)
						{
							sb = &s;
							break;
						}
				const VkImageView standin = sb ? TexturesVK.FallbackViewFor(sb->dim) : VK_NULL_HANDLE;
				stream_race = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == cw.descriptorType && lt && ce.texture == lt &&
				    !ce.name_fallback && !le.name_fallback && VK_NULL_HANDLE == ce.surface &&
				    VK_NULL_HANDLE != le.surface && standin && ci.imageView == standin && li.imageView != standin &&
				    ci.imageLayout == li.imageLayout && ci.sampler == li.sampler && lt->flags.bLoaded.load() &&
				    !lt->vk_is_loading() && (VkImage)lt->surface_get_raw() == le.surface;
			}
			if (stream_race && any_image_diff)
				mismatch = FALSE;
		}
		if (mismatch)
		{
			//	Budgeted: a dependency miss is systematic, one line per way kind is plenty.
			static u32 s_stale_logged = 0;
			if (s_stale_logged < 16)
			{
				++s_stale_logged;
				//	Detail of the FIRST mismatching entry, appended after the original text so log
				//	parsers keyed on that prefix keep matching. Handles print raw (%llx); "cached" is
				//	what the draw would have pushed, "live" is the audit's own re-resolve a moment later.
				auto hv = [](auto v) -> unsigned long long { return (unsigned long long)(uintptr_t)v; };
				auto dtype_name = [](VkDescriptorType t) -> const char*
				{
					switch (t)
					{
					case VK_DESCRIPTOR_TYPE_SAMPLER: return "SAMPLER";
					case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "SAMPLED_IMAGE";
					case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "STORAGE_IMAGE";
					case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "UNIFORM_BUFFER";
					default: return "OTHER";
					}
				};
				string2048 detail;
				detail[0] = 0;
				if (!verify_ok)
					xr_strcpy(detail, "live re-resolve failed (constant ring full)");
				else if (verify_count != dc.write_count || bad_index >= verify_count)
					xr_sprintf(detail, "list shape differs: cached %u writes, live %u (no single bad entry)",
					    dc.write_count, verify_count);
				else
				{
					const VkWriteDescriptorSet& cw = dc.writes[bad_index];
					const VkWriteDescriptorSet& lw = s_verify_writes[bad_index];
					const VK_DescAssemblyCache::Entry& ce = dc.entries[bad_index];
					const VK_DescAssemblyCache::Entry& le = s_verify_entries[bad_index];
					if (lw.dstBinding != cw.dstBinding || lw.descriptorType != cw.descriptorType)
						xr_sprintf(detail, "set 1 binding differs: cached %u %s, live %u %s",
						    cw.dstBinding, dtype_name(cw.descriptorType), lw.dstBinding,
						    dtype_name(lw.descriptorType));
					else if (lw.pTexelBufferView)
					{
						xr_sprintf(detail,
						    "set 1 binding %u %s (texel buffer entry, resource '%s') | cached view %llx token %llu | "
						    "live view %llx token %llu",
						    cw.dstBinding, dtype_name(cw.descriptorType),
						    ce.bind ? ce.bind->name.c_str() : "?", hv(ce.texel_view), (unsigned long long)ce.texel_token,
						    hv(le.texel_view), (unsigned long long)le.texel_token);
					}
					else if (lw.pBufferInfo)
					{
						const VkDescriptorBufferInfo& cb = dc.buffers[bad_index];
						const VkDescriptorBufferInfo& lb = s_verify_buffers[bad_index];
						const VK_ConstantBufferShadow* sh = ce.shadow;
						xr_sprintf(detail,
						    "set 1 binding %u %s (cbuffer entry) | cached buffer %llx offset %llu range %llu | "
						    "live buffer %llx offset %llu range %llu | shadow %p ring frame %u size %u active %u "
						    "changed %d (live shadow %p)",
						    cw.dstBinding, dtype_name(cw.descriptorType), hv(cb.buffer), (unsigned long long)cb.offset,
						    (unsigned long long)cb.range, hv(lb.buffer), (unsigned long long)lb.offset,
						    (unsigned long long)lb.range, (const void*)sh, sh ? sh->RingFrame() : 0u,
						    sh ? sh->RingSize() : 0u, sh ? sh->ActiveSize() : 0u, sh ? int(sh->Changed()) : -1,
						    (const void*)le.shadow);
					}
					else
					{
						const VkDescriptorImageInfo& ci = dc.images[bad_index];
						const VkDescriptorImageInfo& li = s_verify_images[bad_index];
						const VK_SamplerBind* sb = nullptr;
						if (pso.samplers)
							for (const VK_SamplerBind& s : *pso.samplers)
								if (s.binding == cw.dstBinding && s.type == cw.descriptorType)
								{
									sb = &s;
									break;
								}
						const VkImageView standin = sb ? TexturesVK.FallbackViewFor(sb->dim) : VK_NULL_HANDLE;
						//	The cached texture is only dereferenced when it is the very texture the live walk
						//	resolved (validated this draw); otherwise its pointer is printed bare.
						CTexture* lt = le.texture;
						const bool same_tex = ce.texture == le.texture;
						//	Consistent snapshot of the texture's view cache entry (seqlock), same
						//	dereference rule as `lt` above.
						ID3DBaseTexture* peek_surface = nullptr;
						u64 peek_view = 0;
						u32 peek_type = 0;
						const bool peek_ok = lt && lt->vk_view_peek(peek_surface, peek_view, peek_type);
						xr_sprintf(detail,
						    "set 1 binding %u %s resource '%s' stage %u slot %u | texture cached %p '%s' live %p '%s' | "
						    "surface cached %llx live %llx raw-now %llx | name-fallback cached %d live %d reg-gen "
						    "cached %llu live %llu | view cached %llx live %llx stand-in %d/%d | layout cached %d live %d | "
						    "sampler cached %llx live %llx | differs: sampler %d view %d layout %d | "
						    "texture state loading %d loaded %d view-cache surface %llx view %llx",
						    cw.dstBinding, dtype_name(cw.descriptorType), sb ? sb->name.c_str() : "?",
						    u32(ce.stage), u32(ce.slot), (void*)ce.texture,
						    (same_tex && lt) ? lt->cName.c_str() : "<n/a>", (void*)le.texture,
						    lt ? lt->cName.c_str() : "<none>", hv(ce.surface), hv(le.surface),
						    lt ? hv(lt->surface_get_raw()) : 0ull, int(ce.name_fallback), int(le.name_fallback),
						    (unsigned long long)ce.name_fallback_reg_gen, (unsigned long long)le.name_fallback_reg_gen,
						    hv(ci.imageView), hv(li.imageView),
						    (standin && ci.imageView == standin) ? 1 : (standin ? 0 : -1),
						    (standin && li.imageView == standin) ? 1 : (standin ? 0 : -1), int(ci.imageLayout),
						    int(li.imageLayout), hv(ci.sampler), hv(li.sampler), int(ci.sampler != li.sampler),
						    int(ci.imageView != li.imageView), int(ci.imageLayout != li.imageLayout),
						    lt ? int(lt->vk_is_loading()) : -1, lt ? int(lt->flags.bLoaded.load()) : -1,
						    peek_ok ? hv(peek_surface) : 0ull, peek_ok ? (unsigned long long)peek_view : 0ull);
					}
				}
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK desc cache: STALE list on %s (way %u, entry %d of %u, verify count %u, shader '%s') - "
				    "an input of the assembled descriptor list is not covered by the cache's checks | "
				    "frame %u pass '%s' ps '%s' vs '%s' audit %s%s%s stale-entries-this-draw %u buffer-entries %u | %s",
				    restored ? "a cache hit (restored way)" : "the most recently used way", way_index,
				    int(bad_index), dc.write_count, verify_count, ps_name ? ps_name : (vs_name ? vs_name : "?"),
				    frame_now, RenderScopeVK.PassName() ? RenderScopeVK.PassName() : "?", ps_name ? ps_name : "?",
				    vs_name ? vs_name : "?", audit_sampled ? "[1-in-64]" : "", partial_audit ? "[partial 1-in-8]" : "",
				    hit_audit ? "[restore 1-in-8]" : "", stale_count, buffer_entry_count, detail);
			}
		}
	}

	// --- set 0 (canonical samplers) -----------------------------------------
	//	Bound once per command buffer, and again only when the set itself was
	//	rebuilt by a console aniso/bias change. Every graphics layout names the
	//	same VkDescriptorSetLayout at set 0 and set 0 is the lowest set, so
	//	neither a pipeline bind nor the set-1 push below (through any layout)
	//	ever disturbs it, and rebinding it through the current layout leaves a
	//	set 1 recorded under another compatible layout valid (the binding rule
	//	only disturbs HIGHER sets, and only when the replaced set was bound
	//	through an incompatible layout - never the case here). Nothing is
	//	written per draw - the set is complete when it is allocated.
	{
		const VkDescriptorSet canon = SamplerCacheVK.CanonSet();
		if (c.canon_set != canon)
		{
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_CANON, 1,
			                        &canon, 0, nullptr);
			c.canon_set = canon;
		}
	}

	// --- set 1 (per-draw push set) -------------------------------------------
	//	The push itself reads dc.writes/dc.write_count: whether `dc` was just
	//	rebuilt above or reused unchanged, it names exactly what this draw's
	//	shader needs. VK_DrawStateCache::DescriptorDelta still
	//	runs every draw: it answers a DIFFERENT question (does the command
	//	buffer already hold this content), which a clean assembly does not
	//	answer by itself - a cmd/scope reset or an intervening pipeline bind
	//	can drop that memo while this cache's own list stays perfectly valid.
	//	pso.set0 means set 1 is a normal set layout because the shader
	//	declares more bindings than maxPushDescriptors: the same write list is
	//	written into a set allocated from this frame slot's pool and bound,
	//	instead of pushed. The by-value memo applies unchanged - an identical
	//	list under the same layout means the command buffer already has a set
	//	with this content bound, so neither the allocation nor the bind repeats.
	//	Layouts with set0 == nullptr (every shader of <= maxPushDescriptors
	//	bindings) never leave the push branch below.
	if (dc.write_count || pso.set0)
	{
		//	The uniform-buffer writes are the leading run of the list: assemble()
		//	walks the cbuffers before the textures, samplers and buffer views, and
		//	only those entries are is_buffer. An allocated set is written whole
		//	into a fresh set per miss, so it reports no leading run and never
		//	takes the partial push.
		u32 buffer_writes = 0;
		if (!pso.set0)
			while (buffer_writes < dc.write_count && dc.entries[buffer_writes].is_buffer)
				++buffer_writes;
		const VK_DrawStateCache::DescPush push =
		    c.DescriptorDelta(pso.layout, dc.writes, dc.write_count, buffer_writes);
		if (VK_DrawStateCache::DescPush_Buffers == push)
		{
			//	Only the per-object constant offsets moved. Set 1 is still the push
			//	set recorded under this layout, so the texture and sampler writes
			//	after the leading run stay in place.
			HWVK.vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_DRAW,
			                            buffer_writes, dc.writes);
			c.BuffersRecorded(dc.writes, buffer_writes);
		}
		else if (VK_DrawStateCache::DescPush_All == push)
		{
			if (pso.set0)
			{
				const VkDescriptorSet set0 = FrameLoopVK.AllocSet0(*pso.set0);
				if (VK_NULL_HANDLE == set0)
				{
					//	AllocSet0 already logged it and noted a hard failure.
					//	Exhaustion of a pool never reaches here - it
					//	grows a new one - so this is a genuine driver failure.
					r5_report_gap("per-draw fallback descriptor set unavailable - draw skipped");
					return FALSE;
				}
				//	dstSet is the only field that differs from the push form; the
				//	cached list is rewritten in place (push ignores it, and the
				//	memo and the audit never read it).
				for (u32 i = 0; i < dc.write_count; ++i)
					dc.writes[i].dstSet = set0;
				if (dc.write_count)
					vkUpdateDescriptorSets(HWVK.device, dc.write_count, dc.writes, 0, nullptr);
				vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_DRAW, 1,
				                        &set0, 0, nullptr);
			}
			else
				HWVK.vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_DRAW,
				                            dc.write_count, dc.writes);
			c.DescriptorsRecorded(pso.layout, dc.writes, dc.write_count, buffer_writes);
		}
	}
	//	A draw that pushes nothing changes nothing, so the memo keeps naming what
	//	the buffer holds and is deliberately left alone here.

	// --- geometry ----------------------------------------------------------
	R5_DrawPrep::BindGeometry(dp, indexed);

	return TRUE;
}

void vk_submit_draw(u32 count, u32 first, u32 baseVertex, BOOL indexed)
{
	if (!RCache.PrepareDrawVK(indexed))
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (indexed)
		vkCmdDrawIndexed(cmd, count, 1, first, baseVertex, 0);
	else
		vkCmdDraw(cmd, count, 1, first, 0);

	++DrawStatsVK.draws;
}

void vk_submit_draw_instanced(u32 indexCount, u32 firstIndex, u32 baseVertex, u32 instanceCount, u32 firstInstance)
{
	if (!RCache.PrepareDrawVK(TRUE))
		return;

	vkCmdDrawIndexed(FrameLoopVK.current().cmd, indexCount, instanceCount, firstIndex, baseVertex, firstInstance);

	++DrawStatsVK.draws;
}

// ---------------------------------------------------------------------------
// 5B: grouped submission. See vk_submit_draw_group in vkDraw.h.
// ---------------------------------------------------------------------------
void vk_submit_draw_group(const VkDrawArgs* a, u32 n)
{
	if (!a || !n)
		return;

	if (!RCache.PrepareDrawVK(TRUE))
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;

	//	The direct-draw loop below also takes whatever the indirect path leaves
	//	over: n < 2, no multi-draw-indirect feature, or the indirect ring full.
	u32 done = 0;
	if (n >= 2 && HWVK.has_multi_draw_indirect)
	{
		const u32 max_k = _max(1u, HWVK.physical_device_props.limits.maxDrawIndirectCount);
		while (done < n)
		{
			const u32 k = _min(n - done, max_k);
			VkDeviceSize offset = 0;
			VkDrawIndexedIndirectCommand* cmds =
			    static_cast<VkDrawIndexedIndirectCommand*>(IndirectRingVK.Alloc(k, offset));
			if (!cmds)
				break;
			for (u32 j = 0; j < k; ++j)
			{
				const VkDrawArgs& d = a[done + j];
				VkDrawIndexedIndirectCommand& c = cmds[j];
				c.indexCount = 3 * d.PC;
				c.instanceCount = 1;
				c.firstIndex = d.startI;
				c.vertexOffset = s32(d.baseV);
				c.firstInstance = 0;
			}
			vkCmdDrawIndexedIndirect(cmd, IndirectRingVK.buffer, offset, k, sizeof(VkDrawIndexedIndirectCommand));
			done += k;
		}
	}

	for (u32 i = done; i < n; ++i)
		vkCmdDrawIndexed(cmd, 3 * a[i].PC, 1, a[i].startI, s32(a[i].baseV), 0);

	DrawStatsVK.draws += n;
}

// ---------------------------------------------------------------------------
// Dispatch. No VK_DrawStateCache-style elision: that cache earns its keep
// against the thousands of draws a command buffer records every frame, and a
// compute dispatch is nowhere near that frequent (one or two SSFX passes), so
// assembling and pushing every time is the right amount of machinery here.
// ---------------------------------------------------------------------------
//	Collects the image barriers one dispatch needs into a single
//	vkCmdPipelineBarrier2 instead of one call per image; the final
//	Flush also carries the dispatch's buffer barriers, so a dispatch records one
//	barrier call before and one after. Each Add
//	asks both registries for the barrier(s) it would have recorded (neither
//	records anything, and each ignores an image it does not own or that already
//	rests in the wanted layout) and queues them; Flush emits the lot. An image
//	that is already queued in this batch flushes it first, so two transitions of
//	one image (a kernel that binds the same surface as t# and u#) still reach
//	the GPU as separate, ordered barriers exactly like the per-call sequence did.
//	The layout bookkeeping each registry does at Add time is unchanged.
struct R5_ComputeBarrierBatch
{
	enum { Cap = 32 };
	VkImageMemoryBarrier2 barriers[Cap];
	VkImage queued[Cap];
	u32 count = 0;
	u32 queued_count = 0;

	void Flush(VkCommandBuffer cmd, const VkBufferMemoryBarrier2* buffer_barriers = nullptr, u32 buffer_count = 0,
	           const VkMemoryBarrier2* memory_barrier = nullptr)
	{
		if (!count && !buffer_count && !memory_barrier)
			return;
		VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
		di.memoryBarrierCount = memory_barrier ? 1u : 0u;
		di.pMemoryBarriers = memory_barrier;
		di.bufferMemoryBarrierCount = buffer_count;
		di.pBufferMemoryBarriers = buffer_barriers;
		di.imageMemoryBarrierCount = count;
		di.pImageMemoryBarriers = barriers;
		vkCmdPipelineBarrier2(cmd, &di);
		count = 0;
		queued_count = 0;
	}

	void Add(VkCommandBuffer cmd, VkImage image, BOOL writing)
	{
		if (VK_NULL_HANDLE == image)
			return;
		for (u32 i = 0; i < queued_count; ++i)
			if (queued[i] == image)
			{
				Flush(cmd);
				break;
			}
		//	Each registry appends at most 2 barriers for one image.
		if (count + 4 > u32(Cap))
			Flush(cmd);
		const u32 before = count;
		count += RenderTargetsVK.AppendTransitionForCompute(image, writing, barriers + count);
		count += TexturesVK.AppendTransitionForCompute(image, writing, barriers + count);
		if (count != before)
			queued[queued_count++] = image;
	}
};

//	Compute chain (vk_compute_chain_begin/end): the dispatches of one multi-run pass bind the
//	same storage images every run, so they stay in GENERAL between runs instead of bouncing to
//	SHADER_READ_ONLY and back. `images` are the ones left in GENERAL (restored at the end);
//	while any is held, the next dispatch needs an explicit compute-to-compute barrier where
//	the layout round trip would otherwise order the two.
static struct R5_ComputeChain
{
	bool active = false;
	u32 count = 0;
	VkImage images[R5_ComputeBarrierBatch::Cap];
} s_compute_chain;

void vk_compute_chain_begin()
{
	VERIFY(!s_compute_chain.active && 0 == s_compute_chain.count);
	s_compute_chain.active = true;
	s_compute_chain.count = 0;
}

void vk_compute_chain_end()
{
	R5_ComputeChain& c = s_compute_chain;
	c.active = false;
	if (!c.count)
		return;
	//	No recording frame (device lost / reset between begin and end): the images are being
	//	torn down with it, so there is nothing to restore into; drop the list.
	if (!FrameLoopVK.m_frame_valid)
	{
		c.count = 0;
		return;
	}
	//	Same restore the per-dispatch path records, now once after the last run: the source
	//	scope is the GENERAL one (compute storage write|read), which covers every run.
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
	{
		c.count = 0;
		return;
	}
	R5_ComputeBarrierBatch restore;
	for (u32 i = 0; i < c.count; ++i)
		restore.Add(cmd, c.images[i], FALSE);
	restore.Flush(cmd);
	c.count = 0;
}

//	One buffer barrier for a live shader bus texel buffer a dispatch binds.
//	`pre` (a buffer the dispatch writes): every earlier reader and writer of any
//	stage - earlier dispatches, draws of this and the previous frames, copies,
//	indirect reads - against this dispatch's reads and writes, which covers
//	write-after-read and write-after-write. Not needed for a buffer the dispatch
//	only reads: its writers (a dispatch, an upload, a fill) each end with their own
//	barrier into every consumer stage. `post` (a buffer the dispatch wrote): the
//	storage writes against every consumer, the later shader stages, copies for a
//	readback and indirect reads.
static VkPipelineStageFlags2 r5_texel_buffer_stages()
{
	return HWVK.UploadConsumerStages() | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
}

static void r5_texel_buffer_barrier(VkBufferMemoryBarrier2& b, VkBuffer buffer, BOOL post)
{
	b = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
	const VkAccessFlags2 all = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
		VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
	if (post)
	{
		b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		b.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
		b.dstStageMask = r5_texel_buffer_stages();
		b.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
			VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
	}
	else
	{
		b.srcStageMask = r5_texel_buffer_stages();
		b.srcAccessMask = all;
		b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		b.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	}
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.buffer = buffer;
	b.offset = 0;
	b.size = VK_WHOLE_SIZE;
}

//	The one dispatch implementation behind vk_submit_dispatch and
//	vk_submit_dispatch_indirect: same close-the-scope, pipeline, descriptor and
//	UAV-restore path; only the final command (and the args barrier) differs.
static void r5_dispatch_common(VkShaderModule cs, const R_constant_table* ctable,
                               CTexture* const* textures_cs, CTexture* const* uav_cs,
                               const vkState* state,
                               VK_ConstantBufferShadow* const* compute_constants,
                               u32 groupsX, u32 groupsY, u32 groupsZ,
                               BOOL indirect, VkBuffer args_buf, VkDeviceSize args_offset)
{
	//	CBackend cannot name R5_VK_StageOrdinal (shared header), so the UAV
	//	array's stage count is written out there; it has to match the ordinal
	//	the callers index it with.
	static_assert(CBackend::mtMaxUAVStages == R5_VK_STAGE_COUNT,
	              "CBackend::textures_uav must have one row per Vulkan resource stage");
	//	No recording command buffer outside a valid frame (skipped or minimized
	//	frame, device loss): the same window every other R5 pass gates on.
	if (!FrameLoopVK.m_frame_valid)
		return;
	if (VK_NULL_HANDLE == cs)
	{
		r5_report_gap("dispatch reached the backend with no compute shader bound");
		return;
	}
	if (indirect && (VK_NULL_HANDLE == args_buf || 0 != (args_offset & 3)))
	{
		r5_report_gap("indirect dispatch has no args buffer or an unaligned offset - dispatch skipped");
		return;
	}

	r5_sync_sampler_generation();

	//	vkCmdDispatch is illegal inside a vkCmdBeginRendering scope
	//	(VUID-vkCmdDispatch-renderpass). A graphics phase can leave one open
	//	when a compute pass runs between its draws, so close it here rather
	//	than assert - the next set_RT/ApplyRTandZB reopens whatever it needs,
	//	exactly as set_RT_present already does at the swapchain boundary.
	//
	//	The pass identity is read BEFORE that close, because closing is what
	//	destroys it: End() nulls m_pass_name, and the clear-arm fallback stops
	//	speaking for a scope that is no longer open (VK_RenderScope::PassName).
	//	Read here it names the phase this dispatch runs inside; read after the
	//	End() below it would name nothing, or last frame's leftover latch.
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	const LPCSTR dispatch_pass = RenderScopeVK.PassName();
	if (RenderScopeVK.IsOpen())
	{
		RenderScopeVK.End(cmd);
		RCache.invalidate_RT();
	}

	VK_PipelineManager::Entry pso = PipelineManagerVK.GetCompute(cs, ctable);
	if (VK_NULL_HANDLE == pso.pipeline)
	{
		r5_report_gap("no compute pipeline for the recorded state - dispatch skipped");
		return;
	}

	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pso.pipeline);

	enum { MaxWrites = R5_MaxDescriptorWrites };
	VkDescriptorBufferInfo buffers[MaxWrites];
	VkDescriptorImageInfo images[MaxWrites];
	VkBufferView views[MaxWrites]; // what a live texel-buffer write's pTexelBufferView names
	VkWriteDescriptorSet writes[MaxWrites];
	u32 write_count = 0;

	//	Live shader bus buffers this dispatch binds (the resolver answered), with
	//	whether the binding is a storage one. Barriers around the dispatch are
	//	recorded for them; the dummy needs none.
	VkBuffer live_buffers[MaxWrites];
	BOOL live_written[MaxWrites];
	u32 live_count = 0;

	//	UAVs this dispatch moved to GENERAL, restored to shader-read once it
	//	returns - see the note on VK_RenderTargets::TransitionForCompute. Sized
	//	like the write arrays; a dispatch can name at most that many bindings,
	//	so it can name at most that many storage images.
	VkImage uav_images[MaxWrites];
	u32 uav_count = 0;
	//	Layout transitions for this dispatch, emitted as one barrier call before the
	//	descriptors are pushed and one after the dispatch (restore).
	R5_ComputeBarrierBatch pre_barriers;

	// --- constants -----------------------------------------------------
	if (ctable && ConstantRingVK.buffer)
	{
		for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
		{
			if (write_count >= MaxWrites)
			{
				r5_report_gap("compute cbuffer descriptor writes exceed storage - walks diverged from GetLayout");
				break;
			}

			//	A compute constant table only ever reflects CB_BufferComputeShader
			//	blocks (VK_ConstantTable::Parse tags by the single stage it
			//	parsed), but PrepareDrawVK's switch is what this mirrors, so the
			//	same filter stays here rather than assuming the invariant holds.
			if ((b.key & CB_BufferTypeMask) != CB_BufferComputeShader)
				continue;

			const u32 index = b.key & CB_BufferIndexMask;
			if (index >= CBackend::MaxCBuffers)
				continue;

			const u32 binding = index + r5_vk_b_base(b.key & CB_BufferTypeMask);

			VK_ConstantBufferShadow* shadow_ptr = compute_constants[index];
			if (!shadow_ptr || 0 == shadow_ptr->ActiveSize())
				continue;
			VK_ConstantBufferShadow& shadow = *shadow_ptr;

			u32 offset = shadow.RingOffset();
			VkBuffer offset_buffer = shadow.RingBuffer();
			if (shadow.Changed() || shadow.RingFrame() != Device.dwFrame ||
			    shadow.RingSize() < shadow.ActiveSize())
			{
				void* dst = ConstantRingVK.Alloc(shadow.ActiveSize(), offset, offset_buffer);
				if (!dst)
				{
					r5_report_gap("constant ring slice full - dispatch skipped");
					return;
				}
				memcpy(dst, shadow.Data(), shadow.ActiveSize());
				shadow.MarkUploaded(offset_buffer, offset, Device.dwFrame, shadow.ActiveSize());
			}

			//	shadow.RingBuffer(), not ConstantRingVK.buffer: see the same
			//	note on the draw-path upload above this mirrors.
			buffers[write_count] = {offset_buffer, offset, shadow.ActiveSize()};

			VkWriteDescriptorSet& w = writes[write_count];
			w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
			w.dstBinding = binding;
			w.descriptorCount = 1;
			w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			w.pBufferInfo = &buffers[write_count];
			++write_count;
		}
	}

	// --- textures, samplers and UAVs ------------------------------------
	if (pso.samplers)
	{
		for (const VK_SamplerBind& s : *pso.samplers)
		{
			if (write_count >= MaxWrites)
			{
				r5_report_gap("compute descriptor writes exceed storage - walks diverged from GetLayout");
				break;
			}

			VkDescriptorImageInfo& img = images[write_count];
			img = {};
			if (VK_DESCRIPTOR_TYPE_SAMPLER == s.type)
			{
				img.sampler = (state && s.slot < R5_MAX_SAMPLER_SLOTS)
					? state->samplers[R5_SS_COMPUTE][s.slot] : VK_NULL_HANDLE;
				if (VK_NULL_HANDLE == img.sampler)
					img.sampler = TexturesVK.FallbackSampler();
			}
			else if (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == s.type || VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type)
			{
				//	The class decides which array answers: a kernel that declares
				//	both t0 and u0 has two live resources at slot 0, and reading
				//	both out of one array would let whichever the blender
				//	recorded last stand in for the other. Same bound either way -
				//	every stage window is R5_VK_SHIFT_SPAN wide under VK, so
				//	mtMaxPixelShaderTextures is the shared width, not a
				//	pixel-stage-specific one.
				CTexture* const* const from =
					(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type) ? uav_cs : textures_cs;
				CTexture* t = (s.slot < CBackend::mtMaxPixelShaderTextures) ? from[s.slot] : nullptr;
				if (!t && s_resource_manager)
					t = s_resource_manager->FindTexture(s.name.c_str());
				if (!t && VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == s.type)
					t = r5_bus_alias_texture(s.name.c_str());
				if (t)
					MarkUsedThisFrame(t); // evaluated for this dispatch's descriptors - see vkSH_Texture.h
				VkImage surface = t ? (VkImage)t->surface_get_for_bind() : VK_NULL_HANDLE;

				if (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type)
				{
					//	GENERAL is the only layout VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
					//	accepts; moved back to shader-read after vkCmdDispatch
					//	below, because the graphics draw path hardcodes
					//	SHADER_READ_ONLY_OPTIMAL for every SAMPLED_IMAGE it pushes.
					//	Both registries' TransitionForCompute are no-ops on a
					//	surface they did not create (vkTexture.h's
					//	VK_TextureRegistry::TransitionForCompute contract), so calling
					//	both here - RenderTargetsVK for a render-target-owned UAV,
					//	TexturesVK for a registry storage volume (no creation path
					//	makes one today, so it no-ops) - is always safe regardless
					//	of which registry actually owns the bound image.
					if (surface != VK_NULL_HANDLE)
					{
						pre_barriers.Add(cmd, surface, TRUE);
						if (uav_count < MaxWrites)
							uav_images[uav_count++] = surface;
					}
					img.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
					//	No surface: FallbackViewFor's stand-ins rest at
					//	SHADER_READ_ONLY_OPTIMAL forever (every SAMPLED_IMAGE
					//	push assumes that), so they cannot double as a GENERAL
					//	target here - a dedicated storage-capable dummy avoids
					//	the layout clash (VUID-VkWriteDescriptorSet-descriptorType-00339).
					//	A render target (a bus UAV target) binds through its own level-0
					//	view: the sampled view of a mipped target spans the whole chain,
					//	and a storage image descriptor names one level.
					VkImageView rt_storage = surface ? RenderTargetsVK.StorageViewOf(surface) : VK_NULL_HANDLE;
					img.imageView = rt_storage ? rt_storage
					                           : (surface ? TexturesVK.View(surface) : TexturesVK.FallbackViewForStorage(s.dim));
				}
				else
				{
					//	A registry storage volume (an is_storage record)
					//	resting at GENERAL (left there by a compute pass
					//	that wrote it as a STORAGE_IMAGE and never got read
					//	back) needs one more transition before a plain
					//	Texture3D/Texture2D SAMPLED read of it is legal -
					//	the STORAGE_IMAGE branch above only primes bindings
					//	declared RWTexture*, not this one. No-op for every
					//	ordinary texture and for a volume already at
					//	SHADER_READ_ONLY_OPTIMAL (vkTexture.cpp's
					//	TransitionForCompute: not is_storage, or
					//	storage_layout already matches, both return early).
					//
					//	A render target sampled here rests in COLOR/DEPTH_
					//	ATTACHMENT_OPTIMAL after the scope that rendered it (End()
					//	does not transition), and nothing else moves it to
					//	SHADER_READ_ONLY before this push - so RenderTargetsVK
					//	gets the same call, no-op for a surface it does not own
					//	and for a target already at shader-read. The graphics
					//	scope was closed above, so no image here is inside an open
					//	render scope.
					if (surface != VK_NULL_HANDLE)
					{
						pre_barriers.Add(cmd, surface, FALSE);
					}
					img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					//	Same pass/stage/constant attribution the draw path
					//	fills, off the identity captured before this dispatch
					//	closed the graphics scope. No shader name to give: cs
					//	carries none outside DEBUG (CBackend::cs_name), so the
					//	pass name plus the compute stage is what identifies it.
					VK_ViewSlot who;
					who.pass = dispatch_pass;
					who.resource = s.name.c_str();
					who.texture = t ? t->cName.c_str() : nullptr;
					who.slot = s.slot;
					who.stage = u8(R5_SS_COMPUTE);
					img.imageView = surface ? TexturesVK.ViewFor(surface, s.dim, &who)
					                        : TexturesVK.FallbackViewFor(s.dim);
				}

				//	Same two silent-failure cases PrepareDrawVK reports, deduped
				//	the same way (r5_slot_once); no shader name here, cs carries
				//	none outside DEBUG (CBackend::cs_name). The class is named
				//	because the two now read different arrays - a u# miss and a
				//	t# miss at the same slot are separate faults.
				const char* cls = (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type) ? "u" : "t";
				if (RenderDebug::Enabled() && t && VK_NULL_HANDLE == surface && r5_slot_once(s.name.c_str()))
					RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"VK slot: '%s' %s%u is bound to texture '%s' with no surface (compute)",
					    s.name.c_str(), cls, s.slot, t->cName.c_str());
				else if (RenderDebug::Enabled() && !t && r5_slot_once(s.name.c_str()))
					RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"VK slot: '%s' %s%u is declared by a compute shader but the blender "
					    "bound nothing there - reads as the %s stand-in",
					    s.name.c_str(), cls, s.slot,
					    (R_constant::VK_DIM_CUBE == s.dim) ? "cube" : "2D");
			}
			else
				continue;

			VkWriteDescriptorSet& w = writes[write_count];
			w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
			w.dstBinding = s.binding;
			w.descriptorCount = 1;
			w.descriptorType = s.type;
			w.pImageInfo = &img;
			++write_count;
		}
	}

	//	Buffer resources. A statically used binding left unwritten is
	//	VUID-vkCmdDispatch-None-08114, so each takes the live shader bus view the
	//	resolver answers - named by the alias CTexture the blender bound at the
	//	binding's slot (t# from textures_cs, u# from uav_cs) or by the declaring
	//	name - or the dummy. A missing dummy drops the dispatch (the UAV restore
	//	still runs).
	BOOL set_ready = TRUE;
	if (pso.buffers)
	{
		for (const VK_BufferBind& bb : *pso.buffers)
		{
			if (write_count >= MaxWrites)
			{
				r5_report_gap("compute buffer descriptor writes exceed storage - walks diverged from GetLayout");
				break;
			}
			CTexture* const* const from = bb.uav ? uav_cs : textures_cs;
			const CTexture* const bound = (bb.slot < CBackend::mtMaxPixelShaderTextures) ? from[bb.slot] : nullptr;
			VK_TexelBufferBinding live;
			if (!r5_write_buffer_bind(bb, bound, buffers[write_count], views[write_count], writes[write_count], live))
			{
				r5_report_gap("compute buffer resource has no dummy buffer/view - dispatch skipped");
				set_ready = FALSE;
				break;
			}
			if (VK_NULL_HANDLE != live.view && VK_NULL_HANDLE != live.buffer && live_count < MaxWrites)
			{
				live_buffers[live_count] = live.buffer;
				live_written[live_count] = (VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == bb.type);
				++live_count;
			}
			++write_count;
		}
	}

	//	Buffer barriers before the dispatch: each written live buffer against
	//	everything that touched it before (see r5_texel_buffer_barrier), and an
	//	indirect args buffer made visible to INDIRECT_COMMAND_READ - a compute
	//	write or a transfer (a CPU row upload) of it is the source.
	VkBufferMemoryBarrier2 pre[MaxWrites + 1];
	u32 pre_count = 0;
	if (set_ready)
	{
		for (u32 i = 0; i < live_count; ++i)
			if (live_written[i])
				r5_texel_buffer_barrier(pre[pre_count++], live_buffers[i], FALSE);
		if (indirect)
		{
			VkBufferMemoryBarrier2& a = pre[pre_count++];
			a = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
			a.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
			a.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
			a.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
			a.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
			a.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			a.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			a.buffer = args_buf;
			a.offset = 0;
			a.size = VK_WHOLE_SIZE;
		}
	}
	//	A later run of a compute chain: the images are still in GENERAL from the run before
	//	(their transitions above were no-ops), so order that run's storage writes and reads
	//	against this one's. The pair of layout transitions this replaces gave the same
	//	dependency: compute storage write|read before compute storage read|write.
	VkMemoryBarrier2 chain_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
	chain_barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	chain_barrier.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	chain_barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	chain_barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	const bool chain_follows = set_ready && s_compute_chain.active && s_compute_chain.count;

	//	Every layout transition the walk above queued, with those buffer barriers,
	//	in one call before anything reads or writes the resources (the push below
	//	only names them).
	pre_barriers.Flush(cmd, pre, pre_count, chain_follows ? &chain_barrier : nullptr);

	//	pso.set0: a kernel whose Set 0 exceeds maxPushDescriptors takes
	//	an allocated set (write it, bind it) instead of the push. The UAV
	//	restore below still runs if the set cannot be had, so a dropped
	//	dispatch never leaves a storage image in GENERAL.
	if (!set_ready)
	{
		//	A buffer resource had no dummy: nothing is pushed (a write naming a null
		//	handle is invalid) and the dispatch below is skipped.
	}
	else if (pso.set0)
	{
		const VkDescriptorSet set0 = FrameLoopVK.AllocSet0(*pso.set0);
		if (VK_NULL_HANDLE == set0)
		{
			r5_report_gap("compute Set 0 fallback descriptor set unavailable - dispatch skipped");
			set_ready = FALSE;
		}
		else
		{
			for (u32 i = 0; i < write_count; ++i)
				writes[i].dstSet = set0;
			if (write_count)
				vkUpdateDescriptorSets(HWVK.device, write_count, writes, 0, nullptr);
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pso.layout, R5_SET_COMPUTE_DRAW, 1,
			                        &set0, 0, nullptr);
		}
	}
	else if (write_count)
		HWVK.vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pso.layout, R5_SET_COMPUTE_DRAW,
		                            write_count, writes);

	VkBufferMemoryBarrier2 post[MaxWrites];
	u32 post_count = 0;
	if (set_ready)
	{
		if (indirect)
			vkCmdDispatchIndirect(cmd, args_buf, args_offset);
		else
			vkCmdDispatch(cmd, groupsX, groupsY, groupsZ);

		//	The storage writes of this dispatch against every later consumer of
		//	each written live buffer - the next dispatch of a multi-run pass, the
		//	draws that read the lane, a readback copy, an indirect args read.
		for (u32 i = 0; i < live_count; ++i)
			if (live_written[i])
				r5_texel_buffer_barrier(post[post_count++], live_buffers[i], TRUE);
	}

	//	Restore every UAV to the layout the graphics path assumes, so the draw
	//	that reads this dispatch's output next needs no special case for it.
	//	Both calls are no-ops on a surface their own registry did not create.
	//	The buffer barriers above go out in the same call.
	//	Inside a compute chain the restore waits for the chain's end (a full list restores
	//	immediately, as outside a chain).
	R5_ComputeBarrierBatch post_barriers;
	for (u32 i = 0; i < uav_count; ++i)
	{
		if (s_compute_chain.active)
		{
			R5_ComputeChain& c = s_compute_chain;
			u32 k = 0;
			while (k < c.count && c.images[k] != uav_images[i])
				++k;
			if (k < c.count)
				continue;
			if (c.count < u32(R5_ComputeBarrierBatch::Cap))
			{
				c.images[c.count++] = uav_images[i];
				continue;
			}
		}
		post_barriers.Add(cmd, uav_images[i], FALSE);
	}
	post_barriers.Flush(cmd, post, post_count);
}

void vk_submit_dispatch(VkShaderModule cs, const R_constant_table* ctable,
                        CTexture* const* textures_cs, CTexture* const* uav_cs,
                        const vkState* state,
                        VK_ConstantBufferShadow* const* compute_constants,
                        u32 groupsX, u32 groupsY, u32 groupsZ)
{
	r5_dispatch_common(cs, ctable, textures_cs, uav_cs, state, compute_constants, groupsX, groupsY, groupsZ,
	                   FALSE, VK_NULL_HANDLE, 0);
}

void vk_submit_dispatch_indirect(VkShaderModule cs, const R_constant_table* ctable,
                                 CTexture* const* textures_cs, CTexture* const* uav_cs,
                                 const vkState* state,
                                 VK_ConstantBufferShadow* const* compute_constants,
                                 VkBuffer args_buf, VkDeviceSize args_offset)
{
	r5_dispatch_common(cs, ctable, textures_cs, uav_cs, state, compute_constants, 0, 0, 0,
	                   TRUE, args_buf, args_offset);
}
