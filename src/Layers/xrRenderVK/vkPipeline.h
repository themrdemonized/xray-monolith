// vkPipeline.h : the PSO cache, and the D3D9-token to Vulkan-enum converters.
//
// D3D11 lets the engine set a shader, then a blend state, then a vertex buffer,
// each independently. Vulkan bakes shaders, blend, depth, raster, vertex input
// and attachment formats into one immutable VkPipeline, so the whole set has to
// be known at once - which is only true at the draw. This cache is what turns
// CBackend's recorded state into that object without rebuilding it per draw.
//
// What is NOT in the key, because it is dynamic pipeline state instead
// (Vulkan 1.3 core, no extension or feature bit needed):
//
//   viewport, scissor, cull mode, front face, primitive topology (within its
//   class), depth test/write/compare, stencil test/op/masks/reference.
//
// That matters more than it looks. Those are exactly the states X-Ray's
// CBackend overrides per draw on top of the blender's state block
// (set_CullMode, set_Z, set_ZFunc, set_Stencil, ...), so leaving them dynamic
// keeps the pipeline count proportional to the shader set rather than to the
// override combinations, and lets an override apply without a cache lookup.
//
// Blend, polygon mode and colour write mask are not dynamic in core 1.3
// (VK_EXT_extended_dynamic_state3 covers them, but it is not universal), so
// those stay in the key.

#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <shared_mutex>
#include <type_traits>

#include "vkHW.h"
#include "vkVertexInput.h"

class vkState;
class R_constant_table;
struct SDeclaration;

// Recovers the Vulkan binding and descriptor type from the engine resource
// index an R_constant carries (resource class + stage + class-local slot, see
// vkConstantTable.h). Exact inverse of what reflection computed; used by both
// the set-layout builder and the per-draw descriptor push, which must agree.
// Defined in vkPipeline.cpp.
bool r5_resource_binding(u16 index, u16 cls, u32& out_binding, VkDescriptorType& out_type);

// -dxdebug census of Set-0 binding counts per built layout (see
// vkPipeline.cpp). `skin_*` covers layouts whose table reflects `sbones_array`
// in the vertex stage; `all_*` every layout. over_push = layouts wider than
// HWVK.max_push_descriptors, i.e. on the allocated-set (overflow pool) path.
struct VK_Set0BindingProbe
{
	u32 skin_max, skin_layouts, skin_ge28, skin_over_push;
	u32 all_max, all_layouts, all_ge28, all_over_push;
};
VK_Set0BindingProbe vk_set0_binding_probe();

//	Storage for one draw's / dispatch's Set-0 writes. 64 slots for at most
//	maxPushDescriptors (32 on the desktop vendors) actual writes on the push
//	path. It is also the hard ceiling of the allocated-set fallback: the
//	draw path assembles into arrays this size, so a Set-0 layout wider than this
//	could never be fully written and GetLayout refuses to build it.
enum { R5_MaxDescriptorWrites = 64 };

// ---------------------------------------------------------------------------
// One resource slot a constant table declares, resolved once.
//
// The binding, the descriptor type and the stage/slot pair are a pure function
// of the R_constant_table, so they are resolved once alongside the table's
// descriptor set layout and the draw path iterates this list instead of
// re-walking every cbuffer member per draw. The list keeps the same order and
// the same admission test as that walk, so the pushed descriptor writes are
// identical either way.
// ---------------------------------------------------------------------------
struct VK_SamplerBind
{
	shared_str name;    // diagnostics, and the name-driven texture fallback
	u32 binding = 0;    // shifted SPIR-V binding, as reflection numbered it
	VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLER;
	u16 index = u16(-1); // engine resource index, as the blender bound it
	u16 dim = 0;        // R_constant::VK_DIM_*, for the unbound-slot view type
	u8 stage = 0;       // R5_SamplerStage (vkState.h)
	//	Class-local: (stage, slot) is only unique together with `type`, which
	//	is what picks the backend array - a SAMPLED_IMAGE and a STORAGE_IMAGE
	//	in one stage legitimately share a slot number and must not share state.
	u8 slot = 0;        // always < R5_VK_SHIFT_SPAN
};

// One buffer resource (StructuredBuffer / RWStructuredBuffer / Buffer<T> /
// RWBuffer<T>) a constant table declares, resolved once. Every declared buffer
// binding must be written (VUID-vkCmdDraw-None-08114), so the draw/dispatch
// path writes either a live shader bus texel buffer view (vk_set_texel_buffer_resolver,
// vkDraw.h) or HWVK's dummy zeroed buffer. The engine resource index is kept
// (index, stage, slot, uav) so the resolver can find the CTexture alias a
// blender bound at that slot ($user$busbuf_<id> / $user$busbufu_<id>) as well as
// the declaring name. One entry per distinct Set-0 binding.
struct VK_BufferBind
{
	shared_str name;    // diagnostics, and the name-driven bus lane lookup (bus_<id>)
	u16 index = u16(-1); // engine resource index, as the blender bound it (R_constant::samp.index)
	u8 stage = 0;       // R5_SamplerStage of that index (vkState.h)
	u8 slot = 0;        // slot within the stage window, < R5_VK_SHIFT_SPAN
	bool uav = false;   // the index sits in the u# window (RWBuffer / RWStructuredBuffer)
	//	Channels the declaration names (R_constant::components): 1 for a
	//	RWBuffer<uint>/<float>, 4 for the 4-wide types; a structured buffer reports 1.
	u8 components = 0;
	u32 binding = 0;    // shifted SPIR-V binding, as reflection numbered it
	VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	//	Texel buffers only: the element's numeric class as reflected
	//	(R5_VK_TexelElem, vkConstantTable.h: 0 float, 1 uint, 2 sint); 0 for a
	//	structured buffer. Decides which dummy view is written (a Buffer<uint>
	//	needs an integer-format view, not the float one).
	u8 elem = 0;
};

