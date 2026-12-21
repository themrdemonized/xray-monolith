// vkShaderCache.cpp : On-disk SPIR-V cache. Keys are content hashes of the
// already-flattened prepared source (see CShaderCompilerVK::Prepare), so
// they stay stable across runs and processes; paths resolve under
// $app_data_root$.

#include "stdafx.h"
#include "vkShaderCache.h"
#include "FS.h"
#include "vkLog.h"
#include "vkHash.h"
#include "vkShaderCompiler.h" // ShaderCompilerVK.CompilerIdentity()/OptionFingerprint()
#include "vkConstantTable.h"  // r5_spv_module_create, VK_ConstantTable::StashModule
#include <spirv_reflect.h>
#include <io.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>

// Compiler and binding-model epoch, folded into every cache key. Cached SPIR-V bakes in the DXC codegen
// and the reflected binding layout. ShaderCompilerVK already answers for the DXC build, its fixed
// argument set and the content hashes of the shim, SPIR-V post-pass and compiler units
// (r5_dxc_file_identity / r5_dxc_option_fingerprint in vkShaderCompiler.cpp, folded in below). Those
// hashes are also in the manifest's fast key, which hashes the raw source and cannot see a rule edit in
// CShaderShimVK::Apply (it runs before Prepare()'s DXC preprocessing pass), so such an edit cannot reuse
// older bytes. Bump this constant only for what those hashes do not see: a changed meaning of a key
// field, or an invalidation wanted without a rebuild. The value only has to differ from every earlier one.
static const u32 R5_DXC_CACHE_VERSION = 20261221;

// The cache key hash is the fixed FNV-1a-64 of vkHash.h, not the exported crc32(): that one switches
// between a hardware and a table algorithm by CPU, so a key built from it would differ between machines
// sharing a shaders_cache, and 32 bits is too narrow for a few thousand variants plus mod overlays.
// A change to any vk_hash result needs an R5_DXC_CACHE_VERSION bump.

// 16 lowercase hex digits, fixed width. The key must be lowercase: FS.w_open lowercases the path before
// opening and w_close registers that lowered name, so an uppercase key would store a file under a name
// FS.exist never matches. Hand-rolled rather than printf %llx because the engine's formatter rides the
// legacy CRT, which may reject newer length modifiers.
static void r5_key_to_hex(u64 key, xr_string& out)
{
    static const char digits[] = "0123456789abcdef";
    char hex[17];
    for (int i = 15; i >= 0; --i, key >>= 4)
        hex[i] = digits[key & 0xF];
    hex[16] = 0;
    out = hex;
}

// On-disk layout of one cached module: this header, then `size` bytes of SPIR-V. A file the header does
// not vouch for is a cache miss, never data: a truncated write, a bit-rotted sector or a raw-SPIR-V file
// (which starts with the SPIR-V magic, not R5_SPV_CACHE_MAGIC) fails the check and the shader
// recompiles. R5_SPV_CACHE_FORMAT is the layout/validation epoch: bump it when the header, the checks,
// the key derivation or the SPIR-V a key stands for change, so files written by old rules are never read
// under new ones. The manifest folds it in too, so it is the one constant to bump.
// Epoch 2: 64-bit FNV-1a keys (<16 hex>.spv).
static const u32 R5_SPV_CACHE_MAGIC = 0x43533552; // "R5SC"
static const u32 R5_SPV_CACHE_FORMAT = 2;
static const u32 R5_SPIRV_MAGIC = 0x07230203;

// Upper bound on any cache file read into memory. Real files are a few MB; this only stops a corrupt or
// foreign file from asking for a huge allocation.
static const long R5_CACHE_FILE_MAX_BYTES = 512L * 1024 * 1024;

struct R5SpvCacheHeader
{
    u32 magic;      // R5_SPV_CACHE_MAGIC
    u32 format;     // R5_SPV_CACHE_FORMAT
    u32 size;       // payload bytes that follow
    u32 hash;       // r5_spv_payload_hash of the payload
};

// Fixed FNV-1a-32 over the payload, not the exported crc32() (CPU-dependent algorithm; same reason as
// the cache key hash).
static u32 r5_spv_payload_hash(const void* data, u32 size)
{
    return vk_hash::Fnv1a32(data, size);
}

// Every variable-length field is length-prefixed before its bytes: back-to-back variable-length fields
// could otherwise let two different inputs land on the same boundary split (preparedLen N with entry
// "main" and preparedLen N+4 with entry "" hash the same bytes in the same order).
static u64 r5_hash_field(u64 hash, const void* data, u32 len)
{
    hash = vk_hash::Fnv1a64(&len, sizeof(len), hash);
    return len ? vk_hash::Fnv1a64(data, len, hash) : hash;
}

// The entry point name, plus a marker for every name other than "main". Those compile with
// -fspv-entrypoint-name=main (r5_build_codegen_args), so the module carries the name main and the key
// must record the rename.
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

