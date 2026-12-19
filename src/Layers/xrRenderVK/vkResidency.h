// vkResidency.h : manual exact resident top-mip skip for a plain 2D
// file-backed DDS texture, requested through the console, PLUS the automatic
// demand-aware residency controller layered on the exact same transition
// mechanism (r__vk_residency_auto, default 1; see vkResidency.cpp's own
// "automatic controller" section for the full raw-pressure / physical-target
// / wanted-skip / ranking contract).
//
// The controller is ON by default because the raw-pressure load-time gate
// (VK_HW::HeapPressureSkip) can only increase a new texture's skip; it cannot
// recover it, so with automatic residency off a late-loaded texture stays
// blurred for the rest of the run. 0 is a diagnostic A/B gate only; it changes
// neither the manual grammar below nor normal-load bookkeeping.
//
// Grammar (registered in xrRender_console.cpp, USE_VK-gated):
//   vk_residency <texture_name> <skip>   - request exact resident top-mip skip
//   vk_residency status <texture_name>   - report requested/wanted/resident/pending/state
//   vk_residency auto                    - report raw budget, physical target, actions and last no-action reason
//   r__vk_residency_auto 0|1             - cvar: controller default 1; 0 is diagnostic A/B only
// Pipeline, end to end:
//   1. r5_vk_residency_request (operator, string lookup) and the automatic
//      controller's own internal pointer-based admission (vkResidency.cpp,
//      never a console/string lookup - "no duplicate worker pipeline")
//      both fall into the SAME shared admission core: validate the texture
//      (known, loaded, plain 2D, not video/seq/gif/$user$) then - as ONE
//      atomic admission (see vkResidency.cpp's file header comment for why
//      this must be a single critical section, not split state-here/
//      pending-there) - bump CTexture::vk_residency_generation, mark the
//      texture Building, and admit a build task onto this file's own PPL
//      pool (residency_tasks), mirroring r5_texture_task_admit_load's
//      strong-ref-capture shape (vkResourceManager_Resources.cpp). Only an
//      OPERATOR admission moves SVkResidency::requested_skip - the
//      automatic controller only ever moves wanted_skip/resident_skip/
//      pending_skip toward or away from that floor, never the floor itself.
//   2. The worker (r5_vk_residency_build, vkResidency.cpp) builds a fully
//      complete candidate off-thread - VK_TextureRegistry::DemoteMips for a
//      skip increase (GPU-to-GPU mip copy), or a fresh DDS reopen at an
//      explicit skip for a skip decrease (r5_load_dds_explicit_skip,
//      vkSH_Texture.h) - and pushes a completion record. It never touches
//      CTexture::pSurface or CTexture::vk_residency.
//   3. Independently of admission, EVERY successful NORMAL load
//      (CTexture::Load's DDS branch, vkSH_Texture.cpp) calls
//      r5_vk_residency_note_normal_load (below) to record the load's
//      content-requested skip (texture_lod + reduce_lod_texture_list,
//      never HeapPressureSkip) separately from the skip actually resident
//      (content + HeapPressureSkip) - so a texture whose load-time skip was
//      inflated by heap pressure starts life already eligible for the
//      automatic controller's recovery pass instead of carrying a
//      permanent, load-order-dependent skip. Always runs, auto on or off -
//      O(1) field bookkeeping under this file's own lock, never a scan.
//   4. r5_vk_residency_tick, called once per frame from the render thread
//      BEFORE any texture descriptor assembly (CRender::Begin, r5_stubs.cpp),
//      drains completions: a stale generation (a newer request, or an
//      Unload, ran since admission) releases the candidate untouched; a
//      fresh one publishes through CTexture::surface_set (which AddRefs the
//      candidate and retires the OLD surface through the existing
//      timeline-based Release/CollectGarbage path) and releases the
//      worker's own creation reference. When r__vk_residency_auto is set,
//      the SAME call also drives the automatic controller's own throttled
//      scan/rank/admit pass (vkResidency.cpp) - still a bounded, render-
//      thread-owned "slow tick", never per-draw, never a full census in one
//      call.
//   5. r5_vk_residency_resume/_stop_and_wait bracket the same level-load,
//      level-unload, device-create/destroy and vid_restart windows
//      r5_texture_tasks_resume/_stop_and_wait do (see call sites in
//      r5_loader.cpp/r5_stubs.cpp) - stop_and_wait closes admission, drains
//      every already-admitted worker, then drains and discards whatever
//      completions that produced, so nothing publishes into a texture the
//      caller is about to unload/destroy. The automatic controller rides
//      the SAME bracket - it is closed exactly when manual admission is,
//      and its own per-texture dwell/scan-cursor state needs no separate
//      reset: dwell lives on SVkResidency (reset with the rest of that
//      struct by Unload/the stop_and_wait drain) and the scan cursor is a
//      plain resume-anywhere batch position, never a state a stale
//      admission window could corrupt.
#pragma once

