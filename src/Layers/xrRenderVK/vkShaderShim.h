// vkShaderShim.h : pre-compile HLSL source transforms for DXC compat.
// Mechanical text replacements that bridge the FXC/DXC differences found across the shader corpus,
// leaving mod files on disk untouched. Every rule is token-aware: text inside comments and string
// literals is never matched or rewritten.

#pragma once

// Logging seam for vkShaderShim.cpp, which is also compiled into the offline shader validator (no
// xrCore, no engine). The validator's r5_standalone_shim.h defines the same two macros over Msg() /
// g_vkdebug before this file is reached, so the shim source is identical in both builds.
//   VK_SHIM_VERBOSE()                       log every rule that was applied
//   VK_SHIM_LOG(sev, vis, fmt, ...)         sev: Info | Warning | Error
//                                           vis: DedicatedOnly | MainAndDedicated
//                                           fmt: a string literal, no leading mark
#if !defined(R5_STANDALONE_VALIDATOR)
#include "../xrRenderVK/vkDebugGate.h"
#define VK_SHIM_VERBOSE() RenderDebug::Enabled()
#define VK_SHIM_LOG(sev, vis, fmt, ...) \
    RendererLog(ELogCategory::Pipeline, ELogSeverity::sev, ERendererLogVisibility::vis, fmt, __VA_ARGS__)
#endif

class CShaderShimVK
{
public:
    // Applies the transform rules to the source text and writes the result to `out`. If no
    // transform matches, out is a byte copy of the input - a mod is never made worse than stock DXC.
    //
    // topLevel: true for the shader file the engine asked for, false for a file pulled in through
    // #include. Rules 1-3, 6, 7 and 8 run on both (shadow.h owns every s_smap.Load call in the corpus,
    // 4 SSS headers carry [unroll (expr)], skin.h declares the bone palettes). Rule 4 (drop an unused
    // entry-point parameter whose semantic duplicates another parameter's) and rule 5 (depth-only
    // caster PS) run on top-level sources only: they edit an entry-point definition, and an include
    // has none. Both act on EVERY `main(` definition in the file, not just the first: the
    // preprocessor, which runs after the shim, picks the alternate main (#if/#else) that DXC sees.
    //
    // Returns true if at least one transform was applied.
    static bool Apply(LPCSTR shaderName, LPCSTR source, UINT sourceLen, bool topLevel, xr_string& out);

    // True for the shader name whose pixel shader Apply strips of its SV_Target export (rule 5: the
    // depth-only alpha-tested shadow caster). That module has no colour output, so it is only valid in
    // a zero-colour-attachment scope; vkPipeline.cpp uses this to flag a colour-attachment bind.
    static bool IsDepthOnlyCasterPs(LPCSTR shaderName);

    // SHA-256 of the shim's source, generated at build time. Folded into the SPIR-V cache key
    // (r5_dxc_option_fingerprint), so an edited shim never serves bytecode an older rule set produced.
    static const char* BuildStamp();
};