// Hashed in the exact order Prepare() emitted them to DXC, never sorted: two variants that differ only in
// which of two mutually exclusive defines came first are different compiles and must not collide. The
// value hashes as r5_build_defines emits it to DXC (`-D<name>=<value>`, an empty value stays empty), so
// the key reflects what was compiled. Shared by ComputeKey and the manifest's fast key so the two agree
// on what a define set means.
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
    // ShaderCompilerVK could not establish which dxcompiler.dll produced (or will produce) this bytecode
    // (r5_dxc_file_identity in vkShaderCompiler.cpp). Folding in 0 would let a DLL that fails to hash on one
    // run collide with a different DLL that fails to hash on another. Leaving outKey empty disables the
    // on-disk cache for this shader (Load/Store no-op on an empty key) until the identity is known.
    const u32 compilerIdentity = ShaderCompilerVK.CompilerIdentity();
    if (!compilerIdentity)
    {
        outKey.clear();
        return;
    }

    // preparedSource is Prepare()'s retained output: every #include resolved and inlined, both shim passes
    // applied. Hashing it folds in the whole include closure, so a mod's shared header invalidates every
    // shader that pulls it in without a second walk of the includes.
    u64 key = r5_hash_field(vk_hash::kFnv64Offset, preparedSource, preparedLen);
    key = r5_hash_entry(key, entryPoint);
    key = r5_hash_field(key, targetProfile, (u32)xr_strlen(targetProfile));
    key = r5_hash_defines(key, defines);
    key = vk_hash::Fnv1a64(&R5_DXC_CACHE_VERSION, sizeof(R5_DXC_CACHE_VERSION), key);

    // dxcompiler.dll's identity and this build's effective DXC argument set (canonical flags, binding-shift
    // table, latched unknown-image-format acceptance), both settled once by ShaderCompilerVK at Initialize()
    // (r5_dxc_file_identity / r5_dxc_option_fingerprint). They change by themselves whenever the loaded
    // compiler or the option set differs, unlike R5_DXC_CACHE_VERSION.
    const u32 optionFingerprint = ShaderCompilerVK.OptionFingerprint();
    key = vk_hash::Fnv1a64(&compilerIdentity, sizeof(compilerIdentity), key);
    key = vk_hash::Fnv1a64(&optionFingerprint, sizeof(optionFingerprint), key);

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
    // A module parked by an earlier hit that nothing parsed must not outlive the next load on this thread.
    VK_ConstantTable::StashModule(nullptr);

    // Read the file system directly, not through FS.exist / FS.r_open: those answer from the VFS registry,
    // which is built for game data and has not scanned this private directory, so a file that is on disk
    // would report missing and every shader would recompile on every launch. update_path above only
    // resolves $app_data_root$.
    FILE* f = fopen(cachePath, "rb");
    if (!f) return nullptr;

    fseek(f, 0, SEEK_END);
    const long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize < (long)(sizeof(R5SpvCacheHeader) + 4) || fileSize > R5_CACHE_FILE_MAX_BYTES)
    {
        fclose(f);
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK Cache: %s is %ld bytes, not a plausible cached module - recompiling", cacheKey, fileSize);
        return nullptr;
    }

    void* data = xr_malloc((u32)fileSize);
    if (!data)
    {
        fclose(f);
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK Cache: out of memory reading %s (%ld bytes) - recompiling", cacheKey, fileSize);
        return nullptr;
    }
    const size_t got = fread(data, 1, (size_t)fileSize, f);
    fclose(f);

    if (got != (size_t)fileSize)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK Cache: short read of %s (%u of %u)", cacheKey, u32(got), u32(fileSize));
        xr_free(data);
        return nullptr;
    }

    // Everything below is a cache miss on failure: the caller recompiles and Store overwrites this key.
    // Nothing that fails a check reaches vkCreateShaderModule.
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

    // Structural check before the bytes can reach vkCreateShaderModule: the hash proves the bytes are the
    // ones written, this proves a module the reflection (and so the driver) can parse. The parsed module is
    // kept: the Parse that follows on this buffer picks it up from the per-thread slot, so a warm hit parses
    // the SPIR-V once.
    R5_SpvModulePtr probe;
    if (!reject)
    {
        probe = r5_spv_module_create(payload, header.size);
        if (!probe)
            reject = "spirv-reflect refused the module";
    }

    if (reject)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK Cache: rejected %s (%s) - recompiling", cacheKey, reject);
        xr_free(data);
        return nullptr;
    }

    // Hand back the SPIR-V alone, at the start of the allocation the caller will xr_free.
    memmove(data, payload, header.size);
    outSize = header.size;
    VK_ConstantTable::StashModule(std::move(probe));
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        "VK Cache: hit %s (%u bytes)", cacheKey, outSize);
    return data;
}

// ---------------------------------------------------------------------------
bool VK_ShaderCache::Contains(LPCSTR cacheKey)
{
    if (!cacheKey || !cacheKey[0])
        return false;

    string_path cachePath;
    FS.update_path(cachePath, "$app_data_root$", "shaders_cache\\vk\\");
    xr_strcat(cachePath, cacheKey);
    xr_strcat(cachePath, ".spv");

    FILE* f = fopen(cachePath, "rb");
    if (!f)
        return false;
    R5SpvCacheHeader header;
    const bool gotHeader = 1 == fread(&header, sizeof(header), 1, f);
    fseek(f, 0, SEEK_END);
    const long fileSize = ftell(f);
    fclose(f);

    return gotHeader && header.magic == R5_SPV_CACHE_MAGIC && header.format == R5_SPV_CACHE_FORMAT &&
           header.size >= 4 && 0 == (header.size & 3) && fileSize == long(sizeof(header) + header.size);
}