// ---------------------------------------------------------------------------
// Token converters. D3D9 tokens in, Vulkan enums out.
//
// Several D3D9 enums number identically to their D3D11 counterparts, which is
// why dx10StateUtils can look like a cast in places. None of them match Vulkan,
// so every one of these is a real mapping.
// ---------------------------------------------------------------------------

// D3D's front face is clockwise in screen space (R4 leaves
// FrontCounterClockwise FALSE). R5 draws with a negative viewport height to put
// NDC Y where D3D has it, and that flip also reverses screen-space winding - so
// preserving D3D's face sense means naming CLOCKWISE here, not the
// COUNTER_CLOCKWISE a straight reading of the D3D flag suggests. Getting this
// backwards renders the world inside-out and produces no validation message.
constexpr VkFrontFace R5_FRONT_FACE = VK_FRONT_FACE_CLOCKWISE;

IC VkCullModeFlags r5_cull_mode(u32 d3d_cull)
{
	switch (d3d_cull)
	{
	case D3DCULL_NONE: return VK_CULL_MODE_NONE;
	case D3DCULL_CW: return VK_CULL_MODE_FRONT_BIT;
	case D3DCULL_CCW: return VK_CULL_MODE_BACK_BIT;
	default: return VK_CULL_MODE_BACK_BIT;
	}
}

IC VkPolygonMode r5_polygon_mode(u32 d3d_fill)
{
	return (d3d_fill == D3DFILL_WIREFRAME) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
}

IC VkCompareOp r5_compare_op(u32 d3d_cmp)
{
	switch (d3d_cmp)
	{
	case D3DCMP_NEVER: return VK_COMPARE_OP_NEVER;
	case D3DCMP_LESS: return VK_COMPARE_OP_LESS;
	case D3DCMP_EQUAL: return VK_COMPARE_OP_EQUAL;
	case D3DCMP_LESSEQUAL: return VK_COMPARE_OP_LESS_OR_EQUAL;
	case D3DCMP_GREATER: return VK_COMPARE_OP_GREATER;
	case D3DCMP_NOTEQUAL: return VK_COMPARE_OP_NOT_EQUAL;
	case D3DCMP_GREATEREQUAL: return VK_COMPARE_OP_GREATER_OR_EQUAL;
	case D3DCMP_ALWAYS: return VK_COMPARE_OP_ALWAYS;
	default: return VK_COMPARE_OP_LESS_OR_EQUAL;
	}
}

IC VkStencilOp r5_stencil_op(u32 d3d_op)
{
	switch (d3d_op)
	{
	case D3DSTENCILOP_KEEP: return VK_STENCIL_OP_KEEP;
	case D3DSTENCILOP_ZERO: return VK_STENCIL_OP_ZERO;
	case D3DSTENCILOP_REPLACE: return VK_STENCIL_OP_REPLACE;
	case D3DSTENCILOP_INCRSAT: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
	case D3DSTENCILOP_DECRSAT: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
	case D3DSTENCILOP_INVERT: return VK_STENCIL_OP_INVERT;
	case D3DSTENCILOP_INCR: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
	case D3DSTENCILOP_DECR: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
	default: return VK_STENCIL_OP_KEEP;
	}
}

IC VkBlendFactor r5_blend_factor(u32 d3d_blend)
{
	switch (d3d_blend)
	{
	case D3DBLEND_ZERO: return VK_BLEND_FACTOR_ZERO;
	case D3DBLEND_ONE: return VK_BLEND_FACTOR_ONE;
	case D3DBLEND_SRCCOLOR: return VK_BLEND_FACTOR_SRC_COLOR;
	case D3DBLEND_INVSRCCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
	case D3DBLEND_SRCALPHA: return VK_BLEND_FACTOR_SRC_ALPHA;
	case D3DBLEND_INVSRCALPHA: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
	case D3DBLEND_DESTALPHA: return VK_BLEND_FACTOR_DST_ALPHA;
	case D3DBLEND_INVDESTALPHA: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
	case D3DBLEND_DESTCOLOR: return VK_BLEND_FACTOR_DST_COLOR;
	case D3DBLEND_INVDESTCOLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
	case D3DBLEND_SRCALPHASAT: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
	case D3DBLEND_BLENDFACTOR: return VK_BLEND_FACTOR_CONSTANT_COLOR;
	case D3DBLEND_INVBLENDFACTOR: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
	default: return VK_BLEND_FACTOR_ONE;
	}
}

