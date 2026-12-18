// vkVertexLayout.cpp : D3DVERTEXELEMENT9 -> VkPipelineVertexInputState builder.

#include "stdafx.h"
#include "vkVertexLayout.h"
#include "vkHW.h"
#include "vkLog.h"

// Maps D3DDECLUSAGE to HLSL semantic string prefix.
// Same table as dx10BufferUtils.cpp (ConvertSemantic), which is what
// R4's CreateInputLayout path matches against.
static LPCSTR r5_usage_to_semantic(BYTE usage)
{
    switch (usage)
    {
    case D3DDECLUSAGE_POSITION:     return "POSITION";
    case D3DDECLUSAGE_BLENDWEIGHT:  return "BLENDWEIGHT";
    case D3DDECLUSAGE_BLENDINDICES: return "BLENDINDICES";
    case D3DDECLUSAGE_NORMAL:       return "NORMAL";
    case D3DDECLUSAGE_PSIZE:        return "PSIZE";
    case D3DDECLUSAGE_TEXCOORD:     return "TEXCOORD";
    case D3DDECLUSAGE_TANGENT:      return "TANGENT";
    case D3DDECLUSAGE_BINORMAL:     return "BINORMAL";
    case D3DDECLUSAGE_POSITIONT:    return "POSITIONT";
    case D3DDECLUSAGE_COLOR:        return "COLOR";
    default:                        return nullptr;
    }
}

// Maps D3DDECLTYPE to VkFormat
static VkFormat r5_map_vertex_format(BYTE type)
{
    switch (type)
    {
    case D3DDECLTYPE_FLOAT1:    return VK_FORMAT_R32_SFLOAT;
    case D3DDECLTYPE_FLOAT2:    return VK_FORMAT_R32G32_SFLOAT;
    case D3DDECLTYPE_FLOAT3:    return VK_FORMAT_R32G32B32_SFLOAT;
    case D3DDECLTYPE_FLOAT4:    return VK_FORMAT_R32G32B32A32_SFLOAT;
    //  R8G8B8A8, not the B8G8R8A8 that D3D9 semantics would ask for. A
    //  D3DCOLOR is 0xAARRGGBB, so its bytes are B,G,R,A and BGRA is the
    //  "correct" reading - but DX10/11 maps this to
    //  DXGI_FORMAT_R8G8B8A8_UNORM and says so explicitly, with the note that
    //  the shader has to swizzle (dx10BufferUtils.cpp). Every r3 shader
    //  was written against that swap. R5 compiles those same shaders, so it
    //  has to hand them the same swapped bytes; reading BGRA here un-swaps
    //  what the shader then swizzles, which turned blue UI text red and the
    //  cyan charge bars yellow.
    case D3DDECLTYPE_D3DCOLOR:  return VK_FORMAT_R8G8B8A8_UNORM;
    case D3DDECLTYPE_UBYTE4:    return VK_FORMAT_R8G8B8A8_UINT;
    case D3DDECLTYPE_UBYTE4N:   return VK_FORMAT_R8G8B8A8_UNORM;
    case D3DDECLTYPE_SHORT2:    return VK_FORMAT_R16G16_SINT;
    case D3DDECLTYPE_SHORT4:    return VK_FORMAT_R16G16B16A16_SINT;
    case D3DDECLTYPE_SHORT2N:   return VK_FORMAT_R16G16_SNORM;
    case D3DDECLTYPE_SHORT4N:   return VK_FORMAT_R16G16B16A16_SNORM;
    case D3DDECLTYPE_USHORT2N:  return VK_FORMAT_R16G16_UNORM;
    case D3DDECLTYPE_USHORT4N:  return VK_FORMAT_R16G16B16A16_UNORM;
    //  The device probe (vkHW.cpp) decides whether the family can be fetched
    //  as vertex data (VUID-00623). UNDEFINED, not a fallback format: the
    //  element then fails as unmapped rather than reading different bytes.
    case D3DDECLTYPE_UDEC3:     return HWVK.has_vertex_fetch_a2b10g10r10 ? VK_FORMAT_A2B10G10R10_UINT_PACK32 : VK_FORMAT_UNDEFINED;
    case D3DDECLTYPE_DEC3N:     return HWVK.has_vertex_fetch_a2b10g10r10 ? VK_FORMAT_A2B10G10R10_SNORM_PACK32 : VK_FORMAT_UNDEFINED;
    case D3DDECLTYPE_FLOAT16_2: return VK_FORMAT_R16G16_SFLOAT;
    case D3DDECLTYPE_FLOAT16_4: return VK_FORMAT_R16G16B16A16_SFLOAT;
    default:                    return VK_FORMAT_UNDEFINED;
    }
}