// ---------------------------------------------------------------------------
// Writes head then body to `path` so a reader never sees a partial file: the bytes go to a per-process,
// per-thread temp file beside it (shader workers store concurrently, and two threads writing the same key
// must not share a temp file), then one MoveFileEx replaces the destination. A crash mid-write leaves the
// old file (or none) plus a stray .tmp, never a truncated destination. With `durable` the temp file is
// also forced to disk and the rename written through (for a file with no integrity check of its own,
// e.g. pipeline.cache); without it a power loss can leave a short file under the real name, which the
// .spv header + hash check rejects as a miss.
bool VK_ShaderCache::WriteFileAtomic(LPCSTR path, const void* head, u32 headSize,
    const void* body, u32 bodySize, bool durable)
{
    string_path tmp;
    xr_sprintf(tmp, sizeof(tmp), "%s.tmp%lu.%lu", path,
        (unsigned long)::GetCurrentProcessId(), (unsigned long)::GetCurrentThreadId());

    // Creates shaders_cache\vk\ when it is missing.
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
    // Written like Load reads it: straight through the C runtime, never confirmed with FS.exist() (a VFS
    // registry lookup that reports failure for a file that was written correctly). Header and payload go out
    // through a temp file and an atomic rename, so an interrupted write cannot leave a truncated module.
    R5SpvCacheHeader header;
    header.magic = R5_SPV_CACHE_MAGIC;
    header.format = R5_SPV_CACHE_FORMAT;
    header.size = size;
    header.hash = r5_spv_payload_hash(data, size);
    if (!WriteFileAtomic(cachePath, &header, sizeof(header), data, size))
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK Cache: could not write %s - check appdata permissions", cachePath);
        return;
    }
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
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
    u64 payloadHash;     // vk_hash::Fnv1a64 of the payload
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
    // Held across snapshot-and-write in FlushManifest (taken BEFORE s_manifestGuard, never
    // the reverse), so two flushers - the main thread's and the recipe thread's - cannot
    // rename an older snapshot over a newer one.
    xrCriticalSection s_manifestWriteGuard;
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
    //	Search order matches R4's includer (r4.cpp `class includer : public ID3DInclude`): the
    //	getShaderPath() (r3/) prefix first, then the literal include text against the $game_shaders$ root. R4
    //	has no third "shared\" tier.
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
        hash = vk_hash::Fnv1a64(bytes, len);
    else
    {
        IReader* file = FS.r_open(fullPath);
        if (!file)
            return false;
        hash = vk_hash::Fnv1a64(file->pointer(), (size_t)file->length());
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
// Whole-file read buffer for the manifest and recipe files. xr_malloc returns null on failure (the
// same contract LoadPath relies on), which xr_vector's value-initialisation would write through, so
// a failed allocation reads as a cache miss.
struct R5XrFree
{
    void operator()(u8* p) const { void* raw = p; xr_free(raw); }
};
using R5FileBuffer = std::unique_ptr<u8, R5XrFree>;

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
    if (fileSize < (long)sizeof(R5ManifestHeader) || fileSize > R5_CACHE_FILE_MAX_BYTES)
    {
        fclose(f);
        return;
    }
    const size_t byteCount = (size_t)fileSize;
    R5FileBuffer bytes((u8*)xr_malloc(byteCount));
    if (!bytes)
    {
        fclose(f);
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK Cache: out of memory reading the manifest (%ld bytes) - starting cold", fileSize);
        return;
    }
    const size_t got = fread(bytes.get(), 1, byteCount, f);
    fclose(f);
    if (got != byteCount)
        return;

    R5ManifestHeader header;
    memcpy(&header, bytes.get(), sizeof(header));
    const u8* payload = bytes.get() + sizeof(header);
    const size_t payloadSize = byteCount - sizeof(header);
    if (header.magic != R5_MANIFEST_MAGIC || header.layout != R5_MANIFEST_LAYOUT ||
        header.spvFormat != R5_SPV_CACHE_FORMAT ||
        header.compilerIdentity != ShaderCompilerVK.CompilerIdentity() ||
        header.optionFingerprint != ShaderCompilerVK.OptionFingerprint() ||
        header.payloadSize != payloadSize ||
        header.payloadHash != vk_hash::Fnv1a64(payload, payloadSize))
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
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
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
    u64 fast = r5_hash_field(vk_hash::kFnv64Offset, shaderName, (u32)xr_strlen(shaderName));
    fast = r5_hash_field(fast, rawSource, rawLen);
    fast = r5_hash_entry(fast, entryPoint);
    fast = r5_hash_field(fast, targetProfile, (u32)xr_strlen(targetProfile));
    fast = r5_hash_defines(fast, defines);
    fast = vk_hash::Fnv1a64(&R5_DXC_CACHE_VERSION, sizeof(R5_DXC_CACHE_VERSION), fast);
    fast = vk_hash::Fnv1a64(&R5_SPV_CACHE_FORMAT, sizeof(R5_SPV_CACHE_FORMAT), fast);
    fast = vk_hash::Fnv1a64(&R5_MANIFEST_LAYOUT, sizeof(R5_MANIFEST_LAYOUT), fast);
    fast = vk_hash::Fnv1a64(&compilerIdentity, sizeof(compilerIdentity), fast);
    fast = vk_hash::Fnv1a64(&optionFingerprint, sizeof(optionFingerprint), fast);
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

// ===========================================================================
// Shader recipes (see vkShaderCache.h)
//
// Locking: s_recipeGuard is a leaf lock like the manifest's - held for map work
// and the one-time file read, never across DXC or a compile callback. A pass
// works on a copy of the store (snapshot), so nothing is held while it compiles.
// s_recipeWriteGuard serialises the file write (taken BEFORE s_recipeGuard,
// never the reverse), as s_manifestWriteGuard does for the manifest.
// ===========================================================================

static const u32 R5_RECIPE_MAGIC = 0x52533552; // "R5SR"
// Layout epoch of the recipe file. Deliberately NOT tied to R5_SPV_CACHE_FORMAT,
// R5_DXC_CACHE_VERSION or the compiler fingerprint: a recipe is a request, not a
// result, and outliving those changes is its purpose.
// 2: each define set also carries the session in which the game last asked for it,
//    and the header the last session that loaded a level. Layout 1 still loads,
//    with every set counted as asked for in the current session.
static const u32 R5_RECIPE_LAYOUT = 2;
static const u32 R5_RECIPE_LAYOUT_V1 = 1;
// The background pass replays a define set only if the game asked for it within the
// last R5_RECIPE_ACTIVE_SESSIONS sessions (this one included); its recipes are dropped
// once it has gone R5_RECIPE_EXPIRE_SESSIONS without a request. Between the two they
// stay in the store untouched, so switching a quality setting back and forth does not
// lose them, while a setting abandoned for good stops costing background CPU and disk.
static const u32 R5_RECIPE_ACTIVE_SESSIONS = 5;
static const u32 R5_RECIPE_EXPIRE_SESSIONS = 30;
static const u32 R5_RECIPE_CAP = 4096;
static const u32 R5_RECIPE_MAX_STRING = 1u << 16;
static const u32 R5_RECIPE_MAX_PAIRS = 4096;

struct R5RecipeHeader
{
    u32 magic;
    u32 layout;
    u32 setCount;    // define sets in the payload
    u32 recipeCount;
    u32 payloadSize; // bytes that follow the header
    u32 session;     // layout 2: last session that loaded a level and wrote this file; layout 1: zero
    u64 payloadHash; // vk_hash::Fnv1a64 of the payload
};

namespace
{
    struct R5RecipeSlot
    {
        VK_ShaderRecipe recipe;
        u64 seq = 0; // recency: larger = asked for more recently
    };

    xrCriticalSection s_recipeGuard;
    xrCriticalSection s_recipeWriteGuard;
    xr_unordered_map<u64, R5RecipeSlot> s_recipes;
    // Define sets by content hash, so the dozens of recipes that share one set
    // hold (and write) it once.
    xr_unordered_map<u64, std::shared_ptr<const VK_RecipeDefines>> s_recipeSets;
    u64 s_recipeSeq = 0;
    bool s_recipesLoaded = false;
    bool s_recipesDirty = false;

    // Session bookkeeping (all under s_recipeGuard except s_levelLoaded). The current
    // session is one past the last one the file recorded; it only becomes the recorded
    // one when a level loaded (s_levelLoaded, set by StartRecipeWarm), so a process
    // that never got that far does not age every define set.
    u32 s_recipeSession = 1;
    u32 s_persistedSession = 0;
    xr_unordered_map<u64, u32> s_setLastRequested; // define-set hash -> session the game last asked for it
    bool s_stampsDirty = false;                    // a stamp changed; the file is rewritten off the main thread
    std::atomic<bool> s_levelLoaded{false};
}

// Same bytes in the same order as r5_hash_defines over the shared_str form of the
// set, so a recipe hashes alike whether it was just recorded or read back.
static u64 r5_recipe_defines_hash(const VK_RecipeDefines& defines)
{
    u64 key = vk_hash::kFnv64Offset;
    for (const auto& d : defines)
    {
        key = r5_hash_field(key, d.first.data(), (u32)d.first.size());
        key = r5_hash_field(key, d.second.data(), (u32)d.second.size());
    }
    return key;
}

static u64 r5_recipe_id(LPCSTR name, LPCSTR source, LPCSTR ext, LPCSTR target, LPCSTR entry, u64 definesHash)
{
    u64 key = vk_hash::kFnv64Offset;
    LPCSTR const fields[] = {name, source, ext, target, entry};
    for (LPCSTR field : fields)
        key = r5_hash_field(key, field, (u32)xr_strlen(field));
    return vk_hash::Fnv1a64(&definesHash, sizeof(definesHash), key);
}

// The extension the resource manager and the corpus loaders give each stage.
static LPCSTR r5_recipe_ext_for_target(LPCSTR target)
{
    if (target[1] != 's')
        return nullptr;
    switch (target[0])
    {
    case 'v': return ".vs";
    case 'p': return ".ps";
    case 'g': return ".gs";
    case 'h': return ".hs";
    case 'd': return ".ds";
    case 'c': return ".cs";
    }
    return nullptr;
}

static void r5_recipes_path(string_path& path)
{
    FS.update_path(path, "$app_data_root$", "shaders_cache\\vk\\recipes.v1");
}

// Parses a verified payload. FALSE on anything out of range, leaving the outputs
// to be discarded by the caller.
static bool r5_recipes_parse(const R5RecipeHeader& header, const u8* payload, size_t payloadSize, u32 currentSession,
    xr_unordered_map<u64, R5RecipeSlot>& outRecipes,
    xr_unordered_map<u64, std::shared_ptr<const VK_RecipeDefines>>& outSets,
    xr_unordered_map<u64, u32>& outStamps, u64& outMaxSeq)
{
    size_t at = 0;
    auto take = [&](void* dst, size_t n) -> bool
    {
        if (n > payloadSize - at)
            return false;
        memcpy(dst, payload + at, n);
        at += n;
        return true;
    };
    auto takeString = [&](xr_string& out) -> bool
    {
        u32 len = 0;
        if (!take(&len, sizeof(len)) || len > R5_RECIPE_MAX_STRING || len > payloadSize - at)
            return false;
        out.assign((LPCSTR)payload + at, len);
        at += len;
        return true;
    };

    xr_vector<std::shared_ptr<const VK_RecipeDefines>> sets;
    sets.reserve(header.setCount);
    for (u32 i = 0; i < header.setCount; ++i)
    {
        u32 pairCount = 0;
        if (!take(&pairCount, sizeof(pairCount)) || pairCount > R5_RECIPE_MAX_PAIRS)
            return false;
        auto set = std::make_shared<VK_RecipeDefines>();
        set->resize(pairCount);
        for (auto& d : *set)
            if (!takeString(d.first) || d.first.empty() || !takeString(d.second))
                return false;
        u32 lastRequested = currentSession; // layout 1 carried none: count it as recent
        if (header.layout != R5_RECIPE_LAYOUT_V1 && !take(&lastRequested, sizeof(lastRequested)))
            return false;
        const u64 setHash = r5_recipe_defines_hash(*set);
        outSets[setHash] = set;
        outStamps[setHash] = lastRequested;
        sets.push_back(std::move(set));
    }

    outMaxSeq = 0;
    for (u32 i = 0; i < header.recipeCount; ++i)
    {
        R5RecipeSlot slot;
        u32 setIndex = 0;
        if (!take(&slot.seq, sizeof(slot.seq)) || !take(&setIndex, sizeof(setIndex)) || setIndex >= sets.size() ||
            !takeString(slot.recipe.name) || !takeString(slot.recipe.source) || !takeString(slot.recipe.ext) ||
            !takeString(slot.recipe.target) || !takeString(slot.recipe.entry) ||
            slot.recipe.name.empty() || slot.recipe.source.empty() || slot.recipe.ext.empty() ||
            slot.recipe.target.empty() || slot.recipe.entry.empty())
            return false;
        slot.recipe.defines = sets[setIndex];
        slot.recipe.id = r5_recipe_id(slot.recipe.name.c_str(), slot.recipe.source.c_str(), slot.recipe.ext.c_str(),
            slot.recipe.target.c_str(), slot.recipe.entry.c_str(), r5_recipe_defines_hash(*slot.recipe.defines));
        outMaxSeq = std::max(outMaxSeq, slot.seq);
        R5RecipeSlot& dst = outRecipes[slot.recipe.id];
        if (dst.recipe.id == 0 || dst.seq < slot.seq)
            dst = std::move(slot);
    }
    return at == payloadSize;
}

// Reads the recipe file into the store. Caller holds s_recipeGuard. Every failure
// leaves the store empty.
static void r5_recipes_load_locked()
{
    s_recipesLoaded = true;
    s_recipes.clear();
    s_recipeSets.clear();
    s_setLastRequested.clear();
    s_recipeSeq = 0;
    s_recipeSession = 1;
    s_persistedSession = 0;

    string_path path;
    r5_recipes_path(path);
    FILE* f = fopen(path, "rb");
    if (!f)
        return;
    fseek(f, 0, SEEK_END);
    const long fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    const size_t byteCount = (fileSize > 0 && fileSize <= R5_CACHE_FILE_MAX_BYTES) ? (size_t)fileSize : 0;
    R5FileBuffer bytes;
    if (byteCount)
    {
        bytes.reset((u8*)xr_malloc(byteCount));
        if (!bytes)
        {
            fclose(f);
            RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
                "VK recipes: out of memory reading the recipe file (%ld bytes) - starting empty", fileSize);
            return;
        }
    }
    const size_t got = byteCount ? fread(bytes.get(), 1, byteCount, f) : 0;
    fclose(f);

    LPCSTR reject = nullptr;
    R5RecipeHeader header{};
    xr_unordered_map<u64, R5RecipeSlot> recipes;
    xr_unordered_map<u64, std::shared_ptr<const VK_RecipeDefines>> sets;
    xr_unordered_map<u64, u32> stamps;
    u64 maxSeq = 0;
    u32 persisted = 0;
    if (byteCount < sizeof(header) || got != byteCount)
        reject = "unreadable or too short";
    else
    {
        memcpy(&header, bytes.get(), sizeof(header));
        const u8* payload = bytes.get() + sizeof(header);
        const size_t payloadSize = byteCount - sizeof(header);
        if (header.layout == R5_RECIPE_LAYOUT)
            persisted = header.session;
        if (header.magic != R5_RECIPE_MAGIC || (header.layout != R5_RECIPE_LAYOUT && header.layout != R5_RECIPE_LAYOUT_V1))
            reject = "foreign file or layout epoch mismatch";
        else if (header.payloadSize != payloadSize || header.recipeCount > R5_RECIPE_CAP ||
                 header.setCount > R5_RECIPE_CAP)
            reject = "size or count out of range";
        else if (header.payloadHash != vk_hash::Fnv1a64(payload, payloadSize))
            reject = "payload hash mismatch";
        else if (!r5_recipes_parse(header, payload, payloadSize, persisted + 1, recipes, sets, stamps, maxSeq))
            reject = "malformed payload";
    }
    if (reject)
    {
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK recipes: rejected %s (%s) - starting empty", path, reject);
        return;
    }

    s_recipes.swap(recipes);
    s_recipeSets.swap(sets);
    s_setLastRequested.swap(stamps);
    s_recipeSeq = maxSeq;
    s_persistedSession = persisted;
    s_recipeSession = persisted + 1;
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        "VK recipes: loaded %u recipes (%u define sets), session %u", header.recipeCount, header.setCount,
        s_recipeSession);
}

