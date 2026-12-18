// vkConstantTable.h : SPIR-V reflection into R_constant_table mirror.
// Links spirv-reflect from VulkanSDK. Produces member offsets, resource
// bindings, and sampler metadata. Mirror of dx10r_constants.cpp for Vulkan.

#pragma once

#include <spirv_reflect.h>
#include <memory>
#include "vkVertexInput.h"
#include "../xrRender/r_constants.h"

// ---------------------------------------------------------------------------
// Binding model. Each t/s/u class has six disjoint 128-slot stage windows.
// Cbuffers keep their existing six 16-slot windows at 256..351. DXC,
// reflection, and pipeline layout construction use these helpers as inverses.
// ---------------------------------------------------------------------------
enum R5_VK_StageOrdinal : u32
{
    R5_VK_STAGE_PIXEL = 0,
    R5_VK_STAGE_VERTEX,
    R5_VK_STAGE_GEOMETRY,
    R5_VK_STAGE_HULL,
    R5_VK_STAGE_DOMAIN,
    R5_VK_STAGE_COMPUTE,
    R5_VK_STAGE_COUNT,
};

enum R5_VK_ResourceClass : u32
{
    R5_VK_RESOURCE_TEXTURE,
    R5_VK_RESOURCE_SAMPLER,
    R5_VK_RESOURCE_UAV,
};

static constexpr u32 R5_VK_RESOURCE_SLOT_COUNT = 128;
static constexpr u32 R5_VK_RESOURCE_STAGE_COUNT = R5_VK_STAGE_COUNT;
static constexpr u32 R5_VK_RESOURCE_CLASS_STRIDE = R5_VK_RESOURCE_SLOT_COUNT * R5_VK_RESOURCE_STAGE_COUNT;
static constexpr u32 R5_VK_SHIFT_B = 256;
static constexpr u32 R5_VK_SHIFT_B_STRIDE = 16;
static constexpr u32 R5_VK_RESOURCE_TEXTURE_BASE = 512;
static constexpr u32 R5_VK_RESOURCE_SAMPLER_BASE = R5_VK_RESOURCE_TEXTURE_BASE + R5_VK_RESOURCE_CLASS_STRIDE;
static constexpr u32 R5_VK_RESOURCE_UAV_BASE = R5_VK_RESOURCE_SAMPLER_BASE + R5_VK_RESOURCE_CLASS_STRIDE;
// Existing users name this common 128-slot local-resource limit.
static constexpr u32 R5_VK_SHIFT_SPAN = R5_VK_RESOURCE_SLOT_COUNT;

constexpr u32 r5_vk_resource_class_base(R5_VK_ResourceClass resourceClass)
{
    return resourceClass == R5_VK_RESOURCE_TEXTURE ? R5_VK_RESOURCE_TEXTURE_BASE :
           resourceClass == R5_VK_RESOURCE_SAMPLER ? R5_VK_RESOURCE_SAMPLER_BASE :
                                                    R5_VK_RESOURCE_UAV_BASE;
}

constexpr u32 r5_vk_resource_binding_base(R5_VK_ResourceClass resourceClass, R5_VK_StageOrdinal stage)
{
    return r5_vk_resource_class_base(resourceClass) + u32(stage) * R5_VK_RESOURCE_SLOT_COUNT;
}

constexpr u32 r5_vk_b_stage_ordinal(R5_VK_StageOrdinal stage)
{
    return stage == R5_VK_STAGE_VERTEX ? 0 :
           stage == R5_VK_STAGE_PIXEL ? 1 :
           stage == R5_VK_STAGE_GEOMETRY ? 2 :
           stage == R5_VK_STAGE_HULL ? 3 :
           stage == R5_VK_STAGE_DOMAIN ? 4 : 5;
}

constexpr u32 r5_vk_b_binding_base(R5_VK_StageOrdinal stage)
{
    return R5_VK_SHIFT_B + r5_vk_b_stage_ordinal(stage) * R5_VK_SHIFT_B_STRIDE;
}

