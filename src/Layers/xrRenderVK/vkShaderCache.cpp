// vkShaderCache.cpp : On-disk SPIR-V cache. Keys are content hashes of the
// already-flattened prepared source (see CShaderCompilerVK::Prepare), so
// they stay stable across runs and processes; paths resolve under
// $app_data_root$.

#include "stdafx.h"
#include "vkShaderCache.h"
#include "FS.h"
#include "vkLog.h"
#include "vkShaderCompiler.h" // ShaderCompilerVK.CompilerIdentity()/OptionFingerprint()
#include "vkConstantTable.h"  // r5_spv_module_create, VK_ConstantTable::StashModule
#include <spirv_reflect.h>
#include <io.h>
#include <atomic>
#include <memory>

// Compiler and binding-model epoch, folded into every cache key. Cached
// SPIR-V bakes in both the DXC codegen and the reflected binding layout.
// ShaderCompilerVK answers for the DXC build, its own fixed argument set and
// the build stamps of the shim and SPIR-V post-pass units automatically (see
// r5_dxc_file_identity/r5_dxc_option_fingerprint in vkShaderCompiler.cpp,
// folded in below), so a rule edit in CShaderShimVK::Apply - which runs before
// Prepare()'s DXC preprocessing pass and is invisible to DXC itself - cannot
// reuse an older build's bytes. This constant is the manual backstop for
// anything those stamps do not see: a changed meaning of a key field, or an
// invalidation wanted without a rebuild.
// Bumped for the Prepare/CompilePrepared cutover: preparedSource is now the
// hashed content (see ComputeKey below), so the key already reflects the
// full flattened compile input.
// Bumped for vkShaderShim Rule 7 (the storage format of an unannotated RWBuffer<T>): the
// manifest's fast key hashes the RAW source, so a shader cached before the rule keeps its
// stale SpvImageFormatUnknown SPIR-V unless this changes.
static const u32 R5_DXC_CACHE_VERSION = 20261216;

// Fixed FNV-1a-64: the cache key hash. Deliberately not the exported crc32(),
// which switches between a hardware and a table algorithm by CPU and so is
// not one fixed function of its input - a key that depends on the CPU is not
// portable between the machines sharing a shaders_cache, and 32 bits is too
// narrow for a corpus of a few thousand variants plus mod overlays.
static const u64 R5_FNV1A64_SEED = 14695981039346656037ull;
static const u64 R5_FNV1A64_PRIME = 1099511628211ull;
static u64 r5_fnv1a64(u64 hash, const void* data, size_t len)
{
    const u8* p = (const u8*)data;
    while (len--)
    {
        hash ^= *p++;
        hash *= R5_FNV1A64_PRIME;
    }
    return hash;
}

// 16 lowercase hex digits, fixed width. The key must be lowercase hex:
// FS.w_open lowercases the path before opening and w_close registers that
// lowered name, so an uppercase key stores a file under a name FS.exist can
// never match. Hand-rolled instead of a printf %llx: the engine's formatter
// rides the legacy CRT, which has historically rejected newer length modifiers.
static void r5_key_to_hex(u64 key, xr_string& out)
{
    static const char digits[] = "0123456789abcdef";
    char hex[17];
    for (int i = 15; i >= 0; --i, key >>= 4)
        hex[i] = digits[key & 0xF];
    hex[16] = 0;
    out = hex;
}

// On-disk layout of one cached module: this header, then `size` bytes of
// SPIR-V. A file the header does not vouch for is a cache miss, never data:
// a truncated write, a bit-rotted sector or a stale pre-header file (raw
// SPIR-V, which starts with the SPIR-V magic rather than R5_SPV_CACHE_MAGIC)
// all fail the check and the shader simply recompiles. R5_SPV_CACHE_FORMAT is
// the layout/validation epoch: bump it if the header, the checks, the key
// derivation or the SPIR-V a key stands for change, so files written by the
// old rules are never read under the new ones. It is the ONE constant to bump
// - the manifest (see below) folds it in too.
// 2: 64-bit FNV-1a keys (<16 hex>.spv); the 32-bit CRC files are never opened
//    again, and any that a shared directory still holds fail this epoch anyway.
static const u32 R5_SPV_CACHE_MAGIC = 0x43533552; // "R5SC"
static const u32 R5_SPV_CACHE_FORMAT = 2;
static const u32 R5_SPIRV_MAGIC = 0x07230203;