// ---------------------------------------------------------------------------
bool VK_ShaderCache::RecordRecipe(
    LPCSTR name, LPCSTR source, LPCSTR ext, LPCSTR targetProfile, LPCSTR entryPoint,
    const xr_vector<std::pair<shared_str, shared_str>>& defines)
{
    if (!name || !name[0] || !targetProfile || !targetProfile[0] || !entryPoint || !entryPoint[0])
        return false;
    if (!ext || !ext[0])
    {
        ext = r5_recipe_ext_for_target(targetProfile);
        if (!ext)
            return false;
    }
    xr_string derivedSource;
    if (!source || !source[0])
    {
        const char* paren = strchr(name, '(');
        derivedSource.assign(name, paren ? size_t(paren - name) : xr_strlen(name));
        if (derivedSource.empty())
            return false;
        source = derivedSource.c_str();
    }

    // A define without a name cannot be replayed and the loader rejects a file
    // holding one, so it is left out of the record. The hash walks the same
    // filtered list and the same bytes as r5_recipe_defines_hash over what is
    // stored, so the id computed here is the id the file reloads to.
    const auto namedDefine = [](const std::pair<shared_str, shared_str>& d)
    {
        LPCSTR n = d.first.c_str();
        return n && n[0];
    };
    u64 definesHash = vk_hash::kFnv64Offset;
    for (const auto& d : defines)
    {
        if (!namedDefine(d))
            continue;
        LPCSTR value = d.second.c_str();
        if (!value)
            value = "";
        definesHash = r5_hash_field(definesHash, d.first.c_str(), (u32)d.first.size());
        definesHash = r5_hash_field(definesHash, value, (u32)xr_strlen(value));
    }
    const u64 id = r5_recipe_id(name, source, ext, targetProfile, entryPoint, definesHash);

    xrCriticalSectionGuard guard(s_recipeGuard);
    if (!s_recipesLoaded)
        r5_recipes_load_locked();

    // The game asked for this define set in this session. The recipe thread never
    // records, but its replays must not keep a set alive if it ever did.
    if (!OnRecipeThread())
    {
        u32& lastRequested = s_setLastRequested[definesHash];
        if (lastRequested != s_recipeSession)
        {
            lastRequested = s_recipeSession;
            s_stampsDirty = true;
        }
    }

    const auto known = s_recipes.find(id);
    if (known != s_recipes.end())
    {
        // Recency only: not worth a rewrite of the file by itself.
        known->second.seq = ++s_recipeSeq;
        return false;
    }

    std::shared_ptr<const VK_RecipeDefines>& set = s_recipeSets[definesHash];
    if (!set)
    {
        auto copy = std::make_shared<VK_RecipeDefines>();
        copy->reserve(defines.size());
        for (const auto& d : defines)
            if (namedDefine(d))
                copy->emplace_back(d.first.c_str(), d.second.c_str() ? d.second.c_str() : "");
        set = std::move(copy);
    }

    R5RecipeSlot& slot = s_recipes[id];
    slot.recipe.id = id;
    slot.recipe.name = name;
    slot.recipe.source = source;
    slot.recipe.ext = ext;
    slot.recipe.target = targetProfile;
    slot.recipe.entry = entryPoint;
    slot.recipe.defines = set;
    slot.seq = ++s_recipeSeq;
    s_recipesDirty = true;

    // Over the cap: the least recently asked-for falls off.
    while (s_recipes.size() > R5_RECIPE_CAP)
    {
        auto oldest = s_recipes.begin();
        for (auto it = s_recipes.begin(); it != s_recipes.end(); ++it)
            if (it->second.seq < oldest->second.seq)
                oldest = it;
        s_recipes.erase(oldest);
    }
    return true;
}

