// vkConstantTable.cpp : spirv-reflect parser for R5 constant tables.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkConstantTable.h"
#include "vkHW.h"
#include "vkLog.h"


// ---------------------------------------------------------------------------
// Map spirv-reflect type flags to RC_float / RC_int / RC_uint / RC_bool
// ---------------------------------------------------------------------------
u16 VK_ConstantTable::MapSpvType(const SpvReflectTypeDescription& type, const char* name)
{
    const SpvReflectTypeFlags type_flags = type.type_flags;
    // BOOL (0x02) and INT (0x04) are separate type flags: OpTypeBool carries only BOOL, so testing it inside the
        // INT branch would be unreachable and every bool would reflect as RC_float.
    if (type_flags & SPV_REFLECT_TYPE_FLAG_BOOL)
        return RC_bool;
    if (type_flags & SPV_REFLECT_TYPE_FLAG_INT)
    {
        // Shader bus lanes take raw unsigned values (the byte copy delivers the bits unchanged); every other
                // unsigned member is RC_int. signedness is 0 for OpTypeInt width 32 signedness 0; spirv-reflect copies a
                // vector's/array's component scalar traits onto the type.
        if (0 == type.traits.numeric.scalar.signedness && name && 0 == strncmp(name, "bus_", 4))
            return RC_uint;
        return RC_int;
    }
    return RC_float;
}

// ---------------------------------------------------------------------------
// R_constant::dimension / return_type carry the d3dcommon.h numbering on every backend (dx10r_constants.cpp
// stores ResDesc verbatim). The D3D_SRV_DIMENSION_* and D3D_RETURN_TYPE_* names come from vkCommonTypes.h;
// a return type of 0 means none.
// ---------------------------------------------------------------------------

// What dx10r_constants.cpp stores from ResDesc for a resource entry, derived from the SPIR-V binding:
// dimension (buffers of every kind are BUFFER, an image is its Dim/arrayed/ms), return_type (the sampled
// element class of an image or texel buffer; a structured buffer has none, as in D3D) and components. SPIR-V
// does not record how many components a Texture2D<T>/Buffer<T> declared, so typed resources report 4 (the HLSL
// default, and the only width the shader bus accepts for its buffer lanes) and a structured buffer reports 1
// (what D3D_SIF_TEXTURE_COMPONENTS == 0 decodes to). A storage image or storage texel buffer is the exception:
// its SPIR-V image format names the channel count.
struct R5_ResourceTraits
{
    u8 dimension = D3D_SRV_DIMENSION_UNKNOWN;
    u8 return_type = 0;
    u8 components = 0;
};

// Channel count of a storage image format; 4 for Unknown and for every format that is not a plain 1-, 2- or
// 3-channel one.
static u8 r5_storage_format_components(SpvImageFormat format)
{
    switch (format)
    {
    case SpvImageFormatR32f:
    case SpvImageFormatR16f:
    case SpvImageFormatR16:
    case SpvImageFormatR8:
    case SpvImageFormatR16Snorm:
    case SpvImageFormatR8Snorm:
    case SpvImageFormatR32i:
    case SpvImageFormatR16i:
    case SpvImageFormatR8i:
    case SpvImageFormatR32ui:
    case SpvImageFormatR16ui:
    case SpvImageFormatR8ui:
    case SpvImageFormatR64ui:
    case SpvImageFormatR64i:
        return 1;
    case SpvImageFormatRg32f:
    case SpvImageFormatRg16f:
    case SpvImageFormatRg16:
    case SpvImageFormatRg8:
    case SpvImageFormatRg16Snorm:
    case SpvImageFormatRg8Snorm:
    case SpvImageFormatRg32i:
    case SpvImageFormatRg16i:
    case SpvImageFormatRg8i:
    case SpvImageFormatRg32ui:
    case SpvImageFormatRg16ui:
    case SpvImageFormatRg8ui:
        return 2;
    case SpvImageFormatR11fG11fB10f:
        return 3;
    default:
        return 4;
    }
}

static R5_ResourceTraits r5_resource_traits(const SpvReflectDescriptorBinding& b)
{
    R5_ResourceTraits traits;
    u8& dimension = traits.dimension;
    u8& return_type = traits.return_type;
    u8& components = traits.components;

    const auto element_class = [&b]() -> u8
    {
        if (b.type_description && (b.type_description->type_flags & SPV_REFLECT_TYPE_FLAG_INT))
            return b.type_description->traits.numeric.scalar.signedness ? D3D_RETURN_TYPE_SINT
                                                                         : D3D_RETURN_TYPE_UINT;
        return D3D_RETURN_TYPE_FLOAT;
    };

    const bool arrayed = 0 != b.image.arrayed;
    switch (b.descriptor_type)
    {
    case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER:
        break;
    case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        dimension = D3D_SRV_DIMENSION_BUFFER;
        return_type = element_class();
        components = 4;
        break;
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
        dimension = D3D_SRV_DIMENSION_BUFFER;
        return_type = element_class();
        components = r5_storage_format_components(b.image.image_format);
        break;
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER:
        dimension = D3D_SRV_DIMENSION_BUFFER;
        components = 1;
        break;
    case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE:
        switch (b.image.dim)
        {
        case SpvDim1D:
            dimension = arrayed ? D3D_SRV_DIMENSION_TEXTURE1DARRAY : D3D_SRV_DIMENSION_TEXTURE1D;
            break;
        case SpvDim3D:
            dimension = D3D_SRV_DIMENSION_TEXTURE3D;
            break;
        case SpvDimCube:
            dimension = arrayed ? D3D_SRV_DIMENSION_TEXTURECUBEARRAY : D3D_SRV_DIMENSION_TEXTURECUBE;
            break;
        case SpvDimBuffer:
            dimension = D3D_SRV_DIMENSION_BUFFER;
            break;
        default: // 2D, and Rect/SubpassData which HLSL cannot declare
            if (b.image.ms)
                dimension = arrayed ? D3D_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D_SRV_DIMENSION_TEXTURE2DMS;
            else
                dimension = arrayed ? D3D_SRV_DIMENSION_TEXTURE2DARRAY : D3D_SRV_DIMENSION_TEXTURE2D;
            break;
        }
        return_type = element_class();
        components = (SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE == b.descriptor_type)
            ? r5_storage_format_components(b.image.image_format)
            : 4;
        break;
    default:
        break;
    }
    return traits;
}