struct R5SpvCacheHeader
{
    u32 magic;      // R5_SPV_CACHE_MAGIC
    u32 format;     // R5_SPV_CACHE_FORMAT
    u32 size;       // payload bytes that follow
    u32 hash;       // r5_spv_payload_hash of the payload
};

// Fixed FNV-1a-32 over the payload: deliberately not the exported crc32(),
// which switches between a hardware and a table algorithm by CPU and so is not
// one fixed function of its input (same reasoning as r5_fnv1a in
// vkShaderCompiler.cpp).
static u32 r5_spv_payload_hash(const void* data, u32 size)
{
    const u8* p = (const u8*)data;
    u32 hash = 2166136261u;
    for (u32 i = 0; i < size; ++i)
    {
        hash ^= p[i];
        hash *= 16777619u;
    }
    return hash;
}

// Every variable-length field is length-prefixed before its bytes, not just
// concatenated: a fixed number of variable-length fields hashed back to
// back can otherwise let two genuinely different inputs land on the same
// boundary split (e.g. preparedLen N with entryPoint "main" and preparedLen
// N+4 with entryPoint "" hashing the same bytes in the same order).
static u64 r5_hash_field(u64 hash, const void* data, u32 len)
{
    hash = r5_fnv1a64(hash, &len, sizeof(len));
    return len ? r5_fnv1a64(hash, data, len) : hash;
}

// The entry point name, plus a marker for every name other than "main": those
// compile with -fspv-entrypoint-name=main (r5_build_codegen_args), so a module
// cached under the same name before that argument existed carries the wrong
// entry point and must not be served. "main" keys hash exactly as before.
static u64 r5_hash_entry(u64 key, LPCSTR entryPoint)
{
    key = r5_hash_field(key, entryPoint, (u32)xr_strlen(entryPoint));
    if (0 != strcmp(entryPoint, "main"))
    {
        static const char renamed[] = "spv-entrypoint-name=main";
        key = r5_hash_field(key, renamed, (u32)(sizeof(renamed) - 1));
    }
    return key;
}