// What a pass found in the store (see r5_recipes_snapshot).
struct R5RecipeSelection
{
    u32 known = 0;        // recipes in the store when the pass began
    u32 staleSkipped = 0; // define set not asked for in the last R5_RECIPE_ACTIVE_SESSIONS: kept, not replayed
    u32 expired = 0;      // define set not asked for in the last R5_RECIPE_EXPIRE_SESSIONS: dropped now
    u32 session = 0;
};

// Copy of the store, most recently asked-for first: those are the shaders the
// game is likeliest to want next. Recipes of a define set the game has not asked
// for lately are left out, and those of a long-abandoned one are dropped here.
static void r5_recipes_snapshot(xr_vector<VK_ShaderRecipe>& out, R5RecipeSelection& selection)
{
    xr_vector<std::pair<u64, VK_ShaderRecipe>> ordered;
    {
        xrCriticalSectionGuard guard(s_recipeGuard);
        if (!s_recipesLoaded)
            r5_recipes_load_locked();
        selection = R5RecipeSelection();
        selection.known = (u32)s_recipes.size();
        selection.session = s_recipeSession;
        ordered.reserve(s_recipes.size());

        // One hash per distinct set, not per recipe.
        xr_unordered_map<const VK_RecipeDefines*, u32> ageOfSet;
        xr_vector<u64> expired;
        for (const auto& kv : s_recipes)
        {
            const VK_RecipeDefines* set = kv.second.recipe.defines.get();
            auto cached = ageOfSet.find(set);
            if (cached == ageOfSet.end())
            {
                // A set with no stamp cannot be told from a fresh one: count it as asked for now.
                const auto stamp = s_setLastRequested.find(r5_recipe_defines_hash(*set));
                const u32 last = (stamp != s_setLastRequested.end()) ? stamp->second : s_recipeSession;
                cached = ageOfSet.emplace(set, s_recipeSession > last ? s_recipeSession - last : 0).first;
            }
            const u32 age = cached->second;
            if (age >= R5_RECIPE_EXPIRE_SESSIONS)
                expired.push_back(kv.first);
            else if (age >= R5_RECIPE_ACTIVE_SESSIONS)
                ++selection.staleSkipped;
            else
                ordered.emplace_back(kv.second.seq, kv.second.recipe);
        }
        for (u64 id : expired)
            s_recipes.erase(id);
        selection.expired = (u32)expired.size();
        if (!expired.empty())
            s_recipesDirty = true;
    }
    std::sort(ordered.begin(), ordered.end(),
        [](const auto& a, const auto& b) { return a.first > b.first; });
    out.clear();
    out.reserve(ordered.size());
    for (auto& o : ordered)
        out.push_back(std::move(o.second));
}

