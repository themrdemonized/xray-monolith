// vkShaderCompiler.h : In-process DXC shader compiler for R5.
// Encapsulates IDxcCompiler3, IDxcUtils, and the custom X-Ray VFS include
// handler. Loads dxcompiler.dll dynamically, no import lib.

#pragma once

#include <Windows.h>
#include <atomic>
#include <shared_mutex>
#include <dxc/dxcapi.h>
#include "vkShaderCache.h" // VK_IncludeClosure

// We don't link dxcompiler.lib; function pointers fetched at runtime.
typedef HRESULT(__stdcall *DxcCreateInstanceProc)(REFCLSID, REFIID, LPVOID*);

// Returned by CShaderCompilerVK::Compile()/Prepare() for a source that is empty
// or only whitespace (a mod can ship a 0-byte stage file, e.g.
// effects_sun_flare.ps). DXC is never invoked for it and no SPIR-V exists, so
// the caller's answer is "no shader": leave the shader object's module null,
// exactly as a shader named "null" is left, and report success to the resource
// manager. It is a failure code on purpose: a caller that does not know it
// takes its ordinary compile-error path instead of compiling nothing.
static const HRESULT R5_E_BLANK_SHADER = MAKE_HRESULT(SEVERITY_ERROR, FACILITY_ITF, 0x5501);

// ---------------------------------------------------------------------------
// CIncludeHandlerVK: routes DXC include requests through X-Ray VFS.
// Heap-allocated with full COM ref-counting (delete this on last Release).
// Searches r3/, then the literal include path in $game_shaders$.
// ---------------------------------------------------------------------------
class CIncludeHandlerVK : public IDxcIncludeHandler
{
    LONG m_refCount = 1;
    IDxcUtils* m_pUtils = nullptr;
    // TRUE when the loaded dxcompiler.dll cannot be asked for Unknown image
    // formats. A shared header that declares an unannotated storage image is
    // then refused, because the alternative is a module built against a format
    // DXC invented from the element type.
    BOOL m_refuseUnformattedStorage = FALSE;
    // When set, every include LoadSource resolves is recorded here (path +
    // raw file hash) for the manifest. Owned by the one Prepare() call that
    // made this handler, never shared: no locking.
    VK_IncludeClosure* m_closure = nullptr;

public:
    CIncludeHandlerVK(IDxcUtils* pUtils, BOOL refuseUnformattedStorage, VK_IncludeClosure* closure = nullptr)
        : m_pUtils(pUtils), m_refuseUnformattedStorage(refuseUnformattedStorage), m_closure(closure) {}

    HRESULT STDMETHODCALLTYPE LoadSource(
        LPCWSTR pFilename,
        IDxcBlob** ppIncludeSource) override;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override;
    ULONG STDMETHODCALLTYPE AddRef() override;
    ULONG STDMETHODCALLTYPE Release() override;
};

// One DXC compiler + utils pair. IDxcCompiler3 and IDxcUtils are NOT safe to
// call from two threads at once on a single instance, so each thread that
// compiles owns its own pair (see CShaderCompilerVK::ThreadInstance).
struct R5_DxcInstance
{
    IDxcCompiler3* compiler = nullptr;
    IDxcUtils* utils = nullptr;
};

// ---------------------------------------------------------------------------
// CShaderCompilerVK: wraps dxcompiler.dll loading, define construction, and
// the DXC Compile() call. One instance per process, created during device
// bring-up, destroyed at shutdown.
//
// Threading: Compile/Prepare/CompilePrepared may be called from any number of
// threads at once. Each calling thread lazily gets its own R5_DxcInstance
// (DxcCreateInstance on first use); the pairs are registered under a mutex and
// all released by Destroy() before FreeLibrary. Initialize() is idempotent and
// serialised, so racing first calls do not double-initialize. Everything the
// compile paths read besides the per-thread pair - the module handle, the
// DxcCreateInstance pointer, the three latches below - is written once by
// Initialize() BEFORE the loaded flag is published with release semantics and
// is read-only afterwards. Destroy() must only run with no compile in flight
// (the callers join their workers first); a thread's cached pair is
// generation-stamped, so a pair released by Destroy can never be reused by a
// later Initialize.
//
// Three entry points:
//   Compile()          - shim, include, and codegen in one call. The only
//                         path for the three genuinely uncached callers
//                         (two output_grade, one rendertarget); every cached
//                         caller uses the pair below instead.
//   Prepare()           - shims the top-level source once and asks DXC to
//                         preprocess it (the real include handler resolves
//                         every #include, caller defines are applied once),
//                         returning the full retained UTF-8 flattened text.
//                         VK_ShaderCache::ComputeKey hashes exactly this
//                         text, so a mod's shared header or a define change
//                         is visible to the cache key without a second,
//                         source-side CRC walk.
//   CompilePrepared()   - codegen only, over bytes Prepare() already
//                         flattened. No shim, no include handler, no -D
//                         arguments: DXC already resolved every #include and
//                         expanded every define into the text, and replaying
//                         a caller define against already-expanded text
//                         breaks on any name the preprocessor already
//                         substituted. Uses the same canonical
//                         codegen/stage flags as Compile(), so the emitted
//                         SPIR-V is byte-identical to what Compile() would
//                         have produced from the same unprepared source.
//
// Compile()/CompilePrepared() return raw SPIR-V bytecode (caller frees
// ppOutData with xr_free) and error text as an xr_string. No D3D types in
// the API surface.
//
// -fspv-use-unknown-image-format is a DXC 1.9 argument, and DXC fails the
// whole compile on an argument it does not know. Initialize therefore settles
// it ONCE, by compiling a probe kernel with and without the flag, and every
// Compile obeys that one answer: with the flag when it is accepted, without it
// otherwise. An install on older DXC keeps every ordinary shader - the flag
// changes bytecode only for a storage image the source leaves unannotated -
// and Compile refuses exactly those shaders instead of building them against a
// format DXC invented.
//
// CompilerIdentity()/OptionFingerprint() answer the SPIR-V cache key's other
// two questions: which dxcompiler.dll produced this bytecode, and which
// fixed DXC argument set (canonical flags, binding-shift table) this build
// compiles with. Both are settled once here, at Initialize(), the same way
// as the flag above - never re-derived per shader, read-only once published.
// ---------------------------------------------------------------------------
class CShaderCompilerVK
{
    HMODULE m_dxcModule = nullptr;
    DxcCreateInstanceProc m_createInstance = nullptr;

