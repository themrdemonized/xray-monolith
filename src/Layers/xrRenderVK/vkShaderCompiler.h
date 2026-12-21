// vkShaderCompiler.h : in-process DXC shader compiler for R5. Wraps IDxcCompiler3, IDxcUtils and the X-Ray VFS include handler.
// dxcompiler.dll is loaded dynamically (no import lib).

#pragma once

#include <Windows.h>
#include <atomic>
#include <shared_mutex>
#include <dxc/dxcapi.h>
#include "vkShaderCache.h" // VK_IncludeClosure

// dxcompiler.lib is not linked; function pointers are fetched at runtime.
typedef HRESULT(__stdcall *DxcCreateInstanceProc)(REFCLSID, REFIID, LPVOID*);

// Returned by CShaderCompilerVK::Compile()/Prepare() for a source that is empty or only whitespace (a mod can ship a 0-byte
// stage file, e.g. effects_sun_flare.ps). DXC is never invoked and no SPIR-V exists, so the caller's answer is "no shader":
// leave the shader object's module null, as for a shader named "null", and report success to the resource manager. It is a
// failure code on purpose: a caller that does not know it takes its ordinary compile-error path instead of compiling nothing.
static const HRESULT R5_E_BLANK_SHADER = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x5501);

// Failures that say nothing about the shader's source: the compiler could not be used, not "this source does not compile".
// Returned by Compile()/Prepare()/CompilePrepared() so a caller can tell them from a real compile error.
//   R5_E_NO_COMPILER:   no DXC pair for this thread (creation failed) or the compiler was torn down under the call
//   R5_E_DXC_NO_RESULT: DXC returned no result object at all
//   R5_E_INCLUDE_IO:    an include resolved to a file that could not be read
static const HRESULT R5_E_NO_COMPILER = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x5502);
static const HRESULT R5_E_DXC_NO_RESULT = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x5503);
static const HRESULT R5_E_INCLUDE_IO = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x5504);

