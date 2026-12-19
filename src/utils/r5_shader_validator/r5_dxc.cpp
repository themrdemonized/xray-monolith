// r5_dxc.cpp : DXC for the offline validator.
//
// The argument set is the one src/Layers/xrRenderVK/vkShaderCompiler.cpp
// compiles with (g_DxcCanonArgs, the per-stage -fvk-*-shift bindings and the
// optional -fspv-use-unknown-image-format), and the include handler resolves
// through the validator's VFS the way CIncludeHandlerVK does through the
// engine's: "r3/<name>" first, then the literal name, every include shimmed
// with topLevel=false. The engine compiles through a -P preprocess pass first;
// the SPIR-V it caches is byte-identical to a direct compile of the same
// shimmed source, so the validator compiles directly.

#include "r5_validator.h"
#include "vkShaderShim.h"
#include "vkInterfaceFill.h"

// WIN32_LEAN_AND_MEAN (r5_standalone_shim.h) strips the COM headers dxcapi.h
// needs (REFCLSID, IUnknown, IStream).
#include <objbase.h>
#include <dxc/dxcapi.h>

#include <algorithm>
#include <cctype>

namespace r5v
{

struct DxcShared
{
    HMODULE module = nullptr;
    DxcCreateInstanceProc create = nullptr;
    std::string path;
    bool unknownImageFormat = false;
};

// Same set as g_DxcCanonArgs in vkShaderCompiler.cpp. -O3 is element 7.
static const wchar_t* const kCanonArgs[] =
{
    L"-spirv", L"-HV", L"2016", L"-fvk-use-dx-layout",
    L"-fspv-reflect", L"-fspv-target-env=vulkan1.3", L"-Zpr", L"-O3",
    L"-fvk-use-dx-position-w",
    L"-fvk-auto-shift-bindings",
};
static const wchar_t kUnknownImageFormatArg[] = L"-fspv-use-unknown-image-format";
static const wchar_t kShiftSpace[] = L"0";

static std::wstring Widen(const std::string& s)
{
    if (s.empty())
        return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
    std::wstring w(size_t(n > 0 ? n : 0), L'\0');
    if (n > 0)
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), &w[0], n);
    return w;
}