// D3D parity: dx10StateUtils::ValidateState runs on every blend state right
// before it becomes the real D3D object and rewrites the alpha blend factor
// whenever the blender authored a *_COLOR term there - a colour term has no
// meaning in the single-channel alpha slot, so the runtime substitutes the
// alpha-channel equivalent: SRC_COLOR -> SRC_ALPHA, INV_SRC_COLOR ->
// INV_SRC_ALPHA, DEST_COLOR -> DEST_ALPHA, INV_DEST_COLOR -> INV_DEST_ALPHA.
// (D3D11 also rewrites SRC1_COLOR/INV_SRC1_COLOR; this portable D3DBLEND_*
// enum has no dual-source terms, so there is nothing further to normalize.)
// Vulkan has no such implicit substitution - VK_BLEND_FACTOR_SRC_COLOR is
// legal, and silently wrong, in the alpha slot - so every
// srcAlphaBlendFactor/dstAlphaBlendFactor call site MUST route through this
// rather than r5_blend_factor directly.
IC VkBlendFactor r5_blend_factor_alpha(u32 d3d_blend)
{
	switch (d3d_blend)
	{
	case D3DBLEND_SRCCOLOR: return r5_blend_factor(D3DBLEND_SRCALPHA);
	case D3DBLEND_INVSRCCOLOR: return r5_blend_factor(D3DBLEND_INVSRCALPHA);
	case D3DBLEND_DESTCOLOR: return r5_blend_factor(D3DBLEND_DESTALPHA);
	case D3DBLEND_INVDESTCOLOR: return r5_blend_factor(D3DBLEND_INVDESTALPHA);
	default: return r5_blend_factor(d3d_blend);
	}
}

IC VkBlendOp r5_blend_op(u32 d3d_op)
{
	switch (d3d_op)
	{
	case D3DBLENDOP_ADD: return VK_BLEND_OP_ADD;
	case D3DBLENDOP_SUBTRACT: return VK_BLEND_OP_SUBTRACT;
	case D3DBLENDOP_REVSUBTRACT: return VK_BLEND_OP_REVERSE_SUBTRACT;
	case D3DBLENDOP_MIN: return VK_BLEND_OP_MIN;
	case D3DBLENDOP_MAX: return VK_BLEND_OP_MAX;
	default: return VK_BLEND_OP_ADD;
	}
}

IC VkColorComponentFlags r5_color_components(u32 d3d_mask)
{
	VkColorComponentFlags f = 0;
	if (d3d_mask & D3DCOLORWRITEENABLE_RED) f |= VK_COLOR_COMPONENT_R_BIT;
	if (d3d_mask & D3DCOLORWRITEENABLE_GREEN) f |= VK_COLOR_COMPONENT_G_BIT;
	if (d3d_mask & D3DCOLORWRITEENABLE_BLUE) f |= VK_COLOR_COMPONENT_B_BIT;
	if (d3d_mask & D3DCOLORWRITEENABLE_ALPHA) f |= VK_COLOR_COMPONENT_A_BIT;
	return f;
}

// D3D_PRIMITIVE_TOPOLOGY (vkCommonTypes.h) to VkPrimitiveTopology.
IC VkPrimitiveTopology r5_topology(u32 topo)
{
	switch (topo)
	{
	case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	case D3D_PRIMITIVE_TOPOLOGY_LINELIST: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
	case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
	case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
	default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
	}
}

// vkCmdSetPrimitiveTopology may only move within the topology class the
// pipeline was built with (dynamicPrimitiveTopologyUnrestricted is optional and
// not required here), so the class - not the topology - is what the key holds.
enum R5_TopologyClass
{
	R5_TOPO_POINT = 0,
	R5_TOPO_LINE,
	R5_TOPO_TRIANGLE,
	R5_TOPO_PATCH,
};

IC u32 r5_topology_class(u32 topo, bool tessellated)
{
	if (tessellated)
		return R5_TOPO_PATCH;
	switch (topo)
	{
	case D3D_PRIMITIVE_TOPOLOGY_POINTLIST: return R5_TOPO_POINT;
	case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
	case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP: return R5_TOPO_LINE;
	default: return R5_TOPO_TRIANGLE;
	}
}

// ---------------------------------------------------------------------------
// Pipeline identity
//
// POD, compared by memcmp, so every instance must be zero-filled before its
// fields are written or padding bytes decide cache hits. VK_PipelineKey() does
// that; do not add a member with a non-trivial constructor.
//
// The vertex declaration enters as a monotonic 64-bit uid (SDeclaration::vk_uid,
// minted by r5_next_object_uid and never reused), not as a pointer and not by
// value. Declarations are deduped while alive (_CreateDecl compares the
// declaration and returns the existing object), so for two equal LIVE objects
// the uid is as canonical an identity as the address was, and keeps the key
// small. What a pointer cannot do is outlive its object: a freed SDeclaration
// (a device reset, an evicted declaration) hands its address to the next
// allocation, which would then hit the old object's cached pipeline (ABA). A
// uid is never handed out twice, so a cached pipeline of a dead object just
// becomes unreachable until Invalidate() drops it. Callers fill it with
// SetDecl; the declaration's CONTENTS - which only a miss needs - travel in
// VK_PipelineBuildInfo::d3d_elements.
//
// The vkState object does not enter the key at all: a pipeline bakes only its
// alpha-to-coverage bit, blend equation and colour write mask (everything else
// in vkState - samplers, depth, stencil, cull - is dynamic state or a
// descriptor), so the key carries exactly those as one packed word, blend_sig.
// Two states that differ only in the rest share one pipeline.
// ---------------------------------------------------------------------------

