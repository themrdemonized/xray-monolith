// vkShaderShim.h : pre-compile HLSL source transforms for DXC compat.
// Mechanical text replacements that bridge the FXC/DXC differences found
// across the shader corpus, leaving mod files on disk untouched. Every rule is
// token-aware: text inside comments and string literals is never matched or
// rewritten.

#pragma once

// Logging seam for vkShaderShim.cpp, which is also compiled into the offline
// shader validator (no xrCore, no engine). The validator's r5_standalone_shim.h
// defines the same two macros over Msg() / g_vkdebug before this file is ever
// reached, so the shim source is identical in both builds.
//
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
    // Applies the transform rules to the source text and writes the result to
    // `out`. If no transform matches, out is a byte copy of the input - a mod
    // is never made worse than stock DXC.
    //
    // topLevel: true for the shader file the engine asked for, false for a file
    // pulled in through #include. Rules 1-3 run on both (shadow.h owns every
    // s_smap.Load call in the corpus, and 4 SSS headers carry [unroll (expr)]).
    // Rule 4 (drop an unused entry-point parameter whose semantic duplicates
    // another parameter's) runs on top-level sources only: it edits an
    // entry-point parameter list, and an include has none. Rules 4 and 5 act on
    // EVERY `main(` definition in the file, not just the first: the
    // preprocessor, which runs after the shim, picks the alternate main
    // (#if/#else) that DXC sees.
    //
    // Returns true if at least one transform was applied.
    static bool Apply(LPCSTR shaderName, LPCSTR source, UINT sourceLen, bool topLevel, xr_string& out);

    // True for the shader name whose pixel shader Apply strips of its SV_Target
    // export (rule 5: the depth-only alpha-tested shadow caster). That module
    // has no colour output, so it is only valid in a zero-colour-attachment
    // scope; vkPipeline.cpp uses this to flag a colour-attachment bind.
    static bool IsDepthOnlyCasterPs(LPCSTR shaderName);

    // This translation unit's compile date and time. Folded into the SPIR-V
    // cache key (see CShaderCompilerVK::Initialize), so a rebuilt shim can
    // never serve bytecode compiled from text an older rule set produced.
    static const char* BuildStamp();
};