inline bool r5_vk_stage_from_dest(u32 stageFlag, R5_VK_StageOrdinal& outStage)
{
    switch (stageFlag & 0xFF)
    {
    case RC_dest_pixel:    outStage = R5_VK_STAGE_PIXEL; return true;
    case RC_dest_vertex:   outStage = R5_VK_STAGE_VERTEX; return true;
    case RC_dest_geometry: outStage = R5_VK_STAGE_GEOMETRY; return true;
    case RC_dest_hull:     outStage = R5_VK_STAGE_HULL; return true;
    case RC_dest_domain:   outStage = R5_VK_STAGE_DOMAIN; return true;
    case RC_dest_compute:  outStage = R5_VK_STAGE_COMPUTE; return true;
    default: return false;
    }
}

inline bool r5_vk_stage_from_profile(const char* targetProfile, R5_VK_StageOrdinal& outStage)
{
    // Each index is only read once the byte before it is known non-NUL, so an
    // empty or one-character profile never reads past its terminator.
    if (!targetProfile || !targetProfile[0] || !targetProfile[1] || targetProfile[1] != 's' || targetProfile[2] != '_')
        return false;

    switch (targetProfile[0])
    {
    case 'p': outStage = R5_VK_STAGE_PIXEL; return true;
    case 'v': outStage = R5_VK_STAGE_VERTEX; return true;
    case 'g': outStage = R5_VK_STAGE_GEOMETRY; return true;
    case 'h': outStage = R5_VK_STAGE_HULL; return true;
    case 'd': outStage = R5_VK_STAGE_DOMAIN; return true;
    case 'c': outStage = R5_VK_STAGE_COMPUTE; return true;
    default: return false;
    }
}

// Stage window inside the b range, from the CB_Buffer*Shader nibble
// (r_constants.h).
inline u32 r5_vk_b_base(u32 cb_type)
{
    switch (cb_type)
    {
    case 0x20 /*CB_BufferVertexShader*/:   return r5_vk_b_binding_base(R5_VK_STAGE_VERTEX);
    case 0x10 /*CB_BufferPixelShader*/:    return r5_vk_b_binding_base(R5_VK_STAGE_PIXEL);
    case 0x30 /*CB_BufferGeometryShader*/: return r5_vk_b_binding_base(R5_VK_STAGE_GEOMETRY);
    case 0x40 /*CB_BufferHullShader*/:     return r5_vk_b_binding_base(R5_VK_STAGE_HULL);
    case 0x50 /*CB_BufferDomainShader*/:   return r5_vk_b_binding_base(R5_VK_STAGE_DOMAIN);
    case 0x60 /*CB_BufferComputeShader*/:  return r5_vk_b_binding_base(R5_VK_STAGE_COMPUTE);
    default:                               return R5_VK_SHIFT_B;
    }
}

// Per-stage resource-index bases, mirroring CTexture::ResourceShaderType.
// R_Backend::get_ActiveTexture, the DX texture-apply path and the blender
// recorders all route by these ranges, so a resource index that drops its
// stage base binds to the wrong stage.
enum
{
    R5_RST_PIXEL = 0,
    R5_RST_VERTEX = D3DVERTEXTEXTURESAMPLER0,
    R5_RST_GEOMETRY = R5_RST_VERTEX + 256,
    R5_RST_HULL = R5_RST_GEOMETRY + 256,
    R5_RST_DOMAIN = R5_RST_HULL + 256,
    R5_RST_COMPUTE = R5_RST_DOMAIN + 256,
    //	One past the last sampled/sampler index, == CTexture::rstInvalid.
    R5_RST_SPAN = R5_RST_COMPUTE + 256,
};

// ---------------------------------------------------------------------------
// Engine-side resource identity.
//
// An R_constant's samp.index is what a blender binds by and what CBackend's
// state arrays are addressed with, so it must name the resource CLASS as well
// as the stage and the local register: within one stage a sampled t0 and a
// storage u0 are two different resources that may be live in the same shader,
// and an index that encodes only stage+register makes them one.
//
// Sampled images and samplers share the stage numbering above because they
// already resolve out of disjoint state - CBackend's texture arrays versus
// vkState::samplers - so they can never collide. UAVs resolve out of the same
// kind of state as sampled images, so they own a window of their own starting
// where the sampled numbering ends.
//
// Layout, for stage S and local register N (N < R5_VK_RESOURCE_SLOT_COUNT):
//
//   t#/s# : r5_vk_stage_resource_index_base(S) + N
//   u#    : R5_RST_UAV_BASE + r5_vk_stage_resource_index_base(S) + N
//
// Widest index is R5_RST_UAV_BASE + R5_RST_COMPUTE + 127 = 2945, so the u16
// R_constant_load::index carries it without truncation.
// ---------------------------------------------------------------------------
static constexpr u32 R5_RST_UAV_BASE = R5_RST_SPAN;
static constexpr u32 R5_RST_INDEX_LIMIT = R5_RST_UAV_BASE + R5_RST_SPAN;
static_assert(R5_RST_INDEX_LIMIT <= 65535, "engine resource index must fit R_constant_load::index");

