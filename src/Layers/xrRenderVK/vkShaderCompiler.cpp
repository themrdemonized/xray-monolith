// vkShaderCompiler.cpp : DXC in-process shader compiler for R5.
// Compiles HLSL to SPIR-V at runtime via dxcompiler.dll.

#include "stdafx.h"
#include "vkShaderCompiler.h"
#include "vkShaderShim.h"
#include "vkConstantTable.h"
#include "vkInterfaceFill.h"
#include "vkHW.h"
#include "FS.h"
#include "vkLog.h"
#include <stringapiset.h>
#include <algorithm>
#include <cctype>
#include <deque>
#include <string>
#include <string_view>

CShaderCompilerVK ShaderCompilerVK;

// -disasm (ECoreParams::disasm), the flag R1-R4 already honour: they write each
// shader's disassembly to $logs$\disasm\<file_name>.vs / .ps / .gs. R5 has no
// bytecode disassembler to call, so it writes the two artifacts the pipeline
// actually has, under the same folder and base name:
//   <name>.<stage>.hlsl  the shimmed, flattened HLSL DXC compiled (Prepare()) or
//                        the shimmed top-level source (Compile())
//   <name>.<stage>.spv   the SPIR-V DXC returned (feed it to spirv-dis)
// Only shaders that actually go through DXC are dumped: a shader answered from
// the SPIR-V cache or the prepared-source manifest never reaches here, so
// clear the cache directory first for a complete dump.
//
// Worker threads compile different macro permutations under one shader name, so
// the file name carries a hash of the HLSL text that was compiled (tag*): the
// .hlsl and .spv of one permutation share it, permutations never overwrite each
// other. Writes are serialized; the name is length-bounded.
static void r5_disasm_dump(LPCSTR shaderName, LPCSTR targetProfile, LPCSTR suffix,
    const void* tagData, size_t tagSize, const void* data, size_t size)
{
    static const bool enabled = Core.ParamsData.test(ECoreParams::disasm);
    if (!enabled || !shaderName || !targetProfile || !targetProfile[0] || !data || !size)
        return;

    LPCSTR stage = "";
    switch (targetProfile[0])
    {
    case 'v': stage = ".vs"; break;
    case 'p': stage = ".ps"; break;
    case 'g': stage = ".gs"; break;
    case 'h': stage = ".hs"; break;
    case 'd': stage = ".ds"; break;
    case 'c': stage = ".cs"; break;
    }

    // Shader names are VFS-style; anything a file name cannot carry becomes '_'.
    string_path safe_name;
    xr_strcpy(safe_name, sizeof(safe_name), shaderName);
    for (char* c = safe_name; *c; ++c)
        if (strchr("<>:\"|?*", *c))
            *c = '_';

    string_path dname;
    xr_sprintf(dname, sizeof(dname), "disasm\\%.380s.%08x%s%s", safe_name,
        crc32(tagData, (u32)tagSize), stage, suffix);

    static xrCriticalSection s_disasm_guard;
    xrCriticalSectionGuard guard(s_disasm_guard);
    IWriter* W = FS.w_open("$logs$", dname);
    if (!W)
        return;
    W->w(data, (u32)size);
    FS.w_close(W);
}

// Defined with the DXC capability decision it serves, further down. Both the
// top-level source and every include it pulls in have to be asked, so the
// include handler needs it before that section.
static BOOL r5_hlsl_unformatted_storage_decl(LPCSTR text, size_t len, xr_string& outType);

// TRUE for a source with no HLSL in it: empty, or only whitespace/NULs (after an
// optional UTF-8 BOM). DXC answers such a file with a confusing "missing entry
// point" error and the engine treats that as fatal, so it is caught before DXC.
static BOOL r5_source_is_blank(LPCSTR source, UINT len)
{
    UINT i = 0;
    if (len >= 3 && 0xEF == (u8)source[0] && 0xBB == (u8)source[1] && 0xBF == (u8)source[2])
        i = 3;
    for (; i < len; ++i)
    {
        const char c = source[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\v' && c != '\f' && c != '\0')
            return FALSE;
    }
    return TRUE;
}

// Reports a blank source and fills the error text. The name is the resource
// manager's shader name: the file is <$game_shaders$>\<shader path><name>.<stage>.
static void r5_report_blank_source(LPCSTR shaderName, LPCSTR targetProfile, xr_string* pOutErrors)
{
    RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
        "VK DXC: shader '%s' (%s) is empty or whitespace-only - DXC skipped, no shader module is created for it",
        shaderName ? shaderName : "?", targetProfile ? targetProfile : "?");
    if (pOutErrors)
        *pOutErrors = "source is empty or whitespace-only; DXC skipped";
}

// ==========================================================================
// CIncludeHandlerVK
// ==========================================================================

HRESULT STDMETHODCALLTYPE CIncludeHandlerVK::QueryInterface(REFIID riid, void** ppv)
{
    if (riid == __uuidof(IDxcIncludeHandler) || riid == __uuidof(IUnknown))
        { *ppv = this; AddRef(); return S_OK; }
    return E_NOINTERFACE;
}
ULONG STDMETHODCALLTYPE CIncludeHandlerVK::AddRef() { return InterlockedIncrement(&m_refCount); }
ULONG STDMETHODCALLTYPE CIncludeHandlerVK::Release()
{
    ULONG res = InterlockedDecrement(&m_refCount);
    if (res == 0) delete this;
    return res;
}

HRESULT STDMETHODCALLTYPE CIncludeHandlerVK::LoadSource(LPCWSTR pFilename, IDxcBlob** ppIncludeSource)
{
    if (ppIncludeSource) *ppIncludeSource = nullptr;
    if (!pFilename || !ppIncludeSource) return E_INVALIDARG;
    string_path asciiPath;
    if (WideCharToMultiByte(CP_UTF8, 0, pFilename, -1, asciiPath, sizeof(asciiPath), nullptr, nullptr) == 0)
        return E_INVALIDARG;

    // DXC resolves an include against the directory of the file that issued it.
    // The top-level source is an unnamed blob ("hlsl.hlsl"), and the blobs this
    // handler returns are unnamed too, so that directory is always "." and every
    // include arrives as ".\common.h". Strip the prefix - repeatedly, since a
    // nested include can accumulate more than one - and normalise separators,
    // because the corpus writes both.
    for (char* c = asciiPath; *c; ++c)
        if (*c == '/')
            *c = '\\';

    LPCSTR relPath = asciiPath;
    while (relPath[0] == '.' && relPath[1] == '\\')
        relPath += 2;

    IReader* file = nullptr;
    string_path fullPath;

    //	Search order (r3/ -> root, as R4's own includer) lives in
    //	VK_ShaderCache::ResolveInclude, shared with the manifest's include
    //	re-validation so the two can never resolve a name differently.
    if (VK_ShaderCache::ResolveInclude(relPath, fullPath)) file = FS.r_open(fullPath);
    if (!file) { RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK Shader Include Not Found: %s (as '%s')", asciiPath, relPath); return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND); }

    // Manifest record: the raw bytes, before the shim, since the shim is a
    // function of (bytes, name) and the manifest validates the bytes. The hash
    // also seeds the session file-hash table, so re-validating this include
    // later costs nothing.
    if (m_closure)
    {
        bool known = false;
        for (const VK_IncludeRef& inc : *m_closure)
            if (inc.path == relPath) { known = true; break; }
        if (!known)
        {
            VK_IncludeRef ref;
            ref.path = relPath;
            VK_ShaderCache::FileHash(fullPath, file->pointer(), (u32)file->length(), ref.hash);
            m_closure->push_back(std::move(ref));
        }
    }

    // Includes are shimmed too: the constructs the shim rewrites live in the
    // shared headers, not only in the top-level source. `false` marks this as
    // a non-top-level source, which excludes the top-level-only rule that must
    // never rewrite a shared header (see CShaderShimVK::Apply).
    xr_string shimmed;
    CShaderShimVK::Apply(relPath, (LPCSTR)file->pointer(), file->length(), false, shimmed);
    FS.r_close(file);

    // A shared header can declare the storage image just as the top-level
    // source can, so the refusal has to be asked here too. Failing the include
    // fails the compile, which is the point: the alternative is a module built
    // against a format DXC guessed.
    if (m_refuseUnformattedStorage)
    {
        xr_string declaredType;
        if (r5_hlsl_unformatted_storage_decl(shimmed.c_str(), shimmed.size(), declaredType))
        {
            r5_note_hard_failure("VK DXC: unformatted storage image needs DXC 1.9");
            static volatile LONG s_reported_include_unformatted = 0;
            if (0 == ::InterlockedExchange(&s_reported_include_unformatted, 1))
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                    "VK Shader Include '%s' declares %s with no [[vk::image_format]], and this dxcompiler.dll "
                    "does not accept -fspv-use-unknown-image-format (DXC 1.9 and newer) - every shader that "
                    "includes it is refused rather than compiled against a guessed format",
                    relPath, declaredType.c_str());
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        }
    }

    IDxcBlobEncoding* pBlob = nullptr;
    HRESULT hr = m_pUtils->CreateBlob(shimmed.c_str(), (UINT32)shimmed.size(), DXC_CP_UTF8, &pBlob);
    if (SUCCEEDED(hr)) *ppIncludeSource = pBlob;
    return hr;
}