// byte size of a D3DDECLTYPE, for stride computation
static u32 r5_vertex_type_size(BYTE type)
{
    switch (type)
    {
    case D3DDECLTYPE_FLOAT1:    return 4;
    case D3DDECLTYPE_FLOAT2:    return 8;
    case D3DDECLTYPE_FLOAT3:    return 12;
    case D3DDECLTYPE_FLOAT4:    return 16;
    case D3DDECLTYPE_D3DCOLOR:  return 4;
    case D3DDECLTYPE_UBYTE4:    return 4;
    case D3DDECLTYPE_UBYTE4N:   return 4;
    case D3DDECLTYPE_SHORT2:    return 4;
    case D3DDECLTYPE_SHORT4:    return 8;
    case D3DDECLTYPE_SHORT2N:   return 4;
    case D3DDECLTYPE_SHORT4N:   return 8;
    case D3DDECLTYPE_USHORT2N:  return 4;
    case D3DDECLTYPE_USHORT4N:  return 8;
    case D3DDECLTYPE_UDEC3:     return 4;
    case D3DDECLTYPE_DEC3N:     return 4;
    case D3DDECLTYPE_FLOAT16_2: return 4;
    case D3DDECLTYPE_FLOAT16_4: return 8;
    default:                    return 0;
    }
}

// D3DVERTEXELEMENT9::Stream is a WORD; X-Ray never uses more than a couple,
// but the bound has to be explicit or a garbage decl indexes off the array.
static const u32 R5_MAX_VERTEX_STREAMS = 16;

// Integer base type of an attribute format: the set BuildEx checks a declaration
// against the reflected VS input with (an int/float mismatch is refused).
static bool r5_is_int_format(VkFormat f)
{
    switch (f)
    {
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    //  D3DDECLTYPE_UDEC3 (r5_map_vertex_format) is an integer attribute; without
    //  these it was classed as float.
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        return true;
    default:
        return false;
    }
}

// Signed integer formats: the signedness half of the base type.
static bool r5_is_sint_format(VkFormat f)
{
    switch (f)
    {
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        return true;
    default:
        return false;
    }
}

// The same-layout integer format of the other signedness. A declaration keeps
// its bytes and only its fetch changes, so the attribute matches the reflected
// input's signedness (VUID-08733) instead of the whole draw being refused. Formats
// with no counterpart come back unchanged.
static VkFormat r5_int_format_with_signedness(VkFormat f, bool want_signed)
{
    switch (f)
    {
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R8G8B8A8_SINT:
        return want_signed ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16_SINT:
        return want_signed ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16_UINT;
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT:
        return want_signed ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
        return want_signed ? VK_FORMAT_A2B10G10R10_SINT_PACK32 : VK_FORMAT_A2B10G10R10_UINT_PACK32;
    default:
        return f;
    }
}

// The reflected VS input a declaration element feeds: "SEMANTICn", or the bare
// "SEMANTIC" for index 0. nullptr when the element has no HLSL semantic, its
// stream is out of range, or the VS does not read it. `expected` receives the
// name tried first, for the log lines.
static const VK_VertexInput* r5_match_element(const xr_vector<VK_VertexInput>& vs_inputs,
    const D3DVERTEXELEMENT9& elem, string64& expected)
{
    if (elem.Stream >= R5_MAX_VERTEX_STREAMS)
        return nullptr;
    LPCSTR prefix = r5_usage_to_semantic(elem.Usage);
    if (!prefix)
        return nullptr;
    xr_sprintf(expected, sizeof(expected), "%s%u", prefix, u32(elem.UsageIndex));
    const VK_VertexInput* bare = nullptr;
    for (const VK_VertexInput& in : vs_inputs)
    {
        if (0 == xr_strcmp(in.semantic.c_str(), expected))
            return &in;
        if (!bare && 0 == elem.UsageIndex && 0 == xr_strcmp(in.semantic.c_str(), prefix))
            bare = &in;
    }
    return bare;
}