constexpr u32 r5_vk_stage_resource_index_base(R5_VK_StageOrdinal stage)
{
    return stage == R5_VK_STAGE_PIXEL ? R5_RST_PIXEL :
           stage == R5_VK_STAGE_VERTEX ? R5_RST_VERTEX :
           stage == R5_VK_STAGE_GEOMETRY ? R5_RST_GEOMETRY :
           stage == R5_VK_STAGE_HULL ? R5_RST_HULL :
           stage == R5_VK_STAGE_DOMAIN ? R5_RST_DOMAIN :
                                             R5_RST_COMPUTE;
}

constexpr u32 r5_vk_resource_class_index_base(R5_VK_ResourceClass resourceClass)
{
    return resourceClass == R5_VK_RESOURCE_UAV ? R5_RST_UAV_BASE : 0;
}

// Reflection's forward direction: SPIR-V (class, stage, local register) to the
// index CBackend and the blenders carry.
constexpr u32 r5_vk_resource_index(R5_VK_ResourceClass resourceClass, R5_VK_StageOrdinal stage, u32 localSlot)
{
    return r5_vk_resource_class_index_base(resourceClass) + r5_vk_stage_resource_index_base(stage) + localSlot;
}

// Which class window an index falls in. Samplers answer FALSE alongside
// sampled images - the two share one window on purpose (see above), and the
// declared RC_* class is what tells them apart.
inline bool r5_vk_resource_index_is_uav(u32 index)
{
    return index >= R5_RST_UAV_BASE;
}

// The inverse of r5_vk_resource_index. Recovers the stage and the local
// register after stripping the class window, so a u# and a t# on the same
// stage-local register decompose to the same (stage, slot) pair in their own
// class - which is exactly what routes them to independent backend state.
// FALSE for any index outside a real (class, stage) window.
inline bool r5_vk_resource_index_decompose(u32 index, R5_VK_StageOrdinal& outStage, u32& outSlot)
{
    const u32 staged = index - r5_vk_resource_class_index_base(
        r5_vk_resource_index_is_uav(index) ? R5_VK_RESOURCE_UAV : R5_VK_RESOURCE_TEXTURE);

    if (staged >= R5_RST_COMPUTE) outStage = R5_VK_STAGE_COMPUTE;
    else if (staged >= R5_RST_DOMAIN) outStage = R5_VK_STAGE_DOMAIN;
    else if (staged >= R5_RST_HULL) outStage = R5_VK_STAGE_HULL;
    else if (staged >= R5_RST_GEOMETRY) outStage = R5_VK_STAGE_GEOMETRY;
    else if (staged >= R5_RST_VERTEX) outStage = R5_VK_STAGE_VERTEX;
    else outStage = R5_VK_STAGE_PIXEL;

    outSlot = staged - r5_vk_stage_resource_index_base(outStage);
    return outSlot < R5_VK_RESOURCE_SLOT_COUNT;
}