// ==========================================================================
// CShaderCompilerVK
// ==========================================================================

static LPCWSTR g_DxcCanonArgs[] =
{
    L"-spirv", L"-HV", L"2016", L"-fvk-use-dx-layout",
    L"-fspv-reflect", L"-fspv-target-env=vulkan1.3", L"-Zpr", L"-O3",
    // SV_Position.w arrives as 1/w in D3D and as plain w in Vulkan's
    // FragCoord. This makes DXC emit OpFDiv 1.0, FragCoord.w so pixel shaders
    // read the D3D value (refraction depth in ssfx_glass, laser beams). Part of
    // the canonical set, so r5_dxc_option_fingerprint folds it into the SPIR-V
    // cache key and every cached module recompiles once.
    L"-fvk-use-dx-position-w",
    // Resource and cbuffer binding windows are stage-specific and appended in
    // Compile after the target profile determines the stage ordinal.
    L"-fvk-auto-shift-bindings",
    // Not here on purpose: -fvk-support-nonzero-base-instance. Without it
    // SV_InstanceID is InstanceIndex, base included, and the detail manager
    // indexes one instance buffer across its draws by first instance.
};

// Mounted kernels declare RWTexture2D<float> and friends without a
// [[vk::image_format]] attribute, which DXC otherwise answers by INFERRING a
// format from the element type. An inferred format that disagrees with the
// bound view's format is a silent mismatch, not an error - so declare Unknown
// instead and let the device feature decide whether the shader may run at all
// (VK_ConstantTable::ParseResources refuses the module when
// shaderStorageImage*WithoutFormat is missing). A shader that DOES name a
// format keeps it - the flag only fills the gap.
//
// DXC 1.9 and newer only. Appended per compile rather than living in the
// canonical list because DXC fails a whole compile on an argument it does not
// recognise, and an install on DXC 1.8 must still get every ordinary shader.
// Cached bytecode stays consistent either way: the flag can only change the
// module of a shader that leaves a storage image unannotated, and those are
// refused outright when it is unavailable.
static LPCWSTR g_DxcUnknownImageFormatArg = L"-fspv-use-unknown-image-format";

// ---------------------------------------------------------------------------
// Fixed FNV-1a-32 - deliberately not the exported crc32(): that dispatches to
// a hardware SSE4.2 instruction when the CPU has it and a different,
// table-driven algorithm otherwise. The cache-key identity below has to stay
// one fixed function of its input bytes.
static const u32 R5_FNV1A_SEED = 2166136261u;
static u32 r5_fnv1a(u32 hash, const void* data, size_t len)
{
    const u8* p = (const u8*)data;
    while (len--)
    {
        hash ^= *p++;
        hash *= 16777619u;
    }
    return hash;
}

// dxcompiler.dll's own byte identity, folded into the SPIR-V cache key via
// CShaderCompilerVK::CompilerIdentity(). Hashes the resolved module's file
// bytes directly, once, at Initialize() - never the in-memory image (ASLR
// and import-address fixups make two loads of the IDENTICAL file hash
// differently) and never file size/timestamp (a reinstall or archive
// extraction can preserve either while the bytes differ, or touch either
// while the bytes do not). Returns 0 on any failure to resolve/open/read the
// module file, INCLUDING a short/error read partway through - a partial hash
// would silently pass off whatever bytes transferred before the failure as
// this compiler's identity, which is worse than admitting it is unknown. A 0
// return makes VK_ShaderCache::ComputeKey produce an empty key instead - it
// does not fall back to hashing r5_dxc_option_fingerprint() alone, since an
// option-only key could collide across two different DLLs that both failed
// to hash. Load/Store both already no-op on an empty key, so this disables
// the on-disk cache for the session rather than serving/storing anything
// under an unverifiable one.
static u32 r5_dxc_file_identity(HMODULE dxc, u32& outBytesHashed)
{
    outBytesHashed = 0;
    // Wide end to end: the ANSI forms replace every character outside the
    // active code page with '?', so an install under a Cyrillic/CJK/accented
    // directory would fail to reopen its own module and lose the on-disk
    // cache for the whole session.
    wchar_t path[MAX_PATH * 2];
    const DWORD pathLen = GetModuleFileNameW(dxc, path, (DWORD)std::size(path));
    if (pathLen == 0 || pathLen >= std::size(path))
        return 0; // not found, or truncated - either way the path is not trustworthy

    FILE* f = _wfopen(path, L"rb");
    if (!f)
        return 0;

    u32 hash = R5_FNV1A_SEED;
    u8 buf[65536];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        hash = r5_fnv1a(hash, buf, got);
        outBytesHashed += (u32)got;
    }
    const bool readError = ferror(f) != 0;
    fclose(f);
    if (readError)
    {
        outBytesHashed = 0;
        return 0; // a partial hash of an interrupted read is not this compiler's identity
    }
    return hash;
}

// Hashes one wide argument as (length, bytes) rather than raw bytes, so two
// arguments that only differ in where one string ends and the next begins
// cannot fold to the same fingerprint as a different pair whose bytes happen
// to concatenate to the same sequence.
static u32 r5_fnv1a_arg(u32 hash, LPCWSTR arg)
{
    const size_t len = wcslen(arg);
    hash = r5_fnv1a(hash, &len, sizeof(len));
    return r5_fnv1a(hash, arg, len * sizeof(WCHAR));
}

// Register space every -fvk-*-shift pair targets (DXC's second argument to
// each shift flag, appended by Compile's append_shift lambda below). A fixed
// literal today, but named and hashed by r5_dxc_option_fingerprint so a
// future non-zero space cannot compile against a stale key.
static LPCWSTR R5_VK_SHIFT_SPACE = L"0";