// ---------------------------------------------------------------------------
void VK_VertexLayout::CollectInputs(
    const SpvReflectShaderModule& vs_module,
    xr_vector<VK_VertexInput>& out_inputs)
{
    out_inputs.clear();

    u32 varCount = 0;
    if (spvReflectEnumerateInputVariables(&vs_module, &varCount, nullptr) != SPV_REFLECT_RESULT_SUCCESS ||
        0 == varCount)
        return;

    xr_vector<SpvReflectInterfaceVariable*> vars(varCount);
    if (spvReflectEnumerateInputVariables(&vs_module, &varCount, vars.data()) != SPV_REFLECT_RESULT_SUCCESS)
        return;

    out_inputs.reserve(varCount);
    for (u32 v = 0; v < varCount; ++v)
    {
        // Built-ins (SV_VertexID and friends) carry no semantic and are fed by
        // the driver, not by a vertex buffer.
        if (!vars[v] || !vars[v]->semantic || vars[v]->built_in != (SpvBuiltIn)-1)
            continue;
        VK_VertexInput in;
        in.semantic = vars[v]->semantic;
        in.location = vars[v]->location;
        in.format = u32(vars[v]->format);
        out_inputs.push_back(in);
    }
}

// ---------------------------------------------------------------------------
BOOL VK_VertexLayout::Build(
    const xr_vector<VK_VertexInput>& vs_inputs,
    const D3DVERTEXELEMENT9* d3d_elements,
    xr_vector<VkVertexInputBindingDescription>& out_bindings,
    xr_vector<VkVertexInputAttributeDescription>& out_attribs,
    LPCSTR debug_name)
{
    return Result::Ok == BuildEx(vs_inputs, d3d_elements, out_bindings, out_attribs, debug_name);
}

// One-component 32-bit format with the same base type (float / signed / unsigned
// integer) as a reflected VS input format, for the placeholder attribute of an
// input no declaration element feeds. The base type must match the shader's
// (VUID 08733 family); the width is the smallest, so the placeholder fits any
// stream with a stride of at least 4 bytes.
static VkFormat r5_placeholder_format(u32 reflected)
{
    switch (VkFormat(reflected))
    {
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_A2B10G10R10_SINT_PACK32:
    case VK_FORMAT_A2R10G10B10_SINT_PACK32:
        return VK_FORMAT_R32_SINT;
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
    case VK_FORMAT_A2R10G10B10_UINT_PACK32:
        return VK_FORMAT_R32_UINT;
    default:
        return VK_FORMAT_R32_SFLOAT;
    }
}

