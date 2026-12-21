// r5_corpus_shader.h : the one compile path for a DEPLOYED corpus shader.
//
// A corpus shader lives in the install as r3\<name>.<ext> under $game_shaders$ (the
// mod-authoring surface), as opposed to the LPCSTR literals R5's own passes embed. The
// source comes off the VFS, so the MO2/overlay resolution FS already performs decides
// WHICH body compiles, and it carries the normal R5 option/quality define set into both
// the compile and the cache key, as CRender::shader_compile does for every other shader.
//
// CResourceManager::_CreatePS (vkResourceManager_Resources.cpp) is the R4-parity entry,
// but it fills a registered SVS/SPS owned by the resource manager. R5's own passes want a
// bare module plus reflection that they hold and destroy themselves, with no registry
// entry and no ref-counted shader object. This is that path; implementation in
// r5_corpus_shader.cpp.

#pragma once

#include "../xrRenderVK/vkHW.h" // VkShaderModule

class R_constant_table;
struct VK_StageReflection;

// Compiles r3\<name><ext> off $game_shaders$ for `target` and hands back the module plus
// its reflection, merged into `table` at `stage` (RC_dest_*) and also reported separately
// through `out_stage`: vs_stage.inputs is the only record of the vertex layout once the
// module is gone, so the caller needs the per-stage view.
//
// `defines` feeds the compile AND the cache key, so two configurations of the same source
// never collide in the .spv cache. Cache hits skip DXC entirely.
//
// Returns false, after logging why, when the shader is not in this install, fails to
// compile, or fails to produce a module or reflection. On failure `out_module` is
// VK_NULL_HANDLE; a module that reflected badly is destroyed inside the call.
bool r5_corpus_shader_load(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           VkShaderModule& out_module, R_constant_table& table,
                           VK_StageReflection& out_stage);

// SPIR-V for a corpus source the caller already opened off the VFS. Tries the
// include-closure manifest first (no DXC preprocess on a warm start), then
// Prepare -> cache -> compile, and records the answer for the next start.
// `defines` feeds the compile AND both cache keys. The shader name is part of the key
// because the shim has name-gated rules.
//
// On success `out_spv`/`out_size` hold a buffer the caller releases with xr_free. On
// failure `out_spv` is null and `out_error` carries the compiler's text (or "compile
// failed"); the caller logs it under its own prefix. The file is not closed here.
//
// A success also records the request (name, target, defines, source spelling
// r3\<name><ext>) in the shader recipe store that r5_shader_recipes_start_background
// replays. `ext` is that source's extension; null derives it from `target` (vs_ -> ".vs",
// ps_ -> ".ps", ...), right for every caller that opens r3\<name><ext> with the extension
// its stage implies.
bool r5_corpus_acquire_spv(LPCSTR name, LPCSTR target, IReader* file,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           void*& out_spv, u32& out_size, xr_string& out_error,
                           LPCSTR ext = nullptr);

// Starts the background pass over the recorded shader requests (VK_ShaderCache recipes):
// one low-priority thread that, for every request whose SPIR-V is not in the cache under
// the CURRENT compiler key, reopens the source off $game_shaders$ and compiles it as a
// main-thread request would. That keeps a new build or DXC (every key changes) from turning
// each first use of a shader into a main-thread compile. Call after the level's own prewarm.
// A pass still running is left alone; a no-op without a loaded compiler. Stop it with
// VK_ShaderCache::StopRecipeWarm() before level teardown; compiler teardown stops it itself.
void r5_shader_recipes_start_background();

// Attaches the engine's standard constant binders (CBlender_Compile::ApplyStandardMapping:
// the static registry plus the per-renderer list registered through
// CResourceManager::RegisterConstantSetup) to a table built by REFLECTION rather than
// recorded by a blender pass. Without it every constant in such a table has a null handler,
// so CBackend::set_Constants uploads nothing for it and the shader reads whatever the
// previous draw left in the ring (stale camera-space matrices, eye position, fog).
//
// r5_corpus_shader_load calls this on its own success branch, so a mounted table is never
// published unbound. Call it once per STAGE, not once per pass: a merge only reaches names
// already present, and re-applying is idempotent, so names an earlier stage bound keep the
// handler they have. A reflect path that does not go through the corpus loader (a table
// built straight off a parse_vk) owes the same call for the stages it merges.
//
// Only R_constant::handler fields are written; entries, order, blocks and refcounts are
// untouched. A per-pass set_c issued after set_Constants still wins: it writes the constant
// ring directly instead of going through the handler.
void r5_attach_standard_binders(R_constant_table& table);

// Invariant over a COMPLETE table, checked when RenderDebug::Enabled() (-dxdebug or
// -vkdebug): reports and counts every standard constant the table reflected and left
// unbound. Returns 0 without the flag, and 0 when the table is sound, so a caller can fold
// it straight into a gate.
//
// `who` labels the table in the report. Run it once, after the LAST stage has merged:
// r5_attach_standard_binders is per-stage, so checking from inside it would re-report the
// same name on every merge.
//
// m_inv_V and screen_res are in the static registry, so a reflected one is always required.
// pos_decompression_params comes from the per-renderer list (CRender::create registers it)
// and is only required once that list carries it; a table reflected earlier is reported
// without being counted a violation.
u32 r5_verify_standard_binders(R_constant_table& table, LPCSTR who);