// Packed blend signature: the VkPipelineColorBlendAttachmentState and the
// alpha-to-coverage bit a pipeline is built with, already translated to Vulkan
// values (so two D3D spellings that map to the same Vulkan state are one
// signature, and VK_PipelineManager::Build decodes it without a table).
//   bit  0     alpha to coverage
//   bit  1     blend enable
//   bits 2-5   colour write mask (VkColorComponentFlags)
//   bits 6-9   src colour factor      bits 10-13  dst colour factor
//   bits 14-16 colour op              bits 17-20  src alpha factor
//   bits 21-24 dst alpha factor       bits 25-27  alpha op
//   bit  31    set by every signature built here; a key whose word lacks it was
//              never given one, which Build refuses
static_assert(VK_BLEND_FACTOR_SRC_ALPHA_SATURATE < 16 && VK_BLEND_OP_MAX < 8,
              "blend signature fields are 4 / 3 bits wide");
enum : u32 { R5_BLEND_SIG_PRESENT = 0x80000000u };

IC u32 r5_blend_sig_pack(bool a2c, bool blend_enable, VkColorComponentFlags write_mask,
                         VkBlendFactor src, VkBlendFactor dst, VkBlendOp op,
                         VkBlendFactor src_a, VkBlendFactor dst_a, VkBlendOp op_a)
{
	return R5_BLEND_SIG_PRESENT | (a2c ? 1u : 0u) | (blend_enable ? 2u : 0u) | (u32(write_mask) << 2) |
	       (u32(src) << 6) | (u32(dst) << 10) | (u32(op) << 14) |
	       (u32(src_a) << 17) | (u32(dst_a) << 21) | (u32(op_a) << 25);
}

IC bool r5_blend_sig_a2c(u32 sig) { return 0 != (sig & 1u); }

IC VkPipelineColorBlendAttachmentState r5_blend_sig_attachment(u32 sig)
{
	VkPipelineColorBlendAttachmentState a{};
	a.blendEnable = (sig & 2u) ? VK_TRUE : VK_FALSE;
	a.colorWriteMask = VkColorComponentFlags((sig >> 2) & 0xFu);
	a.srcColorBlendFactor = VkBlendFactor((sig >> 6) & 0xFu);
	a.dstColorBlendFactor = VkBlendFactor((sig >> 10) & 0xFu);
	a.colorBlendOp = VkBlendOp((sig >> 14) & 0x7u);
	a.srcAlphaBlendFactor = VkBlendFactor((sig >> 17) & 0xFu);
	a.dstAlphaBlendFactor = VkBlendFactor((sig >> 21) & 0xFu);
	a.alphaBlendOp = VkBlendOp((sig >> 25) & 0x7u);
	return a;
}

struct VK_PipelineKey
{
	VkShaderModule vs, ps, gs, hs, ds;
	//	Monotonic module identities (VK_HW::ModuleUid) of the five handles
	//	above. Callers leave them 0: GetGraphics stamps them from the handles
	//	before the cache lookup, so the cache is keyed on identity that the
	//	driver cannot recycle - a destroyed module's handle value handed out
	//	again by vkCreateShaderModule must never hit the old module's pipeline.
	//	The handles stay in the key because Build needs them and because a
	//	caller-side memo (vkDraw.cpp's VK_DrawStateCache) compares keys before
	//	any stamping happens.
	u64 vs_id, ps_id, gs_id, hs_id, ds_id;
	u64 decl_uid;               // SDeclaration::vk_uid, 0 = no declaration
	u32 blend_sig;              // r5_blend_sig_pack, set by SetBlend
	u32 fill_mode;              // D3DFILLMODE, CBackend override
	u32 topology_class;         // R5_TopologyClass
	u32 patch_control_points;   // tessellation only, 0 otherwise
	u32 color_count;
	u32 samples;                // VkSampleCountFlagBits
	u32 reserved;               // always 0; keeps the key free of tail padding
	VkFormat color[4];
	VkFormat depth;

	VK_PipelineKey() { ZeroMemory(this, sizeof(*this)); }

	//	Templates so this header needs neither type complete; the caller has it.
	//
	//	The state's blend equation, alpha-to-coverage bit and colour write mask,
	//	translated exactly as Build used to translate them from the object.
	//	`cw_mask` is CBackend's colour-write value: it replaces the state's own
	//	write_mask[0] while `cw_override` is set (set_ColorWriteEnable since the
	//	last set_States), and stands in for it when there is no state. With no
	//	state every other field is the pass-through blend (ONE, ZERO, ADD, off).
	template <class S>
	void SetBlend(const S* s, bool cw_override, u32 cw_mask)
	{
		const VkColorComponentFlags wm = r5_color_components((cw_override || !s) ? cw_mask : s->write_mask[0]);
		if (!s)
		{
			blend_sig = r5_blend_sig_pack(false, false, wm, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
			                              VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO,
			                              VK_BLEND_OP_ADD);
			return;
		}
		blend_sig = r5_blend_sig_pack(0 != s->a2c, 0 != s->blend_enable, wm,
		                              r5_blend_factor(s->blend_src), r5_blend_factor(s->blend_dst),
		                              r5_blend_op(s->blend_op),
		                              r5_blend_factor_alpha(s->blend_src_a), r5_blend_factor_alpha(s->blend_dst_a),
		                              r5_blend_op(s->blend_op_a));
	}
	template <class D>
	void SetDecl(const D* d) { decl_uid = d ? d->vk_uid : 0; }