// Hashed in the exact order Prepare() emitted them to DXC, never sorted:
// two otherwise-identical variants that differ only in which of two
// mutually exclusive defines came first are different compiles and must
// not collide. The value hashes exactly as r5_build_defines emits it to DXC
// (`-D<name>=<value>`, an empty value stays empty), so the key reflects what
// was really compiled. Shared by ComputeKey and the manifest's fast key so the
// two cannot disagree about what a define set means.
static u64 r5_hash_defines(u64 key, const xr_vector<std::pair<shared_str, shared_str>>& defines)
{
    for (const auto& d : defines)
    {
        key = r5_hash_field(key, d.first.c_str(), (u32)d.first.size());
        LPCSTR value = d.second.c_str();
        if (!value)
            value = "";
        key = r5_hash_field(key, value, (u32)xr_strlen(value));
    }
    return key;
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::ComputeKey(
    LPCSTR preparedSource, UINT preparedLen,
    LPCSTR entryPoint, LPCSTR targetProfile,
    const xr_vector<std::pair<shared_str, shared_str>>& defines,
    xr_string& outKey)
{
    // ShaderCompilerVK could not establish which dxcompiler.dll produced (or
    // will produce) this bytecode - see r5_dxc_file_identity in
    // vkShaderCompiler.cpp. Folding in 0 here would let one DLL that fails to
    // hash on some run collide with a genuinely DIFFERENT DLL that also fails
    // to hash on another run - exactly the silent stale-reuse defect this
    // fold exists to close. Load/Store both already no-op on an empty key
    // (below), so leaving outKey empty disables the on-disk cache for this
    // shader until the identity can be established again, instead of serving
    // or storing anything under an unverifiable key.
    const u32 compilerIdentity = ShaderCompilerVK.CompilerIdentity();
    if (!compilerIdentity)
    {
        outKey.clear();
        return;
    }

    // preparedSource is CShaderCompilerVK::Prepare()'s retained output: every
    // #include already resolved and inlined, both shim passes already
    // applied. Hashing it directly folds in the whole include closure - a
    // mod's shared header still invalidates every shader that pulls it in,
    // as a side effect of hashing the actual compile input rather than a
    // second, independent walk of it.
    u64 key = r5_hash_field(R5_FNV1A64_SEED, preparedSource, preparedLen);
    key = r5_hash_entry(key, entryPoint);
    key = r5_hash_field(key, targetProfile, (u32)xr_strlen(targetProfile));
    key = r5_hash_defines(key, defines);
    key = r5_fnv1a64(key, &R5_DXC_CACHE_VERSION, sizeof(R5_DXC_CACHE_VERSION));

    // dxcompiler.dll's own identity and this build's effective DXC argument
    // set (canonical flags, binding-shift table, latched unknown-image-format
    // acceptance), both settled once by ShaderCompilerVK at Initialize() -
    // see r5_dxc_file_identity/r5_dxc_option_fingerprint in
    // vkShaderCompiler.cpp. Unlike R5_DXC_CACHE_VERSION above, neither needs
    // a developer to remember anything: they answer for themselves whenever
    // the loaded compiler or the compiled-in/latched option set differs.
    const u32 optionFingerprint = ShaderCompilerVK.OptionFingerprint();
    key = r5_fnv1a64(key, &compilerIdentity, sizeof(compilerIdentity));
    key = r5_fnv1a64(key, &optionFingerprint, sizeof(optionFingerprint));

    r5_key_to_hex(key, outKey);
}

// ---------------------------------------------------------------------------
void* VK_ShaderCache::Load(LPCSTR cacheKey, u32& outSize)
{
    outSize = 0;
    if (!cacheKey || !cacheKey[0]) return nullptr;

    string_path cachePath;
    FS.update_path(cachePath, "$app_data_root$", "shaders_cache\\vk\\");
    xr_strcat(cachePath, cacheKey);
    xr_strcat(cachePath, ".spv");

    return LoadPath(cachePath, cacheKey, outSize);
}

// ---------------------------------------------------------------------------
void* VK_ShaderCache::LoadPath(LPCSTR cachePath, LPCSTR cacheKey, u32& outSize)
{
    outSize = 0;
    // A module parked by an earlier hit that nothing parsed must not outlive
    // the next load on this thread.
    VK_ConstantTable::StashModule(nullptr);

    // Read the file system directly rather than going through FS.exist /
    // FS.r_open. Those answer from the VFS registry, which is built for game
    // data; this directory is a private build artifact the engine has no reason
    // to have scanned, so a file that is plainly on disk still reports missing
    // and every shader recompiles on every launch. update_path is still used
    // above - resolving $app_data_root$ is exactly what it is for.
    FILE* f = fopen(cachePath, "rb");
    if (!f) return nullptr;

    fseek(f, 0, SEEK_END);
    const long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize < (long)(sizeof(R5SpvCacheHeader) + 4))
    {
        fclose(f);
        VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
            "VK Cache: %s is %ld bytes, too short to be a cached module - recompiling", cacheKey, fileSize);
        return nullptr;
    }

    void* data = xr_malloc((u32)fileSize);
    const size_t got = fread(data, 1, (size_t)fileSize, f);
    fclose(f);

    if (got != (size_t)fileSize)
    {
        VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
            "VK Cache: short read of %s (%u of %u)", cacheKey, u32(got), u32(fileSize));
        xr_free(data);
        return nullptr;
    }

    // Everything below is a cache MISS on failure: the caller recompiles and
    // Store overwrites this key. Nothing that fails a check is ever handed to
    // vkCreateShaderModule.
    R5SpvCacheHeader header;
    memcpy(&header, data, sizeof(header));
    LPCSTR reject = nullptr;
    if (header.magic != R5_SPV_CACHE_MAGIC)
        reject = "no cache header (pre-header file or foreign data)";
    else if (header.format != R5_SPV_CACHE_FORMAT)
        reject = "cache format epoch mismatch";
    else if (header.size != (u32)fileSize - sizeof(header))
        reject = "payload size does not match the header (truncated or extended)";
    else if (0 != (header.size & 3) || header.size < 4)
        reject = "payload is not a whole number of SPIR-V words";

    u8* payload = (u8*)data + sizeof(header);
    if (!reject && r5_spv_payload_hash(payload, header.size) != header.hash)
        reject = "payload hash mismatch";
    if (!reject && *(u32*)payload != R5_SPIRV_MAGIC)
        reject = "invalid SPIR-V magic";

    // Structural check before the bytes can reach vkCreateShaderModule: the
    // hash proves the bytes are the ones that were written, this proves they
    // are a module the reflection (and so the driver) can parse.
    // The parsed module is kept, not thrown away: the Parse that follows on
    // this buffer picks it up from the per-thread slot, so a warm hit parses
    // the SPIR-V once here instead of again in VK_ConstantTable::Parse.
    R5_SpvModulePtr probe;
    if (!reject)
    {
        probe = r5_spv_module_create(payload, header.size);
        if (!probe)
            reject = "spirv-reflect refused the module";
    }

    if (reject)
    {
        VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
            "VK Cache: rejected %s (%s) - recompiling", cacheKey, reject);
        xr_free(data);
        return nullptr;
    }

    // Hand back the SPIR-V alone, at the start of the allocation the caller
    // will xr_free: no second buffer.
    memmove(data, payload, header.size);
    outSize = header.size;
    VK_ConstantTable::StashModule(std::move(probe));
    VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
        "VK Cache: hit %s (%u bytes)", cacheKey, outSize);
    return data;
}