#include "../xrRender/SH_Texture.h"

BOOL r5_vk_residency_request(LPCSTR texture_name, u32 skip);
BOOL r5_vk_residency_status(LPCSTR texture_name, LPSTR out, size_t out_size);

// The SAME guarded per-texture read r5_vk_residency_status performs (name
// fixup, lookup, Shape(), refresh_resident_state, then the whole struct read
// under s_vk_residency_guard), delivered as fields instead of a formatted
// line. r5_vk_residency_status is implemented on top of this, so the two can
// never drift apart. It lets a caller interleave these numbers with
// backend-neutral texture facts inside ONE record instead of embedding
// vk_residency's own pre-formatted line.
//
// `state` points at a static string literal ("idle"/"building"/"failed"/
// "unloading"), never at caller or texture storage.
struct VK_ResidencySnapshot
{
	u32 original_mips = 0;
	u32 requested_skip = 0;
	u32 wanted_skip = 0;
	u32 resident_skip = 0;
	u32 pending_skip = 0;
	u32 generation = 0;
	LPCSTR state = "?";
};

// FALSE with `out` untouched whenever there is no residency record to
// report - either no live CTexture answers to this name, or one does but
// nothing has entered residency bookkeeping for it yet.
//
// A REGISTERED texture is not automatically a TRACKED one, and that second
// case must not be answered with TRUE: original_mips is a lazy DDS-header
// fact and the whole struct reads "unknown" for the entire Unload window, so
// a texture with no resident image answers every field with the struct's own
// default - skip 0, gen 0, state idle - which is indistinguishable from a
// genuinely tracked texture that really does sit at skip 0. Answering that
// with success prints an authoritative "resident=0 state=idle" for a texture
// whose real skip nothing has ever looked up.
//
// original_mips is the record's anchor: every skip field is a distance from
// it and means nothing without it, and it is nonzero for every texture this
// file has ever bookkept (r5_dds_original_mips floors at 1). So the zero
// sentinel means "no record", never "no skip" - a tracked zero-skip Idle
// texture has a known mip count and reports TRUE.
BOOL r5_vk_residency_snapshot(LPCSTR texture_name, VK_ResidencySnapshot& out);

// Automatic-controller prerequisite - see this header's item 3
// above for the full contract. Called ONLY from CTexture::Load's DDS
// success path (vkSH_Texture.cpp), never on failure - a failed load keeps
// whatever residency state it already had; retry/backoff state lives
// elsewhere (vkSH_Texture.cpp's own R5_TextureRetry). `content_skip`/
// `resident_skip`/`original_mips` are r5_load_dds's three out-params -
// content-only skip, content+HeapPressureSkip, and the ORIGINAL top-level
// mip count read from the SAME already-open DDS blob r5_load_dds parsed
// (VK_TextureRegistry::PeekDDSMips) - genuinely O(1) field bookkeeping,
// never a second file open under this file's own lock.
void r5_vk_residency_note_normal_load(CTexture* t, u32 content_skip, u32 resident_skip, u32 original_mips);

