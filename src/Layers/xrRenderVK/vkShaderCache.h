// vkShaderCache.h : On-disk SPIR-V bytecode cache.
// Mirrors R4's shader cache pattern.
// Key = FNV-1a-64(prepared bytes + entry, profile, defines, R5_DXC_CACHE_VERSION
// epoch, ShaderCompilerVK's compiler identity + option fingerprint - see
// VK_ShaderCache::ComputeKey and vkShaderCompiler.cpp). "Prepared bytes" are
// CShaderCompilerVK::Prepare()'s retained, fully-flattened UTF-8 output: every
// #include already resolved and every define already expanded, so the key
// needs no separate source-side CRC walk of the include closure.
// Path: $app_data_root$\\shaders_cache\\vk\\<16 hex digit key>.spv

#pragma once

// One #include a Prepare() resolved. `path` is the include text exactly as
// CIncludeHandlerVK resolves it (separators normalised, ".\" prefixes
// stripped); `hash` is the FNV-1a-64 of the raw bytes of the file it resolved
// to. Re-resolving `path` later and hashing that file answers "is this include
// still what the prepared text was built from" without running DXC.
struct VK_IncludeRef
{
    xr_string path;
    u64 hash;
};
typedef xr_vector<VK_IncludeRef> VK_IncludeClosure;

class VK_ShaderCache
{
public:
    // Try to load cached SPIR-V for the given key. Returns nullptr on miss.
    // Caller must free the returned buffer with xr_free().
    static void* Load(LPCSTR cacheKey, u32& outSize);

    // Store SPIR-V bytecode in the disk cache. The file is a small header (magic,
    // format epoch, size, hash) followed by the SPIR-V, written through a temp
    // file and an atomic rename. Load only returns bytes that pass the header
    // checks and spirv-reflect, so a truncated, corrupt or pre-header file is a
    // miss and the shader recompiles.
    static void Store(LPCSTR cacheKey, const void* data, u32 size);

    // Load/Store against an explicit file path; `cacheKey` is only the log
    // label. Load/Store resolve $app_data_root$\shaders_cache\vk\<key>.spv and
    // call these, so the header and integrity rules live in one place. Exposed
    // so the -vkselftest checks can exercise them on a temp file instead of the
    // real cache directory.
    static void* LoadPath(LPCSTR cachePath, LPCSTR cacheKey, u32& outSize);
    static void StorePath(LPCSTR cachePath, LPCSTR cacheKey, const void* data, u32 size);

    // Atomic file write shared with the VkPipelineCache save: head+body go to a
    // per-process, per-thread temp file beside `path`, then replace `path` with one
    // MoveFileEx. Creates the directory. FALSE leaves `path` untouched.
    // `durable` also forces the temp file to disk (_commit) and writes the
    // rename through; leave it off for self-validating files (.spv carry a
    // header + hash) - it costs a disk flush per call.
    static bool WriteFileAtomic(LPCSTR path, const void* head, u32 headSize,
                                const void* body, u32 bodySize, bool durable = false);

    // Compute a deterministic cache key from the prepared source (see
    // CShaderCompilerVK::Prepare) + defines + entry + profile + the
    // compiler's own identity (see ComputeKey). An unknown compiler identity
    // yields an empty outKey, which Load/Store both treat as a cache
    // miss/no-op - never serves or stores under an unverifiable key.
    // preparedSource already carries the full #include closure inline (every
    // include Prepare resolved is flattened into these bytes with #line
    // markers), so editing a mod's common.h changes preparedSource and
    // invalidates the key without this function walking includes itself.
    static void ComputeKey(
        LPCSTR preparedSource,
        UINT preparedLen,
        LPCSTR entryPoint,
        LPCSTR targetProfile,
        const xr_vector<std::pair<shared_str, shared_str>>& defines,
        xr_string& outKey);

    // -----------------------------------------------------------------
    // Include-closure manifest: lets a warm start skip Prepare() (one
    // `dxc -P` per shader) entirely.
    //
    // Per shader the manifest remembers
    //   fast key (raw source, shader name, defines, entry, profile, compiler
    //   identity + option fingerprint, R5_DXC_CACHE_VERSION, R5_SPV_CACHE_FORMAT)
    //     -> { prepared key, every include Prepare resolved + its file hash }.
    // LookupPrepared() answers with the prepared key (the .spv file name)
    // only when every recorded include still resolves, through the same VFS
    // search as the include handler, to a file with the recorded hash. Any
    // change - an edited common.h, a mod adding an r3\ override of a header,
    // a removed include - is a miss and the caller falls back to the full
    // Prepare() -> ComputeKey() path, then records the fresh answer.
    //
    // Every function below is safe to call from concurrent shader workers.
    // The manifest persists in shaders_cache\vk\manifest.v2 (atomic write,
    // self-validating header + hash; a bad or foreign file is an empty
    // manifest).
    //
    // Caller sequence (see CRender::shader_compile):
    //   u64 fast; xr_string key;
    //   if (LookupPrepared(name, raw, rawLen, entry, profile, defines, fast, key))
    //       -> Load(key) and create the module; on a miss or a failure to
    //          create it, fall through
    //   Prepare(..., &closure); ComputeKey(...); Load/Compile/Store;
    //   RecordPrepared(fast, key, closure)   // after the .spv is on disk
    //   ... FlushManifest() once after the batch / level shader load.
    //
    // `outFastKey` is always set (0 only when the cache is disabled because the
    // compiler identity is unknown), so the miss path can record under it.
    // -----------------------------------------------------------------
    static bool LookupPrepared(
        LPCSTR shaderName,
        LPCSTR rawSource,
        UINT rawLen,
        LPCSTR entryPoint,
        LPCSTR targetProfile,
        const xr_vector<std::pair<shared_str, shared_str>>& defines,
        u64& outFastKey,
        xr_string& outPreparedKey);

    // Remember what a successful Prepare() produced. `preparedKey` is the
    // ComputeKey() result for that prepared text, `includes` the closure
    // Prepare() filled in. A zero `fastKey` or an empty key is ignored.
    static void RecordPrepared(u64 fastKey, const xr_string& preparedKey, const VK_IncludeClosure& includes);

    // Write the manifest if it changed since it was loaded/last written.
    static void FlushManifest();

    // The include handler's VFS search: r3\<path> under $game_shaders$ first,
    // then the literal path. FALSE when neither exists. Shared by the handler
    // and the manifest's re-validation so both resolve identically.
    static bool ResolveInclude(LPCSTR relPath, string_path& outFullPath);

    // FNV-1a-64 of a raw VFS file, hashed once per process run and remembered
    // by resolved path (a shader file does not change under a running game;
    // InvalidateSources drops the table when the VFS itself changes).
    // `bytes`/`len` are the caller's already-open copy of the file; pass
    // nullptr to have it opened through FS. FALSE only when that open fails.
    static bool FileHash(LPCSTR fullPath, const void* bytes, u32 len, u64& outHash);

    // Forgets every remembered file hash and every include resolution that
    // LookupPrepared memoised, so the next warm lookup re-reads the VFS. Call
    // when the VFS gained files that can shadow or replace shader sources
    // (a newly mounted archive); Shutdown calls it as well.
    static void InvalidateSources();

    // End of the compiler's life: flush the manifest, then drop it and the
    // session hash tables so nothing outlives the module.
    static void Shutdown();
};