// ---------------------------------------------------------------------------
// Writes head then body to `path` so a reader can never see a partial file:
// the bytes go to a per-process, per-thread temp file beside it (shader
// workers store concurrently, and two threads writing the same key - a rare
// duplicate compile - must not share one temp file) and then replace the
// destination in one MoveFileEx. A crash or kill mid-write leaves the old file
// (or none) plus a stray .tmp, never a truncated destination. With `durable`
// the temp file is also forced to the disk and the rename written through
// (needed for a file with no integrity check of its own, e.g. pipeline.cache);
// without it a power loss can still leave a short file under the real name,
// which the .spv header + hash check rejects as a clean miss.
bool VK_ShaderCache::WriteFileAtomic(LPCSTR path, const void* head, u32 headSize,
    const void* body, u32 bodySize, bool durable)
{
    string_path tmp;
    xr_sprintf(tmp, sizeof(tmp), "%s.tmp%lu.%lu", path,
        (unsigned long)::GetCurrentProcessId(), (unsigned long)::GetCurrentThreadId());

    // Creates shaders_cache\vk\ when it is missing, which the old w_open path
    // did implicitly.
    VerifyPath(path);

    FILE* f = fopen(tmp, "wb");
    if (!f)
        return false;

    bool ok = (0 == headSize || 1 == fwrite(head, headSize, 1, f)) &&
              (0 == bodySize || 1 == fwrite(body, bodySize, 1, f));
    ok = ok && 0 == fflush(f) && (!durable || 0 == _commit(_fileno(f)));
    ok = (0 == fclose(f)) && ok;

    if (ok)
        ok = 0 != ::MoveFileExA(tmp, path,
            durable ? (MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) : MOVEFILE_REPLACE_EXISTING);
    if (!ok)
        ::DeleteFileA(tmp);
    return ok;
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::Store(LPCSTR cacheKey, const void* data, u32 size)
{
    if (!cacheKey || !cacheKey[0] || !data || size == 0) return;

    string_path cachePath;
    FS.update_path(cachePath, "$app_data_root$", "shaders_cache\\vk\\");
    xr_strcat(cachePath, cacheKey);
    xr_strcat(cachePath, ".spv");

    StorePath(cachePath, cacheKey, data, size);
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::StorePath(LPCSTR cachePath, LPCSTR cacheKey, const void* data, u32 size)
{
    // Written like Load reads it - straight through the C runtime, never
    // confirmed with FS.exist() (a VFS registry lookup that reports failure for
    // a file that was written correctly). Header and payload go out through a
    // temp file and an atomic rename, so an interrupted write cannot leave a
    // truncated module under the real key.
    R5SpvCacheHeader header;
    header.magic = R5_SPV_CACHE_MAGIC;
    header.format = R5_SPV_CACHE_FORMAT;
    header.size = size;
    header.hash = r5_spv_payload_hash(data, size);
    if (!WriteFileAtomic(cachePath, &header, sizeof(header), data, size))
    {
        VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
            "VK Cache: could not write %s - check appdata permissions", cachePath);
        return;
    }
    VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
        "VK Cache: stored %s (%u bytes)", cacheKey, size);
}

