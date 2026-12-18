// r5_corpus_shader.h : the one compile path for a DEPLOYED corpus shader.
//
// A corpus shader is one that lives in the install as r3\<name>.<ext> under
// $game_shaders$ - i.e. the mod-authoring surface - as opposed to the LPCSTR
// literals R5's own passes embed. Reading one is not the same operation as
// compiling an embedded body: the source comes off the VFS (so the MO2/overlay
// resolution FS already performs decides WHICH body compiles), and it has to
// carry the normal R5 option/quality define set into both the compile and the
// cache key, exactly as CRender::shader_compile does for every other shader
// this engine builds.
//
// CResourceManager::_CreatePS (vkResourceManager_Resources.cpp) is the R4-parity
// name for this, but it fills a registered SVS/SPS and the shader stays owned
// by the resource manager (DEV is live - R5 owns the CResourceManager). R5's own
// passes want a bare module plus reflection they hold and destroy themselves,
// with no registry entry and no ref-counted shader object. This is that path -
// implementation in r5_corpus_shader.cpp.

#pragma once

#include "../xrRenderVK/vkHW.h" // VkShaderModule

class R_constant_table;
struct VK_StageReflection;

// Compiles r3\<name><ext> off $game_shaders$ for `target` and hands back the
// module plus its reflection, merged into `table` at `stage` (RC_dest_*) and
// also reported separately through `out_stage` - the caller needs the per-stage
// view because vs_stage.inputs is the only surviving record of the vertex
// layout once the module is gone.
//
// `defines` is the caller's define set; it feeds the compile AND the cache key,
// so two configurations of the same source never collide in the .spv cache.
// Cache hits skip DXC entirely.
//
// Returns false - after logging why - when the shader is not in this install,
// fails to compile, or fails to produce a module or reflection. On failure
// `out_module` is VK_NULL_HANDLE; a module that reflected badly is destroyed
// inside the call.
bool r5_corpus_shader_load(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           VkShaderModule& out_module, R_constant_table& table,
                           VK_StageReflection& out_stage);

// SPIR-V for a corpus source the caller already opened off the VFS. Tries the
// include-closure manifest first (no DXC preprocess on a warm start), then
// Prepare -> cache -> compile, and records the answer for the next start.
// `defines` feeds the compile AND both cache keys. The shader name is part of
// the key because the shim has name-gated rules.
//
// On success `out_spv`/`out_size` hold a buffer the caller releases with
// xr_free. On failure `out_spv` is null and `out_error` carries the compiler's
// text (or "compile failed"); the caller logs it under its own prefix. The
// file is not closed here.
bool r5_corpus_acquire_spv(LPCSTR name, LPCSTR target, IReader* file,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           void*& out_spv, u32& out_size, xr_string& out_error);

// Attaches the engine's standard constant binders to a table built by
// REFLECTION rather than recorded by a blender pass: CBlender_Compile's single
// SetMapping registry plus the per-renderer list registered through
// CResourceManager::RegisterConstantSetup. Without it every constant in a
// mounted table has a null handler, so CBackend::set_Constants uploads nothing
// for it and the shader reads whatever the previous draw left in the ring -
// stale camera-space matrices, stale eye position, stale fog.
//
// r5_corpus_shader_load calls this on its own success branch, so a mounted table
// is never published unbound. Call it once per STAGE, not once per pass: a merge
// only reaches names already present, and re-applying is idempotent, so names an
// earlier stage bound keep the handler they have.
//
// It is exposed because a reflect path that does NOT go through the corpus
// loader - a table built straight off a parse_vk elsewhere - owns the same
// obligation for the stages it merges.
//
// Only R_constant::handler fields are written - entries, order, blocks and
// refcounts are untouched. A per-pass set_c issued after set_Constants still
// wins: it writes the constant ring directly instead of going through the
// handler.
void r5_attach_standard_binders(R_constant_table& table);

// -dxdebug invariant over a COMPLETE table: reports and counts every standard
// constant the table reflected and left unbound. Returns 0 without the flag, and
// 0 when the table is sound, so a caller can fold it straight into a gate.
//
// `who` labels the table in the report. Run it once, after the LAST stage has
// merged: r5_attach_standard_binders is per-stage, so checking from inside it
// would re-report the same name on every merge.
//
// m_inv_V and screen_res are in the static registry, so a reflected one is
// always required. pos_decompression_params comes from the per-renderer list
// (CRender::create registers it) and is only required once that list carries it -
// a table reflected earlier than that is reported without being counted a violation.
u32 r5_verify_standard_binders(R_constant_table& table, LPCSTR who);
