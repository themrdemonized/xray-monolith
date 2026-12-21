// vkDxcCanonArgs.h : the DXC argument set the R5 shader pipeline compiles with.
//
// Shared by vkShaderCompiler.cpp and the offline validator (utils/r5_shader_validator/r5_dxc.cpp) so the
// validator's SPIR-V is the engine's. Plain wchar_t, no xrCore. Hashed into the shader-cache key by content
// (R5XformCompilerFile in xrRender_R5.vcxproj) and by value (r5_dxc_option_fingerprint).

#pragma once

#include <cstddef>
#include <cstdint>

#include "vkBindingLayout.h"

constexpr bool r5_dxc_arg_eq(const wchar_t* a, const wchar_t* b)
{
    while (*a && *a == *b)
    {
        ++a;
        ++b;
    }
    return *a == *b;
}

inline constexpr const wchar_t* g_DxcCanonArgs[] =
{
    L"-spirv", L"-HV", L"2016", L"-fvk-use-dx-layout",
    L"-fspv-reflect", L"-fspv-target-env=vulkan1.3", L"-Zpr", L"-O3",
        // D3D's SV_Position.w is 1/w; Vulkan's FragCoord.w is w. This makes DXC emit OpFDiv 1.0, FragCoord.w so
        // pixel shaders read the D3D value (ssfx_glass refraction depth, laser beams).
    L"-fvk-use-dx-position-w",
        // Resource and cbuffer binding windows are stage-specific; Compile appends them once the target profile
        // fixes the stage ordinal.
    L"-fvk-auto-shift-bindings",
        // Deliberately absent: -fvk-support-nonzero-base-instance. Without it SV_InstanceID is InstanceIndex, base
        // included, which the detail manager relies on to index one instance buffer by first instance.
};

// The optimisation level the validator substitutes per run (its --opt option). The engine compiles at -O3.
static constexpr size_t R5_DXC_OPT_LEVEL_ARG = 7;
static_assert(r5_dxc_arg_eq(g_DxcCanonArgs[R5_DXC_OPT_LEVEL_ARG], L"-O3"),
              "g_DxcCanonArgs[R5_DXC_OPT_LEVEL_ARG] must be the -O3 argument");

// Mounted kernels declare RWTexture2D<float> and friends without [[vk::image_format]]. DXC would infer a
// format from the element type, and an inferred format that disagrees with the bound view is a silent
// mismatch. This flag declares Unknown instead, so the device decides whether the shader may run at all
// (VK_ConstantTable::ParseResources refuses the module when shaderStorageImage*WithoutFormat is missing).
// A shader that names a format keeps it.
//
// DXC 1.9+ only, and appended per compile rather than listed in g_DxcCanonArgs: DXC fails a whole compile on
// an unknown argument, and DXC 1.8 must still compile every ordinary shader. Cached bytecode stays
// consistent: the flag changes only modules that leave a storage image unannotated, and those are refused
// when it is unavailable.
inline constexpr const wchar_t* g_DxcUnknownImageFormatArg = L"-fspv-use-unknown-image-format";

// Register space every -fvk-*-shift pair targets (DXC's second argument to each shift flag). Hashed by
// r5_dxc_option_fingerprint so a non-zero space cannot compile against a stale key.
inline constexpr const wchar_t* R5_VK_SHIFT_SPACE = L"0";

// The four -fvk-*-shift bindings for one stage: flag name paired with the binding base DXC is given. The
// engine (Compile and the option fingerprint) and the validator build their argument lists from this one
// table, so they cannot drift from each other or from the windows in vkBindingLayout.h.
struct R5_VK_ShiftBinding
{
    const wchar_t* flag;
    uint32_t value;
};

inline void r5_vk_shift_bindings(R5_VK_StageOrdinal stage, R5_VK_ShiftBinding out[4])
{
    out[0] = { L"-fvk-t-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, stage) };
    out[1] = { L"-fvk-s-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_SAMPLER, stage) };
    out[2] = { L"-fvk-b-shift", r5_vk_b_binding_base(stage) };
    out[3] = { L"-fvk-u-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_UAV, stage) };
}

// The capability probe's kernel: one storage image with no format attribute, the declaration the flag above
// answers. Include-free, so the probe needs no VFS include handler.
inline constexpr char g_DxcProbeSource[] =
    "RWTexture2D<float> r5_probe_storage;\n"
    "[numthreads(1,1,1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    r5_probe_storage[tid.xy] = 1.0f;\n"
    "}\n";