// The four -fvk-*-shift bindings for one stage - flag name paired with the
// binding-base value Compile actually passes to DXC. ONE table shared by
// Compile (which appends R5_VK_SHIFT_SPACE after each value) and
// r5_dxc_option_fingerprint (which hashes both), so the two cannot drift:
// there is no second, hand-copied list of these four flags to fall out of
// step with the binding-base formulas or with each other.
struct R5_VK_ShiftBinding { LPCWSTR flag; u32 value; };
static void r5_vk_shift_bindings(R5_VK_StageOrdinal stage, R5_VK_ShiftBinding out[4])
{
    out[0] = { L"-fvk-t-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, stage) };
    out[1] = { L"-fvk-s-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_SAMPLER, stage) };
    out[2] = { L"-fvk-b-shift", r5_vk_b_binding_base(stage) };
    out[3] = { L"-fvk-u-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_UAV, stage) };
}

// This build's effective DXC argument set, folded into the SPIR-V cache key
// via CShaderCompilerVK::OptionFingerprint(): g_DxcCanonArgs, R5_VK_SHIFT_SPACE,
// the r5_vk_shift_bindings table for every stage, the build stamps of the
// translation units that transform a shader before or after DXC, and whether
// this process's dxcompiler.dll accepted g_DxcUnknownImageFormatArg. The
// first four are compile-time constants of this build (and the exact values
// Compile emits, via the shared table above), so this answer changes
// automatically whenever a canon arg, the shift space, a binding-base formula
// or any of those translation units changes - no epoch bump required.
//
// The stamps are each unit's __DATE__ __TIME__, which MSBuild refreshes
// whenever the unit or anything it includes is recompiled, so no edit to the
// shim rules (vkShaderShim.cpp), the SPIR-V post-passes (vkInterfaceFill.cpp)
// or this file's own Prepare/Compile/include handling can reach a cached
// module without changing the key. The price is a cold cache after a rebuild
// of any of those units, whether or not their output changed - the safe side
// of the trade. The accepted-flag is a per-process latch
// (CShaderCompilerVK::Initialize), passed in once settled: today a
// storage-image shader that needs it is refused outright when it is
// unavailable rather than compiled to different bytecode (see
// g_DxcUnknownImageFormatArg's own comment), so this flag cannot currently
// cause a stale hit either way - it is folded in anyway so a future change to
// that refusal policy stays covered without a matching key-composition edit.
static u32 r5_dxc_option_fingerprint(BOOL unknownImageFormatAccepted)
{
    u32 hash = R5_FNV1A_SEED;
    for (LPCWSTR arg : g_DxcCanonArgs)
        hash = r5_fnv1a_arg(hash, arg);
    if (unknownImageFormatAccepted)
        hash = r5_fnv1a_arg(hash, g_DxcUnknownImageFormatArg);
    hash = r5_fnv1a_arg(hash, R5_VK_SHIFT_SPACE);

    // Length-prefixed like the wide arguments above, for the same reason.
    const char* const stamps[] =
    {
        CShaderShimVK::BuildStamp(),
        r5_spirv_passes_build_stamp(),
        __DATE__ " " __TIME__, // this unit: Prepare/Compile/CompilePrepared and the include handler
    };
    for (const char* stamp : stamps)
    {
        const size_t len = strlen(stamp);
        hash = r5_fnv1a(hash, &len, sizeof(len));
        hash = r5_fnv1a(hash, stamp, len);
    }

    for (u32 s = 0; s < R5_VK_STAGE_COUNT; ++s)
    {
        R5_VK_ShiftBinding shifts[4];
        r5_vk_shift_bindings((R5_VK_StageOrdinal)s, shifts);
        for (const auto& sb : shifts)
        {
            hash = r5_fnv1a_arg(hash, sb.flag);
            hash = r5_fnv1a(hash, &sb.value, sizeof(sb.value));
        }
    }
    return hash;
}

// The capability probe's kernel: one storage image with no format attribute,
// which is exactly the declaration the flag exists to answer. Include-free, so
// the probe needs no VFS include handler and no mounted asset.
static const char g_DxcProbeSource[] =
    "RWTexture2D<float> r5_probe_storage;\n"
    "[numthreads(1,1,1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    r5_probe_storage[tid.xy] = 1.0f;\n"
    "}\n";

// TRUE when the probe kernel compiles. outDiagnostic carries DXC's text for the
// log only - the decision below reads compile status, never message wording, so
// a localised or reworded DXC cannot change which branch is taken.
static BOOL r5_dxc_probe_compiles(IDxcCompiler3* compiler, IDxcUtils* utils,
    BOOL withUnknownImageFormat, xr_string& outDiagnostic)
{
    outDiagnostic.clear();

    IDxcBlobEncoding* probeBlob = nullptr;
    if (FAILED(utils->CreateBlob(g_DxcProbeSource, (UINT32)(sizeof(g_DxcProbeSource) - 1),
            DXC_CP_UTF8, &probeBlob)) || !probeBlob)
        return FALSE;

    xr_vector<LPCWSTR> args;
    args.reserve(std::size(g_DxcCanonArgs) + 6);
    args.push_back(L"-T"); args.push_back(L"cs_5_0");
    args.push_back(L"-E"); args.push_back(L"main");
    for (LPCWSTR a : g_DxcCanonArgs) args.push_back(a);
    if (withUnknownImageFormat) args.push_back(g_DxcUnknownImageFormatArg);

    DxcBuffer srcBuf;
    srcBuf.Ptr = probeBlob->GetBufferPointer();
    srcBuf.Size = probeBlob->GetBufferSize();
    srcBuf.Encoding = DXC_CP_UTF8;

    IDxcResult* pResult = nullptr;
    const HRESULT hr = compiler->Compile(&srcBuf, args.data(), (UINT32)args.size(), nullptr,
        __uuidof(IDxcResult), (LPVOID*)&pResult);
    probeBlob->Release();

    // An unknown argument is answered either way depending on the DXC build:
    // a failing HRESULT with no result object, or a result carrying a failed
    // status. Both are the same answer here.
    if (!pResult)
        return FALSE;

    HRESULT status = E_FAIL;
    pResult->GetStatus(&status);
    IDxcBlobUtf8* pErrors = nullptr;
    pResult->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), (LPVOID*)&pErrors, nullptr);
    if (pErrors && pErrors->GetStringLength() > 0)
        outDiagnostic.assign(pErrors->GetStringPointer(), pErrors->GetStringLength());
    if (pErrors) pErrors->Release();
    pResult->Release();

    return SUCCEEDED(hr) && SUCCEEDED(status);
}

// The single capability decision, taken once per loaded dxcompiler.dll. The
// paired probe is what makes it deterministic: the two compiles differ by that
// one argument and nothing else, so a with-flag failure that a without-flag
// success follows is the argument being rejected, with no error text parsed.
//
// Returns FALSE when neither probe compiles: this DXC cannot build a five-line
// kernel with the canonical argument set (-spirv among it), so no shader will
// ever compile and the module is unusable. outAccepted is the flag answer
// otherwise; outFailure receives the user-facing explanation on FALSE.
static BOOL r5_dxc_probe_capabilities(IDxcCompiler3* compiler, IDxcUtils* utils, LPCSTR dxcDir,
    BOOL& outAccepted, xr_string& outFailure)
{
    outAccepted = FALSE;
    outFailure.clear();

    xr_string diagnostic;
    if (r5_dxc_probe_compiles(compiler, utils, TRUE, diagnostic))
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
            "VK DXC: -fspv-use-unknown-image-format accepted, storage images with no format attribute declare Unknown");
        outAccepted = TRUE;
        return TRUE;
    }

    if (r5_dxc_probe_compiles(compiler, utils, FALSE, diagnostic))
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
            "VK DXC: this dxcompiler.dll rejects -fspv-use-unknown-image-format (DXC 1.9 and newer only) - "
            "ordinary shaders compile without it, and a shader declaring RWTexture/RWBuffer with no "
            "[[vk::image_format]] is refused rather than built against a format DXC invents");
        return TRUE;
    }

    // Built as a string: the DXC diagnostic has no bounded length.
    outFailure = "VK DXC: the dxcompiler.dll loaded from ";
    outFailure += dxcDir[0] ? dxcDir : "an unknown location";
    outFailure += " cannot generate SPIR-V (a five-line probe kernel compiles neither with nor without "
                  "-fspv-use-unknown-image-format). This is typically a DXC build without SPIR-V code generation, "
                  "such as the one in the Windows SDK, answering ahead of the Vulkan SDK's copy - place the Vulkan "
                  "SDK's dxcompiler.dll beside the executable. DXC said: ";
    outFailure += diagnostic.empty() ? "(nothing)" : diagnostic.c_str();
    RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "%s", outFailure.c_str());
    return FALSE;
}