// TRUE when `hr` is such a failure and a retry (another run, another DXC) can succeed on the same source: the codes above, an
// allocation failure, and ERROR_NOT_SUPPORTED, the refusal of an unformatted storage image by a dxcompiler.dll older than 1.9
// (a property of the installed DXC, not of the shader). Everything else (DXC diagnostics, an empty source, an unsupported
// profile) is the source's own fault.
static inline bool R5_IsEnvironmentalFailure(HRESULT hr)
{
    return hr == R5_E_NO_COMPILER || hr == R5_E_DXC_NO_RESULT || hr == R5_E_INCLUDE_IO || hr == E_OUTOFMEMORY ||
           hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

// TRUE for the one environmental failure that is a refusal of this shader by a healthy compiler (ERROR_NOT_SUPPORTED:
// unformatted storage image on a DXC older than 1.9). Every other shader compiles, so a run of these says nothing about the
// compiler being unusable and must not end a recipe pass.
static inline bool R5_IsUnsupportedByCompiler(HRESULT hr)
{
    return hr == HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
}

// ---------------------------------------------------------------------------
// CIncludeHandlerVK: routes DXC include requests through the X-Ray VFS. Heap-allocated with full COM ref-counting (delete
// this on last Release). Searches r3/, then the literal include path in $game_shaders$.
// ---------------------------------------------------------------------------
class CIncludeHandlerVK : public IDxcIncludeHandler
{
    LONG m_refCount = 1;
    IDxcUtils* m_pUtils = nullptr;
    // TRUE when the loaded dxcompiler.dll cannot be asked for Unknown image formats. A shared header that declares an unannotated
    // storage image is then refused, because the alternative is a module built against a format DXC invented from the element type.
    BOOL m_refuseUnformattedStorage = FALSE;
    // When set, every include LoadSource resolves is recorded here (path + raw file hash) for the manifest. Owned by the one
    // Prepare() call that made this handler, never shared: no locking.
    VK_IncludeClosure* m_closure = nullptr;
    // The first include failure that was not the source's fault (R5_IsEnvironmentalFailure). DXC turns a failed LoadSource into
    // plain diagnostic text, so the code is kept here for the owning Compile()/Prepare() to report.
    HRESULT m_environmentalFailure = S_OK;

public:
    CIncludeHandlerVK(IDxcUtils* pUtils, BOOL refuseUnformattedStorage, VK_IncludeClosure* closure = nullptr)
        : m_pUtils(pUtils), m_refuseUnformattedStorage(refuseUnformattedStorage), m_closure(closure) {}

    HRESULT EnvironmentalFailure() const { return m_environmentalFailure; }

    HRESULT STDMETHODCALLTYPE LoadSource(
        LPCWSTR pFilename,
        IDxcBlob** ppIncludeSource) override;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
};

// One DXC compiler + utils pair. IDxcCompiler3 and IDxcUtils are not safe to call from two threads at once on a single
// instance, so each compiling thread owns its own pair (CShaderCompilerVK::ThreadInstance).
struct R5_DxcInstance
{
    IDxcCompiler3* compiler = nullptr;
    IDxcUtils* utils = nullptr;
};

// ---------------------------------------------------------------------------
// CShaderCompilerVK: wraps dxcompiler.dll loading, define construction and the DXC Compile() call. One instance per process,
// created during device bring-up, destroyed at shutdown.
//
// Threading: Compile/Prepare/CompilePrepared may be called from any number of threads at once. Each calling thread lazily gets
// its own R5_DxcInstance (DxcCreateInstance on first use); the pairs are registered under a mutex and all released by
// Destroy() before FreeLibrary. Initialize() is idempotent and serialised, so racing first calls do not double-initialize.
// Everything the compile paths read besides the per-thread pair (the module handle, the DxcCreateInstance pointer, the three
// latches below) is written once by Initialize() before the loaded flag is published with release semantics and is read-only
// afterwards. Destroy() must only run with no compile in flight (the callers join their workers first); a thread's cached
// pair is generation-stamped, so a pair released by Destroy is never reused by a later Initialize.
//
// Three entry points:
//   Compile()         - shim, include and codegen in one call. The only path for the three uncached callers (two
//                       output_grade, one rendertarget); every cached caller uses the pair below.
//   Prepare()         - shims the top-level source once and asks DXC to preprocess it (the real include handler resolves
//                       every #include, caller defines are applied once), returning the full retained UTF-8 flattened text.
//                       VK_ShaderCache::ComputeKey hashes exactly this text, so a mod's shared header or a define change is
//                       visible to the cache key without a second, source-side CRC walk.
//   CompilePrepared() - codegen only, over bytes Prepare() already flattened. No shim, no include handler, no -D arguments:
//                       DXC already resolved every #include and expanded every define into the text, and replaying a caller
//                       define against already-expanded text breaks on any name the preprocessor already substituted. Uses
//                       the same canonical codegen/stage flags as Compile(), so the SPIR-V is byte-identical to what
//                       Compile() would produce from the same unprepared source.
//
// Compile()/CompilePrepared() return raw SPIR-V bytecode (caller frees ppOutData with xr_free) and error text as an
// xr_string. No D3D types in the API surface.
//
// -fspv-use-unknown-image-format is a DXC 1.9 argument, and DXC fails the whole compile on an argument it does not know.
// Initialize therefore settles it once, by compiling a probe kernel with and without the flag, and every Compile obeys that
// answer: with the flag when accepted, without it otherwise. An install on older DXC keeps every ordinary shader (the flag
// changes bytecode only for a storage image the source leaves unannotated) and Compile refuses exactly those shaders instead
// of building them against a format DXC invented.
//
// CompilerIdentity()/OptionFingerprint() answer the SPIR-V cache key's other two questions: which dxcompiler.dll produced this
// bytecode, and which fixed DXC argument set (canonical flags, binding-shift table) this build compiles with. Both are
// settled once at Initialize(), like the flag above, and are read-only once published.
// ---------------------------------------------------------------------------
class CShaderCompilerVK
{
    HMODULE m_dxcModule = nullptr;
    DxcCreateInstanceProc m_createInstance = nullptr;

    // Published (release) by Initialize() once everything above and below is settled; cleared by Destroy(). Every compile path
    // checks it first.
    std::atomic<bool> m_loaded{false};

    // Bumped by Initialize() and Destroy(): stamps each thread's cached R5_DxcInstance so one from a previous module lifetime is
    // never reused. Stored (seq_cst RMW) before the release store to m_loaded; readers acquire m_loaded first.
    std::atomic<LONG> m_generation{0};

    // Every R5_DxcInstance ever handed to a thread, owned here. Guarded by m_instanceGuard together with Initialize()/Destroy().
    xrCriticalSection m_instanceGuard;
    xr_vector<R5_DxcInstance*> m_instances;

    // Module lifetime lock. Compile/Prepare/CompilePrepared hold it shared for their whole body, so the thread's DXC pair, the
    // function pointer and the post-race cleanup in ThreadInstance() all run while dxcompiler.dll is mapped; Destroy() takes it
    // unique before releasing any COM object or calling FreeLibrary, so it waits for in-flight compiles instead of unmapping
    // code under them. Initialize() does not take it (it only runs while nothing is loaded, serialised by m_instanceGuard), and
    // no path that holds it shared calls Initialize() or Destroy().
    // Lock order: m_moduleLock, then m_instanceGuard.
    std::shared_mutex m_moduleLock;

    // 1 when the flag is accepted. Written by Initialize before m_loaded is published, so no Compile observes an undecided latch
    // and emits bytecode the next one would not; read-only afterwards.
    volatile LONG m_unknownImageFormat = 0;

    // dxcompiler.dll's own byte identity (r5_dxc_file_identity) and this build's fixed DXC argument set
    // (r5_dxc_option_fingerprint), both written by Initialize before m_loaded is published and read-only afterwards, like
    // m_unknownImageFormat.
    volatile LONG m_compilerIdentity = 0;
    volatile LONG m_optionFingerprint = 0;

    // Set by Initialize() when the resolved dxcompiler.dll cannot generate SPIR-V at all (see InitFailureMessage); further
    // Initialize() calls fail at once instead of reloading and re-probing the same module per shader. Cleared by Destroy(), the
    // only point a different DLL could be picked up. m_initFailure is guarded by m_instanceGuard.
    std::atomic<bool> m_unusableDxc{false};
    xr_string m_initFailure;

    // The settled answer, as Compile and the include handler ask it.
    BOOL UnknownImageFormatAccepted() const { return 0 != m_unknownImageFormat; }

    // The calling thread's own compiler/utils pair, created on first use. nullptr when the module is not loaded or the pair
    // cannot be created.
    R5_DxcInstance* ThreadInstance();

public:
    // FALSE when dxcompiler.dll is missing, lacks DxcCreateInstance, or cannot compile SPIR-V (a DXC without SPIR-V code
    // generation shadowing the Vulkan SDK's copy). The reason is logged; the last SPIR-V-capability failure is also kept for
    // InitFailureMessage().
    BOOL Initialize();
    void Destroy();

    // The user-facing text of an Initialize() failure caused by an unusable (SPIR-V-less) dxcompiler.dll, empty when none has
    // been recorded. For a device-creation caller that has to say why the renderer cannot start.
    xr_string InitFailureMessage();

    HRESULT Compile(
        LPCSTR shaderName,
        LPCSTR source,
        UINT sourceLen,
        LPCSTR entryPoint,
        LPCSTR targetProfile,
        const xr_vector<std::pair<shared_str, shared_str>>& defines,
        void** ppOutData,
        u32* pOutSize,
        xr_string* pOutErrors);

    // Shims and preprocesses once, returning the full retained UTF-8 text CompilePrepared() compiles and
    // VK_ShaderCache::ComputeKey hashes. pOutErrors receives DXC's preprocessing diagnostics on success (warnings) or failure.
    // pOutIncludes, when given, is cleared and receives every #include the preprocess resolved (see
    // VK_ShaderCache::LookupPrepared/RecordPrepared).
    HRESULT Prepare(
        LPCSTR shaderName,
        LPCSTR source,
        UINT sourceLen,
        LPCSTR entryPoint,
        LPCSTR targetProfile,
        const xr_vector<std::pair<shared_str, shared_str>>& defines,
        xr_string& outPrepared,
        xr_string* pOutErrors,
        VK_IncludeClosure* pOutIncludes = nullptr);

    // Codegen only, over preparedSource exactly as Prepare() returned it: no shim, no include resolution, no defines.
    HRESULT CompilePrepared(
        LPCSTR shaderName,
        LPCSTR preparedSource,
        UINT preparedLen,
        LPCSTR entryPoint,
        LPCSTR targetProfile,
        void** ppOutData,
        u32* pOutSize,
        xr_string* pOutErrors);

    BOOL IsLoaded() const { return m_loaded.load(std::memory_order_acquire); }
    // Folded into VK_ShaderCache::ComputeKey so a compiler swap or a change to this build's fixed DXC arguments forces a cold
    // recompile instead of reusing bytecode a different compiler/option set produced.
    u32 CompilerIdentity() const { return (u32)m_compilerIdentity; }
    u32 OptionFingerprint() const { return (u32)m_optionFingerprint; }
};

extern CShaderCompilerVK ShaderCompilerVK;