// ===========================================================================
// Include-closure manifest (see vkShaderCache.h)
//
// Locking: s_fileHashGuard and s_manifestGuard are leaf locks - neither is held
// across FS access, hashing a file, DXC, or while taking the other - so
// shader workers contend only for the instants they spend in a map.
// ===========================================================================

static const u32 R5_MANIFEST_MAGIC = 0x4D533552; // "R5SM"
// The manifest's own layout epoch. R5_SPV_CACHE_FORMAT is validated too (and is
// part of every fast key), so a format bump discards the manifest by itself.
static const u32 R5_MANIFEST_LAYOUT = 1;

struct R5ManifestHeader
{
    u32 magic;
    u32 layout;
    u32 spvFormat;       // R5_SPV_CACHE_FORMAT the entries were written under
    u32 compilerIdentity; // ShaderCompilerVK.CompilerIdentity() it was written under
    u32 optionFingerprint;
    u32 count;
    u32 payloadSize;     // bytes that follow the header
    u32 reserved;
    u64 payloadHash;     // r5_fnv1a64 of the payload
};

struct R5ManifestEntry
{
    u64 preparedKey;
    VK_IncludeClosure includes;
};

namespace
{
    // Session raw-file hashes, by resolved path.
    xrCriticalSection s_fileHashGuard;
    xr_unordered_map<xr_string, u64> s_fileHashes;

    // Session memo of what a manifest include resolves to: the include text
    // as recorded -> the hash of the file it resolved to. Only successful
    // resolutions are kept, so a missing include is looked up again.
    xrCriticalSection s_includeMemoGuard;
    xr_unordered_map<xr_string, u64> s_includeHashes;

    xrCriticalSection s_manifestGuard;
    xr_unordered_map<u64, std::shared_ptr<const R5ManifestEntry>> s_manifest;
    bool s_manifestLoaded = false;
    bool s_manifestDirty = false;
    std::atomic<u32> s_manifestHit{0};
    std::atomic<u32> s_manifestStale{0}; // had an entry, an include changed
    std::atomic<u32> s_manifestMiss{0};  // no entry
}

// ---------------------------------------------------------------------------
bool VK_ShaderCache::ResolveInclude(LPCSTR relPath, string_path& outFullPath)
{
    //	Search: r3/ -> root, matching R4's own D3D includer (r4.cpp `class
    //	includer : public ID3DInclude`): getShaderPath()-prefixed, then the
    //	literal include text against $game_shaders$ root. R4 has no third
    //	"shared\" tier, so a mounted include depending on one would already
    //	fail to compile there - this port carries none.
    xr_string r3Path = "r3\\";
    r3Path += relPath;
    FS.update_path(outFullPath, "$game_shaders$", r3Path.c_str());
    if (FS.exist(outFullPath))
        return true;
    FS.update_path(outFullPath, "$game_shaders$", relPath);
    return FS.exist(outFullPath) ? true : false;
}