// TRUE when this source declares a read-write image with no explicit format
// attribute, naming the declared type in outType. Those declarations - and only
// those - need g_DxcUnknownImageFormatArg, so on a DXC that rejects it this is
// the difference between "compiles as always" and "must be refused".
//
// One forward pass over the shimmed text: comments are skipped so a mention of
// RWTexture2D<float> in prose cannot refuse a shader, and an [[vk::image_format]]
// attribute counts for the declaration that follows it, up to the next statement
// or block boundary. Preprocessor branches are not evaluated, so a declaration
// the defines would have excluded still counts - a refusal that says so beats
// guessing the preprocessor's answer.
static BOOL r5_hlsl_unformatted_storage_decl(LPCSTR text, size_t len, xr_string& outType)
{
    static LPCSTR s_storageTypes[] =
    {
        "RWTexture", "RWBuffer",
        "RasterizerOrderedTexture", "RasterizerOrderedBuffer",
    };

    auto is_ident = [](char c) {
        return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9') || '_' == c;
    };

    BOOL annotated = FALSE;
    for (size_t i = 0; i < len;)
    {
        const char c = text[i];

        if ('/' == c && i + 1 < len && '/' == text[i + 1])
        {
            i += 2;
            while (i < len && '\n' != text[i]) ++i;
            continue;
        }
        if ('/' == c && i + 1 < len && '*' == text[i + 1])
        {
            i += 2;
            while (i + 1 < len && !('*' == text[i] && '/' == text[i + 1])) ++i;
            i = (i + 1 < len) ? i + 2 : len;
            continue;
        }
        // A preprocessor directive is text, not HLSL: `#define FOO image_format`
        // must not read as the attribute, and a macro body naming a storage
        // type must not fake a declaration. Skip to the directive's end
        // (a backslash-newline continues it) without touching `annotated`,
        // so real annotation state from the previous statement survives.
        if ('#' == c)
        {
            ++i;
            while (i < len)
            {
                if ('\\' == text[i] && i + 1 < len &&
                    ('\n' == text[i + 1] || ('\r' == text[i + 1] && i + 2 < len && '\n' == text[i + 2])))
                {
                    i += ('\r' == text[i + 1]) ? 3 : 2;
                    continue;
                }
                if ('\n' == text[i])
                {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        if (';' == c || '{' == c || '}' == c)
        {
            annotated = FALSE;
            ++i;
            continue;
        }
        if (!is_ident(c) || ('0' <= c && c <= '9'))
        {
            ++i;
            continue;
        }

        const size_t tokenStart = i;
        while (i < len && is_ident(text[i])) ++i;
        const size_t tokenLen = i - tokenStart;

        // The attribute's own identifier. Nothing else in HLSL is spelled this
        // way, so matching the bare token is enough to mark the declaration.
        if (tokenLen == 12 && 0 == strncmp(text + tokenStart, "image_format", 12))
        {
            annotated = TRUE;
            continue;
        }
        if (annotated)
            continue;

        // A storage image type is always templated on its element type, so the
        // next non-space character settles a type name from a variable whose
        // name merely starts the same way.
        size_t after = i;
        while (after < len && (' ' == text[after] || '\t' == text[after] ||
               '\r' == text[after] || '\n' == text[after])) ++after;
        if (after >= len || '<' != text[after])
            continue;

        for (LPCSTR type : s_storageTypes)
        {
            const size_t typeLen = xr_strlen(type);
            if (tokenLen >= typeLen && 0 == strncmp(text + tokenStart, type, typeLen))
            {
                outType.assign(text + tokenStart, tokenLen);
                return TRUE;
            }
        }
    }

    return FALSE;
}

// Owns the wide strings the DXC argument pointers point into. A deque never
// moves its elements, so a pointer taken from one stays valid as the pool
// grows, short strings included.
using R5_WideArgPool = std::deque<std::wstring>;

// Appends `ascii_prefix` followed by `utf8`, both widened, to the pool and
// returns the pooled string.
static LPCWSTR r5_pool_wide(R5_WideArgPool& pool, LPCSTR ascii_prefix, LPCSTR utf8)
{
    std::wstring& w = pool.emplace_back(ascii_prefix, ascii_prefix + strlen(ascii_prefix));
    const int len = (int)strlen(utf8);
    if (len > 0)
    {
        const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, len, nullptr, 0);
        const size_t head = w.size();
        w.resize(head + wlen);
        MultiByteToWideChar(CP_UTF8, 0, utf8, len, w.data() + head, wlen);
    }
    return w.c_str();
}

static void r5_build_defines(
    const xr_vector<std::pair<shared_str, shared_str>>& defines,
    xr_vector<LPCWSTR>& args, R5_WideArgPool& pool)
{
    // The whole define set is built engine-side by r5_build_shader_defines(),
    // mirroring what R4 hands D3DCompile. Nothing is added here on purpose:
    // the cache key hashes exactly this list, so a define invisible to the
    // caller would let two different variants share one cached .spv.
    for (const auto& d : defines)
    {
        // The value goes through as given: an empty value is `-DNAME=`, which
        // defines NAME as empty exactly as D3DCompile's D3D_SHADER_MACRO with an
        // empty Definition does. Coercing it to "1" turned `#define X` into
        // `#define X 1` and changed what `#if X` / `X + 1` mean.
        LPCSTR value = d.second.c_str();
        xr_string def = "-D";
        def += d.first.c_str();
        def += "=";
        def += value ? value : "";
        args.push_back(r5_pool_wide(pool, "", def.c_str()));
    }
}

static bool r5_is_identifier_char(char c)
{
    return '_' == c || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

// True when `text` holds `needle` (lowercase) as a whole identifier, ignoring
// case, on a line that is not a preprocessor line. The #line directives DXC
// leaves in preprocessed text carry file names, which can contain the needle.
static bool r5_text_names_identifier(std::string_view text, std::string_view needle)
{
    auto hit = text.begin();
    for (;;)
    {
        hit = std::search(hit, text.end(), needle.begin(), needle.end(),
            [](char a, char b) { return char(::tolower(u8(a))) == b; });
        if (hit == text.end())
            return false;
        const size_t at = size_t(hit - text.begin());
        const size_t end = at + needle.size();
        const bool whole = (0 == at || !r5_is_identifier_char(text[at - 1])) &&
            (end == text.size() || !r5_is_identifier_char(text[end]));
        const size_t newline = text.rfind('\n', at);
        size_t first = (std::string_view::npos == newline) ? 0 : newline + 1;
        while (first < at && (' ' == text[first] || '\t' == text[first]))
            ++first;
        if (whole && '#' != text[first])
            return true;
        ++hit;
    }
}

// SV_ShadingRate exists from shader model 6.4 on, and DXC refuses it under the
// 5_0 profiles the engine names (which it compiles as 6_0). `prepared` has every
// include expanded and every inactive #if arm and comment removed, so finding
// the semantic there means the shader uses it. Returns the profile to compile
// with: `profile` itself, or its 6_4 form written into `storage`. The choice
// follows from the text alone, so the cache key, which hashes that text, still
// names one module.
static LPCSTR r5_profile_for_prepared(LPCSTR prepared, UINT preparedLen, LPCSTR profile, string16& storage)
{
    // Semantics are case-insensitive, so the needle is matched ignoring case.
    if (!r5_text_names_identifier(std::string_view(prepared, preparedLen), "sv_shadingrate") ||
        xr_strlen(profile) != 6 || profile[3] != '5')
        return profile;

    xr_strcpy(storage, profile);
    storage[3] = '6';
    storage[5] = '4';
    return storage;
}

// Builds the -T/-E/canonical/shift-binding argument set shared by every
// codegen compile: the raw Compile() below and CompilePrepared(). This is
// exactly the flag set r5_dxc_option_fingerprint promises the cache key, so
// Compile() and CompilePrepared() are kept from drifting apart by construction
// rather than by two hand-written copies staying in sync. Defines are NOT
// included here - callers append r5_build_defines() themselves, since
// CompilePrepared takes none.
static void r5_build_codegen_args(
    LPCSTR entryPoint, LPCSTR targetProfile, R5_VK_StageOrdinal stage,
    BOOL unknownImageFormatAccepted,
    xr_vector<LPCWSTR>& args, R5_WideArgPool& pool)
{
    auto makeArg = [&](LPCSTR prefix, LPCSTR value) {
        args.push_back(r5_pool_wide(pool, prefix, value));
    };
    makeArg("-T", targetProfile);
    makeArg("-E", entryPoint);
    // Pipeline creation names every stage "main"; a module whose HLSL entry
    // point has another name (a legacy main_vs_*/main_ps_*) is renamed so the
    // two agree. "main" shaders get no extra argument, so their output and
    // cache keys are untouched. VK_ShaderCache hashes the same condition.
    if (0 != strcmp(entryPoint, "main"))
        args.push_back(L"-fspv-entrypoint-name=main");
    for (LPCWSTR f : g_DxcCanonArgs) args.push_back(f);
    if (unknownImageFormatAccepted) args.push_back(g_DxcUnknownImageFormatArg);

    auto append_shift = [&](LPCWSTR flag, u32 binding)
    {
        pool.push_back(std::to_wstring(binding));
        args.push_back(flag);
        args.push_back(pool.back().c_str());
        args.push_back(R5_VK_SHIFT_SPACE);
    };

    R5_VK_ShiftBinding shifts[4];
    r5_vk_shift_bindings(stage, shifts);
    for (const auto& sb : shifts)
        append_shift(sb.flag, sb.value);
}

// ---------------------------------------------------------------------------
// Loads dxcompiler.dll, asking the executable's own directory FIRST by full
// path and only then letting Windows resolve the bare name through the process
// search order. Rationale: R5 cannot compile a single shader without this
// module - Initialize() runs before the SPIR-V cache is even consulted, so a
// warm cache does not rescue a missing DLL - and a bare-name load on a clean
// install resolves to nothing at all. The copy shipped beside the executable
// is the one the build validated against; the bare-name fallback is what keeps
// a machine whose only copy is a Vulkan SDK on PATH working.
//
// dxcompiler.dll alone is the dependency: -spirv (g_DxcCanonArgs) makes DXC
// emit a SPIR-V module as its object output, and no IDxcValidator is ever
// created, so the DXIL signing path that needs dxil.dll is never entered.
//
// outResolvedDir receives the directory the module actually came from, with a
// trailing separator, or an empty string when it cannot be determined - the
// log has to be able to say "PATH answered, not the shipped copy".
//
// Paths stay wide until the log line: an install directory outside the active
// code page would otherwise lose the by-full-path load (the ANSI path holds '?'
// for each such character) and fall back to the bare-name search.
static HMODULE r5_load_dxcompiler(string_path& outResolvedDir)
{
    outResolvedDir[0] = 0;

    // Truncates a full module path to its directory, separator kept. FALSE when
    // the path carries no separator, which no GetModuleFileName result does.
    auto keep_directory = [](wchar_t* path) -> BOOL
    {
        wchar_t* slash = wcsrchr(path, L'\\');
        if (!slash)
            return FALSE;
        *(slash + 1) = 0;
        return TRUE;
    };

    // The log wants UTF-8; an overflow leaves the directory unreported.
    auto publish_directory = [&](const wchar_t* dir)
    {
        if (0 == WideCharToMultiByte(CP_UTF8, 0, dir, -1, outResolvedDir, (int)sizeof(outResolvedDir), nullptr, nullptr))
            outResolvedDir[0] = 0;
    };

    wchar_t exeDir[MAX_PATH * 2];
    const DWORD exeLen = GetModuleFileNameW(nullptr, exeDir, (DWORD)std::size(exeDir));
    if (exeLen != 0 && exeLen < std::size(exeDir) && keep_directory(exeDir))
    {
        wchar_t candidate[MAX_PATH * 2 + 16];
        wcscpy_s(candidate, exeDir);
        wcscat_s(candidate, L"dxcompiler.dll");
        if (HMODULE beside = LoadLibraryW(candidate))
        {
            publish_directory(exeDir);
            return beside;
        }
    }

    HMODULE dxc = LoadLibraryW(L"dxcompiler.dll");
    if (dxc)
    {
        wchar_t loadedDir[MAX_PATH * 2];
        const DWORD loadedLen = GetModuleFileNameW(dxc, loadedDir, (DWORD)std::size(loadedDir));
        if (loadedLen != 0 && loadedLen < std::size(loadedDir) && keep_directory(loadedDir))
            publish_directory(loadedDir);
    }
    return dxc;
}

// ---------------------------------------------------------------------------
// The calling thread's cached pair. A pair belongs to the module lifetime
// (generation) it was created in; Initialize()/Destroy() bump the generation,
// so a stale entry here is recognised and replaced, never dereferenced.
namespace
{
    struct R5_DxcSlot
    {
        LONG generation;
        R5_DxcInstance* instance;
    };
    thread_local R5_DxcSlot s_dxcSlot = {0, nullptr};
}

R5_DxcInstance* CShaderCompilerVK::ThreadInstance()
{
    // Acquire m_loaded before reading m_generation: Initialize() stores the
    // generation before its release store to m_loaded.
    if (!m_loaded.load(std::memory_order_acquire))
        return nullptr;
    const LONG generation = m_generation.load(std::memory_order_relaxed);
    if (s_dxcSlot.instance && s_dxcSlot.generation == generation)
        return s_dxcSlot.instance;

    // The DxcCreateInstance calls run outside the registry lock - they are the
    // slow part and only this thread needs the result. m_createInstance is
    // settled before m_loaded was published (observed just above).
    IDxcCompiler3* compiler = nullptr;
    IDxcUtils* utils = nullptr;
    HRESULT hr = m_createInstance(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), (LPVOID*)&compiler);
    if (SUCCEEDED(hr) && compiler)
        hr = m_createInstance(CLSID_DxcUtils, __uuidof(IDxcUtils), (LPVOID*)&utils);
    if (FAILED(hr) || !compiler || !utils)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            "VK: could not create a DXC instance for this thread (0x%08X)", hr);
        if (utils) utils->Release();
        if (compiler) compiler->Release();
        return nullptr;
    }

    R5_DxcInstance* inst = new R5_DxcInstance();
    inst->compiler = compiler;
    inst->utils = utils;
    {
        xrCriticalSectionGuard guard(m_instanceGuard);
        // Destroy() (or a Destroy/Initialize cycle) slipped in between: this
        // pair belongs to a module that is already gone, so it must not
        // outlive it - release now rather than register it.
        if (!m_loaded.load(std::memory_order_acquire) || generation != m_generation.load(std::memory_order_relaxed))
        {
            utils->Release();
            compiler->Release();
            delete inst;
            return nullptr;
        }
        m_instances.push_back(inst);
    }
    s_dxcSlot.generation = generation;
    s_dxcSlot.instance = inst;
    return inst;
}

