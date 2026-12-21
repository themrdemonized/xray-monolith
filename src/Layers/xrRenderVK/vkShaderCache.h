// vkShaderCache.h : on-disk SPIR-V bytecode cache, mirroring R4's shader cache pattern.
// Key = FNV-1a-64(prepared bytes + entry, profile, defines, R5_DXC_CACHE_VERSION epoch, ShaderCompilerVK's
// compiler identity + option fingerprint); see VK_ShaderCache::ComputeKey. "Prepared bytes" are
// CShaderCompilerVK::Prepare()'s retained, fully flattened UTF-8 output (every #include resolved, every
// define expanded), so the key needs no separate walk of the include closure.
// Path: $app_data_root$\shaders_cache\vk\<16 hex digit key>.spv

#pragma once

#include <memory>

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

// What it takes to ask for one deployed shader again: the compile request a
// main-thread caller made (name, target, entry, the exact define pairs) plus
// the VFS spelling of its source, r3\<source><ext> under $game_shaders$.
// Persisted apart from the manifest (see RecordRecipe).
typedef xr_vector<std::pair<xr_string, xr_string>> VK_RecipeDefines;
struct VK_ShaderRecipe
{
    u64 id = 0;         // hash of every field below; the dedupe/drop handle
    xr_string name;     // exactly the `name` handed to Prepare (the shim's name-gated rules and every key read it)
    xr_string source;   // file name under r3\ without extension (name up to '(' for a resource-manager shader)
    xr_string ext;      // ".vs" / ".ps" / ...
    xr_string target;   // "ps_5_0"
    xr_string entry;    // "main" or a legacy "main_vs_1_1"
    std::shared_ptr<const VK_RecipeDefines> defines; // shared between recipes with the same set; never null
};