// Map spirv-reflect numeric traits to RC_1x1 / RC_1x4 / RC_4x4 / etc.
u16 VK_ConstantTable::MapSpvClass(SpvReflectNumericTraits numeric)
{
    u32 rows = numeric.matrix.row_count;
    u32 cols = numeric.matrix.column_count;

    if (rows == 0)
    {
        // Vector or scalar. spirv-reflect writes component_count only for OpTypeVector; a plain `float` arrives
                // with component_count == 0. Treating that as the switch default (RC_1x4) would make every scalar flush
                // as a 4-float write and stomp the three floats behind it. D3D maps a scalar to RC_1x1.
        u32 width = numeric.vector.component_count;
        switch (width)
        {
        case 0: return RC_1x1; // scalar
        case 1: return RC_1x1;
        case 2: return RC_1x2;
        case 3: return RC_1x3;
        case 4:
        default: return RC_1x4;
        }
    }
    else
    {
        // Matrix. DXC transposes on the way to SPIR-V, so spv column_count is the HLSL row count and spv
                // row_count is the HLSL column count:
                //   HLSL float4x4 -> spv cols 4, rows 4
                //   HLSL float3x4 -> spv cols 3, rows 4
                //   HLSL float4x3 -> spv cols 4, rows 3
                // -Zpr and -Zpc emit identical OpTypeMatrix and differ only in ColMajor/RowMajor, so a shader declaring
                // column_major does not invert it. Switching on spv `cols` reproduces the D3D parse (Columns pinned to 4,
                // class picked from Rows); switching on rows would classify every float3x4 as RC_1x4.
        if (numeric.matrix.row_count != 4)
        {
            // D3D treats this as fatal. RC_4x4 is the least-wrong fallback; log so the substitution is never silent.
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK Reflect: matrix with %u rows (HLSL float%ux%u) has no R_constant class, using RC_4x4",
                numeric.matrix.row_count, cols, numeric.matrix.row_count);
        }
        switch (cols)
        {
        case 2: return RC_2x4;
        case 3: return RC_3x4;
        case 4:
        default: return RC_4x4;
        }
    }
}

// stage flag (RC_dest_*) -> the CB_Buffer* tag R_constant_table::m_VKBlocks keys with, as m_CBTable is keyed on
// the D3D path.
static u32 r5_stage_to_cb_type(u32 stageFlag)
{
    switch (stageFlag & 0xFF)
    {
    case RC_dest_pixel:    return CB_BufferPixelShader;
    case RC_dest_vertex:   return CB_BufferVertexShader;
    case RC_dest_geometry: return CB_BufferGeometryShader;
    case RC_dest_hull:     return CB_BufferHullShader;
    case RC_dest_domain:   return CB_BufferDomainShader;
    case RC_dest_compute:  return CB_BufferComputeShader;
    default:               return CB_BufferPixelShader;
    }
}

// constant-buffer index shift for this stage, mirroring the D3D dest_to_shift_value
static u32 r5_dest_to_cb_shift(u32 stageFlag)
{
    switch (stageFlag & 0xFF)
    {
    case RC_dest_pixel:    return RC_dest_pixel_cb_index_shift;
    case RC_dest_vertex:   return RC_dest_vertex_cb_index_shift;
    case RC_dest_geometry: return RC_dest_geometry_cb_index_shift;
    case RC_dest_hull:     return RC_dest_hull_cb_index_shift;
    case RC_dest_domain:   return RC_dest_domain_cb_index_shift;
    case RC_dest_compute:  return RC_dest_compute_cb_index_shift;
    default:               return RC_dest_pixel_cb_index_shift;
    }
}

// ---------------------------------------------------------------------------
// Parse cbuffer members and populate R_constant_table. DXC-stripped cbuffers are silent no-ops.
// ---------------------------------------------------------------------------
//	r5_vk_b_base spells the CB_Buffer*Shader nibbles as literals to keep the header free of r_constants.h;
//	the assert fails the build if the enum moves.
static_assert(CB_BufferPixelShader == 0x10 && CB_BufferVertexShader == 0x20 &&
              CB_BufferGeometryShader == 0x30 && CB_BufferHullShader == 0x40 &&
              CB_BufferDomainShader == 0x50 && CB_BufferComputeShader == 0x60,
              "r5_vk_b_base literals no longer match r_constants.h");

