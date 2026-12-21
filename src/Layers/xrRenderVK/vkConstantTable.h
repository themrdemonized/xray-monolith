// vkConstantTable.h : SPIR-V reflection into an R_constant_table (spirv-reflect from the VulkanSDK).
// Produces member offsets, resource bindings and sampler metadata; the Vulkan mirror of dx10r_constants.cpp.

#pragma once

#include <spirv_reflect.h>
#include <memory>
#include "vkBindingLayout.h"
#include "vkSpvSetRemap.h"
#include "vkVertexInput.h"
#include "../xrRender/r_constants.h"

// The binding windows (R5_VK_Stage*, R5_VK_Resource*, r5_vk_*_binding_base, r5_vk_stage_from_profile) are in
// vkBindingLayout.h, shared with the offline shader validator. What follows needs engine types.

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

// Stage window inside the b range, from the CB_Buffer*Shader nibble (r_constants.h).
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

// Per-stage resource-index bases, mirroring CTexture::ResourceShaderType. R_Backend::get_ActiveTexture, the DX
// texture-apply path and the blender recorders route by these ranges, so a resource index that drops its stage
// base binds to the wrong stage.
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
// An R_constant's samp.index is what a blender binds by and what CBackend's state arrays are addressed with,
// so it names the resource class as well as the stage and local register: within one stage a sampled t0 and
// a storage u0 are different resources that may be live in one shader.
//
// Sampled images and samplers share the stage numbering above because they resolve out of disjoint state
// (CBackend's texture arrays versus vkState::samplers). UAVs resolve out of the same kind of state as sampled
// images, so they own a window starting where the sampled numbering ends.
//
// Layout, for stage S and local register N (N < R5_VK_RESOURCE_SLOT_COUNT):
//
//   t#/s# : r5_vk_stage_resource_index_base(S) + N
//   u#    : R5_RST_UAV_BASE + r5_vk_stage_resource_index_base(S) + N
//
// The widest index is R5_RST_UAV_BASE + R5_RST_COMPUTE + 127 = 2945, which the u16 R_constant_load::index carries.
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

// Reflection's forward direction: SPIR-V (class, stage, local register) to the index CBackend and the blenders carry.
constexpr u32 r5_vk_resource_index(R5_VK_ResourceClass resourceClass, R5_VK_StageOrdinal stage, u32 localSlot)
{
    return r5_vk_resource_class_index_base(resourceClass) + r5_vk_stage_resource_index_base(stage) + localSlot;
}

// Which class window an index falls in. Samplers answer false alongside sampled images: the two share one
// window on purpose, and the declared RC_* class tells them apart.
inline bool r5_vk_resource_index_is_uav(u32 index)
{
    return index >= R5_RST_UAV_BASE;
}

// The inverse of r5_vk_resource_index: strips the class window and recovers stage and local register, so a u#
// and a t# on the same register decompose to the same (stage, slot) in their own class. False for an index
// outside a real (class, stage) window.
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
// R_constant (shared with the D3D renderers) records a resource as an engine index plus a class that can only
// say "sampled image" or "storage image". StructuredBuffer / RWStructuredBuffer / Buffer<T> / RWBuffer<T> are
// descriptors of other types, so the reflected descriptor type is carried in vk_dim (otherwise a small
// image-dimension enum, R_constant::VK_DIM_* = 0..2): the high bit marks a buffer, bits 0..7 are the
// SpvReflectDescriptorType (equal to the VkDescriptorType), bits 8..9 are the texel element class of a
// Buffer<T> / RWBuffer<T> (R5_VK_TexelElem; 0 for other buffers). vk_dim is part of R_constant::equal() and of
// the layout-cache table fingerprint, so tables differing only here stay distinct.
//
// Consumers: GetLayoutEntry declares these bindings with the right descriptor type and lists them as
// VK_BufferBind. The draw and dispatch binders write each with a live shader bus texel buffer view when the
// resolver registered through vk_set_texel_buffer_resolver (vkDraw.h) answers for it, else with HWVK's dummy
// buffer; a graphics-stage UAV always takes the dummy.
// ---------------------------------------------------------------------------
static constexpr u16 R5_VK_DIM_BUFFER_FLAG = 0x8000;

// Numeric class of a texel buffer's element (the sampled type of its OpTypeImage). It picks which dummy view
// is written into an unbound Buffer<T> / RWBuffer<T>: the view's format must have the numeric type the shader's
// Sampled Type names (float: R32G32B32A32_SFLOAT, uint: R32_UINT, sint: R32_SINT), or the descriptor is
// invalid for that shader.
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
    //	SpvReflectDescriptorType, numerically the VkDescriptorType: SAMPLER, SAMPLED_IMAGE, STORAGE_IMAGE,
    //	UNIFORM_TEXEL_BUFFER, STORAGE_TEXEL_BUFFER or STORAGE_BUFFER.
    u32         desc_type = 0;
    //	The image's declared SpvDim and OpTypeImage Arrayed bit, sampled and storage images only (image_dim stays
    //	-1 otherwise, since SpvDim1D is 0). `dim` folds 1D/arrayed shapes the engine cannot back into the nearest
    //	R_constant::VK_DIM_*; these keep the exact shape.
    u32         image_dim = u32(-1); // SpvDim (SpvDim1D, SpvDim2D, SpvDimCube, ...)
    u32         image_arrayed = 0;
    //	OpTypeImage Image Format, storage images only. SpvImageFormatUnknown means the shader named no format,
    //	which is legal to read or write only on a device reporting shaderStorageImageReadWithoutFormat /
    //	shaderStorageImageWriteWithoutFormat.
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
        // pixel stage only: how many SV_Target outputs the PS declares (0 for other stages). The draw path compares
        // it with the scope's attachment count to catch a shader whose outputs do not match the scope.
    u32 output_count = 0;
};