// ---------------------------------------------------------------------------
// Buffer resources in R_constant::vk_dim.
//
// R_constant (shared with the D3D renderers) records a resource as an engine
// index plus a class, which can only say "sampled image" or "storage image".
// StructuredBuffer / RWStructuredBuffer / Buffer<T> / RWBuffer<T> are
// descriptors of other types, so the reflected descriptor type is carried in
// vk_dim, which is otherwise a small image-dimension enum (R_constant::VK_DIM_*
// is 0..2): the high bit marks "this is a buffer", bits 0..7 are the
// SpvReflectDescriptorType, which equals the VkDescriptorType, and bits 8..9
// are the texel element class of a Buffer<T> / RWBuffer<T> (R5_VK_TexelElem;
// 0 for every other buffer kind). vk_dim is part of R_constant::equal() and of
// the layout-cache table fingerprint, so tables differing only here still stay
// distinct.
//
// Consumers: GetLayoutEntry declares these bindings with the right descriptor
// type and lists them as VK_BufferBind (not VK_SamplerBind). The draw and
// dispatch binders write each one with a live shader bus texel buffer view when
// the resolver registered through vk_set_texel_buffer_resolver (vkDraw.h)
// answers for it, else with HWVK's dummy buffer; a graphics-stage UAV always
// takes the dummy.
// ---------------------------------------------------------------------------
static constexpr u16 R5_VK_DIM_BUFFER_FLAG = 0x8000;

// Numeric class of a texel buffer's element (the sampled type of its
// OpTypeImage). It picks which dummy view the draw/dispatch writes into an
// unbound Buffer<T> / RWBuffer<T>: the view's format must have the numeric
// type the shader's Sampled Type names (float: R32G32B32A32_SFLOAT, uint:
// R32_UINT, sint: R32_SINT), or the descriptor is invalid for that shader.
enum R5_VK_TexelElem : u32
{
    R5_VK_ELEM_FLOAT = 0,
    R5_VK_ELEM_UINT = 1,
    R5_VK_ELEM_SINT = 2,
};

constexpr u16 r5_vk_dim_buffer(u32 descriptorType, u32 elem = R5_VK_ELEM_FLOAT)
{
    return u16(R5_VK_DIM_BUFFER_FLAG | ((elem & 3u) << 8) | (descriptorType & 0xFFu));
}
constexpr bool r5_vk_dim_is_buffer(u16 vkDim)
{
    return 0 != (vkDim & R5_VK_DIM_BUFFER_FLAG);
}
constexpr u32 r5_vk_dim_buffer_descriptor_type(u16 vkDim)
{
    return u32(vkDim & 0xFFu);
}
constexpr u32 r5_vk_dim_buffer_elem(u16 vkDim)
{
    return u32((vkDim >> 8) & 3u);
}

// ---------------------------------------------------------------------------
// Per-stage resource binding (texture, sampler, UAV)
// ---------------------------------------------------------------------------
struct VK_ResourceBinding
{
    shared_str  name;
    u32         set = 0;
    u32         binding = 0;        // shifted SPIR-V binding, as reflected
    u32         spirv_id = 0;       // OpVariable result id, for debug only
    u16         index = u16(-1);    // engine resource index: class + stage + local slot
    u16         type = u16(-1);     // RC_dx10texture, RC_sampler, RC_dx11UAV
    u16         dim = 0;            // R_constant::VK_DIM_*, for the unbound view type; r5_vk_dim_buffer() for a buffer
    //	SpvReflectDescriptorType, numerically the VkDescriptorType the binding
    //	needs: SAMPLER, SAMPLED_IMAGE, STORAGE_IMAGE, UNIFORM_TEXEL_BUFFER,
    //	STORAGE_TEXEL_BUFFER or STORAGE_BUFFER.
    u32         desc_type = 0;
    //	The image's declared SpvDim and OpTypeImage Arrayed bit, sampled and
    //	storage images only (image_dim stays -1 otherwise, since SpvDim1D is 0).
    //	`dim` above folds 1D/arrayed shapes the engine cannot back into the
    //	nearest R_constant::VK_DIM_*; these keep the exact shape.
    u32         image_dim = u32(-1); // SpvDim (SpvDim1D, SpvDim2D, SpvDimCube, ...)
    u32         image_arrayed = 0;
    //	OpTypeImage Image Format, storage images only (SpvImageFormatUnknown
    //	for every other class). SpvImageFormatUnknown means the shader named no
    //	format, which is only legal to write - and to read - on a device
    //	reporting shaderStorageImageWriteWithoutFormat /
    //	shaderStorageImageReadWithoutFormat.
    u32         image_format = 0;   // SpvImageFormatUnknown
};

// ---------------------------------------------------------------------------
// Per-stage constant-buffer member offset/size
// ---------------------------------------------------------------------------
struct VK_ConstantMember
{
    shared_str name;
    u16        offset = 0;
    u16        size = 0;
    u16        type = u16(-1);      // RC_float, RC_int, RC_bool
    u16        cls_type = u16(-1);  // RC_1x4, RC_4x4, etc.
    u16        block = 0;           // b-register index of the owning cbuffer
};

