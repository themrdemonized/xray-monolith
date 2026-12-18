// vkSH_Texture.h : VK-side additions to the shared CTexture (SH_Texture.h)
// that do not belong in that header - it is compiled into every renderer
// (dx9/dx10/dx11/vk), and every symbol below is free functions taking a
// CTexture* rather than new members on the class, specifically so this file
// stays entirely VK-owned. Every field these functions read or write
// (flags.bLoaded/bLoading, dwLastUsedFrame, cName, Load()) is already public
// on CTexture for exactly this reason - resptrcode_texture::create and this
// renderer's own r5_load_dds/fix_texture_name (vkSH_Texture.cpp) are the
// same shape of free helper.
#pragma once

#include "../xrRender/SH_Texture.h"
#include "../../xrEngine/device.h"

// ---------------------------------------------------------------------------
// Texture load/reload task lifecycle (textures_load_tasks, the PPL task
// group defined in vkResourceManager_Resources.cpp).
//
// r5_texture_task_admit_load is the ONE admission path for independently
// scheduled loads: resptrcode_texture::create calls it only after `_set`
// acquires the caller's reference for a first load, and CTexture::apply_load
// uses it for an evicted-texture reload. Deferred folder/config prefetch is
// deliberately different: _CreateTexture only registers and preloads those
// zero-reference cache entries, then shared CResourceManager::DeferredUpload
// performs the bulk Load() pass, matching R4. Each asynchronous admission
// owns one strong `ref_texture` in the pending map while its PPL callable
// captures only the stable raw key, so queued/running work cannot outlive the
// caller-owned texture.
//
// r5_texture_tasks_resume()/r5_texture_tasks_stop_and_wait() are the global
// admission gate around that: level-load and device-create resume it;
// level-unload, device-shutdown and vid_restart's resource reset stop it
// FIRST - closing admission, bumping the epoch every admitted-but-not-yet-
// dequeued task will see, then blocking on textures_load_tasks.wait() until
// every task already admitted (queued or already running) has finished -
// before touching anything a worker's Load() reads or writes (pSurface,
// TexturesVK, HWVK). No cancel: a queued task simply no-ops the moment it
// dequeues (its captured epoch no longer matches), and a task already
// inside Load() is not interrupted - it finishes the bounded work it is
// already doing, which stop_and_wait's wait() covers same as a queued one.
// NEVER call stop_and_wait while holding creationGuard (ResourceManager.h)
// or any other lock a worker might need - it blocks on independent PPL
// worker threads, not on the caller's own prior work, so the "current
// worker only waits on GPU submission it already made" frame-loop rule does
// not apply here (this is a CPU task-group wait, never a GPU one), but the
// no-lock-across-a-wait rule still does.
// ---------------------------------------------------------------------------
// Returns true when nothing further is owed to the request (task enqueued, or
// the texture is already loaded / inside Load()); false when it was dropped
// (admission gated off, Device not ready, or a stale pending entry exists).
// Callers that merely bind again later (create, apply_load) may ignore it;
// CTexture::surface_get_for_bind restores its consumed evicted marker on false.
bool r5_texture_task_admit_load(CTexture* t);
void r5_texture_tasks_resume();
void r5_texture_tasks_stop_and_wait();

// True while `t` has a load/reload task admitted (r5_texture_task_admit_load
// above) that has not yet FINISHED - covers both the window before a worker
// dequeues it and the window while a worker is inside Load() running it.
// CTexture::flags.bLoading alone does not cover the first half: that bit is
// set by Load() itself only once a worker actually reaches it
// (vkSH_Texture.cpp's CTexture::Load, entry guard), not at admission time.
// CTexture::Unload spins on this the same way it already spins on
// bLoading, so an Unload() that lands anywhere in a task's admitted-but-
// not-finished window - the per-frame stale-texture eviction sweep calls
// Unload() directly, with no global stop/resume bracket around it - cannot
// race the worker's Load() call over pSurface/flags/pTheora/pAVI/
// gifPlayer/seqDATA.
bool r5_texture_task_pending(CTexture* t);

// ---------------------------------------------------------------------------
// Prefetch set ownership. The stage marker brackets adoption only; it does
// not alter mip selection or upload policy.
void r5_texture_prefetch_pin(CTexture* t);
void r5_texture_prefetch_release_all();
void r5_texture_prefetch_stage(bool active);
bool r5_texture_prefetch_stage_active();
void r5_texture_prefetch_adopt(CTexture* t);