	bool operator==(const VK_PipelineKey& o) const
	{
		return 0 == memcmp(this, &o, sizeof(VK_PipelineKey));
	}
};

// The key is hashed and compared as raw bytes, so it must have no padding and
// no member whose equal values can differ in representation.
static_assert(std::has_unique_object_representations_v<VK_PipelineKey>,
              "VK_PipelineKey must be padding-free: it is memcmp-compared and byte-hashed");

struct VK_PipelineKeyHash
{
	size_t operator()(const VK_PipelineKey& k) const noexcept
	{
		// FNV-1a over the raw bytes. Safe only because the key is zero-filled
		// on construction; see the note above.
		const u8* p = (const u8*)&k;
		size_t h = 1469598103934665603ULL;
		for (size_t i = 0; i < sizeof(VK_PipelineKey); ++i)
		{
			h ^= p[i];
			h *= 1099511628211ULL;
		}
		return h;
	}
};

// ---------------------------------------------------------------------------
// Everything a build needs that is not part of the identity: the reflected VS
// inputs (the module handle in the key cannot be queried for them - the
// reflection module is destroyed at load) and the pass constant table, which is
// where the descriptor set layout comes from.
// ---------------------------------------------------------------------------
struct VK_PipelineBuildInfo
{
	const xr_vector<VK_VertexInput>* vs_inputs = nullptr;
	//	The declaration's elements, which the key carries only as an identity
	//	uid. Kept apart so the builder never dereferences a key field: the
	//	key's job is to answer "same pipeline?", and only the miss path needs
	//	the contents.
	const D3DVERTEXELEMENT9* d3d_elements = nullptr;
	//	Only for messages. An unfed vertex input or a rebuilt pipeline is
	//	unactionable without knowing which shader it was, and these failures
	//	produce no validation message to cross-reference.
	LPCSTR debug_name = nullptr;
	//	The VS and PS file names separately: debug_name keeps only one of them,
	//	and a stage-interface VUID (e.g. 08743) is a property of the PAIR.
	LPCSTR vs_name = nullptr;
	LPCSTR ps_name = nullptr;
	const R_constant_table* ctable = nullptr;
	VkShaderStageFlags stages = 0;
};

//	C4324: the counters below are cache-line aligned on purpose, which pads the class.
#pragma warning(push)
#pragma warning(disable : 4324)
class VK_PipelineManager
{
public:
	struct Entry
	{
		VkPipeline pipeline = VK_NULL_HANDLE;
		VkPipelineLayout layout = VK_NULL_HANDLE;   // weak: owned by m_layouts
		//	The constant table's resolved resource slots, weak for the same
		//	reason and with the same lifetime as the layout: both live in
		//	m_layouts, whose element addresses are stable (node-based map) until
		//	Invalidate clears it, which only happens with the device idle.
		const xr_vector<VK_SamplerBind>* samplers = nullptr;
		//	The table's buffer resources, same lifetime as `samplers`. Never
		//	null for a built entry (graphics or compute); empty when the table
		//	declares none. Declared in the layout, so every one needs a
		//	descriptor written at draw/dispatch.
		const xr_vector<VK_BufferBind>* buffers = nullptr;
		//	The sampler names this graphics layout serves from the canonical
		//	set 0 instead of the per-draw set (binding = the canonical binding),
		//	same lifetime as `samplers`. Never null for a graphics entry, always
		//	null for a compute one. Not read to draw - the canonical set carries
		//	no per-draw writes - only by the -dxdebug audit that compares each
		//	against the state's sampler.
		const xr_vector<VK_SamplerBind>* canon_samplers = nullptr;
		//	Non-null only when this layout's per-draw set (set R5_SET_GRAPHICS_DRAW
		//	on a graphics layout, R5_SET_COMPUTE_DRAW on a compute one - the
		//	historical "Set 0" of the names below) is a NORMAL (non-push) set
		//	layout, i.e. the shader declares more per-draw bindings than
		//	HWVK.max_push_descriptors: the draw/dispatch must take a set
		//	from VK_FrameLoop::AllocSet0(*set0), write it with
		//	vkUpdateDescriptorSets and bind it at that set index with
		//	vkCmdBindDescriptorSets instead of vkCmdPushDescriptorSet. Null =
		//	push layout, the zero-allocation path. Weak, same lifetime as
		//	`samplers`.
		const VK_Set0Layout* set0 = nullptr;
	};

	//	Cached lookup; builds on miss. VK_NULL_HANDLE on build failure, which is
	//	logged once per key. Thread-safe, and single-flight per key: a thread that
	//	misses a key another thread is already building waits for that build and
	//	takes its result instead of compiling a second copy. The wait holds no
	//	manager lock (only the shared side of the build gate, like the build it
	//	waits for). If the build it waited on was discarded - a module of the key
	//	was purged or the layout table cleared meanwhile - the waiter looks the
	//	key up again from scratch, so it never sees the stale result.
	Entry GetGraphics(const VK_PipelineKey& key, const VK_PipelineBuildInfo& info);

