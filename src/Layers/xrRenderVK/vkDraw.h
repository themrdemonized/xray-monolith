// vkDraw.h : the seam between CBackend's recorded state and the command buffer.
//
// CBackend::Render records topology, buffers, shaders and constants and then
// calls one of these. CBackend::PrepareDrawVK turns that record into a bound
// pipeline, a pushed descriptor set and dynamic state; these submit the draw
// itself. CBackend::Compute does the equivalent for dispatch, minus the
// per-draw elision cache below - PrepareDrawVK earns that back over thousands
// of draws a frame, dispatch is nowhere near that frequency.
//
// Texture and sampler descriptors are written every draw, not left unbound:
// PrepareDrawVK assembles a VkDescriptorImageInfo per binding (image view +
// sampler) and falls back to a stand-in view/sampler whenever CTexture has no
// surface or the blender left the slot unbound, rather than skipping the write.
//
// A draw or dispatch with no rendering scope open is also dropped: recording
// outside vkCmdBeginRendering is invalid, and the render-target layer is what
// opens one for anything other than the swapchain image. Dispatch runs the
// other way - vkCmdDispatch is illegal INSIDE one - so vk_submit_dispatch
// closes any open scope itself rather than asserting; the next set_RT/
// ApplyRTandZB reopens whatever it needs, same as set_RT_present already does.

#pragma once

#include "vkHW.h"
#include "vkLog.h" // r5_report_once / r5_report_gap / r5_slot_once / r5_report_reset

class R_constant_table;
class CTexture;
class vkState;
class VK_ConstantBufferShadow;
class CResourceManager;

// indexed = TRUE  -> count is an index count, first is the first index,
//                    baseVertex is added to each fetched index
// indexed = FALSE -> count is a vertex count, first is the first vertex
void vk_submit_draw(u32 count, u32 first, u32 baseVertex, BOOL indexed);

// An indexed draw of instanceCount instances. The shader's SV_InstanceID counts
// from firstInstance: DXC maps it to InstanceIndex, which includes the base.
void vk_submit_draw_instanced(u32 indexCount, u32 firstIndex, u32 baseVertex, u32 instanceCount, u32 firstInstance);

// A StructuredBuffer<T> SRV for graphics draws. Every draw whose shader declares
// a structured buffer at the engine resource index (R_constant::samp.index) reads
// `range` bytes at `offset` of `buffer`, until the unbind. The bytes live in the
// constant ring (ConstantRingVK.Alloc), so the bind does not outlast the frame.
// One bind at a time; a structured buffer nothing is bound for reads zero.
void vk_bind_structured_srv(u32 resource_index, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize range);
void vk_unbind_structured_srv();

// The resource manager PrepareDrawVK resolves unbound texture slots through (name lookup, registry
// generation). Owned by the renderer layer above: set once it exists, nullptr before it is destroyed.
void VK_SetResourceManager(CResourceManager* rm);

// 5B: n >= 1 indexed TRIANGLELIST draws that share one (SPass*, SGeometry*) and
// one RenderScopeVK. One PrepareDrawVK, then one vkCmdDrawIndexedIndirect per
// chunk out of IndirectRingVK (n >= 2 and the multi-draw-indirect feature) or a
// vkCmdDrawIndexed loop. Logical DrawStatsVK.draws advances by n draws' worth
// exactly as n x vk_submit_draw would.
struct VkDrawArgs;
void vk_submit_draw_group(const VkDrawArgs* a, u32 n);

// CBackend::Compute's only VK-side call. Takes what PrepareDrawVK reads off
// `this` directly, as explicit arguments instead - this is a free function in
// a file CBackend does not grant friendship to, and Compute()
// (vkR_Backend_Runtime.h) already has the private access to hand them over.
//   cs               - the bound compute shader, cast the same way PrepareDrawVK
//                       casts vs/ps/gs/hs/ds.
//   ctable           - the compute shader's reflected constant table (CBackend's
//                       single shared ctable field; set_CS + set_Constants leave
//                       it naming the compute shader by the time Compute() runs).
//   textures_cs      - CBackend::textures_cs, mtMaxComputeShaderTextures wide.
//                       Sampled images (t#) only.
//   uav_cs           - CBackend::textures_uav[R5_VK_STAGE_COMPUTE], same width.
//                       Storage images (u#) only. A separate array because the
//                       two classes share the local slot numbering: a kernel's
//                       t0 and u0 are different resources at the same slot.
//   state            - CBackend::state, cast to vkState* (samplers live here).
//   compute_constants - CBackend::m_aStageConstants[R_constants::BT_Compute],
//                       MaxCBuffers wide - active POINTERS into the bound
//                       compute table's own owned shadows (r_constants.h),
//                       reseated by set_Constants; a null entry means that
//                       block index is not declared by the bound table.
void vk_submit_dispatch(VkShaderModule cs, const R_constant_table* ctable,
                        CTexture* const* textures_cs, CTexture* const* uav_cs,
                        const vkState* state,
                        VK_ConstantBufferShadow* const* compute_constants,
                        u32 groupsX, u32 groupsY, u32 groupsZ);