// Name lookup for Parse's writes. R_constant_table::get() is a lower_bound, and the table is sorted only
// between Parse calls: ParseMembers/ParseResources append unsorted and Parse re-sorts once at the end. A
// lower_bound over the half-appended table can miss a constant this same call added (the same name in two
// cbuffers, or a resource named like a member), creating a second R_constant for one name. Names are interned
// shared_str, so the scan is a pointer compare.
static R_constant* r5_find_constant(R_constant_table& table, const shared_str& name)
{
    for (const ref_constant& c : table.table)
        if (c->name.equal(name))
            return &*c;
    return nullptr;
}

void VK_ConstantTable::ParseMembers(SpvReflectShaderModule& module, u32 stageFlag,
    R5_VK_StageOrdinal stageOrdinal, VK_StageReflection& stage, R_constant_table& table)
{
    // Enumerate all descriptor bindings to find the uniform buffer ($Globals)
    u32 descCount = 0;
    SpvReflectResult sr = spvReflectEnumerateDescriptorBindings(&module, &descCount, nullptr);
    if (sr != SPV_REFLECT_RESULT_SUCCESS || descCount == 0)
        return;

    xr_vector<SpvReflectDescriptorBinding*> bindings(descCount);
    spvReflectEnumerateDescriptorBindings(&module, &descCount, bindings.data());

    // Every uniform block, not just the first. X-Ray shaders declare several: $Globals (where DXC folds the
        // loose `uniform float4 foo;` declarations) plus named blocks like dynamic_transforms and static_globals,
        // and the engine sets members of all of them by name. R4 loops over its ConstantBuffers the same way and
        // encodes the buffer index into `destination` so two blocks' member offsets cannot be confused.
    const u32 cb_shift = r5_dest_to_cb_shift(stageFlag);

    for (u32 i = 0; i < descCount; ++i)
    {
        const SpvReflectDescriptorBinding* ubo = bindings[i];
        if (ubo->descriptor_type != SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            ubo->block.member_count == 0)
            continue;

        //	Validate against this stage's window: the compiler bakes a per-stage -fvk-b-shift, so a block outside
        //	the window means the compile and reflect sides disagree.
        const u32 b_base = r5_vk_b_binding_base(stageOrdinal);
        if (ubo->binding < b_base || ubo->binding >= b_base + R5_VK_SHIFT_B_STRIDE)
        {
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK Reflect: uniform block '%s' binding %u outside the stage window %u..%u - check the per-stage -fvk-b-shift",
                    ubo->name ? ubo->name : "<unnamed>", ubo->binding, b_base, b_base + R5_VK_SHIFT_B_STRIDE - 1);
            continue;
        }

        VK_ConstantBlock blk;
        blk.name = ubo->name ? ubo->name : (ubo->type_description && ubo->type_description->type_name
                                                ? ubo->type_description->type_name : "");
        blk.binding = ubo->binding;
        blk.index = ubo->binding - b_base;
        blk.size = ubo->block.padded_size;

        if (blk.index > CB_BufferIndexMask)
        {
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK Reflect: uniform block '%s' index %u exceeds the 0..15 R_constant destination field",
                    blk.name.c_str(), blk.index);
            continue;
        }
        stage.blocks.push_back(blk);
        if (0 == xr_strcmp(blk.name.c_str(), "$Globals"))
            stage.cbuffer_size = blk.size;

        // Record it on the table too, and size the persistent CPU shadow the table owns for it:
                // CBackend::set_Constants only reseats a pointer into it, so this is the one place a VK block's shadow
                // is Reserve()'d.
        {
            R_constant_table::vk_block_record rec;
            rec.key = r5_stage_to_cb_type(stageFlag) | blk.index;
            rec.size = blk.size;
            rec.shadow.Reserve(blk.size);
            table.m_VKBlocks.push_back(rec);
        }

        // buffer index rides in the high bits; get_load() masks them off
        const u32 dest = stageFlag | (blk.index << cb_shift);

        for (u32 mi = 0; mi < ubo->block.member_count; ++mi)
        {
            const SpvReflectBlockVariable& m = ubo->block.members[mi];
            if (!m.name)
                continue;

            VK_ConstantMember cm;
            cm.name = m.name;
            cm.offset = u16(m.offset);
            cm.size = u16(m.padded_size);
            cm.type = MapSpvType(*m.type_description, m.name);
            cm.cls_type = MapSpvClass(m.type_description->traits.numeric);
            cm.block = u16(blk.index);

            stage.members.push_back(cm);

            // Populate R_constant_table, matching R4's parseConstants path.
            R_constant* C = r5_find_constant(table, cm.name);
            if (!C)
            {
                C = xr_new<R_constant>();
                C->name = cm.name;
                C->type = cm.type;
                C->destination = dest;
                table.table.push_back(C);
            }
            else { C->destination |= dest; }

            R_constant_load& load = C->get_load(stageFlag);
            load.index = cm.offset;
            load.cls = cm.cls_type;
            //	Declared size in bytes of the whole member, array included (D3D's VarDesc.Size). The shader bus reads
            //	it to size a lane and R_constant_load::equal compares it. SPIR-V `size` is the member's own extent;
            //	padded_size also covers the gap to the next member, so it is only the fallback when the reflector left
            //	size 0. Taken from the reflector, not from cm.size (u16): a 4096-row lane is 64 KiB.
            load.size = m.size ? m.size : m.padded_size;
        }
    }
}