// One owner for a parsed spirv-reflect module: the destructor is the only spvReflectDestroyShaderModule call
// on the shared-parse path, so every exit destroys it exactly once. Heap-allocated because the module is handed
// between owners (cache load -> constant-table parse) and its internals are not documented as relocatable.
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

// The descriptor set numbering of a pipeline layout (R5_SET_*, r5_set_graphics_draw) and the module rewrite that
// applies it are in vkSpvSetRemap.h, shared with the offline shader validator. A graphics module's SPIR-V is
// rewritten by VK_ConstantTable::RemapGraphicsSets, not in the compiler's output.

// VK_ConstantTable: parses SPIR-V via spirv-reflect and populates an R_constant_table. Handles all 6 stages
// (vs/ps/gs/cs/hs/ds).
class VK_ConstantTable
{
public:
        // Parse compiled SPIR-V bytecode. Populates the R_constant_table and fills optional per-stage reflection
        // data; if outStage is non-null the raw member/resource lists are stored there (debug, caching,
        // vertex-input construction).
        //
        // stageFlag: RC_dest_pixel, RC_dest_vertex, etc.
        //
        // FALSE refuses the module: the caller must destroy the shader module built from this SPIR-V and fail,
        // never publish it. On FALSE the table is left as found (still sorted, no half-filled stage) and outStage is
        // not written.
    static BOOL Parse(
        const void* spvData,
        u32 spvSize,
        u32 stageFlag,
        R_constant_table& table,
        VK_StageReflection* outStage = nullptr);

        // Same as Parse over a module the caller already parsed from these exact bytes (no second
        // spvReflectCreateShaderModule). The module is only read; the caller keeps ownership.
    static BOOL ParseModule(
        SpvReflectShaderModule& module,
        u32 stageFlag,
        R_constant_table& table,
        VK_StageReflection* outStage = nullptr);

        // Warm-load hand-off from VK_ShaderCache::LoadPath: the module it parsed to validate a cache hit is parked
        // here, per thread, so the Parse that follows on the same buffer (create_shader_vk: Load, then parse_vk, on
        // one worker thread) reuses it. Parse consumes the slot on its next call: it uses the module only when the
        // bytes it was given are identical to the module's own copy of the code (size + memcmp), and drops it
        // otherwise, so a stale slot (another buffer reusing the freed address, a compile-path call) is never
        // mistaken for the matching one. A null argument just clears the slot.
    static void StashModule(R5_SpvModulePtr module);

        // Rewrites a graphics-stage module to the graphics set numbering (r5_spv_remap_graphics_sets, vkSpvSetRemap.h)
        // on a copy of the words: a sampler variable whose name is in the canonical table (r5_canon_sampler_binding)
        // keeps set 0 and takes its table index as binding; with `cb_cap` > 0 the cbuffers of a vertex or pixel module
        // that holds 1..cb_cap of them move to set R5_SET_GRAPHICS_CB; every other (set 0, register-window binding)
        // resource becomes (the per-draw set, same binding).
        //
        // Runs only on the way into vkCreateShaderModule (VK_HW::CreateShaderModule). The SPIR-V cached on disk and
        // handed to Parse is the DXC output untouched, so the shader cache key is unaffected; reflection still
        // numbers every resource in its register window (the index blenders and R5 passes bind by); the layout
        // builder (vkPipeline.cpp) declares the reflected bindings in the sets this puts them in and drops the
        // canonical samplers by name and graphics-ness, the facts this function keys on (the dynamic cbuffers through
        // the same r5_cb_stage_dynamic). Compute modules are never touched: a compute pipeline layout has one set.
    static R5_SetRemap RemapGraphicsSets(const void* spvData, size_t spvSize, xr_vector<u32>& out, u32 cb_cap);

private:
        //	Both take stageFlag's resolved ordinal: Parse refuses a destination that names no stage before either runs.
    static void ParseMembers(SpvReflectShaderModule& module, u32 stageFlag,
        R5_VK_StageOrdinal stageOrdinal, VK_StageReflection& stage, R_constant_table& table);
        //	FALSE refuses the whole module: see the definition's note on unformatted storage images.
    static BOOL ParseResources(SpvReflectShaderModule& module,
        R5_VK_StageOrdinal stageOrdinal, VK_StageReflection& stage, R_constant_table& table);
    static void ParseInputs(SpvReflectShaderModule& module, VK_StageReflection& stage);
    static void ParseOutputs(SpvReflectShaderModule& module, VK_StageReflection& stage);
    static void ParseVertexOutputs(SpvReflectShaderModule& module, VK_StageReflection& stage);
        //	`name` decides unsigned integers: a uint member is RC_uint only for the shader bus's `bus_` lanes and
        //	RC_int otherwise (dx10r_constants.cpp makes any other uint fatal; R5 accepts it as an int).
    static u16 MapSpvType(const SpvReflectTypeDescription& type, const char* name);
    static u16 MapSpvClass(SpvReflectNumericTraits numeric);
};