BOOL CShaderCompilerVK::Initialize()
{
    // Serialised, then re-checked: workers that all find the compiler not yet
    // loaded queue here and the later ones return at once.
    xrCriticalSectionGuard guard(m_instanceGuard);
    if (IsLoaded()) return TRUE;
    string_path dxcDir;
    // A module already found unable to generate SPIR-V stays that way for the
    // life of the process, and every shader would otherwise reload and re-probe
    // it: answer at once without repeating the log.
    if (m_unusableDxc.load(std::memory_order_acquire)) return FALSE;
    HMODULE dxc = r5_load_dxcompiler(dxcDir);
    if (!dxc) { RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: dxcompiler.dll not found - neither beside the executable nor on the process DLL search path"); return FALSE; }
    auto DxcCreateInstance = (DxcCreateInstanceProc)GetProcAddress(dxc, "DxcCreateInstance");
    if (!DxcCreateInstance) { RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DxcCreateInstance not exported"); FreeLibrary(dxc); return FALSE; }

    IDxcCompiler3* compiler = nullptr; IDxcUtils* utils = nullptr;
    HRESULT hr = DxcCreateInstance(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), (LPVOID*)&compiler);
    if (FAILED(hr) || !compiler) { RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: IDxcCompiler3 failed (0x%08X)", hr); FreeLibrary(dxc); return FALSE; }
    hr = DxcCreateInstance(CLSID_DxcUtils, __uuidof(IDxcUtils), (LPVOID*)&utils);
    if (FAILED(hr) || !utils) { RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: IDxcUtils failed (0x%08X)", hr); compiler->Release(); FreeLibrary(dxc); return FALSE; }

    // MainAndDedicated, not DedicatedOnly: DedicatedOnly records print only
    // under -dxdebug, and the one configuration this line has to answer for
    // is a default run where a stale dxcompiler.dll elsewhere on PATH
    // answered instead of the copy shipped beside the executable.
    RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated, "VK DXC: dxcompiler.dll loaded from %s", dxcDir[0] ? dxcDir : "n/a");

    // Settled before the compiler is published, so the first Compile already
    // has the answer and no shader is built on a different argument set than
    // its neighbours.
    BOOL unknownImageFormat = FALSE;
    xr_string probeFailure;
    if (!r5_dxc_probe_capabilities(compiler, utils, dxcDir, unknownImageFormat, probeFailure))
    {
        m_initFailure = probeFailure;
        m_unusableDxc.store(true, std::memory_order_release);
        utils->Release();
        compiler->Release();
        FreeLibrary(dxc);
        return FALSE;
    }
    ::InterlockedExchange(&m_unknownImageFormat, unknownImageFormat ? 1 : 0);

    // Cache-key identity, settled the same way and for the same reason: no
    // Compile/ComputeKey pair may observe a half-decided answer. See
    // r5_dxc_file_identity/r5_dxc_option_fingerprint above.
    u32 hashedBytes = 0;
    const u32 identity = r5_dxc_file_identity(dxc, hashedBytes);
    const u32 fingerprint = r5_dxc_option_fingerprint(m_unknownImageFormat != 0);
    ::InterlockedExchange(&m_compilerIdentity, (LONG)identity);
    ::InterlockedExchange(&m_optionFingerprint, (LONG)fingerprint);
    if (identity)
        RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
            "VK DXC: compiler identity %08X (%u bytes hashed), option fingerprint %08X - folded into the shader cache key",
            identity, hashedBytes, fingerprint);
    else
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
            "VK DXC: could not hash dxcompiler.dll for a cache-key identity - the on-disk shader cache is disabled this session");

    m_dxcModule = dxc;
    m_createInstance = DxcCreateInstance;

    // The probe pair becomes the initialising thread's own: it is already
    // exclusive to this thread, so nothing is thrown away.
    R5_DxcInstance* inst = new R5_DxcInstance();
    inst->compiler = compiler;
    inst->utils = utils;
    m_instances.push_back(inst);
    const LONG generation = m_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    s_dxcSlot.generation = generation;
    s_dxcSlot.instance = inst;

    // Last: every field above is visible to a thread that observes this.
    m_loaded.store(true, std::memory_order_release);
    return TRUE;
}