    // Published (release) by Initialize() once everything above and below is
    // settled; cleared by Destroy(). Every compile path checks it first.
    std::atomic<bool> m_loaded{false};

    // Bumped by Initialize() and Destroy(): stamps each thread's cached
    // R5_DxcInstance so one from a previous module lifetime is never reused.
    // Stored (seq_cst RMW) before the release store to m_loaded; readers
    // acquire m_loaded first.
    std::atomic<LONG> m_generation{0};

    // Every R5_DxcInstance ever handed to a thread, owned here. Guarded by
    // m_instanceGuard together with Initialize()/Destroy().
    xrCriticalSection m_instanceGuard;
    xr_vector<R5_DxcInstance*> m_instances;

    // Module lifetime lock. Compile/Prepare/CompilePrepared hold it SHARED for
    // their whole body, so the thread's DXC pair, the function pointer and the
    // post-race cleanup in ThreadInstance() all run while dxcompiler.dll is
    // mapped; Destroy() takes it UNIQUE before releasing any COM object or
    // calling FreeLibrary, so it waits for in-flight compiles instead of
    // unmapping code under them. Initialize() does not take it (it only runs
    // while nothing is loaded, serialised by m_instanceGuard), and no path that
    // holds it shared calls Initialize() or Destroy().
    // Lock order: m_moduleLock, then m_instanceGuard.
    std::shared_mutex m_moduleLock;

    // 1 when the flag is accepted. Written by Initialize BEFORE m_loaded is
    // published, so no Compile can observe an undecided latch and emit
    // bytecode the next one would not; read-only afterwards.
    volatile LONG m_unknownImageFormat = 0;

    // dxcompiler.dll's own byte identity (see r5_dxc_file_identity) and this
    // build's fixed DXC argument set (see r5_dxc_option_fingerprint), both
    // written by Initialize BEFORE m_loaded is published and read-only
    // afterwards, same discipline as m_unknownImageFormat above.
    volatile LONG m_compilerIdentity = 0;
    volatile LONG m_optionFingerprint = 0;

    // Set by Initialize() when the resolved dxcompiler.dll cannot generate
    // SPIR-V at all (see InitFailureMessage); further Initialize() calls fail
    // at once instead of reloading and re-probing the same module per shader.
    // Cleared by Destroy(), which is the only point a different DLL could be
    // picked up. m_initFailure is guarded by m_instanceGuard.
    std::atomic<bool> m_unusableDxc{false};
    xr_string m_initFailure;

    // The settled answer, as Compile and the include handler ask it.
    BOOL UnknownImageFormatAccepted() const { return 0 != m_unknownImageFormat; }

    // The calling thread's own compiler/utils pair, created on first use.
    // nullptr when the module is not loaded or the pair cannot be created.
    R5_DxcInstance* ThreadInstance();

public:
    // FALSE when dxcompiler.dll is missing, lacks DxcCreateInstance, or cannot
    // compile SPIR-V (a DXC without SPIR-V code generation shadowing the
    // Vulkan SDK's copy). The reason is logged; the last SPIR-V-capability
    // failure is also kept for InitFailureMessage().
    BOOL Initialize();
    void Destroy();

    // The user-facing text of an Initialize() failure caused by an unusable
    // (SPIR-V-less) dxcompiler.dll, empty when none has been recorded. For a
    // device-creation caller that has to say why the renderer cannot start.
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

    // See the class comment above: shims and preprocesses once, returning
    // the full retained UTF-8 text CompilePrepared() below compiles and
    // VK_ShaderCache::ComputeKey hashes. pOutErrors receives DXC's
    // preprocessing diagnostics on either success (warnings) or failure.
    // pOutIncludes, when given, is cleared and receives every #include the
    // preprocess resolved (see VK_ShaderCache::LookupPrepared/RecordPrepared).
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

    // Codegen only, over preparedSource exactly as Prepare() returned it - no
    // shim, no include resolution, no defines. See the class comment above.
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
    // Folded into VK_ShaderCache::ComputeKey so a compiler swap or a change
    // to this build's fixed DXC arguments forces a cold recompile instead of
    // silently reusing bytecode a different compiler/option set produced.
    u32 CompilerIdentity() const { return (u32)m_compilerIdentity; }
    u32 OptionFingerprint() const { return (u32)m_optionFingerprint; }
};

extern CShaderCompilerVK ShaderCompilerVK;
