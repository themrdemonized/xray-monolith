// vkSH_Texture.h : VK-side additions to the shared CTexture (SH_Texture.h). That header is compiled into
// every renderer (dx9/dx10/dx11/vk), so everything below is a free function taking a CTexture* rather than
// a new member, which keeps this file entirely VK-owned. Every field these functions read or write
// (flags.bLoaded/bLoading, dwLastUsedFrame, cName, Load()) is public on CTexture for that reason;
// resptrcode_texture::create, r5_load_dds and fix_texture_name (vkSH_Texture.cpp) are the same shape of
// free helper.
#pragma once

#include "../xrRender/SH_Texture.h"
#include "../../xrEngine/device.h"

// ---------------------------------------------------------------------------
// Texture load/reload task lifecycle (textures_load_tasks, the PPL task group defined in
// vkResourceManager_Resources.cpp).
//
// r5_texture_task_admit_load is the ONE admission path for independently scheduled loads:
// resptrcode_texture::create calls it only after `_set` acquires the caller's reference for a first
// load, and CTexture::apply_load uses it for an evicted-texture reload. Deferred folder/config prefetch
// differs: _CreateTexture only registers and preloads those zero-reference cache entries, then shared
// CResourceManager::DeferredUpload performs the bulk Load() pass, matching R4. Each asynchronous
// admission owns one strong `ref_texture` in the pending map while its PPL callable captures only the
// stable raw key, so queued or running work cannot outlive the caller-owned texture.
//
// r5_texture_tasks_resume()/r5_texture_tasks_stop_and_wait() are the global admission gate: level-load
// and device-create resume it; level-unload, device-shutdown and vid_restart's resource reset stop it
// FIRST (closing admission, bumping the epoch every admitted-but-not-yet-dequeued task will see, then
// blocking on textures_load_tasks.wait() until every admitted task, queued or running, has finished)
// before touching anything a worker's Load() reads or writes (pSurface, TexturesVK, HWVK). There is no
// cancel: a queued task no-ops when it dequeues (its captured epoch no longer matches), and a task already
// inside Load() finishes its bounded work, which the wait() covers.
// NEVER call stop_and_wait while holding creationGuard (ResourceManager.h) or any other lock a worker
// might need: it blocks on independent PPL worker threads (a CPU task-group wait, not a GPU one), so the
// frame-loop rule "the current worker only waits on GPU submission it already made" does not apply, but
// no-lock-across-a-wait does.
// ---------------------------------------------------------------------------
// Returns true when nothing further is owed to the request (task enqueued, or the texture is already
// loaded / inside Load()); false when it was dropped (admission gated off, Device not ready, or a stale
// pending entry exists). Callers that merely bind again later (create, apply_load) may ignore it;
// CTexture::surface_get_for_bind restores its consumed evicted marker on false. `evicted_reload` only
// labels the wait diagnostics of profiled builds.
// Returns true when nothing further is owed to the request (task enqueued, or
// the texture is already loaded / inside Load()); false when it was dropped
// (admission gated off, Device not ready, or a stale pending entry exists).
// Callers that merely bind again later (create, apply_load) may ignore it;
// CTexture::surface_get_for_bind restores its consumed evicted marker on false.
// `evicted_reload` only labels the wait diagnostics of profiled builds.
bool r5_texture_task_admit_load(CTexture* t, bool evicted_reload = false);
void r5_texture_tasks_resume();
void r5_texture_tasks_stop_and_wait();

// True while `t` has a load/reload task admitted (r5_texture_task_admit_load) that has not yet FINISHED,
// covering both the window before a worker dequeues it and the window while a worker is inside Load().
// CTexture::flags.bLoading alone misses the first half: Load() sets it only once a worker reaches it
// (the entry guard of CTexture::Load in vkSH_Texture.cpp), not at admission. CTexture::Unload spins on
// this as it does on bLoading, so an Unload() landing anywhere in a task's admitted-but-not-finished
// window (the per-frame stale-texture eviction sweep calls Unload() directly, with no stop/resume
// bracket) cannot race the worker's Load() over pSurface/flags/pTheora/pAVI/gifPlayer/seqDATA.
bool r5_texture_task_pending(CTexture* t);

// Blocks until `t` has no load running or queued: the wait behind CTexture::surface_set/surface_get/
// vk_wait_for_load_to_settle. A load whose task no worker has started yet is run on the calling thread
// instead of waiting for the pool to reach it (the task then no-ops when dequeued); a load already inside
// Load() on a worker is waited out. Never runs a load for a stale epoch or while admission is stopped.
// The caller must own a reference to `t`. allow_inline_load = false keeps the plain wait, for callers
// inside state that Load() itself updates.
void r5_texture_wait_loading(CTexture* t, bool allow_inline_load = true);