// ---------------------------------------------------------------------------
// The unbound-slot view type for an image's declared Dim, as R_constant::VK_DIM_*.
//
// R_constant::VK_DIM_* names only 2D, cube and 3D, and the texture registry behind it
// (VK_TextureRegistry::ViewFor) answers 2D (including 2D array, which View() serves) or treats the slot as
// cube/3D:
//   2D, 2DArray    -> VK_DIM_2D    (View() covers arrayed 2D images)
//   Cube           -> VK_DIM_CUBE
//   3D             -> VK_DIM_3D
//   CubeArray      -> VK_DIM_CUBE  (nearest; no cube-array view exists)
//   1D, 1DArray    -> VK_DIM_2D    (nearest; no 1D view exists)
// The last two are substitutions and are reported, since a descriptor of that kind is bound with the wrong
// view type. The exact shape stays in VK_ResourceBinding::image_dim/image_arrayed.
// ---------------------------------------------------------------------------
static u16 r5_map_image_dim(const SpvReflectDescriptorBinding& b)
{
    const bool arrayed = 0 != b.image.arrayed;
    LPCSTR unsupported = nullptr;
    u16 dim = R_constant::VK_DIM_2D;
    switch (b.image.dim)
    {
    case SpvDimCube:
        dim = R_constant::VK_DIM_CUBE;
        if (arrayed)
            unsupported = "TextureCubeArray (bound as a cube)";
        break;
    case SpvDim3D:
        dim = R_constant::VK_DIM_3D;
        break;
    case SpvDim1D:
        unsupported = arrayed ? "Texture1DArray (bound as 2D)" : "Texture1D (bound as 2D)";
        break;
    default:
        break;
    }

    if (unsupported)
    {
        static volatile LONG s_reported_dim_substitution = 0;
        if (::InterlockedIncrement(&s_reported_dim_substitution) <= 8)
            RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
                "VK Reflect: '%s' declares %s - the engine has no matching view type, so an unbound slot "
                "gets the nearest stand-in",
                b.name ? b.name : "<unnamed>", unsupported);
    }
    return dim;
}

// Optional device features a module can declare as a SPIR-V capability. Using one the device did not enable is
// undefined behaviour (and a validation error), so a module that declares one is refused unless the matching
// feature was enabled at device creation. DXC emits a *WithoutFormat capability only for the access it
// lowers, so a write-only kernel needs the write feature alone.
namespace
{
struct R5_OptionalCapability
{
    SpvCapability capability;
    const char* feature;
    BOOL VK_HW::* enabled;
};

const R5_OptionalCapability k_optional_capabilities[] = {
    {SpvCapabilityStorageImageReadWithoutFormat, "shaderStorageImageReadWithoutFormat",
        &VK_HW::has_storage_image_read_without_format},
    {SpvCapabilityStorageImageWriteWithoutFormat, "shaderStorageImageWriteWithoutFormat",
        &VK_HW::has_storage_image_write_without_format},
    {SpvCapabilityFloat64, "shaderFloat64", &VK_HW::has_shader_float64},
    {SpvCapabilityInt64, "shaderInt64", &VK_HW::has_shader_int64},
    {SpvCapabilityMinLod, "shaderResourceMinLod", &VK_HW::has_shader_resource_min_lod},
    {SpvCapabilityCullDistance, "shaderCullDistance", &VK_HW::has_shader_cull_distance},
    // Enabled at device creation (VK_HW::CreateDevice) only when the adapter reports them.
        // has_storage_ext_formats is also cleared when R16F has no storage support, which the spec rules out once
        // the feature is on, so it tracks the feature itself.
    {SpvCapabilityStorageImageExtendedFormats, "shaderStorageImageExtendedFormats", &VK_HW::has_storage_ext_formats},
    {SpvCapabilityTessellation, "tessellationShader", &VK_HW::has_tessellation},
    {SpvCapabilityImageCubeArray, "imageCubeArray", &VK_HW::has_image_cube_array},
    {SpvCapabilitySampledCubeArray, "imageCubeArray", &VK_HW::has_image_cube_array},
    {SpvCapabilityClipDistance, "shaderClipDistance", &VK_HW::has_shader_clip_distance},
    {SpvCapabilitySampleRateShading, "sampleRateShading", &VK_HW::has_sample_rate_shading},
    {SpvCapabilityImageGatherExtended, "shaderImageGatherExtended", &VK_HW::has_shader_image_gather_extended},
};

// Each missing feature is reported once, not once per refused module.
BOOL r5_module_capabilities_supported(const SpvReflectShaderModule& module)
{
    static volatile LONG s_reported = 0;
    BOOL ok = TRUE;
    for (u32 c = 0; c < module.capability_count; ++c)
    {
        for (size_t i = 0; i < sizeof(k_optional_capabilities) / sizeof(k_optional_capabilities[0]); ++i)
        {
            const R5_OptionalCapability& cap = k_optional_capabilities[i];
            if (module.capabilities[c].value != cap.capability || HWVK.*cap.enabled)
                continue;
            ok = FALSE;
            r5_note_hard_failure("VK Reflect: module declares a capability the device does not enable");
            if (0 == (::InterlockedOr(&s_reported, LONG(1) << i) & (LONG(1) << i)))
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                    "VK Reflect: a shader declares a capability that needs %s, which this device does not "
                    "report - the shader is refused rather than run with undefined behaviour",
                    cap.feature);
        }
    }
    return ok;
}
}