void CShaderCompilerVK::Destroy()
{
    // Before the identity below is zeroed: the manifest is written under it.
    VK_ShaderCache::Shutdown();

    // Waits for every in-flight Compile/Prepare/CompilePrepared (they hold the
    // lock shared) and keeps new ones out: they re-check IsLoaded() under it.
    std::unique_lock<std::shared_mutex> moduleLock(m_moduleLock);
    xrCriticalSectionGuard guard(m_instanceGuard);
    m_loaded.store(false, std::memory_order_release);
    m_generation.fetch_add(1, std::memory_order_acq_rel); // every thread's cached pair is now stale

    // Every COM object goes before the module that implements it: releasing
    // one after FreeLibrary would call into unmapped code. All pairs are
    // reached through the registry, so no thread's pair is missed - callers
    // join their workers before Destroy, so none is in use.
    for (R5_DxcInstance* inst : m_instances)
    {
        if (inst->utils) inst->utils->Release();
        if (inst->compiler) inst->compiler->Release();
        delete inst;
    }
    m_instances.clear();
    m_createInstance = nullptr;
    if (m_dxcModule) { FreeLibrary(m_dxcModule); m_dxcModule = nullptr; }
    // The answer belongs to the module that was just unloaded: a later
    // Initialize may find a different dxcompiler.dll and must probe again.
    ::InterlockedExchange(&m_unknownImageFormat, 0);
    ::InterlockedExchange(&m_compilerIdentity, 0);
    ::InterlockedExchange(&m_optionFingerprint, 0);
    m_unusableDxc.store(false, std::memory_order_release);
    m_initFailure.clear();
}

xr_string CShaderCompilerVK::InitFailureMessage()
{
    xrCriticalSectionGuard guard(m_instanceGuard);
    return m_initFailure;
}

// ---------------------------------------------------------------------------
// Hands DXC's SPIR-V object to the caller as an xr_malloc'd buffer, adding
// Position invariance where the module needs it (r5_spirv_invariant_position).
// It runs here, on the bytes Compile()/CompilePrepared() return, so the module
// the on-disk cache stores already carries it and a cache hit needs no second
// pass; the pass's build stamp is part of OptionFingerprint() for that reason.
static void r5_publish_spirv(IDxcBlob* blob, void** ppOutData, u32* pOutSize)
{
    const void* src = blob->GetBufferPointer();
    const size_t bytes = blob->GetBufferSize();
    xr_vector<u32> patched;
    if (0 == (bytes & 3) && r5_spirv_invariant_position((const u32*)src, bytes / sizeof(u32), patched))
    {
        *pOutSize = (u32)(patched.size() * sizeof(u32));
        *ppOutData = xr_malloc(*pOutSize);
        CopyMemory(*ppOutData, patched.data(), *pOutSize);
        return;
    }
    *pOutSize = (u32)bytes;
    *ppOutData = xr_malloc(*pOutSize);
    CopyMemory(*ppOutData, src, *pOutSize);
}