// Coherent CPU-ready payload snapshot: published textures awaiting upload.
// Excludes active preparation/materialization, GPU images and upload staging.
void r5_ram_payload_snapshot(u32& out_count, u64& out_bytes);
// Creation-time R4 option snapshot; unlike the live console mask this remains
// stable for the texture lifecycle.
bool r5_texture_ram_first_enabled();

// Bare store: `t` was evaluated for a shader descriptor this draw/dispatch.
// Called from vkDraw.cpp's graphics descriptor assembly (both the full
// rebuild and the per-part cache-hit reuse check) and its compute dispatch,
// for every non-null CTexture actually bound - including a slot whose
// texture has no surface yet (the DeferredLoad/still-loading fallback
// case), since it is the CTexture that must not be judged stale, not its
// surface. CBackend::set_Texture only calls CTexture::bind()/apply_* on a
// real slot CHANGE (R_Backend_Runtime.cpp, outside this lane's owned
// files), so a texture that stays continuously bound across many frames
// would otherwise never refresh dwLastUsedFrame and would read as stale to
// CResourceManager::EvictStalledTextures' age test. One field store, no
// lock, no branch beyond the caller's own null check - safe on every draw.
inline void MarkUsedThisFrame(CTexture* t) { t->dwLastUsedFrame = Device.dwFrame; }

// Re-admits the load of a texture something other than a draw bind wants back
// (the shader bus lane pass), under apply_load's own gate: the failed-load
// backoff (r5_texture_retry_due) and the same-frame emergency-eviction guard.
// Without the gate a lane naming a file that cannot load would queue a load
// every frame.
void r5_texture_admit_reload_if_due(CTexture* t);

// Shader bus texture lane lookup (r5_bus_textures.h owns the aliases): the
// registered `$user$<name>` texture for a shader resource declared `bus_<id>`,
// nullptr for any other name or when no alias exists. Find-only - never creates
// or loads. The draw paths' name-driven fallback calls it for a slot a hand-built
// pipeline (one no CBlender_Compile bound, so SetMapping never added the alias to
// a texture list) declares as a bus lane.
CTexture* r5_bus_alias_texture(LPCSTR hlsl_name);

// RES-01 promotion (vkResidency.cpp): reopens the ORIGINAL content payload at
// an explicit operator-chosen skip, bypassing r5_texture_load_lod entirely -
// no reduce_lod_texture_list term, no HeapPressureSkip() term; one-mip PNG
// (and any one-mip DDS) clamps that skip to zero. Same file-
// resolution rules and parser (VK_TextureRegistry::CreateFromDDS) as the
// normal Load() path (vkSH_Texture.cpp's r5_load_dds); only the skip
// decision differs. Return type is ID3DBaseTexture* rather than VkImage -
// type-identical on this build (vkCommonTypes.h), spelled this way so this
// header stays Vulkan-header-agnostic like the rest of the file (no
// <vulkan/vulkan.h> pulled in here) - callers that need the VkImage spelling
// cast, same as vkDraw.cpp already does for surface_get_raw(). NULL on any
// failure (missing file, malformed DDS, allocation failure) - out_mem_usage
// is left at 0.
ID3DBaseTexture* r5_load_dds_explicit_skip(LPCSTR name, u32 skip, u32& out_mem_usage);

// RES-01 status (vkResidency.cpp): the ORIGINAL top-level mip count `name`'s
// supported payload declares, resolved via the same fallback rules r5_load_dds
// uses and read by VK_TextureRegistry::PeekDDSMips with no image creation.
// Content-sniffed PNG returns one; missing/unreadable/mipless input also floors
// at one, matching CreateFromDDS's "nothing smaller to sample" rule.
u32 r5_dds_original_mips(LPCSTR name);

// Session-lifetime (never-reset) skip census totals - the cumulative
// counterpart to r5_skip_census_note's own windowed 1 s histograms
// (vkSH_Texture.cpp). Each output bucket mirrors that function's windowed
// shape (content_skip[0..2], pressure_skip[0..4], total_skip[0..6]) but is
// never zeroed by this file's own 1 s flush. vkResidency.cpp's correlated
// per-sweep record ("VK vram sweep:") reads this once per completed sweep
// and subtracts its own previous-sweep snapshot to report a per-sweep
// DELTA bracketed by that record's window_ms - loader worker threads keep
// incrementing between sweeps, so the delta is not an instantaneous
// sample. Torn-read-safe: every counter is read via CompareExchange(&x, 0, 0).
void r5_skip_census_totals(u32& out_loads, u32 out_content[3], u32 out_pressure[5], u32 out_total[7]);