// CBackend::ComputeIndirect(VkBuffer, VkDeviceSize)'s only VK-side call: the same
// binding path as vk_submit_dispatch (one shared implementation), ending in
// vkCmdDispatchIndirect. The group counts are three consecutive u32 at
// `args_offset` of `args_buf`, a buffer created with VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
// (a shader bus args lane, r5_bus_buffers.h). A buffer barrier makes the args
// visible to INDIRECT_COMMAND_READ here, so a compute write or a CPU upload to
// the buffer needs no extra synchronisation from the caller. A null `args_buf`
// skips the dispatch (counted in dispatches_skipped).
void vk_submit_dispatch_indirect(VkShaderModule cs, const R_constant_table* ctable,
                                 CTexture* const* textures_cs, CTexture* const* uav_cs,
                                 const vkState* state,
                                 VK_ConstantBufferShadow* const* compute_constants,
                                 VkBuffer args_buf, VkDeviceSize args_offset);

// ---------------------------------------------------------------------------
// Live texel buffers behind Buffer<T> / RWBuffer<T> bindings.
//
// The shader bus (r5_bus_buffers.cpp, xrRenderPC_R5) owns the VkBuffer of each
// buffer lane and registers a resolver at device create; the draw and dispatch
// binders call it once per declared texel-buffer binding and write whatever it
// answers (falling back to HWVK's dummy view when it answers false).
//
//   alias_name  cName of the CTexture the blender bound at the binding's slot
//               ($user$busbuf_<id> / $user$busbufu_<id>), null for none.
//   hlsl_name   the declared HLSL name (bus_<id>), the lookup when alias_name is null.
//   type        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER or ..._STORAGE_TEXEL_BUFFER.
//   elem        R5_VK_TexelElem of the declaration (0 float, 1 uint, 2 sint).
//   components  channels the declaration names (R_constant::components), 1 for a
//               RWBuffer<uint>, 4 for the 4-wide types.
//
// The resolver answers false for a lane it has no buffer for yet and for a lane
// whose kind does not match the declaration; `out` is then ignored.
// ---------------------------------------------------------------------------
struct VK_TexelBufferBinding
{
	VkBufferView view = VK_NULL_HANDLE;
	// The buffer behind `view`, for the barriers the dispatch records.
	VkBuffer buffer = VK_NULL_HANDLE;
	// Unique per buffer creation, never reused: a recycled VkBufferView handle
	// compares equal to the one it replaced, the token does not, so the
	// descriptor assembly cache fingerprints (view, token).
	u64 token = 0;
};

typedef bool (*VK_TexelBufferResolver)(LPCSTR alias_name, LPCSTR hlsl_name, VkDescriptorType type, u32 elem,
                                       u32 components, VK_TexelBufferBinding& out);

// Registers the resolver, null unregisters it. Render thread, at device create and destroy.
void vk_set_texel_buffer_resolver(VK_TexelBufferResolver fn);

// Blend constants (VK_DYNAMIC_STATE_BLEND_CONSTANTS is declared by every pipeline) for draws whose
// state uses D3DBLEND_BLENDFACTOR, the shader bus object masks (r5_bus_mask). VK-global, render
// thread only. PrepareDrawVK records them on the first draw of each command buffer and again
// whenever they differ from what the buffer last received, so a frame that never calls this
// still records exactly one vkCmdSetBlendConstants({0,0,0,0}) per command buffer.
// The value is valid for the engine frame (Device.dwFrame) it was set in only: a later frame reads
// zeros again without an explicit reset, so an unbalanced caller cannot leak a factor across frames.
void r5_set_blend_constants(const float rgba[4]);
// Back to {0,0,0,0}. Call at the end of a replay and from RCache.Invalidate-style resets.
void r5_blend_constants_reset();

// Re-resolves every live vkState's samplers if the console aniso/bias changed since the last draw
// (the sweep PrepareDrawVK runs first). For a caller that copies another state's sampler handles
// before its draw (the shader bus object masks' derived states), so it never copies handles the
// sweep is about to retire. Render thread only.
void vk_sync_sampler_generation();

// Makes the next draw rebind pipeline, dynamic state, vertex/index buffers and descriptors on its
// command buffer. For a caller that lets foreign code (a vendor SDK) record into the buffer, which
// leaves those bindings in a state the draw cache cannot know. Render thread only.
void vk_draw_state_invalidate();

// Count of draws submitted this session (vk_submit_draw and vk_submit_draw_group;
// a group advances it by its draw count). Occlusion-query producers compare it
// before and after a draw to tell whether PrepareDrawVK actually submitted it.
struct VK_DrawStats
{
	u32 draws = 0;
};

extern VK_DrawStats DrawStatsVK;