// ---------------------------------------------------------------------------
// One reflected constant buffer. X-Ray shaders declare several: $Globals (the
// loose `uniform float4 foo;` declarations DXC folds together) plus named ones
// like dynamic_transforms and static_globals.
// ---------------------------------------------------------------------------
struct VK_ConstantBlock
{
    shared_str name;
    u32 binding = 0;    // shifted SPIR-V binding, as reflected
    u32 index = 0;      // b-register index = binding - r5_vk_b_base(stage)
    u32 size = 0;       // DX-layout padded size
};

// ---------------------------------------------------------------------------
// Per-stage reflection result: members in $Globals and resource bindings.
// ---------------------------------------------------------------------------
struct VK_StageReflection
{
    xr_vector<VK_ConstantMember> members;
    xr_vector<VK_ResourceBinding> resources;
    xr_vector<VK_ConstantBlock> blocks;
    // vertex stage only: semantics the VS declares, with owned strings
    xr_vector<VK_VertexInput> inputs;
    // vertex stage only: the first output (location 0) is TEXCOORD0 with at least two components, so
    // the shader bus object mask can sample the base texture with it (R4's SVS::bus_uv_first)
    bool uv_first = false;
    u32 cbuffer_size = 0;   // size of $Globals (0 if the shader has none)
    // pixel stage only: how many SV_Target outputs the PS declares (0 for
    // any other stage). The draw path compares this against the scope's
    // attachment count to catch a shader whose output layout does not match
    // the scope it is drawn into.
    u32 output_count = 0;
};

// One owner for a parsed spirv-reflect module: the destructor is the only
// spvReflectDestroyShaderModule call on the shared-parse path, so every exit
// destroys it exactly once. Heap-allocated because the module struct is
// handed between owners (cache load -> constant-table parse) and its
// internals are not documented as relocatable.
struct R5_SpvModuleDeleter
{
    void operator()(SpvReflectShaderModule* m) const noexcept
    {
        spvReflectDestroyShaderModule(m);
        delete m;
    }
};
using R5_SpvModulePtr = std::unique_ptr<SpvReflectShaderModule, R5_SpvModuleDeleter>;

// Parses `spvData` into a new owned module. Null on failure; *outResult (when
// given) carries spirv-reflect's code.
R5_SpvModulePtr r5_spv_module_create(const void* spvData, size_t spvSize, SpvReflectResult* outResult = nullptr);

// Descriptor set numbering of a pipeline layout.
//   graphics: set 0 = the canonical samplers (SamplerCacheVK.CanonSet(), bound
//             once per command buffer, identical in every graphics layout so
//             it stays valid across layout changes);
//             set 1 = everything else, the per-draw set - a push descriptor
//             set, or an allocated one past maxPushDescriptors bindings.
//   compute:  set 0 = the per-draw set; no canonical samplers.
// The SPIR-V a graphics module is created from is rewritten to this numbering
// by VK_ConstantTable::RemapGraphicsSets, never in the compiler's output: DXC's
// -fvk-*-shift flags cannot do it ("N M" shifts registers of HLSL space M, and
// no X-Ray shader declares a space, so M = 1 matches nothing).
static constexpr u32 R5_SET_GRAPHICS_CANON = 0;
static constexpr u32 R5_SET_GRAPHICS_DRAW = 1;
static constexpr u32 R5_SET_COMPUTE_DRAW = 0;

// Outcome of VK_ConstantTable::RemapGraphicsSets.
enum R5_SetRemap
{
    R5_SETREMAP_NONE,    // nothing to move (no resources, or a compute module): use the input as is
    R5_SETREMAP_DONE,    // the rewritten module is in `out`
    R5_SETREMAP_FAILED,  // the module could not be rewritten and must not be created
};