// ---------------------------------------------------------------------------
// Prefetch set ownership. The stage marker brackets adoption only; it does not alter mip selection or
// upload policy.
void r5_texture_prefetch_pin(CTexture* t);
void r5_texture_prefetch_release_all();
void r5_texture_prefetch_stage(bool active);
bool r5_texture_prefetch_stage_active();
void r5_texture_prefetch_adopt(CTexture* t);

// Coherent CPU-ready payload snapshot: published textures awaiting upload.
// Excludes active preparation/materialization, GPU images and upload staging.
void r5_ram_payload_snapshot(u32& out_count, u64& out_bytes);
// Sets the creation-time "keep decoded textures parked in RAM" snapshot that CTexture::Load consults;
// unlike the live console mask it stays stable for the texture lifecycle. Defaults to enabled. The
// renderer calls it whenever it derives its options.
void vk_texture_set_ram_first(bool enabled);

// Bare store: `t` was evaluated for a shader descriptor this draw/dispatch. Called from vkDraw.cpp's
// graphics descriptor assembly (both the full rebuild and the per-part cache-hit reuse check) and its
// compute dispatch, for every non-null CTexture actually bound, including a slot whose texture has no
// surface yet (the DeferredLoad/still-loading fallback), since it is the CTexture that must not be judged
// stale, not its surface. CBackend::set_Texture calls CTexture::bind()/apply_* only on a real slot
// CHANGE, so a texture that stays bound across many frames would otherwise never refresh
// dwLastUsedFrame and would read as stale to CResourceManager::EvictStalledTextures' age test. One field
// store, no lock, no branch beyond the caller's own null check.
inline void MarkUsedThisFrame(CTexture* t) { t->dwLastUsedFrame = Device.dwFrame; }

// Re-admits the load of a texture something other than a draw bind wants back (the shader bus lane pass),
// under apply_load's own gate: the failed-load backoff (r5_texture_retry_due) and the same-frame
// emergency-eviction guard. Without the gate a lane naming a file that cannot load would queue a load
// every frame.
void r5_texture_admit_reload_if_due(CTexture* t);

// Shader bus texture lane lookup (r5_bus_textures.h owns the aliases): the registered `$user$<name>`
// texture for a shader resource declared `bus_<id>`, nullptr for any other name or when no alias exists.
// Find-only: never creates or loads. The draw paths' name-driven fallback calls it for a slot a
// hand-built pipeline (one no CBlender_Compile bound, so SetMapping never added the alias to a texture
// list) declares as a bus lane.
CTexture* r5_bus_alias_texture(LPCSTR hlsl_name);

// Residency promotion (vkResidency.cpp): reopens the ORIGINAL content payload at an explicit
// operator-chosen skip, bypassing both skip terms of r5_load_dds (r5_texture_content_skip with its
// reduce_lod_texture_list term, and HeapPressureSkip()); a one-mip PNG (or any one-mip DDS) clamps the skip to zero. File resolution
// and parser (VK_TextureRegistry::CreateFromDDS) are the normal Load() path's (r5_load_dds in
// vkSH_Texture.cpp); only the skip decision differs. The return type is ID3DBaseTexture*, type-identical
// to VkImage on this build (vkCommonTypes.h), so this header stays free of <vulkan/vulkan.h>; callers
// that need the VkImage spelling cast, as vkDraw.cpp does for surface_get_raw(). NULL on any failure
// (missing file, malformed DDS, allocation failure); out_mem_usage is then left at 0.
ID3DBaseTexture* r5_load_dds_explicit_skip(LPCSTR name, u32 skip, u32& out_mem_usage);

// Residency status (vkResidency.cpp): the ORIGINAL top-level mip count `name`'s supported payload
// declares, resolved by the same fallback rules as r5_load_dds and read by
// VK_TextureRegistry::PeekDDSMips with no image creation. A content-sniffed PNG returns one;
// missing/unreadable/mipless input also floors at one, matching CreateFromDDS's "nothing smaller to
// sample" rule.
u32 r5_dds_original_mips(LPCSTR name);

// Session-lifetime (never-reset) skip census totals: the cumulative counterpart to the windowed 1 s
// histograms of r5_skip_census_note (vkSH_Texture.cpp). Output buckets mirror its windowed shape
// (content_skip[0..2], pressure_skip[0..4], total_skip[0..6]) but are never zeroed by that file's 1 s
// flush. vkResidency.cpp's per-sweep record ("VK vram sweep:") reads this once per completed sweep and
// subtracts its previous-sweep snapshot to report a per-sweep DELTA over that record's window_ms; loader
// worker threads keep incrementing between sweeps, so the delta is not an instantaneous sample.
// Torn-read-safe: every counter is read via CompareExchange(&x, 0, 0).

void r5_skip_census_totals(u32& out_loads, u32 out_content[3], u32 out_pressure[5], u32 out_total[7]);