	// Compute has no rasterizer/blend/vertex-input state and no attachment
	// formats to key on, so the module's identity (VK_HW::ModuleUid, never the
	// recyclable handle) alone keys it - unlike VK_PipelineKey, which exists
	// because a graphics pipeline bakes state the module can't speak to. Same
	// disk cache, same miss/build/insert shape as GetGraphics.
	Entry GetCompute(VkShaderModule cs, const R_constant_table* ctable);

	// Retires every cached pipeline built from the module with this
	// VK_HW::ModuleUid, so nothing keeps naming a destroyed module. Called by
	// VK_HW when a module is destroyed or its handle value is handed out again.
	// The VkPipelines are not destroyed here - the module may be destroyed
	// while frames that bind its pipelines are in flight - but parked and
	// freed by Invalidate()/Destroy(), which run with the device idle.
	void PurgeModule(u64 module_uid);

	// Bumped by every path that retires pipelines or the objects they name:
	// PurgeModule (a module destroyed, or its handle value handed out again),
	// Invalidate (level unload / device reset) and Destroy. A caller-side memo
	// that holds a VK_PipelineKey, an Entry or a raw VkPipeline compares this
	// against the value it last saw and drops all three on a mismatch - the
	// raw VkShaderModule handles in the key are recyclable, so a key match
	// alone does not prove the entry still describes live objects.
	u64 PurgeEpoch() const { return m_purge_epoch.load(std::memory_order_acquire); }

	// Exclusive side of the build gate. A pipeline create (GetGraphics /
	// GetCompute, from the module-identity read through the driver call) runs
	// WITHOUT m_guard and holds the shared side, because a VkShaderModule may
	// not be destroyed while a create that names it executes
	// (VUID-vkDestroyShaderModule-module-00697). With wait, the returned lock
	// owns the gate once every create in flight has returned; without it,
	// owns_lock() is false while one runs and the caller retries at its next
	// safe point. VK_HW::FlushRetiredShaderModules is the only caller.
	std::unique_lock<std::shared_mutex> LockBuildGate(bool wait);

	// Descriptor set layout for one constant table, wrapped in a pipeline
	// layout. The per-draw set (see vkConstantTable.h, R5_SET_*) is
	// VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR (unless the table
	// declares more than HWVK.max_push_descriptors bindings: then a normal
	// layout, see Entry::set0), bindings taken from reflection by name (see
	// vkConstantTable.h for the register-shift numbering), minus the canonical
	// samplers of a graphics layout. Every GRAPHICS layout carries
	// SamplerCacheVK.CanonLayout() as set 0 and the per-draw set as set 1; a
	// compute layout is the per-draw set alone, at 0. Layouts are shared by
	// binding signature, see GetSigLayout.
	VkPipelineLayout GetLayout(const R_constant_table* ctable, VkShaderStageFlags stages);

	void Destroy();

	// Drop every pipeline but keep the VkPipelineCache. For device reset, where
	// attachment formats and the state objects the keys name both change.
	void Invalidate();

	// VkPipelineCache disk round-trip: the canonical Vulkan warm start. The
	// file name carries vendor / device / pipelineCacheUUID and the blob header
	// is checked against them before vkCreatePipelineCache, so a stale or foreign
	// blob is a cold start. The file read runs outside m_guard.
	void LoadDiskCache();
	// Writes pipeline.cache through a temp file and an atomic rename, so a kill
	// mid-write keeps the previous file. A no-op when nothing was built since the
	// last save. Called from Destroy(), Invalidate() (level unload and device
	// reset) and by CRender::PrewarmPipelines' caller once the warm-up is done.
	void SaveDiskCache();

	//	The counters below are bumped by whichever thread takes a lookup (prewarm
	//	workers included).
	alignas(64) std::atomic<u32> builds{0};
	std::atomic<u32> hits{0};
	std::atomic<u32> failures{0};
	//	Every GetGraphics call that found neither the key in the cache nor a
	//	build of it in flight, counted here before its build attempt. Only a
	//	thread that goes on to build counts a miss: one that finds the key being
	//	built waits, then counts a hit (or re-misses if that build was
	//	discarded), so every miss ends in exactly one of builds / failures, an
	//	OOM-backoff failure, or a discarded (purged) build. `builds`/`failures`
	//	above are ALSO written by GetCompute (its own
	//	Build call, same two counters), so the sum only compares against misses
	//	in a window with no concurrent GetCompute caller. Read directly, same
	//	convention as builds/hits/failures (r5_loader.cpp, r5.cpp, r5_stubs.cpp).
	std::atomic<u32> misses{0};