// ---------------------------------------------------------------------------
HRESULT CShaderCompilerVK::Compile(
    LPCSTR shaderName,
    LPCSTR source, UINT sourceLen, LPCSTR entryPoint, LPCSTR targetProfile,
    const xr_vector<std::pair<shared_str, shared_str>>& defines,
    void** ppOutData, u32* pOutSize, xr_string* pOutErrors)
{
    std::shared_lock<std::shared_mutex> moduleLock(m_moduleLock);
    R5_DxcInstance* dxc = IsLoaded() ? ThreadInstance() : nullptr;
    if (!dxc) return E_FAIL;

    R5_VK_StageOrdinal stage;
    if (!r5_vk_stage_from_profile(targetProfile, stage))
    {
        if (pOutErrors)
            *pOutErrors = "Unsupported Vulkan shader target profile";
        return E_INVALIDARG;
    }

    if (ppOutData) *ppOutData = nullptr;
    if (pOutSize) *pOutSize = 0;

    if (r5_source_is_blank(source, sourceLen))
    {
        r5_report_blank_source(shaderName, targetProfile, pOutErrors);
        return R5_E_BLANK_SHADER;
    }

    xr_string shimmedSource;
    CShaderShimVK::Apply(shaderName, source, sourceLen, true, shimmedSource);
    r5_disasm_dump(shaderName, targetProfile, ".hlsl", shimmedSource.c_str(), shimmedSource.size(),
        shimmedSource.c_str(), shimmedSource.size());

    // Refused before a single argument is built: on a DXC without
    // g_DxcUnknownImageFormatArg the only alternative is a module whose storage
    // image carries a format DXC guessed from the element type, which no
    // descriptor write can be trusted against.
    if (!UnknownImageFormatAccepted())
    {
        xr_string declaredType;
        if (r5_hlsl_unformatted_storage_decl(shimmedSource.c_str(), shimmedSource.size(), declaredType))
        {
            r5_note_hard_failure("VK DXC: unformatted storage image needs DXC 1.9");
            if (pOutErrors)
            {
                *pOutErrors = "declares ";
                *pOutErrors += declaredType;
                *pOutErrors += " with no [[vk::image_format]], and this dxcompiler.dll does not accept "
                               "-fspv-use-unknown-image-format (DXC 1.9 and newer) - refused rather than "
                               "compiled against a guessed format";
            }
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        }
    }

    R5_WideArgPool pool;
    xr_vector<LPCWSTR> args; args.reserve(128);
    r5_build_codegen_args(entryPoint, targetProfile, stage, UnknownImageFormatAccepted(), args, pool);
    r5_build_defines(defines, args, pool);

    IDxcBlobEncoding* pSourceBlob = nullptr;
    HRESULT hr = dxc->utils->CreateBlob(shimmedSource.c_str(), (UINT32)shimmedSource.size(), DXC_CP_UTF8, &pSourceBlob);
    if (FAILED(hr)) return hr;

    CIncludeHandlerVK* pInclude = new CIncludeHandlerVK(dxc->utils, UnknownImageFormatAccepted() ? FALSE : TRUE);

    DxcBuffer srcBuf; srcBuf.Ptr = pSourceBlob->GetBufferPointer(); srcBuf.Size = pSourceBlob->GetBufferSize(); srcBuf.Encoding = DXC_CP_UTF8;

    IDxcResult* pResult = nullptr;
    hr = dxc->compiler->Compile(&srcBuf, args.data(), (UINT32)args.size(), pInclude, __uuidof(IDxcResult), (LPVOID*)&pResult);
    pSourceBlob->Release(); pInclude->Release();

    // no result object = no status and no bytecode. Reporting S_OK here would
    // hand the caller a null buffer with a success code.
    if (!pResult)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC returned no result for %s (0x%08X)", shaderName, hr);
        return FAILED(hr) ? hr : E_FAIL;
    }

    // GetStatus's own HRESULT and the Compile() call's HRESULT are both
    // asked, as in Prepare()/CompilePrepared(): a result object whose status
    // query failed must not read as success from an optimistic default.
    HRESULT compileStatus = E_FAIL;
    const HRESULT statusHr = pResult->GetStatus(&compileStatus);
    if (FAILED(statusHr) || (FAILED(hr) && SUCCEEDED(compileStatus)))
        compileStatus = FAILED(hr) ? hr : E_FAIL;

    IDxcBlobUtf8* pErrors = nullptr;
    pResult->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), (LPVOID*)&pErrors, nullptr);
    if (pErrors && pErrors->GetStringLength() > 0 && pOutErrors)
        pOutErrors->assign(pErrors->GetStringPointer(), pErrors->GetStringLength());
    if (pErrors) pErrors->Release();
    if (SUCCEEDED(compileStatus) && ppOutData && pOutSize)
    {
        IDxcBlob* pSpirv = nullptr;
        const HRESULT outHr = pResult->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), (LPVOID*)&pSpirv, nullptr);
        if (SUCCEEDED(outHr) && pSpirv && pSpirv->GetBufferSize() > 0)
        {
            r5_publish_spirv(pSpirv, ppOutData, pOutSize);
            r5_disasm_dump(shaderName, targetProfile, ".spv", shimmedSource.c_str(), shimmedSource.size(),
                *ppOutData, *pOutSize);
        }
        else
        {
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC reported success but produced no object for %s", shaderName);
            compileStatus = FAILED(outHr) ? outHr : E_FAIL;
        }
        if (pSpirv) pSpirv->Release();
    }
    pResult->Release();

    return compileStatus;
}

// ---------------------------------------------------------------------------
// Shims the top-level source once (topLevel=true, same call as Compile()
// above), then asks DXC to preprocess it with "-P": the real include handler
// resolves every #include and the caller's defines are applied, exactly as a
// full compile would see them, but codegen never runs. The retained UTF-8
// text DXC hands back (DXC_OUT_HLSL) is the full flattened compile input -
// every include inlined, every #if branch the defines choose baked in, DXC's
// own #line bookkeeping intact for downstream diagnostics - and is exactly
// what VK_ShaderCache::ComputeKey hashes and CompilePrepared() below compiles.
//
// No -Fi/output filename: DXC_OUT_HLSL is retrieved from the in-memory
// IDxcResult, the same way DXC_OUT_OBJECT already is in Compile() - no
// temporary file, no round trip through disk.
HRESULT CShaderCompilerVK::Prepare(
    LPCSTR shaderName,
    LPCSTR source, UINT sourceLen, LPCSTR entryPoint, LPCSTR targetProfile,
    const xr_vector<std::pair<shared_str, shared_str>>& defines,
    xr_string& outPrepared, xr_string* pOutErrors, VK_IncludeClosure* pOutIncludes)
{
    outPrepared.clear();
    if (pOutIncludes) pOutIncludes->clear();
    std::shared_lock<std::shared_mutex> moduleLock(m_moduleLock);
    R5_DxcInstance* dxc = IsLoaded() ? ThreadInstance() : nullptr;
    if (!dxc) return E_FAIL;

    R5_VK_StageOrdinal stage;
    if (!r5_vk_stage_from_profile(targetProfile, stage))
    {
        if (pOutErrors)
            *pOutErrors = "Unsupported Vulkan shader target profile";
        return E_INVALIDARG;
    }

    if (r5_source_is_blank(source, sourceLen))
    {
        r5_report_blank_source(shaderName, targetProfile, pOutErrors);
        return R5_E_BLANK_SHADER;
    }

    xr_string shimmedSource;
    CShaderShimVK::Apply(shaderName, source, sourceLen, true, shimmedSource);

    // Same refusal as Compile(), asked against the same shimmed top-level
    // text and at the same point in the pipeline - before DXC ever sees it,
    // so a define-excluded branch still counts (see
    // r5_hlsl_unformatted_storage_decl). Every #include this source pulls in
    // is checked too, inside the -P call below: CIncludeHandlerVK::LoadSource
    // runs its own copy of this same refusal on each included file's shimmed
    // content, so the two checks together cover the whole closure exactly as
    // they would for a real Compile().
    if (!UnknownImageFormatAccepted())
    {
        xr_string declaredType;
        if (r5_hlsl_unformatted_storage_decl(shimmedSource.c_str(), shimmedSource.size(), declaredType))
        {
            r5_note_hard_failure("VK DXC: unformatted storage image needs DXC 1.9");
            if (pOutErrors)
            {
                *pOutErrors = "declares ";
                *pOutErrors += declaredType;
                *pOutErrors += " with no [[vk::image_format]], and this dxcompiler.dll does not accept "
                               "-fspv-use-unknown-image-format (DXC 1.9 and newer) - refused rather than "
                               "compiled against a guessed format";
            }
            return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
        }
    }

    R5_WideArgPool pool;
    xr_vector<LPCWSTR> args; args.reserve(64);
    // Keep preprocessing and codegen options aligned. Apply caller defines
    // only here; replaying them over the retained text would undo #undef.
    r5_build_codegen_args(entryPoint, targetProfile, stage, UnknownImageFormatAccepted(), args, pool);
    r5_build_defines(defines, args, pool);
    args.push_back(L"-P");

    IDxcBlobEncoding* pSourceBlob = nullptr;
    HRESULT hr = dxc->utils->CreateBlob(shimmedSource.c_str(), (UINT32)shimmedSource.size(), DXC_CP_UTF8, &pSourceBlob);
    if (FAILED(hr)) return hr;

    CIncludeHandlerVK* pInclude = new CIncludeHandlerVK(dxc->utils, UnknownImageFormatAccepted() ? FALSE : TRUE, pOutIncludes);

    DxcBuffer srcBuf; srcBuf.Ptr = pSourceBlob->GetBufferPointer(); srcBuf.Size = pSourceBlob->GetBufferSize(); srcBuf.Encoding = DXC_CP_UTF8;

    IDxcResult* pResult = nullptr;
    hr = dxc->compiler->Compile(&srcBuf, args.data(), (UINT32)args.size(), pInclude, __uuidof(IDxcResult), (LPVOID*)&pResult);
    pSourceBlob->Release(); pInclude->Release();

    // no result object = no status and no preprocessed text. Reporting S_OK
    // here would hand the caller an empty "prepared" blob with a success code.
    if (!pResult)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC preprocessing returned no result for %s (0x%08X)", shaderName, hr);
        return FAILED(hr) ? hr : E_FAIL;
    }

    // GetStatus's own HRESULT and the Compile() call's HRESULT are both
    // asked: a Compile() call that failed but still produced a result
    // object, or a GetStatus() call that fails to report one, must not read
    // as success by leaving an optimistic default sitting untouched.
    HRESULT status = E_FAIL;
    const HRESULT statusHr = pResult->GetStatus(&status);
    if (FAILED(statusHr) || (FAILED(hr) && SUCCEEDED(status)))
        status = FAILED(hr) ? hr : E_FAIL;

    IDxcBlobUtf8* pErrors = nullptr;
    pResult->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), (LPVOID*)&pErrors, nullptr);
    if (pErrors && pErrors->GetStringLength() > 0 && pOutErrors)
        pOutErrors->assign(pErrors->GetStringPointer(), pErrors->GetStringLength());
    if (pErrors) pErrors->Release();

    if (SUCCEEDED(status))
    {
        IDxcBlobUtf8* pHlsl = nullptr;
        const HRESULT outHr = pResult->GetOutput(DXC_OUT_HLSL, __uuidof(IDxcBlobUtf8), (LPVOID*)&pHlsl, nullptr);
        // A successful preprocess with no text is refused, not accepted with
        // an empty prepared blob: CompilePrepared would silently compile
        // nothing, and the cache would store the miss under a real key.
        if (SUCCEEDED(outHr) && pHlsl && pHlsl->GetStringLength() > 0)
        {
            outPrepared.assign(pHlsl->GetStringPointer(), pHlsl->GetStringLength());
            r5_disasm_dump(shaderName, targetProfile, ".hlsl", outPrepared.c_str(), outPrepared.size(),
                outPrepared.c_str(), outPrepared.size());
        }
        else
        {
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC reported success but produced no preprocessed output for %s", shaderName);
            status = FAILED(outHr) ? outHr : E_FAIL;
        }
        if (pHlsl) pHlsl->Release();
    }

    pResult->Release();
    return status;
}