// TRUE for a source with no HLSL in it: empty, or only whitespace/NULs after an
// optional UTF-8 BOM. DXC answers it with a confusing "missing entry point".
static bool IsBlank(const std::string& source)
{
    size_t i = 0;
    if (source.size() >= 3 && (uint8_t)source[0] == 0xEF && (uint8_t)source[1] == 0xBB && (uint8_t)source[2] == 0xBF)
        i = 3;
    for (; i < source.size(); ++i)
    {
        const char c = source[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\v' && c != '\f' && c != '\0')
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// include handler
// ---------------------------------------------------------------------------
class IncludeHandler : public IDxcIncludeHandler
{
public:
    IncludeHandler(IDxcUtils* utils, const Vfs* vfs) : m_utils(utils), m_vfs(vfs) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv)
    {
        if (riid == __uuidof(IDxcIncludeHandler) || riid == __uuidof(IUnknown))
        {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() { return ULONG(InterlockedIncrement(&m_refCount)); }
    ULONG STDMETHODCALLTYPE Release()
    {
        const ULONG r = ULONG(InterlockedDecrement(&m_refCount));
        if (r == 0)
            delete this;
        return r;
    }

    HRESULT STDMETHODCALLTYPE LoadSource(LPCWSTR pFilename, IDxcBlob** ppIncludeSource)
    {
        if (ppIncludeSource)
            *ppIncludeSource = nullptr;
        if (!pFilename || !ppIncludeSource)
            return E_INVALIDARG;

        char ascii[2 * MAX_PATH];
        if (WideCharToMultiByte(CP_UTF8, 0, pFilename, -1, ascii, int(sizeof(ascii)), nullptr, nullptr) == 0)
            return E_INVALIDARG;

        std::string key;
        if (!m_vfs->ResolveInclude(ascii, key))
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        std::string text;
        if (!m_vfs->Read(key, text))
            return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);

        // Includes are shimmed too, as CIncludeHandlerVK does; false keeps the
        // entry-point-only rule off a shared header.
        xr_string shimmed;
        CShaderShimVK::Apply(key.c_str(), text.c_str(), UINT(text.size()), false, shimmed);

        IDxcBlobEncoding* blob = nullptr;
        const HRESULT hr = m_utils->CreateBlob(shimmed.c_str(), UINT32(shimmed.size()), DXC_CP_UTF8, &blob);
        if (SUCCEEDED(hr))
            *ppIncludeSource = blob;
        return hr;
    }

private:
    LONG m_refCount = 1;
    IDxcUtils* m_utils;
    const Vfs* m_vfs;
};

// ---------------------------------------------------------------------------
// module loading + capability probe
// ---------------------------------------------------------------------------
static const char kProbeSource[] =
    "RWTexture2D<float> r5_probe_storage;\n"
    "[numthreads(1,1,1)]\n"
    "void main(uint3 tid : SV_DispatchThreadID)\n"
    "{\n"
    "    r5_probe_storage[tid.xy] = 1.0f;\n"
    "}\n";

static bool ProbeCompiles(IDxcCompiler3* compiler, IDxcUtils* utils, bool withUnknownImageFormat)
{
    IDxcBlobEncoding* blob = nullptr;
    if (FAILED(utils->CreateBlob(kProbeSource, UINT32(sizeof(kProbeSource) - 1), DXC_CP_UTF8, &blob)) || !blob)
        return false;

    std::vector<LPCWSTR> args;
    args.push_back(L"-T");
    args.push_back(L"cs_5_0");
    args.push_back(L"-E");
    args.push_back(L"main");
    for (const wchar_t* a : kCanonArgs)
        args.push_back(a);
    if (withUnknownImageFormat)
        args.push_back(kUnknownImageFormatArg);

    DxcBuffer buf;
    buf.Ptr = blob->GetBufferPointer();
    buf.Size = blob->GetBufferSize();
    buf.Encoding = DXC_CP_UTF8;

    IDxcResult* result = nullptr;
    const HRESULT hr = compiler->Compile(&buf, args.data(), UINT32(args.size()), nullptr, __uuidof(IDxcResult),
                                         (LPVOID*)&result);
    blob->Release();
    if (!result)
        return false;
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    result->Release();
    return SUCCEEDED(hr) && SUCCEEDED(status);
}

DxcShared* LoadDxc(const std::string& explicitPath, std::string& err)
{
    HMODULE module = nullptr;
    std::string used;
    auto attempt = [&](const std::string& path) {
        if (module)
            return;
        if (HMODULE m = LoadLibraryA(path.c_str()))
        {
            module = m;
            used = path;
        }
    };

    if (!explicitPath.empty())
        attempt(explicitPath);
    else
    {
        char exe[MAX_PATH];
        const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        if (n != 0 && n < MAX_PATH)
        {
            const std::string dir(exe, n);
            const size_t slash = dir.find_last_of("\\/");
            if (slash != std::string::npos)
                attempt(dir.substr(0, slash + 1) + "dxcompiler.dll");
        }
        // Bare name: the loader's own search, which covers PATH. Tried before the
        // machine-specific install path so a dxcompiler the user put on PATH wins.
        attempt("dxcompiler.dll");
        attempt("C:\\Anomaly\\bin\\dxcompiler.dll");
    }
    if (!module)
    {
        err = explicitPath.empty() ? "dxcompiler.dll not found (beside the exe, PATH, C:\\Anomaly\\bin); use --dxc"
                                   : "cannot load " + explicitPath;
        return nullptr;
    }

    DxcCreateInstanceProc create = (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance");
    if (!create)
    {
        err = "DxcCreateInstance is not exported by " + used;
        FreeLibrary(module);
        return nullptr;
    }

    IDxcCompiler3* compiler = nullptr;
    IDxcUtils* utils = nullptr;
    if (FAILED(create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), (LPVOID*)&compiler)) || !compiler ||
        FAILED(create(CLSID_DxcUtils, __uuidof(IDxcUtils), (LPVOID*)&utils)) || !utils)
    {
        err = "cannot create IDxcCompiler3/IDxcUtils from " + used;
        if (compiler)
            compiler->Release();
        FreeLibrary(module);
        return nullptr;
    }

    DxcShared* shared = new DxcShared();
    shared->module = module;
    shared->create = create;
    shared->path = used;
    // the engine's paired probe: with the flag compiles = accepted
    shared->unknownImageFormat = ProbeCompiles(compiler, utils, true);
    compiler->Release();
    utils->Release();
    return shared;
}

void UnloadDxc(DxcShared* shared)
{
    if (!shared)
        return;
    if (shared->module)
        FreeLibrary(shared->module);
    delete shared;
}

const std::string& DxcPath(const DxcShared* shared)
{
    return shared->path;
}

bool DxcAcceptsUnknownImageFormat(const DxcShared* shared)
{
    return shared->unknownImageFormat;
}

// ---------------------------------------------------------------------------
// per-thread compiler
// ---------------------------------------------------------------------------
struct DxcWorker::Impl
{
    IDxcCompiler3* compiler = nullptr;
    IDxcUtils* utils = nullptr;
    const DxcShared* shared = nullptr;
};

DxcWorker::DxcWorker() : m_impl(new Impl()) {}

DxcWorker::~DxcWorker()
{
    if (m_impl->compiler)
        m_impl->compiler->Release();
    if (m_impl->utils)
        m_impl->utils->Release();
    delete m_impl;
}

bool DxcWorker::Init(const DxcShared* shared, std::string& err)
{
    m_impl->shared = shared;
    if (FAILED(shared->create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), (LPVOID*)&m_impl->compiler)) ||
        !m_impl->compiler ||
        FAILED(shared->create(CLSID_DxcUtils, __uuidof(IDxcUtils), (LPVOID*)&m_impl->utils)) || !m_impl->utils)
    {
        err = "cannot create a DXC compiler instance for a worker thread";
        return false;
    }
    return true;
}