static void r5_recipes_drop(u64 id)
{
    xrCriticalSectionGuard guard(s_recipeGuard);
    if (s_recipes.erase(id))
        s_recipesDirty = true;
}

// Writes the store when recipes were added or dropped. `withStamps` also writes it
// when only a define set's last-asked session (or the session counter) changed: those
// change once per set per run, on the main thread's first request, so only the
// recipe thread and Shutdown pay for the rewrite.
static void r5_recipes_flush(bool withStamps)
{
    xrCriticalSectionGuard writeGuard(s_recipeWriteGuard);

    xr_vector<u8> payload;
    u32 setCount = 0;
    u32 recipeCount = 0;
    u32 sessionToWrite = 0;
    {
        xrCriticalSectionGuard guard(s_recipeGuard);
        // A session counts once a level loaded; before that the file keeps the one it had.
        const bool counted = s_levelLoaded.load(std::memory_order_acquire);
        sessionToWrite = counted ? s_recipeSession : s_recipeSession - 1;
        const bool stampsDue = withStamps && (s_stampsDirty || sessionToWrite != s_persistedSession);
        if (!s_recipesLoaded || !(s_recipesDirty || stampsDue))
            return;
        s_recipesDirty = false;
        s_stampsDirty = false;

        auto put = [&](const void* p, size_t n)
        {
            const u8* b = (const u8*)p;
            payload.insert(payload.end(), b, b + n);
        };
        auto putString = [&](const xr_string& s)
        {
            const u32 len = (u32)s.size();
            put(&len, sizeof(len));
            put(s.data(), len);
        };

        // Each distinct set once, in first-use order; recipes name theirs by index.
        xr_unordered_map<const VK_RecipeDefines*, u32> setIndex;
        xr_vector<const VK_RecipeDefines*> setOrder;
        for (const auto& kv : s_recipes)
        {
            const VK_RecipeDefines* set = kv.second.recipe.defines.get();
            if (setIndex.emplace(set, (u32)setOrder.size()).second)
                setOrder.push_back(set);
        }
        for (const VK_RecipeDefines* set : setOrder)
        {
            const u32 pairCount = (u32)set->size();
            put(&pairCount, sizeof(pairCount));
            for (const auto& d : *set)
            {
                putString(d.first);
                putString(d.second);
            }
            const auto stamp = s_setLastRequested.find(r5_recipe_defines_hash(*set));
            const u32 lastRequested = (stamp != s_setLastRequested.end()) ? stamp->second : s_recipeSession;
            put(&lastRequested, sizeof(lastRequested));
        }
        for (const auto& kv : s_recipes)
        {
            const R5RecipeSlot& slot = kv.second;
            const u32 index = setIndex[slot.recipe.defines.get()];
            put(&slot.seq, sizeof(slot.seq));
            put(&index, sizeof(index));
            putString(slot.recipe.name);
            putString(slot.recipe.source);
            putString(slot.recipe.ext);
            putString(slot.recipe.target);
            putString(slot.recipe.entry);
        }
        setCount = (u32)setOrder.size();
        recipeCount = (u32)s_recipes.size();

        // A set only the table holds belongs to a recipe that was dropped or evicted.
        for (auto it = s_recipeSets.begin(); it != s_recipeSets.end();)
            it = (it->second.use_count() == 1) ? s_recipeSets.erase(it) : std::next(it);
        for (auto it = s_setLastRequested.begin(); it != s_setLastRequested.end();)
            it = s_recipeSets.count(it->first) ? std::next(it) : s_setLastRequested.erase(it);
    }

    R5RecipeHeader header{};
    memset(&header, 0, sizeof(header));
    header.magic = R5_RECIPE_MAGIC;
    header.layout = R5_RECIPE_LAYOUT;
    header.setCount = setCount;
    header.recipeCount = recipeCount;
    header.payloadSize = (u32)payload.size();
    header.session = sessionToWrite;
    header.payloadHash = vk_hash::Fnv1a64(payload.data(), payload.size());

    string_path path;
    r5_recipes_path(path);
    if (!VK_ShaderCache::WriteFileAtomic(path, &header, sizeof(header), payload.data(), (u32)payload.size()))
    {
        {
            xrCriticalSectionGuard guard(s_recipeGuard);
            s_recipesDirty = true; // retry at the next flush
        }
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK recipes: could not write %s - check appdata permissions", path);
        return;
    }
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        "VK recipes: wrote %u recipes, %u define sets (%u B)", recipeCount, setCount,
        u32(payload.size() + sizeof(header)));
    xrCriticalSectionGuard guard(s_recipeGuard);
    s_persistedSession = sessionToWrite;
}

// ---------------------------------------------------------------------------
// Background pass. One persistent thread, created by the first StartRecipeWarm and ended by Shutdown
// (each thread that compiles owns a DXC instance pair until the compiler is destroyed, so it is one
// thread per process, not per level). It never touches the Vulkan device; the compile callback only
// reads the VFS and calls ShaderCompilerVK, which holds its module lock shared for each compile (see
// CShaderCompilerVK::Destroy).
namespace
{
    struct R5RecipeWarm
    {
        std::mutex m;
        std::condition_variable cv;
        HANDLE thread = nullptr;
        VK_RecipeCompileFn compile = nullptr;
        bool wantRun = false; // a pass was requested and has not begun
        bool running = false; // a pass is in progress
        bool quit = false;    // end the thread
        std::atomic<bool> cancel{false};
    };
    R5RecipeWarm s_warm;
    thread_local bool s_onRecipeThread = false;
}

bool VK_ShaderCache::OnRecipeThread()
{
    return s_onRecipeThread;
}

// ---------------------------------------------------------------------------
// Orphan prune, run by the recipe thread after a pass that reached its end.
//
// Every key change (a hashed source edit, a DXC update) leaves the previous key's <16 hex>.spv files
// behind, and nothing else removes them. A file goes only when ALL hold:
//   - its name is exactly 16 lowercase hex digits + ".spv" (the names Store writes), directly inside
//     shaders_cache\vk\ (no recursion; the manifest, recipe, pipeline-cache and .tmp files do not match);
//   - the manifest does not name it as a prepared key. The manifest was loaded under the current compiler
//     identity and option fingerprint (any other file is discarded whole by r5_manifest_load_locked) and
//     entries are only added, so it names every module the current key has loaded or compiled, and the
//     finished pass has just added every recipe's;
//   - its write time is at least 14 days old: the release and profiled exes share this directory with
//     different keys, and a rollback must still find its files; a file Store wrote moments ago is never
//     eligible.
// A cancelled pass, or an empty or unloaded manifest, prunes nothing: the referenced set would be
// incomplete.
static const u64 R5_SPV_PRUNE_MIN_AGE = 14ull * 24 * 3600 * 10000000ull; // FILETIME ticks (100 ns)