// ---------------------------------------------------------------------------
bool VK_ShaderCache::FileHash(LPCSTR fullPath, const void* bytes, u32 len, u64& outHash)
{
    const xr_string key = fullPath;
    {
        xrCriticalSectionGuard guard(s_fileHashGuard);
        auto it = s_fileHashes.find(key);
        if (it != s_fileHashes.end())
        {
            outHash = it->second;
            return true;
        }
    }

    // Hashed outside the lock: two workers racing on the same file both
    // compute the same value and the second insert is a no-op overwrite.
    u64 hash;
    if (bytes)
        hash = r5_fnv1a64(R5_FNV1A64_SEED, bytes, len);
    else
    {
        IReader* file = FS.r_open(fullPath);
        if (!file)
            return false;
        hash = r5_fnv1a64(R5_FNV1A64_SEED, file->pointer(), (size_t)file->length());
        FS.r_close(file);
    }

    {
        xrCriticalSectionGuard guard(s_fileHashGuard);
        s_fileHashes[key] = hash;
    }
    outHash = hash;
    return true;
}

// ---------------------------------------------------------------------------
// Hash of the file a manifest include currently resolves to. The first call
// per include text pays the VFS search and the file hash; every later shader
// naming the same include answers from s_includeHashes.
static bool r5_include_hash(const xr_string& relPath, u64& outHash)
{
    {
        xrCriticalSectionGuard guard(s_includeMemoGuard);
        auto it = s_includeHashes.find(relPath);
        if (it != s_includeHashes.end())
        {
            outHash = it->second;
            return true;
        }
    }

    string_path full;
    if (!VK_ShaderCache::ResolveInclude(relPath.c_str(), full) ||
        !VK_ShaderCache::FileHash(full, nullptr, 0, outHash))
        return false;

    xrCriticalSectionGuard guard(s_includeMemoGuard);
    s_includeHashes[relPath] = outHash;
    return true;
}

// ---------------------------------------------------------------------------
static void r5_manifest_path(string_path& path)
{
    FS.update_path(path, "$app_data_root$", "shaders_cache\\vk\\manifest.v2");
}

// Reads the manifest into s_manifest. Caller holds s_manifestGuard and has
// checked the compiler identity is known. Every failure leaves it empty: a
// manifest nobody can vouch for is just a cold start.
static void r5_manifest_load_locked()
{
    s_manifestLoaded = true;
    s_manifest.clear();

    string_path path;
    r5_manifest_path(path);
    FILE* f = fopen(path, "rb");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    const long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize < (long)sizeof(R5ManifestHeader))
    {
        fclose(f);
        return;
    }
    xr_vector<u8> bytes((size_t)fileSize);
    const size_t got = fread(bytes.data(), 1, bytes.size(), f);
    fclose(f);
    if (got != bytes.size())
        return;

    R5ManifestHeader header;
    memcpy(&header, bytes.data(), sizeof(header));
    const u8* payload = bytes.data() + sizeof(header);
    const size_t payloadSize = bytes.size() - sizeof(header);
    if (header.magic != R5_MANIFEST_MAGIC || header.layout != R5_MANIFEST_LAYOUT ||
        header.spvFormat != R5_SPV_CACHE_FORMAT ||
        header.compilerIdentity != ShaderCompilerVK.CompilerIdentity() ||
        header.optionFingerprint != ShaderCompilerVK.OptionFingerprint() ||
        header.payloadSize != payloadSize ||
        header.payloadHash != r5_fnv1a64(R5_FNV1A64_SEED, payload, payloadSize))
        return;

    size_t at = 0;
    auto take = [&](void* dst, size_t n) -> bool
    {
        if (n > payloadSize - at)
            return false;
        memcpy(dst, payload + at, n);
        at += n;
        return true;
    };

    xr_unordered_map<u64, std::shared_ptr<const R5ManifestEntry>> parsed;
    for (u32 i = 0; i < header.count; ++i)
    {
        u64 fastKey = 0;
        u32 includeCount = 0;
        auto entry = std::make_shared<R5ManifestEntry>();
        if (!take(&fastKey, sizeof(fastKey)) || !take(&entry->preparedKey, sizeof(entry->preparedKey)) ||
            !take(&includeCount, sizeof(includeCount)) || includeCount > 4096)
            return;
        entry->includes.resize(includeCount);
        for (VK_IncludeRef& inc : entry->includes)
        {
            u32 pathLen = 0;
            if (!take(&pathLen, sizeof(pathLen)) || pathLen == 0 || pathLen >= sizeof(string_path) ||
                pathLen > payloadSize - at)
                return;
            inc.path.assign((LPCSTR)payload + at, pathLen);
            at += pathLen;
            if (!take(&inc.hash, sizeof(inc.hash)))
                return;
        }
        parsed[fastKey] = std::move(entry);
    }
    if (at != payloadSize)
        return;

    s_manifest.swap(parsed);
    VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
        "VK manifest: loaded %u entries", header.count);
}