	//	VkPipelineCreationFeedback telemetry (core 1.3; counted only on a 1.3+
	//	device, graphics and compute creates alike): creates for which the
	//	driver returned a valid feedback, how many of those the VkPipelineCache
	//	served (APPLICATION_PIPELINE_CACHE_HIT). Cache reuse is
	//	feedback_cache_hits / feedback_valid; a zero feedback_valid means
	//	"no signal", not "no hits".
	std::atomic<u32> feedback_valid{0};
	std::atomic<u32> feedback_cache_hits{0};
	//	Layout dedupe telemetry: constant-table layout entries built vs distinct
	//	descriptor signatures (VkDescriptorSetLayout + VkPipelineLayout pairs)
	//	they collapsed to. tables >> sigs is the dedupe working: every table
	//	with an equal binding signature shares one pipeline layout, so a pipeline
	//	switch between them no longer changes layout.
	std::atomic<u32> layout_tables{0};
	std::atomic<u32> layout_sigs{0};

private:
	//	Canonical identity of one descriptor-set layout: exactly what Vulkan's
	//	"identically defined" compatibility rule looks at, and nothing about the
	//	constant table it was derived from. Every binding has count 1, no
	//	immutable samplers and the same stage mask (ALL_GRAPHICS for a graphics
	//	layout, COMPUTE for a compute one), so (binding, type) per binding plus
	//	the graphics/compute split is the whole definition. `bindings` is sorted
	//	ascending, each element (binding << 16) | VkDescriptorType.
	struct SigKey
	{
		bool graphics = false;
		xr_vector<u64> bindings;
		bool operator==(const SigKey& o) const { return graphics == o.graphics && bindings == o.bindings; }
	};
	struct SigKeyHash
	{
		size_t operator()(const SigKey& k) const noexcept
		{
			u64 h = k.graphics ? 0x9E3779B97F4A7C15ull : 0xC2B2AE3D27D4EB4Full;
			for (u64 b : k.bindings)
			{
				h ^= b + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
				h *= 1099511628211ull;
			}
			return size_t(h);
		}
	};
	//	The Vulkan objects of one signature, shared by every constant table that
	//	reduces to it. Owned by m_sig_layouts (node-based: addresses stable until
	//	Invalidate, same lifetime rule as m_layouts).
	struct SigLayout
	{
		VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
		VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
		//	Set-0 allocation shape; set_layout is its `layout`. Only filled for
		//	a non-push Set 0 (see Entry::set0), otherwise left empty.
		VK_Set0Layout set0;
		bool set0_allocated = false;
	};

	struct LayoutEntry
	{
		//	The shared layout objects for this table's binding signature. Never
		//	null for an entry GetLayoutEntry returns.
		const SigLayout* sig = nullptr;
		//	Built by the same walk that builds the set layout - the draw path
		//	needs the same slots the layout declares, and the two must agree.
		xr_vector<VK_SamplerBind> samplers;
		//	Buffer resources, one per distinct binding; see VK_BufferBind.
		xr_vector<VK_BufferBind> buffer_binds;
		//	The canonical sampler names this table declares, resolved by the same
		//	walk; graphics layouts only. See Entry::canon_samplers.
		xr_vector<VK_SamplerBind> canon_samplers;
	};

	//	Everything derived once per constant table. GetLayout above is the
	//	public face of it; the draw path reaches the sampler list through the
	//	Entry that GetGraphics hands back. nullptr if the layout could not be
	//	built. Takes m_guard.
	const LayoutEntry* GetLayoutEntry(const R_constant_table* ctable, VkShaderStageFlags stages);

	//	out_result, when given, receives the vkCreate*Pipelines result
	//	(VK_SUCCESS for a failure that never reached the driver), so a caller can
	//	tell an out-of-memory null pipeline, which is worth retrying, from a
	//	permanent one.
	VkPipeline Build(const VK_PipelineKey& key, const VK_PipelineBuildInfo& info,
	                 VkPipelineLayout layout, VkResult* out_result = nullptr);
	VkPipeline BuildCompute(VkShaderModule cs, VkPipelineLayout layout, VkResult* out_result = nullptr);
	//	Folds one create's VkPipelineCreationFeedback into the counters above;
	//	true when it was valid and reported a pipeline-cache hit.
	bool NoteCreationFeedback(const VkPipelineCreationFeedback& fb);

	//	True when a pipeline built without m_guard from the module identities
	//	`ids` (zeros ignored) may still be published: nothing cleared the layout
	//	table meanwhile (m_reset_epoch) and none of those modules was purged
	//	since the miss (m_recent_purges). `purge_epoch`/`reset_epoch` are the
	//	values read before the module identities were. Caller holds m_guard.
	bool BuildStillValid(const u64* ids, u32 count, u64 purge_epoch, u64 reset_epoch) const;

	//	Layout cache identity. The table pointer alone is not an identity: a
	//	table lives inside its SVS/SPS/... or is a pass-merged heap object, and a
	//	freed one's address is reused by the next table, which would then be
	//	handed the previous table's descriptor set layout and sampler list.
	//	`generation` is a 64-bit content fingerprint of exactly what
	//	GetLayoutEntry reads from the table (r5_ctable_generation, vkPipeline.cpp):
	//	two parses of the same address that differ in any binding differ in it.
	//	`stages` is part of the layout (every binding's stageFlags), so the same
	//	table under two stage masks is two layouts. Push vs normal Set 0 needs no
	//	field of its own: it is a pure function of the binding count (table +
	//	stages) against the fixed device limit, see LayoutEntry::set0_allocated.
	struct LayoutKey
	{
		const R_constant_table* table;
		u64 generation;
		VkShaderStageFlags stages;
		bool operator==(const LayoutKey& o) const
		{
			return table == o.table && generation == o.generation && stages == o.stages;
		}
	};
	struct LayoutKeyHash
	{
		size_t operator()(const LayoutKey& k) const noexcept
		{
			u64 h = u64(uintptr_t(k.table)) * 0x9E3779B97F4A7C15ull;
			h ^= k.generation + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
			h ^= u64(k.stages) * 0xC2B2AE3D27D4EB4Full;
			return size_t(h);
		}
	};