static bool r5_spv_file_key(LPCSTR name, u64& outKey)
{
    if (strlen(name) != 20 || 0 != strcmp(name + 16, ".spv"))
        return false;
    u64 key = 0;
    for (int i = 0; i < 16; ++i)
    {
        const char c = name[i];
        u32 digit;
        if (c >= '0' && c <= '9')
            digit = u32(c - '0');
        else if (c >= 'a' && c <= 'f')
            digit = u32(c - 'a') + 10;
        else
            return false;
        key = (key << 4) | digit;
    }
    outKey = key;
    return true;
}

static void r5_prune_spv_cache()
{
    PROF_EVENT("VK::SpvCachePrune", PROF_CAT(Rendering));
    CTimer wall;
    wall.Start();

    xr_vector<u64> referenced;
    {
        xrCriticalSectionGuard guard(s_manifestGuard);
        if (!s_manifestLoaded || s_manifest.empty())
            return;
        referenced.reserve(s_manifest.size());
        for (const auto& kv : s_manifest)
            referenced.push_back(kv.second->preparedKey);
    }
    std::sort(referenced.begin(), referenced.end());

    string_path dir;
    FS.update_path(dir, "$app_data_root$", "shaders_cache\\vk\\");
    string_path pattern;
    xr_strcpy(pattern, dir);
    xr_strcat(pattern, "*.spv");

    WIN32_FIND_DATAA fd;
    HANDLE find = ::FindFirstFileExA(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (INVALID_HANDLE_VALUE == find)
        return;

    FILETIME nowFt;
    ::GetSystemTimeAsFileTime(&nowFt);
    const u64 now = (u64(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;

    u32 scanned = 0, referencedKept = 0, tooNew = 0, removed = 0, failed = 0;
    u64 removedBytes = 0;
    bool cancelled = false;
    do
    {
        if (s_warm.cancel.load(std::memory_order_acquire))
        {
            cancelled = true;
            break;
        }
        u64 key;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !r5_spv_file_key(fd.cFileName, key))
            continue;
        ++scanned;
        if (std::binary_search(referenced.begin(), referenced.end(), key))
        {
            ++referencedKept;
            continue;
        }
        const u64 written = (u64(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (written > now || now - written < R5_SPV_PRUNE_MIN_AGE)
        {
            ++tooNew;
            continue;
        }
        string_path full;
        xr_strcpy(full, dir);
        xr_strcat(full, fd.cFileName);
        if (::DeleteFileA(full))
        {
            ++removed;
            removedBytes += (u64(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        }
        else
            ++failed;
    } while (::FindNextFileA(find, &fd));
    ::FindClose(find);

    const double removedMB = double(removedBytes) / (1024.0 * 1024.0);
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        "VK cache prune: removed %u orphaned .spv (%.1f MB), kept %u referenced + %u under 14 days old, "
        "%u could not be deleted, of %u in %.0f ms%s",
        removed, removedMB, referencedKept, tooNew, failed, scanned, wall.GetElapsed_ms_f(),
        cancelled ? " (CANCELLED)" : "");
#if XR_PROFILER_ENABLED
    PROF_TAG("removed", removed);
    PROF_TAG("kept referenced", referencedKept);
    PROF_TAG("kept recent", tooNew);
    char buf[160];
    xr_sprintf(buf, sizeof(buf), "VK cache prune: removed %u .spv (%.1f MB), kept %u referenced + %u recent, %u failed",
        removed, removedMB, referencedKept, tooNew, failed);
    PROF_MSG_C(buf, 0x66CC66);
#endif
}

static void r5_recipe_warm_pass(VK_RecipeCompileFn compile)
{
    PROF_EVENT("VK::RecipePass", PROF_CAT(Rendering));
    CTimer wall;
    wall.Start();
    xr_vector<VK_ShaderRecipe> list;
    R5RecipeSelection selection;
    r5_recipes_snapshot(list, selection);

    u32 cached = 0, compiled = 0, failed = 0, skipped = 0, transient = 0, unsupported = 0, visited = 0;
    bool cancelled = false;
    bool abortedOnTransient = false;
    // A compiler that cannot be used (no DXC instance for this thread, out of memory) fails
    // every recipe the same way, and each attempt logs: stop after a short run of them.
    // Unsupported results do not count: a compiler that declines one shader still compiles the rest.
    u32 transientRun = 0;
    static const u32 R5_RECIPE_TRANSIENT_RUN_LIMIT = 8;
    // The manifest and recipe files are rewritten whole; flush in batches rather
    // than once per compiled shader.
    u32 unflushed = 0;
    CTimer sinceFlush;
    sinceFlush.Start();

    for (const VK_ShaderRecipe& recipe : list)
    {
        if (s_warm.cancel.load(std::memory_order_acquire))
        {
            cancelled = true;
            break;
        }
        const VK_RecipeResult result = compile(recipe);
        if (VK_RecipeResult::Aborted == result)
        {
            cancelled = true;
            break;
        }
        ++visited;
        transientRun = (VK_RecipeResult::Transient == result) ? transientRun + 1 : 0;
        switch (result)
        {
        case VK_RecipeResult::Cached: ++cached; break;
        case VK_RecipeResult::Compiled: ++compiled; ++unflushed; break;
        case VK_RecipeResult::Failed: ++failed; r5_recipes_drop(recipe.id); break;
        case VK_RecipeResult::Transient: ++transient; break;
        case VK_RecipeResult::Unsupported: ++unsupported; break;
        default: ++skipped; break;
        }
        if (transientRun >= R5_RECIPE_TRANSIENT_RUN_LIMIT)
        {
            abortedOnTransient = true;
            break;
        }
        if (unflushed && (unflushed >= 64 || sinceFlush.GetElapsed_ms() >= 5000))
        {
            VK_ShaderCache::FlushManifest(true);
            unflushed = 0;
            sinceFlush.Start();
        }
    }
    VK_ShaderCache::FlushManifest(); // also writes the recipe file when drops or the session stamps changed it

    const bool partial = cancelled || abortedOnTransient;
    RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
        "VK recipes: session %u, %u known, %u skipped (define set not asked for in the last %u sessions), "
        "%u expired (not asked for in %u sessions, dropped); of the rest: %u already cached, %u compiled, "
        "%u failed (dropped), %u kept after a compiler or I/O failure, %u kept unsupported by this dxcompiler.dll "
        "(needs DXC 1.9), %u skipped (source missing) in %.0f ms%s",
        selection.session, selection.known, selection.staleSkipped, R5_RECIPE_ACTIVE_SESSIONS, selection.expired,
        R5_RECIPE_EXPIRE_SESSIONS, cached, compiled, failed, transient, unsupported, skipped, wall.GetElapsed_ms_f(),
        cancelled ? " (CANCELLED)" : (abortedOnTransient ? " (STOPPED: compiler unusable)" : ""));
    if (partial)
        RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
            "VK recipes: %s after %u of %u", cancelled ? "cancelled" : "stopped", visited, u32(list.size()));
#if XR_PROFILER_ENABLED
    PROF_TAG("compiled", compiled);
    PROF_TAG("cached", cached);
    PROF_TAG("skipped stale", selection.staleSkipped);
    PROF_TAG("dropped failed", failed);
    PROF_TAG("dropped expired", selection.expired);
    PROF_TAG("kept transient", transient);
    PROF_TAG("kept unsupported", unsupported);
    char buf[384];
    xr_sprintf(buf, sizeof(buf),
        "VK recipes: %u compiled, %u cached, %u stale skipped, %u dropped (%u failed, %u expired), %u kept transient, "
        "%u kept unsupported (DXC < 1.9)%s",
        compiled, cached, selection.staleSkipped, failed + selection.expired, failed, selection.expired, transient,
        unsupported, cancelled ? ", cancelled" : (abortedOnTransient ? ", stopped (compiler unusable)" : ""));
    PROF_MSG_C(buf, (transient || unsupported) ? 0xFFA500 : 0x66CC66);
#endif
    if (!partial)
        r5_prune_spv_cache();
}

static void r5_recipe_worker(void*)
{
    // Below the game's own threads, including the shared task pool: a compile is
    // minutes of CPU on a cold cache and must not take a core a frame needs.
    ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    s_onRecipeThread = true;
    for (;;)
    {
        VK_RecipeCompileFn compile = nullptr;
        {
            std::unique_lock<std::mutex> lock(s_warm.m);
            s_warm.cv.wait(lock, [] { return s_warm.wantRun || s_warm.quit; });
            if (s_warm.quit)
                return;
            s_warm.wantRun = false;
            s_warm.running = true;
            compile = s_warm.compile;
        }
        r5_recipe_warm_pass(compile);
        {
            std::lock_guard<std::mutex> lock(s_warm.m);
            s_warm.running = false;
        }
        s_warm.cv.notify_all();
    }
}

void VK_ShaderCache::StartRecipeWarm(VK_RecipeCompileFn compile)
{
    if (!compile)
        return;
    // A level has loaded: this run is a session (see s_recipeSession). A plain store, no I/O.
    s_levelLoaded.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(s_warm.m);
        if (s_warm.running || s_warm.wantRun)
            return;
        if (!s_warm.thread)
        {
            s_warm.quit = false;
            s_warm.thread = thread_spawn_ex(&r5_recipe_worker, "R5 shader recipes", 0, nullptr);
            if (!s_warm.thread)
            {
                RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
                    "VK recipes: could not start the background thread");
                return;
            }
        }
        s_warm.compile = compile;
        s_warm.cancel.store(false, std::memory_order_release);
        s_warm.wantRun = true;
    }
    s_warm.cv.notify_all();
}

void VK_ShaderCache::StopRecipeWarm()
{
    std::unique_lock<std::mutex> lock(s_warm.m);
    s_warm.wantRun = false;
    s_warm.cancel.store(true, std::memory_order_release);
    s_warm.cv.wait(lock, [] { return !s_warm.running; });
}

// Ends the thread itself. Only Shutdown does: from here the next StartRecipeWarm
// makes a new one.
static void r5_recipe_thread_end()
{
    HANDLE thread = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_warm.m);
        thread = s_warm.thread;
        s_warm.thread = nullptr;
        s_warm.wantRun = false;
        s_warm.quit = true;
        s_warm.cancel.store(true, std::memory_order_release);
    }
    s_warm.cv.notify_all();
    if (thread)
    {
        ::WaitForSingleObject(thread, INFINITE);
        ::CloseHandle(thread);
    }
    std::lock_guard<std::mutex> lock(s_warm.m);
    s_warm.running = false;
    s_warm.quit = false;
}