// ---------------------------------------------------------------------------
// FALSE means the module cannot be used on this device at all: it declares a SPIR-V capability whose device
// feature is not enabled (see above), so the shader is refused.
// ---------------------------------------------------------------------------
BOOL VK_ConstantTable::ParseResources(SpvReflectShaderModule& module,
    R5_VK_StageOrdinal stageOrdinal, VK_StageReflection& stage, R_constant_table& table)
{
    if (!r5_module_capabilities_supported(module))
        return FALSE;

    u32 descCount = 0;
    SpvReflectResult sr = spvReflectEnumerateDescriptorBindings(&module, &descCount, nullptr);
    if (sr != SPV_REFLECT_RESULT_SUCCESS || descCount == 0)
        return TRUE;

    xr_vector<SpvReflectDescriptorBinding*> bindings(descCount);
    spvReflectEnumerateDescriptorBindings(&module, &descCount, bindings.data());

    for (u32 i = 0; i < descCount; ++i)
    {
        const SpvReflectDescriptorBinding* b = bindings[i];
        if (!b->name)
            continue;

        VK_ResourceBinding rb;
        rb.name = b->name;
        rb.set = b->set;
        rb.binding = b->binding;
        rb.spirv_id = b->spirv_id;

        // Class matters twice: the blender recorder's r_dx10Sampler asserts C->type == RC_sampler, so folding
                // samplers into RC_dx10texture is a hard assert; and the class is half of the engine resource index, which
                // keeps a t# and a u# on the same stage-local register apart. Standalone `sampler` /
                // `SamplerComparisonState` objects all reflect as SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER.
        u16 rcType;
        R5_VK_ResourceClass resourceClass;
        switch (b->descriptor_type)
        {
        case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLER:
            rcType = RC_sampler;
            resourceClass = R5_VK_RESOURCE_SAMPLER;
            break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
            rcType = RC_dx10texture;
            resourceClass = R5_VK_RESOURCE_TEXTURE;
            break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            continue;
        case SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            // Buffer<T>: a t# register, so the texture window and class.
            rcType = RC_dx10texture;
            resourceClass = R5_VK_RESOURCE_TEXTURE;
            break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
            // RWBuffer<T>: a u# register.
            rcType = RC_dx11UAV;
            resourceClass = R5_VK_RESOURCE_UAV;
            break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            // One descriptor type for both: DXC emits StructuredBuffer (an SRV, t#) and RWStructuredBuffer (a UAV,
                        // u#) as STORAGE_BUFFER, and spirv-reflect tells them apart by NonWritable, reported as
                        // SPV_REFLECT_RESOURCE_FLAG_SRV. The class decides which binding window DXC put it in; a wrong
                        // class binds the descriptor in the wrong window.
            if (b->resource_type & SPV_REFLECT_RESOURCE_FLAG_SRV)
            {
                rcType = RC_dx10texture;
                resourceClass = R5_VK_RESOURCE_TEXTURE;
            }
            else
            {
                rcType = RC_dx11UAV;
                resourceClass = R5_VK_RESOURCE_UAV;
            }
            break;
        case SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            rcType = RC_dx11UAV;
            resourceClass = R5_VK_RESOURCE_UAV;
            break;
        default:
            continue;
        }
        rb.type = rcType;
        rb.desc_type = u32(b->descriptor_type);

        // R_constant has no descriptor-type field and the class (RC_dx10texture / RC_dx11UAV) only says image, so a
                // buffer rides on vk_dim (r5_vk_dim_buffer); otherwise the layout would declare the binding as an image
                // while the shader uses a buffer.
        if (SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER == b->descriptor_type ||
            SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == b->descriptor_type ||
            SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER == b->descriptor_type)
        {
            //	A texel buffer's element class is the sampled type of its OpTypeImage, which spirv-reflect folds into
            //	the binding's type description (INT/FLOAT flag, scalar signedness). Anything it cannot name stays float.
            u32 elem = R5_VK_ELEM_FLOAT;
            if ((SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER == b->descriptor_type ||
                 SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == b->descriptor_type) &&
                b->type_description && (b->type_description->type_flags & SPV_REFLECT_TYPE_FLAG_INT))
                elem = b->type_description->traits.numeric.scalar.signedness ? R5_VK_ELEM_SINT : R5_VK_ELEM_UINT;
            rb.dim = r5_vk_dim_buffer(rb.desc_type, elem);
        }

        // Cube and 3D sampled images need a matching view type when nothing is bound; 2D is the default.
        if (SPV_REFLECT_DESCRIPTOR_TYPE_SAMPLED_IMAGE == b->descriptor_type ||
            SPV_REFLECT_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER == b->descriptor_type)
        {
            rb.dim = r5_map_image_dim(*b);
            rb.image_dim = u32(b->image.dim);
            rb.image_arrayed = b->image.arrayed;
        }

        if (SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE == b->descriptor_type)
        {
            //	A storage image's view type must match its declared Dim as a sampled image's does: binding a mounted
            //	RWTexture3D through the 2D stand-in view is an invalid descriptor write.
            rb.dim = r5_map_image_dim(*b);
            rb.image_dim = u32(b->image.dim);
            rb.image_arrayed = b->image.arrayed;
        }

        // RWBuffer<T> is a storage TEXEL buffer; its Unknown format is gated by the same module capabilities as an
                // unformatted storage image.
        if (SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_IMAGE == b->descriptor_type ||
            SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == b->descriptor_type)
            rb.image_format = u32(b->image.image_format);

        // Invert Compile's class-and-stage window to restore the engine resource index (the exact inverse of
                // r5_vk_resource_index_decompose).
        const u32 bindingBase = r5_vk_resource_binding_base(resourceClass, stageOrdinal);
        if (b->binding < bindingBase || b->binding >= bindingBase + R5_VK_RESOURCE_SLOT_COUNT)
        {
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK Reflect: '%s' binding %u outside its stage window [%u,%u)",
                    b->name, b->binding, bindingBase, bindingBase + R5_VK_RESOURCE_SLOT_COUNT);
            continue;
        }
        rb.index = u16(r5_vk_resource_index(resourceClass, stageOrdinal, b->binding - bindingBase));

        stage.resources.push_back(rb);

        // Populate R_constant_table, matching R4's parseResources path.
        const R5_ResourceTraits traits = r5_resource_traits(*b);
        R_constant* C = r5_find_constant(table, rb.name);
        if (!C)
        {
            C = xr_new<R_constant>();
            C->name = rb.name;
            C->destination = RC_dest_sampler;
            C->type = rb.type;
            C->samp.index = rb.index;
            C->samp.cls = rb.type;
            C->vk_dim = rb.dim;
            C->dimension = traits.dimension;
            C->return_type = traits.return_type;
            C->components = traits.components;
            table.table.push_back(C);
        }
        else if ((C->destination & RC_dest_sampler) &&
                 (C->samp.index != rb.index || C->samp.cls != rb.type))
        {
            // One R_constant carries one resource slot (samp), and the index encodes the stage, so a name that two
                        // stages of a pass both declare cannot be held for both. The first declaration keeps the slot: letting
                        // the second overwrite it would bind the first stage's descriptor against the wrong stage's texture.
                        // GetLayoutEntry builds the VkDescriptorSetLayout and the draw-time descriptor writes from the table's
                        // one slot per name, so the ignored stage's binding is neither declared nor written and the pipeline
                        // is invalid. R4 enforces the same contract (R_constant_table::merge: "Can't have samplers or
                        // textures with the same name for PS, VS and GS", then FATALs in get_load on the sampler
                        // destination), and no shipped GAMMA VS/PS pair violates it. So this is reported, not served: rename
                        // the resource in one stage.
                        //
                        // A shader-bus resource (`bus_` prefix) is the exception: the bus contract (R_constant_table::merge,
                        // ShaderBus::refuse) is that the first stage keeps the binding and later stages are skipped with a
                        // log, so it is a diagnostic here, not a failed shader.
            const bool bus_resource = 0 == strncmp(rb.name.c_str(), "bus_", 4);
            if (!bus_resource)
                r5_note_hard_failure("VK Reflect: resource name shared by two stages with different bindings");
            static volatile LONG s_reported_shared_resource = 0;
            static volatile LONG s_reported_shared_bus_resource = 0;
            if (::InterlockedIncrement(bus_resource ? &s_reported_shared_bus_resource : &s_reported_shared_resource) <= 8)
                RendererLog(ELogCategory::Resource, bus_resource ? ELogSeverity::Warning : ELogSeverity::Error,
                    ERendererLogVisibility::MainAndDedicated,
                    "VK Reflect: resource '%s' is declared by two stages of one pass with different slots "
                    "(index %u class %u kept, index %u class %u binding %u ignored) - the ignored stage's "
                    "binding is NOT in the descriptor set layout and will not be written, so the pipeline is "
                    "invalid; R4 refuses this too - give the stages distinct names%s",
                    rb.name.c_str(), u32(C->samp.index), u32(C->samp.cls), u32(rb.index), u32(rb.type),
                    rb.binding,
                    bus_resource ? " (shader bus resource: the first stage keeps the lane, not counted as a hard failure)" : "");
        }
        else
        {
            C->destination |= RC_dest_sampler;
            C->samp.index = rb.index;
            C->samp.cls = rb.type;
            C->vk_dim = rb.dim;
            C->dimension = traits.dimension;
            C->return_type = traits.return_type;
            C->components = traits.components;
        }
    }

    return TRUE;
}