VK_VertexLayout::Result VK_VertexLayout::BuildEx(
    const xr_vector<VK_VertexInput>& vs_inputs,
    const D3DVERTEXELEMENT9* d3d_elements,
    xr_vector<VkVertexInputBindingDescription>& out_bindings,
    xr_vector<VkVertexInputAttributeDescription>& out_attribs,
    LPCSTR debug_name)
{
    out_bindings.clear();
    out_attribs.clear();

    //	Both early exits return the same FALSE the per-input audit below does, so
    //	without a line here the caller's warning is all that reaches the log and
    //	it cannot say why. Empty reflection inputs and an empty declaration have
    //	entirely different fixes - EXCEPT when they occur together: a
    //	fullscreen VS (stub_notransform_t.vs and friends - g_comp_vs's
    //	SV_VertexID-driven triangle, no vertex buffer at all) reflects zero
    //	inputs BY DESIGN and is built with a zero-element declaration to
    //	match. That pairing is a perfect match, not a mismatch: ~14 passes
    //	every run hit it (r5_composite, r5_hdao, every post/PP fullscreen
    //	blit), and logging it at '!' - doubled by the caller's own "vertex
    //	declaration does not feed every VS input" - would drown the
    //	validation-zero gate reading in permanent, intentional noise. A VS
    //	reflecting zero inputs while the declaration is NOT empty stays loud:
    //	either reflection failed or the shader was meant to read vertex data
    //	and does not.
    if (vs_inputs.empty())
    {
        u32 declElems = 0;
        for (; d3d_elements[declElems].Stream != 0xFF; ++declElems) {}
        if (0 == declElems)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
                "VK VertexLayout: '%s' fullscreen VS/declaration pair (0 inputs, 0 elements)",
                debug_name ? debug_name : "?");
            return Result::Ok;   // matched: nothing to bind, bindings/attribs stay empty
        }
        RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            "VK VertexLayout: '%s' VS declares no inputs (empty reflection signature)",
            debug_name ? debug_name : "?");
        return Result::MissingOptional;
    }

    // Enumerate D3DVERTEXELEMENT9 array (terminated by D3DDECL_END)
    u32 elemCount = 0;
    for (; d3d_elements[elemCount].Stream != 0xFF; ++elemCount) {}
    if (elemCount == 0)
    {
        RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK VertexLayout: '%s' vertex declaration is empty", debug_name ? debug_name : "?");
        //  vs_inputs is non-empty here: without vertexAttributeRobustness every
        //  Location needs an attribute (VUID-07904) and an empty state has none.
        return HWVK.has_vertex_attribute_robustness ? Result::MissingOptional : Result::HardIncompatible;
    }

    // stride per stream = max(offset + size) over the whole declaration,
    // including elements this VS does not consume - the buffer layout is the
    // same either way. Binding descriptions with stride 0 make every vertex
    // read offset 0.
    u32 strides[R5_MAX_VERTEX_STREAMS] = {};
    for (u32 e = 0; e < elemCount; ++e)
    {
        const D3DVERTEXELEMENT9& elem = d3d_elements[e];
        if (elem.Stream >= R5_MAX_VERTEX_STREAMS)
            continue;
        const u32 end = u32(elem.Offset) + r5_vertex_type_size(elem.Type);
        if (end > strides[elem.Stream])
            strides[elem.Stream] = end;
    }

    u8 streamsSeen[R5_MAX_VERTEX_STREAMS] = {};

    const u32 maxAttribs = HWVK.physical_device_props.limits.maxVertexInputAttributes;

    // Match each D3D element to a SPIR-V input by semantic name. Elements the
    // VS does not consume are skipped, exactly as D3D's CreateInputLayout
    // tolerates them (dx10R_Backend_Runtime.h): failing on those would make
    // R5 stricter than R4 and reject every real declaration.
    u32 matched = 0;
    for (u32 e = 0; e < elemCount; ++e)
    {
        const D3DVERTEXELEMENT9& elem = d3d_elements[e];

        if (elem.Stream >= R5_MAX_VERTEX_STREAMS)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
                "VK VertexLayout: element %u has stream %u, above the %u supported",
                e, u32(elem.Stream), R5_MAX_VERTEX_STREAMS);
            continue;
        }

        LPCSTR semanticPrefix = r5_usage_to_semantic(elem.Usage);
        if (!semanticPrefix)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
                "VK VertexLayout: element %u has usage %u with no HLSL semantic, skipped",
                e, u32(elem.Usage));
            continue;
        }

        // "PREFIXN" (e.g. "TEXCOORD0"), or the bare "PREFIX" for index 0
        string64 expected;
        const VK_VertexInput* found = r5_match_element(vs_inputs, elem, expected);
        if (!found)
            continue; // VS does not read this element; harmless

        VkFormat format = r5_map_vertex_format(elem.Type);
        if (format == VK_FORMAT_UNDEFINED)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                "VK VertexLayout: element %u (%s) has unmapped D3DDECLTYPE %u",
                e, expected, u32(elem.Type));
            return Result::HardIncompatible; // an input the VS reads cannot be fed
        }

        // Base-type check against the reflected input. Vulkan (like D3D11)
        // requires the attribute format's base type to match the shader's -
        // r3 static VS inputs are int2/int4 fed by SHORT2/SHORT4, so a float
        // declaration paired with an int input means the wrong declaration is
        // being matched, and the draw would read garbage with no visual clue.
        // SpvReflectFormat values are VkFormat values, so the name test works
        // on either side.
        if (found->format != 0)
        {
            // DXC reflects shader inputs as 32-bit scalars/vectors only; the
            // declaration side is whatever r5_map_vertex_format emits.
            const bool decl_int = r5_is_int_format(format);
            const bool shader_int = r5_is_int_format(VkFormat(found->format));
            if (decl_int != shader_int)
            {
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                    "VK VertexLayout: %s: declaration feeds %s but the VS reads %s - wrong declaration bound",
                    expected, decl_int ? "integers" : "floats", shader_int ? "integers" : "floats");
                return Result::HardIncompatible; // base-type mismatch: binding this would read garbage, not warn-and-continue
            }
            //  Both integer, other signedness (UBYTE4 or SHORT2 fed to an int or
            //  uint input is legal in D3D11): the attribute must carry the input's
            //  signedness (VUID-08733). D3D11 reads the integer value; hardware
            //  sign-extends SINT but zero-extends UINT, so a narrow value with its
            //  top bit set (e.g. a byte of 128..255) reads negative after a
            //  UINT->SINT coercion. That keeps the draw alive and is assumed safe
            //  for indices and counts below the sign bit.
            const bool shader_sint = r5_is_sint_format(VkFormat(found->format));
            if (decl_int && r5_is_sint_format(format) != shader_sint)
            {
                const VkFormat declared = format;
                format = r5_int_format_with_signedness(format, shader_sint);
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
                    "VK VertexLayout: '%s' %s (VS '%s'): signedness coerced %s -> %s (VkFormat %u -> %u); "
                    "narrow values are %s-extended",
                    debug_name ? debug_name : "?", expected, found->semantic.c_str(),
                    shader_sint ? "unsigned" : "signed", shader_sint ? "signed" : "unsigned",
                    u32(declared), u32(format), shader_sint ? "sign" : "zero");
                if (VK_FORMAT_A2B10G10R10_SINT_PACK32 == format && !HWVK.has_vertex_fetch_a2b10g10r10_sint)
                {
                    RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                        "VK VertexLayout: '%s' %s: A2B10G10R10_SINT vertex fetch unsupported (VUID-00623)",
                        debug_name ? debug_name : "?", expected);
                    return Result::HardIncompatible;
                }
            }
        }
        if (found->location >= maxAttribs)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                "VK VertexLayout: element %u (%s) location %u exceeds maxVertexInputAttributes %u",
                e, expected, found->location, maxAttribs);
            return Result::HardIncompatible;
        }

        bool duplicate = false;
        for (const VkVertexInputAttributeDescription& a : out_attribs)
            if (a.location == found->location)
            {
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
                    "VK VertexLayout: element %u (%s) reuses location %u, skipped",
                    e, expected, found->location);
                duplicate = true;
                break;
            }
        if (duplicate)
            continue;

        VkVertexInputAttributeDescription attrib;
        attrib.location = found->location;
        attrib.binding = elem.Stream;
        attrib.format = format;
        attrib.offset = elem.Offset;
        out_attribs.push_back(attrib);

        if (!streamsSeen[elem.Stream])
        {
            streamsSeen[elem.Stream] = 1;
            VkVertexInputBindingDescription binding;
            binding.binding = elem.Stream;
            binding.stride = strides[elem.Stream];
            binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
            out_bindings.push_back(binding);
        }

        ++matched;
    }

    // Every input the VS actually declares must be fed. Unconsumed decl
    // elements are fine; a consumed-but-unmatched input is not (it still gets
    // a placeholder attribute below so the pipeline is valid Vulkan).
    u32 required = 0, missing = 0;
    for (const VK_VertexInput& in : vs_inputs)
    {
        ++required;
        bool covered = false;
        for (const VkVertexInputAttributeDescription& a : out_attribs)
            if (a.location == in.location) { covered = true; break; }
        if (!covered)
        {
            RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                "VK VertexLayout: '%s' VS input '%s' (location %u) has no matching vertex element",
                debug_name ? debug_name : "?", in.semantic.c_str(), in.location);
            ++missing;

            //	Vulkan needs every Location-decorated VS input to appear in
            //	pVertexAttributeDescriptions (VUID-VkGraphicsPipelineCreateInfo-
            //	Input-07904) unless vertexAttributeRobustness is enabled, and an
            //	unfed input is then an invalid pipeline rather than a harmless
            //	gap. With robustness the input is simply left undescribed and
            //	reads (0,0,0,1), D3D11's unfed value.
            //	Otherwise it gets a placeholder: the shader's own reflected format
            //	(so the base-type rule holds) at offset 0 of stream 0. Stream 0 is
            //	the only stream that is always bound for a declaration with
            //	elements on it, so a placeholder on any other stream could name a
            //	buffer the draw never bound. The input still reads stream 0's data,
            //	not its own; this makes the pipeline valid, it does not fix the gap,
            //	which stays counted and logged above and by the caller.
            //	Without robustness, a location out of range or a stream 0 that cannot
            //	carry it refuses the build (HardIncompatible below).
            if (HWVK.has_vertex_attribute_robustness)
                continue;
            //  No robustness: an input left undescribed is an invalid pipeline
            //  (VUID-07904), so an unplaceable one refuses the build.
            if (in.location >= maxAttribs)
            {
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                    "VK VertexLayout: '%s' VS input '%s' location %u exceeds maxVertexInputAttributes %u, cannot be described",
                    debug_name ? debug_name : "?", in.semantic.c_str(), in.location, maxAttribs);
                return Result::HardIncompatible;
            }
            //  The placeholder is ONE 32-bit component (Vulkan expands the missing
            //  ones to (r, 0, 0, 1)), so it needs only 4 bytes at offset 0 of the
            //  stream: robustBufferAccess is off, and a full vec4 on a stream with
            //  a smaller stride would read past the last vertex of a tightly packed
            //  buffer. Stream 0 under 4 bytes cannot carry it.
            if (strides[0] < 4)
            {
                RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                    "VK VertexLayout: '%s' VS input '%s' (location %u) is unfed and stream 0 (stride %u) cannot carry a placeholder",
                    debug_name ? debug_name : "?", in.semantic.c_str(), in.location, strides[0]);
                return Result::HardIncompatible;
            }
            if (!streamsSeen[0])
            {
                streamsSeen[0] = 1;
                VkVertexInputBindingDescription binding;
                binding.binding = 0;
                binding.stride = strides[0];
                binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
                out_bindings.push_back(binding);
            }
            VkVertexInputAttributeDescription dummy;
            dummy.location = in.location;
            dummy.binding = 0;
            dummy.format = r5_placeholder_format(in.format);
            dummy.offset = 0;
            out_attribs.push_back(dummy);
        }
    }

    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        "VK VertexLayout: %u/%u decl elements bound, %u/%u VS inputs fed",
        matched, elemCount, required - missing, required);

    return missing == 0 ? Result::Ok : Result::MissingOptional;
}