// ---------------------------------------------------------------------------
void VK_ShaderCache::FlushManifest(bool quiet)
{
    // The recipe file has nothing to do with the compiler, so it goes first,
    // before the identity check below.
    r5_recipes_flush(OnRecipeThread());

    const u32 compilerIdentity = ShaderCompilerVK.CompilerIdentity();
    if (!compilerIdentity)
        return;

    xrCriticalSectionGuard writeGuard(s_manifestWriteGuard);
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
    header.payloadHash = vk_hash::Fnv1a64(payload.data(), payload.size());

    string_path path;
    r5_manifest_path(path);
    if (!WriteFileAtomic(path, &header, sizeof(header), payload.data(), (u32)payload.size()))
    {
        {
            xrCriticalSectionGuard guard(s_manifestGuard);
            s_manifestDirty = true; // retry at the next flush
        }
        RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
            "VK manifest: could not write %s - check appdata permissions", path);
        return;
    }
    RendererLog(ELogCategory::Stats, ELogSeverity::Info,
        quiet ? ERendererLogVisibility::DedicatedOnly : ERendererLogVisibility::MainAndDedicated,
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
    // First: the recipe thread compiles through ShaderCompilerVK and records into
    // the tables cleared below. Destroy() calls this before it takes the module
    // lock, so the compile it waits out here can still finish.
    r5_recipe_thread_end();
    r5_recipes_flush(true); // the stamps and the session counter, which FlushManifest leaves to the recipe thread
    FlushManifest();
    {
        xrCriticalSectionGuard guard(s_manifestGuard);
        s_manifest.clear();
        s_manifestLoaded = false;
        s_manifestDirty = false;
    }
    {
        xrCriticalSectionGuard guard(s_recipeGuard);
        s_recipes.clear();
        s_recipeSets.clear();
        s_setLastRequested.clear();
        s_recipeSeq = 0;
        s_recipesLoaded = false;
        s_recipesDirty = false;
        s_stampsDirty = false;
        s_recipeSession = 1;
        s_persistedSession = 0;
        s_levelLoaded.store(false, std::memory_order_release);
    }
    InvalidateSources();
    s_manifestHit.store(0, std::memory_order_relaxed);
    s_manifestStale.store(0, std::memory_order_relaxed);
    s_manifestMiss.store(0, std::memory_order_relaxed);
}