// ---------------------------------------------------------------------------
// Vertex-shader inputs. The semantic string is copied out of the module: the SpvReflectInterfaceVariable array
// dies with the module, so keeping pointers into it would leave the vertex-layout builder reading freed memory.
// ---------------------------------------------------------------------------
void VK_ConstantTable::ParseInputs(SpvReflectShaderModule& module, VK_StageReflection& stage)
{
    u32 count = 0;
    if (spvReflectEnumerateInputVariables(&module, &count, nullptr) != SPV_REFLECT_RESULT_SUCCESS || 0 == count)
        return;

    xr_vector<SpvReflectInterfaceVariable*> vars(count);
    if (spvReflectEnumerateInputVariables(&module, &count, vars.data()) != SPV_REFLECT_RESULT_SUCCESS)
        return;

    stage.inputs.reserve(count);
    for (u32 i = 0; i < count; ++i)
    {
        const SpvReflectInterfaceVariable* v = vars[i];
        // Built-ins (SV_VertexID and friends) carry no semantic and are fed by the driver, not a vertex buffer.
        if (!v || !v->semantic || v->built_in != (SpvBuiltIn)-1)
            continue;
        VK_VertexInput in;
        in.semantic = v->semantic;
        in.location = v->location;
        in.format = u32(v->format);
        stage.inputs.push_back(in);
    }
}