// What the background pass's compile callback found for one recipe.
enum class VK_RecipeResult : u8
{
    Cached,        // SPIR-V already available under the current key
    Compiled,      // had to run DXC; the result is in the cache now
    Failed,        // source opened but would not compile - the recipe is dropped
    Transient,     // the compiler or an I/O step failed, not the source - kept, counted, retried next pass
    Unsupported,   // a healthy compiler refuses this shader (DXC older than 1.9, unformatted storage image) - kept, counted, never ends the pass
    SourceMissing, // no such file in this install - skipped, kept
    Aborted,       // compiler gone: stop the pass, keep the recipe
};
typedef VK_RecipeResult (*VK_RecipeCompileFn)(const VK_ShaderRecipe& recipe);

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

    // Load/Store against an explicit file path; `cacheKey` is only the log label. Load/Store resolve
    // $app_data_root$\shaders_cache\vk\<key>.spv and call these, so the header and integrity rules live in
    // one place. Exposed so the -vkselftest checks can use a temp file instead of the real cache directory.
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

    // Compute a deterministic cache key from the prepared source + defines + entry + profile + the compiler's
    // own identity. An unknown compiler identity yields an empty outKey, which Load/Store treat as a
    // miss/no-op: nothing is served or stored under an unverifiable key. preparedSource already carries the
    // full #include closure inline (flattened with #line markers), so editing a mod's common.h changes the
    // key without this function walking includes.
    static void ComputeKey(
        LPCSTR preparedSource,
        UINT preparedLen,
        LPCSTR entryPoint,
        LPCSTR targetProfile,
        const xr_vector<std::pair<shared_str, shared_str>>& defines,
        xr_string& outKey);

    // -----------------------------------------------------------------
    // Include-closure manifest: lets a warm start skip Prepare() (one `dxc -P` per shader).
    //
    // Per shader it remembers
    //   fast key (raw source, shader name, defines, entry, profile, compiler identity + option fingerprint,
    //   R5_DXC_CACHE_VERSION, R5_SPV_CACHE_FORMAT)
    //     -> { prepared key, every include Prepare resolved + its file hash }.
    // LookupPrepared() answers with the prepared key (the .spv file name) only when every recorded include
    // still resolves, through the same VFS search as the include handler, to a file with the recorded hash.
    // Any change (an edited common.h, a mod adding an r3\ override of a header, a removed include) is a miss;
    // the caller then runs the full Prepare() -> ComputeKey() path and records the fresh answer.
    //
    // Every function below is safe to call from concurrent shader workers. The manifest persists in
    // shaders_cache\vk\manifest.v2 (atomic write, self-validating header + hash; a bad or foreign file is an
    // empty manifest).
    //
    // Caller sequence (CRender::shader_compile):
    //   u64 fast; xr_string key;
    //   if (LookupPrepared(name, raw, rawLen, entry, profile, defines, fast, key))
    //       -> Load(key) and create the module; on a miss or a failure to create it, fall through
    //   Prepare(..., &closure); ComputeKey(...); Load/Compile/Store;
    //   RecordPrepared(fast, key, closure)   // after the .spv is on disk
    //   ... FlushManifest() once after the batch / level shader load.
    //
    // `outFastKey` is always set (0 only when the cache is disabled because the compiler identity is
    // unknown), so the miss path can record under it.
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

    // Write the manifest (and the recipe file) if it changed since it was
    // loaded/last written. The "VK manifest: wrote" line goes to the main log
    // too unless `quiet`, which the background pass uses for its periodic
    // in-pass flushes so a cold rebuild does not repeat it every few seconds.
    static void FlushManifest(bool quiet = false);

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

    // -----------------------------------------------------------------
    // Shader recipes: a record of which shaders a run asked for, kept in shaders_cache\vk\recipes.v1.
    //
    // The manifest above is keyed on the compiler fingerprint, so a new build or DXC drops it whole and every
    // shader recompiles on first use, on whichever thread asks. The recipe file holds only the request, never
    // a result, so it is not keyed on the fingerprint: it survives that change and a background pass can
    // rebuild the cache before the game asks.
    //
    // One record per distinct request (name, source, ext, target, entry, define pairs in order); a repeat only
    // refreshes its recency. Capped at 4096; the least recently asked-for fall off. A file whose magic,
    // layout, size or payload hash does not verify is an empty store. Safe to call from any thread. Flushed by
    // FlushManifest and Shutdown. Defines with an empty or null name are not recorded (the file could not be
    // read back with one); ids are computed over the remaining list.
    //
    // Relevance: every define set remembers the last session in which the game asked for it (any thread but
    // the recipe thread; a repeat request counts too). A session is one process run that started a recipe
    // pass, i.e. loaded a level. The pass replays only sets asked for within the last 5 sessions. A set not
    // asked for in the last 30 sessions has its recipes dropped; in between they stay in the store untouched.
    // A store written without session stamps loads with every set counted as just asked for.
    //
    // Returns TRUE when a new recipe was inserted, so the caller can schedule a FlushManifest; a repeat only
    // refreshes recency and returns FALSE, as does a request that is not recordable.
    //
    // `source`/`ext` may be null: source defaults to `name` up to the first '(' and ext to the one `target`
    // implies (vs_ -> .vs ...). Call it only for a request that produced SPIR-V.
    // -----------------------------------------------------------------
    static bool RecordRecipe(
        LPCSTR name,
        LPCSTR source,
        LPCSTR ext,
        LPCSTR targetProfile,
        LPCSTR entryPoint,
        const xr_vector<std::pair<shared_str, shared_str>>& defines);

    // TRUE when the .spv for `cacheKey` exists and its header vouches for its
    // size (no payload hash, no SPIR-V parse). The background pass's "already
    // cached" test: Load() would read, hash and reflect the whole module.
    static bool Contains(LPCSTR cacheKey);

    // Background rebuild of the cache from the recipe store. One persistent low-priority thread (created on
    // the first call, ended by Shutdown) walks the recipes of the define sets the game asked for recently (see
    // RecordRecipe), newest first, handing each to `compile`, which must open the source and run the same
    // acquisition a main-thread request would, so the cache and manifest end up as a main-thread compile
    // leaves them. The pass checks a cancel flag between recipes; the one compile in flight finishes first.
    // A recipe `compile` reports Failed is dropped from the store; Transient keeps it, and a run of
    // consecutive Transient results ends the pass early (the compiler is unusable, and retrying every recipe
    // only floods the log). Unsupported keeps the recipe but does not count toward that run: the compiler
    // works, it only declines this shader. A pass already running is left alone. One DedicatedOnly summary
    // line per pass. The thread never touches the Vulkan device.
    //
    // A pass that ran to the end also prunes shaders_cache\vk\ on the same thread: a <16 hex>.spv that the
    // manifest does not reference and whose write time is more than 14 days old is deleted (the release and
    // profiled exes share the directory, so recent files stay for a rollback). One DedicatedOnly line reports
    // what went.
    static void StartRecipeWarm(VK_RecipeCompileFn compile);

    // TRUE on the recipe thread, FALSE everywhere else. The compiler asks it to
    // tell a background replay from a request the game made.
    static bool OnRecipeThread();

    // Cancels the pass and returns once the thread is idle again (it is not
    // ended). Call before anything the compile callback reads goes away - level
    // unload - and Shutdown does it for the compiler teardown.
    static void StopRecipeWarm();

    // End of the compiler's life: stop the recipe thread, flush the manifest
    // and recipes, then drop them and the session hash tables so nothing
    // outlives the module.
    static void Shutdown();
};