// Render-thread completion tick. No-op cost beyond one guarded size check
// when the completion queue is empty AND r__vk_residency_auto is off - no
// scan, no per-texture work. With auto on, also drives the automatic
// controller's own throttled scan/rank/admit pass (vkResidency.cpp) at
// most once every several frames - still bounded, still never per-draw.
void r5_vk_residency_tick();

void r5_vk_residency_resume();
void r5_vk_residency_stop_and_wait();

// `vk_residency auto` console status line - cvar state, current pressure
// snapshot (or "n/a" terms where the allocator/swapchain are not ready
// yet), and the last auto-initiated transition. Read-only, guarded the
// same way r5_vk_residency_status is; never called from a draw/tick path.
void r5_vk_residency_auto_status(LPSTR out, size_t out_size);

// CTexture::Unload's hooks (vkSH_Texture.cpp) - bracket Unload's ENTIRE
// body, not just one instant. _begin resets the descriptive residency
// fields to "unknown" (recomputed lazily on the next request/status),
// bumps vk_residency_generation (so any completion captured before this
// Unload can never match again, reload or no reload - see SH_Texture.h's
// SVkResidency comment for why the generation lives on the CTexture object
// rather than an erasable sidecar), and marks the texture Unloading so
// r5_vk_residency_request's admission check refuses ANY new request for
// the whole window Unload is actually touching pSurface/flags.bLoaded -
// the generation bump alone only invalidates a build admitted BEFORE
// Unload starts, not one whose (unguarded, earlier) eligibility read
// happened to land before Unload reached those fields. _end clears
// Unloading back to Idle once Unload has finished.
void r5_vk_residency_unload_begin(CTexture* t);
void r5_vk_residency_unload_end(CTexture* t);

// Slow-tick telemetry. All fields are POD snapshots: queue/worker/candidate
// fields are instantaneous, action fields are monotonic totals for a consumer to
// window by baseline subtraction. Completion/worker bytes are candidate-pool
// subsets, not additive memory totals. Skip sums cover only textures with admitted
// workers; this file has no global texture census and must not scan one.
struct VK_ResidencyTelemetry
{
	u32 completion_count = 0;
	u64 completion_bytes = 0;
	u32 worker_count = 0;
	u64 worker_bytes = 0;
	// s_residency_pending's own key count - DISTINCT textures with an in-flight
	// (admitted, not yet finished) residency worker, manual+auto combined.
	// Never a total tracked/resident-texture census: this file has no global
	// texture census and must not scan one (see this file's own header comment).
	u32 pending_worker_textures = 0;
	u64 requested_skip_sum = 0, wanted_skip_sum = 0, resident_skip_sum = 0, pending_skip_sum = 0;
	u32 promotion_requests = 0, demotion_requests = 0;
	u32 promotion_publishes = 0, demotion_publishes = 0;
	u32 promotion_failures = 0, demotion_failures = 0;
	u32 stale_discards = 0;

	// --- Automatic controller scan/rank telemetry -
	// monotonic totals accumulated across every
	// auto-tick scan pass, windowed by baseline subtraction exactly like
	// the action fields above. They are zero until the controller first
	// scans; setting r__vk_residency_auto to 0 stops new scans/transitions
	// but deliberately does NOT erase already-observed session evidence.
	u32 auto_scanned = 0;             // batch entries examined, every pass
	u32 auto_eligible = 0;            // passed every per-texture filter below plus dwell
	u32 auto_demote_candidates = 0;   // eligible entries that scored as a demote candidate this pass
	u32 auto_promote_candidates = 0;  // eligible entries that scored as a promote candidate this pass
	u32 auto_reject_ineligible = 0;   // $user$/video-seq-gif/not-loaded/no-surface/not-plain-2D/no-mip-chain
	u32 auto_reject_pending = 0;      // vk_residency.state was Building/Unloading, or a normal load task (r5_texture_task_pending) was still in flight
	u32 auto_reject_dwell = 0;        // k_auto_dwell_frames not yet satisfied since the last AUTO transition
	u32 auto_reject_no_fit = 0; // ranked candidate exceeded raw VMA fit hint, raw/target headroom, credit, or pool cap
	u32 auto_emergency_evictions = 0; // cold Unload()s issued only under raw-driver-critical pressure (see r5_vk_residency_auto_scan)
	// A raw-critical tick where the emergency candidate qualified but the
	// eviction gate's fourth condition (no residency worker/completion in
	// flight) held it back - see r5_vk_residency_auto_scan's own emergency
	// block comment. Monotonic, same convention as auto_emergency_evictions.
	u32 auto_emergency_deferred_in_flight = 0;