bool VK_VertexLayout::DeclContradictsVS(const xr_vector<VK_VertexInput>& vs_inputs, const D3DVERTEXELEMENT9* els)
{
    if (!els)
        return false; // no declaration, so no element to contradict the VS
    for (u32 e = 0; els[e].Stream != 0xFF; ++e)
    {
        string64 expected;
        const VK_VertexInput* in = r5_match_element(vs_inputs, els[e], expected);
        if (!in)
            continue; // element the VS does not read: harmless
        const VkFormat format = r5_map_vertex_format(els[e].Type);
        if (VK_FORMAT_UNDEFINED == format)
            return true;
        if (in->format != 0 && r5_is_int_format(format) != r5_is_int_format(VkFormat(in->format)))
            return true;
    }
    return false;
}

const VK_VertexInput* VK_VertexLayout::FirstUnfedInput(const xr_vector<VK_VertexInput>& vs_inputs,
    const D3DVERTEXELEMENT9* els)
{
    if (!els)
        return vs_inputs.empty() ? nullptr : &vs_inputs.front(); // nothing feeds anything
    for (const VK_VertexInput& in : vs_inputs)
    {
        bool fed = false;
        for (u32 e = 0; els[e].Stream != 0xFF && !fed; ++e)
        {
            string64 expected;
            fed = (&in == r5_match_element(vs_inputs, els[e], expected));
        }
        if (!fed)
            return &in;
    }
    return nullptr;
}