// ---------------------------------------------------------------------------
// VK_ConstantTable: parses SPIR-V via spirv-reflect and populates an
// R_constant_table from the result. Handles all 6 stages (vs/ps/gs/cs/hs/ds).
// ---------------------------------------------------------------------------
class VK_ConstantTable
{
public:
    // Parse compiled SPIR-V bytecode. Populates the R_constant_table and
    // fills optional per-stage reflection data. If outStage is non-null,
    // the raw member/resource lists are stored there (for debug, caching,
    // or vertex-input construction).
    //
    // stageFlag: RC_dest_pixel, RC_dest_vertex, etc.
    //
    // FALSE refuses the module: the caller must destroy the shader module it
    // built from this SPIR-V and fail, never publish it. On FALSE the table is
    // left exactly as it was found - still sorted, with no half-filled stage -
    // and outStage is not written, so a caller that ignores the result would be
    // running on a module with no reflection at all.
    static BOOL Parse(
        const void* spvData,
        u32 spvSize,
        u32 stageFlag,
        R_constant_table& table,
        VK_StageReflection* outStage = nullptr);

    // Same as Parse, over a module the caller already parsed from these exact
    // bytes (no second spvReflectCreateShaderModule). The module is only read:
    // the caller keeps ownership and destroys it. Output is identical to
    // Parse(spvData...) for the same bytes.
    static BOOL ParseModule(
        SpvReflectShaderModule& module,
        u32 stageFlag,
        R_constant_table& table,
        VK_StageReflection* outStage = nullptr);

    // Warm-load hand-off from VK_ShaderCache::LoadPath: the module it parsed to
    // validate a cache hit is parked here, per thread, so the Parse that
    // follows on the same buffer (create_shader_vk: Load, then parse_vk, on the
    // one worker thread) reuses it instead of parsing the SPIR-V again. Parse
    // consumes the slot on its next call: it uses the module only when the
    // bytes it was given are identical to the module's own copy of the code
    // (size + memcmp), and drops it otherwise, so a stale slot - another
    // buffer that reuses the freed address, a compile-path call - can never
    // be mistaken for the matching one. A null argument just clears the slot.
    static void StashModule(R5_SpvModulePtr module);

    // Rewrites a graphics-stage module to the graphics set numbering above, on a
    // copy of the words: every sampler variable whose name is in the canonical
    // table (r5_canon_sampler_binding) keeps set 0 and takes its table index as
    // binding; every other (set 0, register-window binding) resource becomes
    // (set 1, the same binding).
    //
    // Runs on the way into vkCreateShaderModule (VK_HW::CreateShaderModule) and
    // on nothing else: the SPIR-V that is cached on disk and handed to Parse is
    // the DXC output untouched (so the shader cache key needs no new epoch),
    // reflection still numbers every resource in its register window - the
    // engine resource index a blender and the R5 passes bind by - and the
    // layout builder (vkPipeline.cpp) puts the reflected bindings in set 1 and
    // drops the canonical samplers by NAME and graphics-ness, the same two
    // facts this function keys on.
    // Compute modules are never touched: a compute pipeline layout has one set.
    static R5_SetRemap RemapGraphicsSets(const void* spvData, size_t spvSize, xr_vector<u32>& out);

private:
    //	Both take stageFlag's resolved ordinal: Parse refuses a destination that
    //	names no stage before either of these runs, so neither has to answer for
    //	one.
    static void ParseMembers(SpvReflectShaderModule& module, u32 stageFlag,
        R5_VK_StageOrdinal stageOrdinal, VK_StageReflection& stage, R_constant_table& table);
    //	FALSE refuses the whole module: see the definition's note on
    //	unformatted storage images.
    static BOOL ParseResources(SpvReflectShaderModule& module,
        R5_VK_StageOrdinal stageOrdinal, VK_StageReflection& stage, R_constant_table& table);
    static void ParseInputs(SpvReflectShaderModule& module, VK_StageReflection& stage);
    static void ParseOutputs(SpvReflectShaderModule& module, VK_StageReflection& stage);
    static void ParseVertexOutputs(SpvReflectShaderModule& module, VK_StageReflection& stage);
    //	`name` decides unsigned integers: a uint member is RC_uint only for the
    //	shader bus's `bus_` lanes and RC_int otherwise (dx10r_constants.cpp makes
    //	any other uint fatal; R5 keeps accepting it as an int).
    static u16 MapSpvType(const SpvReflectTypeDescription& type, const char* name);
    static u16 MapSpvClass(SpvReflectNumericTraits numeric);
};