// ---------------------------------------------------------------------------
bool VK_ShaderCache::LookupPrepared(
    LPCSTR shaderName, LPCSTR rawSource, UINT rawLen,
    LPCSTR entryPoint, LPCSTR targetProfile,
    const xr_vector<std::pair<shared_str, shared_str>>& defines,
    u64& outFastKey, xr_string& outPreparedKey)
{
    outFastKey = 0;
    outPreparedKey.clear();

    // Same rule as ComputeKey: no verifiable compiler identity, no cache.
    const u32 compilerIdentity = ShaderCompilerVK.CompilerIdentity();
    if (!compilerIdentity)
        return false;
    const u32 optionFingerprint = ShaderCompilerVK.OptionFingerprint();

    // The shim runs over the raw top-level source with the shader's name (a
    // few rules are name-gated), so the name is part of what the prepared text
    // is a function of, next to the source bytes, defines, entry and profile.
    u64 fast = r5_hash_field(R5_FNV1A64_SEED, shaderName, (u32)xr_strlen(shaderName));
    fast = r5_hash_field(fast, rawSource, rawLen);
    fast = r5_hash_entry(fast, entryPoint);
    fast = r5_hash_field(fast, targetProfile, (u32)xr_strlen(targetProfile));
    fast = r5_hash_defines(fast, defines);
    fast = r5_fnv1a64(fast, &R5_DXC_CACHE_VERSION, sizeof(R5_DXC_CACHE_VERSION));
    fast = r5_fnv1a64(fast, &R5_SPV_CACHE_FORMAT, sizeof(R5_SPV_CACHE_FORMAT));
    fast = r5_fnv1a64(fast, &R5_MANIFEST_LAYOUT, sizeof(R5_MANIFEST_LAYOUT));
    fast = r5_fnv1a64(fast, &compilerIdentity, sizeof(compilerIdentity));
    fast = r5_fnv1a64(fast, &optionFingerprint, sizeof(optionFingerprint));
    outFastKey = fast;

    std::shared_ptr<const R5ManifestEntry> entry;
    {
        xrCriticalSectionGuard guard(s_manifestGuard);
        if (!s_manifestLoaded)
            r5_manifest_load_locked();
        auto it = s_manifest.find(fast);
        if (it != s_manifest.end())
            entry = it->second;
    }
    if (!entry)
    {
        s_manifestMiss.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Re-validated outside the lock: file lookups and the first hash of each
    // header are the slow part and must not serialise the workers.
    for (const VK_IncludeRef& inc : entry->includes)
    {
        u64 hash = 0;
        if (!r5_include_hash(inc.path, hash) || hash != inc.hash)
        {
            s_manifestStale.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    r5_key_to_hex(entry->preparedKey, outPreparedKey);
    s_manifestHit.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::RecordPrepared(u64 fastKey, const xr_string& preparedKey, const VK_IncludeClosure& includes)
{
    if (!fastKey || preparedKey.size() != 16 || !ShaderCompilerVK.CompilerIdentity())
        return;
    const u64 prepared = _strtoui64(preparedKey.c_str(), nullptr, 16);

    auto entry = std::make_shared<R5ManifestEntry>();
    entry->preparedKey = prepared;
    entry->includes = includes;

    xrCriticalSectionGuard guard(s_manifestGuard);
    if (!s_manifestLoaded)
        r5_manifest_load_locked();
    std::shared_ptr<const R5ManifestEntry>& slot = s_manifest[fastKey];
    if (slot && slot->preparedKey == prepared && slot->includes.size() == includes.size())
    {
        bool same = true;
        for (size_t i = 0; i < includes.size() && same; ++i)
            same = slot->includes[i].hash == includes[i].hash && slot->includes[i].path == includes[i].path;
        if (same)
            return; // a duplicate compile racing us, or a re-record: nothing new
    }
    slot = std::move(entry);
    s_manifestDirty = true;
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::FlushManifest()
{
    const u32 compilerIdentity = ShaderCompilerVK.CompilerIdentity();
    if (!compilerIdentity)
        return;

    xr_vector<u8> payload;
    u32 count = 0;
    {
        xrCriticalSectionGuard guard(s_manifestGuard);
        if (!s_manifestLoaded || !s_manifestDirty)
            return;
        s_manifestDirty = false;

        auto put = [&](const void* p, size_t n)
        {
            const u8* b = (const u8*)p;
            payload.insert(payload.end(), b, b + n);
        };
        for (const auto& kv : s_manifest)
        {
            const u64 fastKey = kv.first;
            const R5ManifestEntry& e = *kv.second;
            const u32 includeCount = (u32)e.includes.size();
            put(&fastKey, sizeof(fastKey));
            put(&e.preparedKey, sizeof(e.preparedKey));
            put(&includeCount, sizeof(includeCount));
            for (const VK_IncludeRef& inc : e.includes)
            {
                const u32 pathLen = (u32)inc.path.size();
                put(&pathLen, sizeof(pathLen));
                put(inc.path.data(), pathLen);
                put(&inc.hash, sizeof(inc.hash));
            }
            ++count;
        }
    }

    R5ManifestHeader header;
    memset(&header, 0, sizeof(header));
    header.magic = R5_MANIFEST_MAGIC;
    header.layout = R5_MANIFEST_LAYOUT;
    header.spvFormat = R5_SPV_CACHE_FORMAT;
    header.compilerIdentity = compilerIdentity;
    header.optionFingerprint = ShaderCompilerVK.OptionFingerprint();
    header.count = count;
    header.payloadSize = (u32)payload.size();
    header.payloadHash = r5_fnv1a64(R5_FNV1A64_SEED, payload.data(), payload.size());

    string_path path;
    r5_manifest_path(path);
    if (!WriteFileAtomic(path, &header, sizeof(header), payload.data(), (u32)payload.size()))
    {
        {
            xrCriticalSectionGuard guard(s_manifestGuard);
            s_manifestDirty = true; // retry at the next flush
        }
        VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
            "VK manifest: could not write %s - check appdata permissions", path);
        return;
    }
    VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
        "VK manifest: wrote %u entries (%u B); this run: %u warm hits (no dxc -P), %u stale, %u unknown",
        count, u32(payload.size() + sizeof(header)),
        s_manifestHit.load(std::memory_order_relaxed), s_manifestStale.load(std::memory_order_relaxed),
        s_manifestMiss.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::InvalidateSources()
{
    {
        xrCriticalSectionGuard guard(s_includeMemoGuard);
        s_includeHashes.clear();
    }
    xrCriticalSectionGuard guard(s_fileHashGuard);
    s_fileHashes.clear();
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::Shutdown()
{
    FlushManifest();
    {
        xrCriticalSectionGuard guard(s_manifestGuard);
        s_manifest.clear();
        s_manifestLoaded = false;
        s_manifestDirty = false;
    }
    InvalidateSources();
    s_manifestHit.store(0, std::memory_order_relaxed);
    s_manifestStale.store(0, std::memory_order_relaxed);
    s_manifestMiss.store(0, std::memory_order_relaxed);
}