// ---------------------------------------------------------------------------
void VK_ConstantTable::ParseOutputs(SpvReflectShaderModule& module, VK_StageReflection& stage)
{
    u32 count = 0;
    if (spvReflectEnumerateOutputVariables(&module, &count, nullptr) != SPV_REFLECT_RESULT_SUCCESS || 0 == count)
        return;

    xr_vector<SpvReflectInterfaceVariable*> vars(count);
    if (spvReflectEnumerateOutputVariables(&module, &count, vars.data()) != SPV_REFLECT_RESULT_SUCCESS)
        return;

    // Colour attachments the shader needs: highest SV_Target slot + 1, not the number of outputs. A PS writing
        // SV_Target0 and SV_Target3 needs four attachments (the scope's attachment index is the location); counting
        // two would route it into a scope with no attachment 3. Built-ins (SV_Coverage and friends) are
        // driver-fed, not attachments, the same filter ParseInputs applies.
    u32 attachments = 0;
    for (u32 i = 0; i < count; ++i)
    {
        const SpvReflectInterfaceVariable* v = vars[i];
        if (!v || v->built_in != (SpvBuiltIn)-1 || v->location == 0xFFFFFFFFu)
            continue;
        attachments = std::max<u32>(attachments, v->location + 1);
    }
    stage.output_count = attachments;
}

// ---------------------------------------------------------------------------
// Vertex-shader outputs. Only one fact is kept: whether the output at location 0 is the base uv, TEXCOORD0 of
// two or more components. The shader bus object mask for cutout and blended meshes samples the base texture
// with it, and trusts only a vertex shader that gives it there (the test R4 reads off the D3D signature).
// ---------------------------------------------------------------------------
void VK_ConstantTable::ParseVertexOutputs(SpvReflectShaderModule& module, VK_StageReflection& stage)
{
    u32 count = 0;
    if (spvReflectEnumerateOutputVariables(&module, &count, nullptr) != SPV_REFLECT_RESULT_SUCCESS || 0 == count)
        return;

    xr_vector<SpvReflectInterfaceVariable*> vars(count);
    if (spvReflectEnumerateOutputVariables(&module, &count, vars.data()) != SPV_REFLECT_RESULT_SUCCESS)
        return;

    for (u32 i = 0; i < count; ++i)
    {
        const SpvReflectInterfaceVariable* v = vars[i];
        if (!v || v->built_in != (SpvBuiltIn)-1 || v->location != 0)
            continue;
        const u32 components = v->numeric.vector.component_count;
        stage.uv_first = v->semantic && (0 == _stricmp(v->semantic, "TEXCOORD0") || 0 == _stricmp(v->semantic, "TEXCOORD")) &&
            components >= 2;
        return;
    }
}

// ---------------------------------------------------------------------------
// Undo log for one Parse call.
//
// One R_constant_table carries every stage of a pass on purpose (a vertex and a pixel stage that share a
// constant name are compiled into the same table so the two views merge into one R_constant), and Parse writes
// into it as it walks. A refused module therefore cannot be undone by clearing the table: stages that already
// parsed cleanly are live in it. The refusal path restores instead. R_constant_table::get() is a lower_bound
// and Parse re-sorts only on success, so a refusal that left appended constants behind would leave a
// permanently unsorted table that get() mis-searches.
// ---------------------------------------------------------------------------
namespace
{
struct r5_parse_undo
{
    struct entry
    {
        u32 destination;
        R_constant_load load;   // the one stage slot this parse writes
        R_constant_load samp;
        u16 vk_dim;
        u8 dimension, return_type, components;
    };

    R_constant_table& table;
    const u32 stageFlag;
    const size_t constants;
    const size_t blocks;
    xr_vector<entry> pre;

    r5_parse_undo(R_constant_table& t, u32 stage)
        : table(t), stageFlag(stage), constants(t.table.size()), blocks(t.m_VKBlocks.size())
    {
        pre.resize(constants);
        for (size_t i = 0; i < constants; ++i)
        {
            R_constant& C = *table.table[i];
            pre[i].destination = C.destination;
            pre[i].load = C.get_load(stageFlag);
            pre[i].samp = C.samp;
            pre[i].vk_dim = C.vk_dim;
            pre[i].dimension = C.dimension;
            pre[i].return_type = C.return_type;
            pre[i].components = C.components;
        }
    }

    void rollback()
    {
        for (size_t i = 0; i < constants; ++i)
        {
            R_constant& C = *table.table[i];
            C.destination = pre[i].destination;
            C.get_load(stageFlag) = pre[i].load;
            C.samp = pre[i].samp;
            C.vk_dim = pre[i].vk_dim;
            C.dimension = pre[i].dimension;
            C.return_type = pre[i].return_type;
            C.components = pre[i].components;
        }
        //	Constants this call appended are released the way clear() does.
        for (size_t i = constants; i < table.table.size(); ++i)
            table.table[i] = 0;
        table.table.erase(table.table.begin() + ptrdiff_t(constants), table.table.end());
        table.m_VKBlocks.erase(table.m_VKBlocks.begin() + ptrdiff_t(blocks), table.m_VKBlocks.end());
    }
};
}