// ---------------------------------------------------------------------------
// Codegen only, over preparedSource exactly as Prepare() returned it: no
// shim, no include handler, no -D arguments. Prepare() already resolved every
// #include and expanded every caller define into this text - replaying the
// same -D definitions against already-expanded text breaks on any name the
// preprocessor already substituted - and CShaderShimVK::Apply's rewrites
// already ran once, over the unflattened source, before Prepare() asked DXC
// to preprocess it. Codegen args come from r5_build_codegen_args(), the same
// helper Compile() uses, so the emitted SPIR-V is byte-identical to what
// Compile() would have produced from the same unprepared source and defines
// - only the input has already been flattened.
HRESULT CShaderCompilerVK::CompilePrepared(
    LPCSTR shaderName,
    LPCSTR preparedSource, UINT preparedLen, LPCSTR entryPoint, LPCSTR targetProfile,
    void** ppOutData, u32* pOutSize, xr_string* pOutErrors)
{
    std::shared_lock<std::shared_mutex> moduleLock(m_moduleLock);
    R5_DxcInstance* dxc = IsLoaded() ? ThreadInstance() : nullptr;
    if (!dxc) return E_FAIL;

    R5_VK_StageOrdinal stage;
    if (!r5_vk_stage_from_profile(targetProfile, stage))
    {
        if (pOutErrors)
            *pOutErrors = "Unsupported Vulkan shader target profile";
        return E_INVALIDARG;
    }

    if (ppOutData) *ppOutData = nullptr;
    if (pOutSize) *pOutSize = 0;

    string16 raisedProfile;
    R5_WideArgPool pool;
    xr_vector<LPCWSTR> args; args.reserve(64);
    r5_build_codegen_args(entryPoint, r5_profile_for_prepared(preparedSource, preparedLen, targetProfile, raisedProfile),
        stage, UnknownImageFormatAccepted(), args, pool);

    IDxcBlobEncoding* pSourceBlob = nullptr;
    HRESULT hr = dxc->utils->CreateBlob(preparedSource, preparedLen, DXC_CP_UTF8, &pSourceBlob);
    if (FAILED(hr)) return hr;

    DxcBuffer srcBuf; srcBuf.Ptr = pSourceBlob->GetBufferPointer(); srcBuf.Size = pSourceBlob->GetBufferSize(); srcBuf.Encoding = DXC_CP_UTF8;

    // No include handler: preparedSource carries no #include left to resolve
    // - Prepare() already flattened every one of them into this text.
    IDxcResult* pResult = nullptr;
    hr = dxc->compiler->Compile(&srcBuf, args.data(), (UINT32)args.size(), nullptr, __uuidof(IDxcResult), (LPVOID*)&pResult);
    pSourceBlob->Release();

    // no result object = no status and no bytecode. Reporting S_OK here would
    // hand the caller a null buffer with a success code.
    if (!pResult)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC returned no result for %s (0x%08X)", shaderName, hr);
        return FAILED(hr) ? hr : E_FAIL;
    }

    // GetStatus's own HRESULT and the Compile() call's HRESULT are both
    // asked: a Compile() call that failed but still produced a result
    // object, or a GetStatus() call that fails to report one, must not read
    // as success by leaving an optimistic default sitting untouched.
    HRESULT compileStatus = E_FAIL;
    const HRESULT statusHr = pResult->GetStatus(&compileStatus);
    if (FAILED(statusHr) || (FAILED(hr) && SUCCEEDED(compileStatus)))
        compileStatus = FAILED(hr) ? hr : E_FAIL;

    IDxcBlobUtf8* pErrors = nullptr;
    pResult->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), (LPVOID*)&pErrors, nullptr);
    if (pErrors && pErrors->GetStringLength() > 0 && pOutErrors)
        pOutErrors->assign(pErrors->GetStringPointer(), pErrors->GetStringLength());
    if (pErrors) pErrors->Release();
    if (SUCCEEDED(compileStatus) && ppOutData && pOutSize)
    {
        IDxcBlob* pSpirv = nullptr;
        const HRESULT outHr = pResult->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), (LPVOID*)&pSpirv, nullptr);
        if (SUCCEEDED(outHr) && pSpirv && pSpirv->GetBufferSize() > 0)
        {
            r5_publish_spirv(pSpirv, ppOutData, pOutSize);
            r5_disasm_dump(shaderName, targetProfile, ".spv", preparedSource, preparedLen,
                *ppOutData, *pOutSize);
        }
        else
        {
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC reported success but produced no object for %s", shaderName);
            compileStatus = FAILED(outHr) ? outHr : E_FAIL;
        }
        if (pSpirv) pSpirv->Release();
    }
    pResult->Release();

    return compileStatus;
}