	// --- Bounded per-scan admission loop telemetry - see
	// r5_vk_residency_auto_scan's own "Bounded per-scan admission loop"
	// comment (vkResidency.cpp) for the full contract. attempted is a
	// monotonic total, windowed like the fields above; byte_cap_exhausted
	// counts scans that stopped specifically because
	// k_auto_scan_byte_budget_bytes was reached, distinct from a lane
	// simply running out of ranked candidates or hitting no-fit/no-credit.
	u32 auto_actions_attempted = 0;      // every candidate the loop evaluated for admission, success or not
	u32 auto_byte_cap_exhausted = 0;     // scans that stopped because the per-scan byte budget was reached
	// Latest scan's own reading (not a monotonic total) - a bounded-BATCH
	// sample, never a whole-corpus census: see each field's own comment
	// beside its definition (vkResidency.cpp) for what it does and does not
	// claim. convergence_estimate_frames is 0 when there is no backlog or
	// this scan admitted no promotions to measure a rate from. The two
	// *_backlog fields are this scan's own unresolved candidate/deficit
	// count when the admission loop stopped; the two *_backlog_trend
	// fields are signed scan-over-scan deltas of those - negative means
	// draining, positive means growing.
	u32 auto_last_convergence_estimate_frames = 0;
	u32 auto_last_demote_backlog = 0;
	s32 auto_demote_backlog_trend = 0;
	u32 auto_last_promote_backlog = 0;
	s32 auto_promote_backlog_trend = 0;
};
void r5_vk_residency_telemetry(VK_ResidencyTelemetry& out);

// True while `t` has a residency build admitted (r5_vk_residency_request
// above) that the worker has not yet FINISHED - mirrors
// r5_texture_task_pending's contract exactly (vkSH_Texture.h), cleared by
// the WORKER on every exit (success or failure), never by the render-thread
// tick - clearing it from the tick would let CTexture::Unload's wait below
// deadlock if Unload runs on the same thread that would otherwise reach the
// next tick() call. CTexture::Unload spins on this the same way it already
// spins on r5_texture_task_pending, so an in-flight worker's
// t->surface_get_raw() read (r5_vk_residency_build) can never race Unload's
// own pSurface mutations.
bool r5_vk_residency_task_pending(CTexture* t);

// True when `t` is resident below its content floor (resident_skip >
// requested_skip as recorded by r5_vk_residency_note_normal_load) - i.e.
// its last normal load was degraded by the raw-pressure gate or the
// prefetch cold skip. One guarded read; false for a texture with no
// residency record.
bool r5_vk_residency_below_content(const CTexture* t);

// Emergency cold-eviction guard: no same-tick reload or request. See
// CTexture::vk_emergency_evicted_frame's own field comment for the full
// contract. Guarded read: TRUE only
// while `t` was emergency-evicted THIS exact frame (r5_vk_residency_auto_scan,
// render thread). Call this from apply_load (vkSH_Texture.cpp, render
// thread) instead of reading the field bare - the stamp it compares
// against is written under the SAME lock this takes, and cleared under it
// from r5_vk_residency_note_normal_load, which runs on a textures_load_tasks
// WORKER thread - a bare unguarded field touch anywhere would be a real
// cross-thread race, not a theoretical one (this file's own "one lock, not
// two" header rationale applies here exactly as it does to SVkResidency).
bool r5_vk_residency_emergency_evicted_this_frame(CTexture* t);