// ---------------------------------------------------------------------------
// Public entry point.
//
// FALSE refuses the module outright. The caller must destroy the shader module it created from this SPIR-V and
// report failure rather than publish it: a refused module has no reflection to build its descriptor set
// layout, vertex input or output-count check from. On FALSE the table is exactly as it went in and outStage is
// untouched.
// ---------------------------------------------------------------------------
R5_SpvModulePtr r5_spv_module_create(const void* spvData, size_t spvSize, SpvReflectResult* outResult)
{
    PROF_EVENT("VK::ReflectSPIRV", PROF_CAT(Rendering));
    R5_SpvModulePtr module(new SpvReflectShaderModule{});
    const SpvReflectResult sr = spvReflectCreateShaderModule(spvSize, spvData, module.get());
    if (outResult)
        *outResult = sr;
    if (sr != SPV_REFLECT_RESULT_SUCCESS)
        module.reset(); // spirv-reflect already freed its internals on failure; destroy is idempotent
    return module;
}

namespace
{
//	One parked module per thread (see VK_ConstantTable::StashModule); thread exit destroys what is left.
thread_local R5_SpvModulePtr s_stashed_module;
}

void VK_ConstantTable::StashModule(R5_SpvModulePtr module)
{
    s_stashed_module = std::move(module);
}

BOOL VK_ConstantTable::Parse(
    const void* spvData,
    u32 spvSize,
    u32 stageFlag,
    R_constant_table& table,
    VK_StageReflection* outStage)
{
    //	The parked module serves this call only if it was parsed from exactly
    //	these bytes; either way the slot is empty afterwards.
    R5_SpvModulePtr module = std::move(s_stashed_module);
    if (module && (spvReflectGetCodeSize(module.get()) != spvSize ||
                   0 != memcmp(spvReflectGetCode(module.get()), spvData, spvSize)))
        module.reset();

    if (!module)
    {
        SpvReflectResult sr = SPV_REFLECT_RESULT_SUCCESS;
        module = r5_spv_module_create(spvData, spvSize, &sr);
        if (!module)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK: spvReflectCreateShaderModule failed (%d)", sr);
            return FALSE;
        }
    }

    return ParseModule(*module, stageFlag, table, outStage);
}

BOOL VK_ConstantTable::ParseModule(
    SpvReflectShaderModule& module,
    u32 stageFlag,
    R_constant_table& table,
    VK_StageReflection* outStage)
{
    //	Resolved before anything is touched: every stage-keyed write below (the b window, the resource windows,
    //	R_constant::get_load) is addressed by this flag, and get_load FATALs on a flag it cannot name.
    R5_VK_StageOrdinal stageOrdinal;
    if (!r5_vk_stage_from_dest(stageFlag, stageOrdinal))
    {
        r5_note_hard_failure("VK Reflect: stage flag names no shader stage");
        RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            "VK Reflect: destination 0x%08X names no shader stage - the module is refused", stageFlag);
        return FALSE;
    }

    r5_parse_undo undo(table, stageFlag);

    VK_StageReflection stage;
    ParseMembers(module, stageFlag, stageOrdinal, stage, table);
    //	A refused resource is a refused module: the table is rolled back to its pre-call state, so no pipeline is
    //	built from a module whose storage image has no legal descriptor on this device and nothing half-written
    //	survives to be read by get().
    if (!ParseResources(module, stageOrdinal, stage, table))
    {
        undo.rollback();
        return FALSE;
    }
    if (stageFlag == RC_dest_vertex)
    {
        ParseInputs(module, stage);
        ParseVertexOutputs(module, stage);
    }
    if (stageFlag == RC_dest_pixel)
        ParseOutputs(module, stage);

    // R_constant_table::get() is a lower_bound, so the table must stay sorted by name; R4 sorts at the end of its
        // parse for the same reason.
    std::sort(table.table.begin(), table.table.end(),
        [](const ref_constant& a, const ref_constant& b) noexcept { return a->name < b->name; });

    // u32 casts, not %zu: the engine's Msg rides the legacy _vsnprintf, which
    // does not understand the length modifier.
    if (RenderDebug::Enabled())
        RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        	"VK Reflect [stage=0x%02X]: %u constants in %u blocks, %u resources, $Globals %u B",
            stageFlag, u32(stage.members.size()), u32(stage.blocks.size()),
            u32(stage.resources.size()), stage.cbuffer_size);

    if (outStage)
        *outStage = std::move(stage);

    return TRUE;
}

// ---------------------------------------------------------------------------
// Graphics descriptor-set split, applied to the copy of the words the driver gets. The numbering and the word pass
// are in vkSpvSetRemap.h, shared with the offline validator.
// ---------------------------------------------------------------------------
R5_SetRemap VK_ConstantTable::RemapGraphicsSets(const void* spvData, size_t spvSize, xr_vector<u32>& out, u32 cb_cap)
{
    return r5_spv_remap_graphics_sets(spvData, spvSize, out, cb_cap);
}

// ---------------------------------------------------------------------------
// R_constant_table::parse_vk
//
// Lives here rather than in r_constants.cpp so the spirv-reflect include stays inside the VK layer:
// r_constants.cpp is shared with the D3D renderers and only its USE_VK arms know anything about SPIR-V.
// ---------------------------------------------------------------------------
BOOL R_constant_table::parse_vk(const void* spv_data, u32 spv_size, u32 destination,
                                VK_StageReflection* outStage)
{
    return VK_ConstantTable::Parse(spv_data, spv_size, destination, *this, outStage);
}