DxcWorker::Result DxcWorker::Compile(const Vfs& vfs, const std::string& shaderName, const std::string& source,
                                     const char* targetProfile, const DefineList& defines, int optLevel,
                                     std::vector<uint8_t>& spirv, std::string& errors)
{
    spirv.clear();
    errors.clear();

    R5_VK_StageOrdinal stage;
    if (!r5_vk_stage_from_profile(targetProfile, stage))
    {
        errors = "unsupported target profile";
        return FAILED_COMPILE;
    }
    if (IsBlank(source))
        return BLANK;

    xr_string shimmed;
    CShaderShimVK::Apply(shaderName.c_str(), source.c_str(), UINT(source.size()), true, shimmed);

    // argument storage first, pointers after: no reallocation moves a string
    std::vector<std::wstring> storage;
    storage.reserve(64 + defines.size());
    storage.push_back(L"-T");
    storage.push_back(Widen(targetProfile));
    storage.push_back(L"-E");
    storage.push_back(L"main");
    for (const wchar_t* a : kCanonArgs)
    {
        if (0 == wcscmp(a, L"-O3"))
            storage.push_back(std::wstring(L"-O") + wchar_t(L'0' + std::min(std::max(optLevel, 0), 3)));
        else
            storage.push_back(a);
    }
    if (m_impl->shared->unknownImageFormat)
        storage.push_back(kUnknownImageFormatArg);

    struct Shift
    {
        const wchar_t* flag;
        uint32_t value;
    };
    const Shift shifts[4] = {
        {L"-fvk-t-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_TEXTURE, stage)},
        {L"-fvk-s-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_SAMPLER, stage)},
        {L"-fvk-b-shift", r5_vk_b_binding_base(stage)},
        {L"-fvk-u-shift", r5_vk_resource_binding_base(R5_VK_RESOURCE_UAV, stage)},
    };
    for (const Shift& s : shifts)
    {
        storage.push_back(s.flag);
        storage.push_back(std::to_wstring(s.value));
        storage.push_back(kShiftSpace);
    }
    for (const Define& d : defines)
        storage.push_back(Widen("-D" + d.name + "=" + d.value)); // as the engine: an empty value stays empty

    std::vector<LPCWSTR> argv;
    argv.reserve(storage.size());
    for (const std::wstring& w : storage)
        argv.push_back(w.c_str());

    IDxcBlobEncoding* sourceBlob = nullptr;
    HRESULT hr = m_impl->utils->CreateBlob(shimmed.c_str(), UINT32(shimmed.size()), DXC_CP_UTF8, &sourceBlob);
    if (FAILED(hr) || !sourceBlob)
    {
        errors = "CreateBlob failed";
        return FAILED_COMPILE;
    }

    IncludeHandler* include = new IncludeHandler(m_impl->utils, &vfs);

    DxcBuffer buf;
    buf.Ptr = sourceBlob->GetBufferPointer();
    buf.Size = sourceBlob->GetBufferSize();
    buf.Encoding = DXC_CP_UTF8;

    IDxcResult* result = nullptr;
    hr = m_impl->compiler->Compile(&buf, argv.data(), UINT32(argv.size()), include, __uuidof(IDxcResult),
                                   (LPVOID*)&result);
    sourceBlob->Release();
    include->Release();

    if (!result)
    {
        errors = "DXC returned no result object";
        return FAILED_COMPILE;
    }

    HRESULT status = E_FAIL;
    if (FAILED(result->GetStatus(&status)))
        status = E_FAIL;

    IDxcBlobUtf8* errBlob = nullptr;
    result->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), (LPVOID*)&errBlob, nullptr);
    if (errBlob)
    {
        if (errBlob->GetStringLength() > 0)
            errors.assign(errBlob->GetStringPointer(), errBlob->GetStringLength());
        errBlob->Release();
    }

    Result ret = FAILED_COMPILE;
    if (SUCCEEDED(hr) && SUCCEEDED(status))
    {
        IDxcBlob* object = nullptr;
        result->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), (LPVOID*)&object, nullptr);
        if (object && object->GetBufferSize() > 0)
        {
            const uint8_t* p = (const uint8_t*)object->GetBufferPointer();
            const size_t bytes = object->GetBufferSize();
            // The engine adds Position invariance to the bytes it returns
            // (CShaderCompilerVK::Compile); the validator reflects the same module.
            xr_vector<u32> invariant;
            if (0 == (bytes & 3) && r5_spirv_invariant_position((const u32*)p, bytes / sizeof(u32), invariant))
            {
                const uint8_t* q = (const uint8_t*)invariant.data();
                spirv.assign(q, q + invariant.size() * sizeof(u32));
            }
            else
                spirv.assign(p, p + bytes);
            ret = COMPILED;
        }
        else if (errors.empty())
            errors = "DXC reported success but produced no object";
        if (object)
            object->Release();
    }
    else if (errors.empty())
        errors = "DXC compile failed with no diagnostic";
    result->Release();

    // The engine compiles a shader that uses SV_ShadingRate under the 6_4 profile, because it finds the semantic in
    // the preprocessed text (r5_profile_for_prepared, vkShaderCompiler.cpp). The validator compiles the text before
    // preprocessing, so it learns the same thing from DXC refusing the semantic under 5_0. The diagnostic spells the
    // semantic as the shader does, and semantics are case-insensitive.
    static const char k_semantic[] = "sv_shadingrate";
    if (FAILED_COMPILE == ret && 6 == strlen(targetProfile) && '5' == targetProfile[3] &&
        std::search(errors.begin(), errors.end(), k_semantic, k_semantic + sizeof(k_semantic) - 1,
                    [](char a, char b) { return char(::tolower(static_cast<unsigned char>(a))) == b; }) != errors.end())
    {
        const char raised[] = {targetProfile[0], 's', '_', '6', '_', '4', 0};
        return Compile(vfs, shaderName, source, raised, defines, optLevel, spirv, errors);
    }
    return ret;
}

} // namespace r5v