	//	Inserts under m_guard (caller holds it) and records the key under each
	//	module identity it names, so PurgeModule can find it without a scan.
	void CacheInsert(const VK_PipelineKey& key, const Entry& entry);

	xr_unordered_map<VK_PipelineKey, Entry, VK_PipelineKeyHash> m_cache;
	//	Keys a GetGraphics call is building right now (stamped keys, so the same
	//	identity as m_cache). Guarded by m_guard; the builder erases its key and
	//	wakes m_inflight_cv on every way out of the build, publishing or not.
	//	Teardown needs no special case: Invalidate/Destroy take m_build_gate
	//	exclusively, and every builder and every waiter holds its shared side
	//	until it returns, so the set is empty whenever the gate is held.
	xr_unordered_set<VK_PipelineKey, VK_PipelineKeyHash> m_inflight;
	std::condition_variable_any m_inflight_cv;
	//	module uid -> the m_cache keys that name it. May hold a key a sibling
	//	module's purge already erased; erasing an absent key is a no-op. A purged
	//	key is not re-inserted by a build that ran across the purge: GetGraphics
	//	checks BuildStillValid before CacheInsert and destroys that pipeline.
	xr_unordered_map<u64, xr_vector<VK_PipelineKey>> m_keys_by_module;
	xr_unordered_map<u64, Entry> m_compute_cache; // key: module uid (VK_HW::ModuleUid, never 0)
	//	Pipelines of purged modules, destroyed by Invalidate() (device idle).
	xr_vector<VkPipeline> m_retired_pipelines;
	//	See PurgeEpoch(). Written under m_guard, read lock-free on the draw path.
	std::atomic<u64> m_purge_epoch{0};
	//	See LockBuildGate(). Shared-held by BuildScope for one create.
	//	Lock order (outermost first):
	//	  m_build_gate -> { VK_HW::m_module_records_guard,
	//	                    m_guard (-> VK_SamplerCache::m_canon_guard),
	//	                    VK_HW::m_retired_modules_guard }
	//	The gate is shared for every build and unique only for the forced flush
	//	of retired shader modules. The braced locks are siblings: none is held
	//	while another is taken. m_cache_rw, where used, precedes m_guard.
	std::shared_mutex m_build_gate;
	//	Bumped (under m_guard) only by Invalidate/Destroy: unlike m_purge_epoch it
	//	says "m_layouts was cleared", which is what makes a build that straddled
	//	it unpublishable (its Entry would point into the cleared layout table).
	std::atomic<u64> m_reset_epoch{0};
	//	The module uid retired by purge-epoch bump number N (slot N % size), 0
	//	for a bump that retired no single module (Invalidate). Lets a build that
	//	straddled bumps tell "some other module died" from "mine did" without
	//	calling into VK_HW (see the lock order at m_build_gate). Written
	//	and read under m_guard only.
	enum { k_recent_purges = 64 };
	u64 m_recent_purges[k_recent_purges] = {};
	//	Shared hold on m_build_gate for one create: from the module-identity
	//	read through the driver call. The exclusive side never waits on a
	//	create except at device teardown, so this never waits for long.
	struct BuildScope
	{
		std::shared_lock<std::shared_mutex> hold;
		explicit BuildScope(std::shared_mutex& gate) : hold(gate) {}
		BuildScope(const BuildScope&) = delete;
		BuildScope& operator=(const BuildScope&) = delete;
	};
	xr_unordered_map<LayoutKey, LayoutEntry, LayoutKeyHash> m_layouts;
	//	Descriptor signature -> shared layout objects; see SigKey. Cleared with
	//	m_layouts by Invalidate (device idle).
	xr_unordered_map<SigKey, SigLayout, SigKeyHash> m_sig_layouts;
	//	Finds or creates the layouts for one signature. `bindings` is the table's
	//	binding list, already sorted and carrying the layout's stage flags.
	//	nullptr when the set layout or pipeline layout cannot be built, or the
	//	allocated-set fallback cannot hold the signature (logged). Caller holds
	//	m_guard.
	const SigLayout* GetSigLayout(const xr_vector<VkDescriptorSetLayoutBinding>& bindings, bool graphics);
	//	Created once by LoadDiskCache() (serialised by its own mutex, not m_guard)
	//	and destroyed by Destroy();
	//	read lock-free by worker-thread builds and the first-touch null checks,
	//	hence atomic - no extra lock on the build path.
	std::atomic<VkPipelineCache> m_pipeline_cache{VK_NULL_HANDLE};
	//	Keeps m_pipeline_cache alive for SaveDiskCache's lock-free-of-m_guard
	//	vkGetPipelineCacheData: shared there, unique in Destroy() around
	//	vkDestroyPipelineCache.
	std::shared_mutex m_cache_rw;
	//	`builds` at the last successful pipeline.cache write; SaveDiskCache skips
	//	the write while it is unchanged.
	u32 m_saved_builds = 0;
	//	GetTickCount64() before which a miss is not built: an OOM failure is not
	//	memoised, and retrying a driver compile on every draw of the same pipeline
	//	would turn memory pressure into a stall.
	ULONGLONG m_oom_retry_after_ms = 0;
	xrCriticalSection m_guard;
};
#pragma warning(pop)

extern VK_PipelineManager PipelineManagerVK;
