// vkResidency.cpp : manual residency requests PLUS the automatic demand-aware
// residency controller layered on it (r__vk_residency_auto,
// xrRender_console.cpp - default 1). See vkResidency.h for the shared pipeline
// contract; the sections below cover what is unique to each half.
//
// Locking: s_vk_residency_guard is the ONE lock for everything this file
// touches on shared state: every field of CTexture::vk_residency (including
// vk_residency_generation - see SH_Texture.h's SVkResidency comment for why a
// plain u32 under this lock is correct where a lock-free atomic alone would
// not be), whether residency_tasks is currently admitting new work, and the
// per-texture in-flight-worker count CTexture::Unload's wait spins on. One
// lock rather than the admission-vs-state split vkResourceManager_Resources.cpp
// uses for textures_load_tasks is deliberate: this file's admission decision
// (generation bump + Building state + in-flight-count increment + task
// enqueue), CTexture::Unload's cancellation (Unloading state + generation
// bump) and its wait (task_pending check) must be atomic with EACH OTHER. A
// two-lock design leaves a window between "this request committed to a
// worker" (state == Building) and "that worker is visible to Unload's wait"
// that it cannot close without another handshake. Held for each decision in
// full (never just around single field touches), it makes "a worker touches
// pSurface" and "Unload tears pSurface down" strictly ordered. The automatic
// controller's file-local bookkeeping (scan cursor, auto action counters,
// last-auto-action snapshot for the console status line) is touched only from
// the render thread's tick plus the console's status read, and rides the SAME
// lock for the same reason.
//
// task_group::run() only schedules a lambda, so holding this lock across the
// enqueue call (admission and the tick's publish/discard both do) costs
// nothing blocking, as r5_texture_task_admit_load does with
// s_texture_task_guard around its own textures_load_tasks.run() call.
//
// AUTOMATIC CONTROLLER - overview (detail sits beside each piece below):
// r5_vk_residency_tick(), called once per frame from CRender::Begin
// (r5_stubs.cpp) to drain manual completions, ALSO drives a throttled
// scan/rank/admit pass when r__vk_residency_auto is set: k_auto_tick_interval_frames
// apart, never per-draw, never a full census in one call (a bounded,
// cursor-resumed batch, like CResourceManager::EvictStalledTextures' own
// cursor walk). Each pass:
// (a) snapshots a bounded batch of strong texture refs with creationGuard
//     released before any policy read (CResourceManager::SnapshotTextures);
// (b) computes ONE pressure/headroom snapshot for the whole pass
//     (r5_vk_residency_auto_pressure) from VmaBudget plus a measured reserve;
// (c) computes each eligible texture's wanted_skip from its render-thread
//     demand fields (CTexture::vk_demand_*, SH_Texture.h) or a conservative
//     recency fallback;
// (d) ranks demotion/promotion candidates and admits a BOUNDED BATCH of
//     transitions (k_auto_actions_per_scan actions, or
//     k_auto_scan_byte_budget_bytes total requested/credited bytes, whichever
//     binds first; see r5_vk_residency_auto_scan's "Bounded per-scan admission
//     loop" comment) through the SAME r5_vk_residency_admit core the manual
//     command uses: never a second worker pipeline, never a console/string
//     lookup.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#pragma hdrstop
#include <algorithm>
#include <cstdarg>

#include "vkResidency.h"
#include "vkTexture.h"
#include "vkSH_Texture.h" // r5_load_dds_explicit_skip, r5_dds_original_mips, r5_texture_task_pending
#include "vkRenderTarget.h" // RenderTargetsVK.Stats - auto controller's reserve
#include "vkLog.h"
#include "../xrRender/ResourceManager.h" // CResourceManager::SnapshotTextures
#include "../xrRender/dxRenderDeviceRender.h" // DEV

// Bounded printf-append: formats into buf[len..cap) and advances `len` by what
// was actually stored. xr_sprintf returns -1 on truncation, so the
// `len += xr_sprintf(...)` idiom turns an overlong line into a negative
// offset (and a write before the buffer on the next call). Here a truncated
// or failed format leaves `len` at the NUL, the buffer terminated, and later
// appends no-ops.
static void r5_append_fmt(char* buf, size_t cap, size_t& len, const char* fmt, ...)
{
	if (len + 1 >= cap)
		return;
	buf[len] = 0;
	va_list args;
	va_start(args, fmt);
	const int n = _vsnprintf_s(buf + len, cap - len, _TRUNCATE, fmt, args);
	va_end(args);
	if (n >= 0 && size_t(n) < cap - len)
	{
		len += size_t(n);
		return;
	}
	buf[cap - 1] = 0;
	len = strlen(buf);
}

// $user$ and bNoEvict textures are owner-managed: residency never admits,
// demotes or cold-evicts them (r5_vk_residency_admit), so every snapshot and
// scan filter must bucket the two together.
static bool r5_residency_owner_managed(const CTexture* t)
{
	return t->flags.bUser || t->bNoEvict;
}

void fix_texture_name(LPSTR fn); // vkSH_Texture.cpp - same forward-decl convention vkResourceManager_Resources.cpp uses
extern int r__vk_residency_auto; // xrRender_console.cpp - default 1; 0 is diagnostic A/B only

namespace
{
	xrCriticalSection s_vk_residency_guard;

	BOOL s_residency_tasks_admitted = TRUE;
	xr_task_group s_residency_tasks;
	// Textures with one or more residency builds admitted and not yet
	// finished, keyed to an in-flight COUNT rather than a bool - a newer
	// request's generation cancels an OLDER build's eventual publish (see
	// r5_vk_residency_tick's freshness check) but does not stop it from
	// still running, so two workers can be genuinely in flight for the SAME
	// texture at once; a bool presence map would have the SECOND worker's
	// PendingGuard erase the entry while the FIRST is still reading
	// t->surface_get_raw(). Incremented as part of the SAME critical section
	// that admits the task (see r5_vk_residency_request), decremented
	// (erased at 0) by the WORKER's PendingGuard on every exit - never by
	// the render-thread tick, see r5_vk_residency_task_pending's own
	// declaration comment (vkResidency.h) for why.
	xr_unordered_map<CTexture*, u32> s_residency_pending;
	u32 s_residency_worker_count = 0;
	u64 s_residency_worker_bytes = 0;
	u32 s_promotion_requests = 0, s_demotion_requests = 0;
	u32 s_promotion_publishes = 0, s_demotion_publishes = 0;
	// An auto promotion is sized straight to the texture's wanted skip (see
	// the promote-pool push in r5_vk_residency_auto_scan), so it normally
	// publishes once; a manual vk_residency command may still name any
	// intermediate skip. Separate from s_promotion_publishes above on purpose -
	// "how many promote steps happened" and "how many PUBLISHES landed AT
	// the (current, live) wanted skip" are different questions, and
	// conflating them is exactly the false-telemetry trap the census log
	// below (r5_vk_residency_auto_scan) exists to avoid. An EVENT count,
	// not a per-texture census - no dedup set is kept, so a texture that
	// reaches wanted, drops under fresh pressure, then reaches it again
	// counts twice. Compared against t->vk_residency.wanted_skip at the
	// SAME instant the publish applies c.to_skip to resident_skip, under
	// the same s_vk_residency_guard span - see the completion-drain loop
	// below for the exact comparison.
	u32 s_promotion_reached_wanted = 0;
	u32 s_promotion_failures = 0, s_demotion_failures = 0;
	u32 s_stale_discards = 0;
	// Load-time admission telemetry (see r5_vk_residency_note_normal_load's
	// own comment below for the full contract). Monotonic session totals,
	// touched only under s_vk_residency_guard, same as every counter above -
	// answers "how many textures did the load path itself degrade below
	// their own content skip because of raw heap pressure" versus "how many
	// of those did the automatic controller promote back afterward"
	// (s_promotion_publishes above already answers the second half).
	u32 s_load_admission_total = 0;
	u32 s_load_admission_degraded = 0;
	u32 s_load_admission_degraded_mips = 0;

	// --- Automatic controller state (r__vk_residency_auto) -------------
	// All bookkeeping here is either (a) touched only from the render
	// thread's tick, or (b) read by the console's `vk_residency auto`
	// status line - both go through s_vk_residency_guard, same as every
	// other field this file owns (file header's "one lock, not two").
	//
	// Every constant below is FIXED, not a cvar: r__vk_residency_auto is the
	// controller's only switch, and sane fixed defaults beat another tuning
	// knob. The shared r__vk_streaming_budget ceiling belongs to both this
	// controller and the always-on load-time gate, so it is not duplicated in
	// this policy.

	// Tick cadence: the scan/rank/admit pass below runs on whichever comes FIRST -
	// every Kth r5_vk_residency_tick() call, or once the wall-clock interval has
	// elapsed. Still a "slow render-thread tick", never per-draw, never every
	// frame.
	// A frame counter alone is not enough: the interval is in FRAMES, so when
	// frame time collapses under memory pressure the reclamation rate collapses
	// with it, exactly when it is needed most (a census sweep of ~16 batches x 15
	// frames at ~190 ms/frame takes tens of seconds). The wall-clock bound removes
	// that. 250 ms is deliberately the 60 fps equivalent of 15 frames, so the
	// steady-state cadence is unchanged and only sub-60 fps behaviour differs.
	// Fixed, not a cvar, per this block's convention above: r__vk_residency_auto
	// remains the controller's only switch.
	constexpr u32 k_auto_tick_interval_frames = 15;
	constexpr u32 k_auto_tick_interval_ms = 250;
	// Bounded per-tick enumeration batch - mirrors ps_r__tex_evict_batch_size's
	// cursor-resumed walk (ResourceManager.cpp EvictStalledTextures) so a
	// texture set of any size is covered incrementally across many ticks
	// rather than one unbounded scan.
	//
	// Sized for a REVISIT PERIOD, not for a per-tick cost: the cursor has to
	// come back to a given texture often enough that the demand windows below
	// still mean something when it does. revisit = (textures / batch) *
	// interval frames; at a GAMMA-sized ~20k texture set that is
	// 20000/512*15 = ~586 frames, ~10s at 60 fps. A batch small enough to push
	// the revisit period past the demand windows below would stop the
	// controller ever seeing a texture as "in demand" (see
	// k_auto_demand_window_frames). Per-frame cost is batch/interval = ~34
	// textures, each a few field reads plus one Shape() map lookup; the byte
	// estimators only run for ranked candidates, never for the whole batch.
	constexpr u32 k_auto_scan_batch = 512;
	// Dwell: minimum frames between two AUTO-initiated transitions on the
	// SAME texture, either direction. A manual vk_residency command is
	// never subject to this.
	constexpr u32 k_auto_dwell_frames = 180; // ~3s @ 60 fps
	// Demand window: a texture counts as "in demand" when
	// r5_vk_demand_touch_pass (r5_vk_demand.cpp) stamped vk_demand_frame
	// within this many frames. That stamp is already self-clearing per frame
	// - the pass overwrites frame/pixels/flags wholesale on a texture's first
	// touch in a new frame (r5_vk_demand.cpp) - so vk_demand_frame is exactly
	// "the last frame this texture was drawn", never an accumulated maximum.
	//
	// This MUST be read against the cursor revisit period above, not against
	// a single frame: the scan only looks at any given texture every ~586
	// frames, so a window of "drawn within the last 2 frames" could only pass
	// if the cursor happened to land on a texture during the same two frames it
	// was drawn - which would make fresh demand, and with it retention
	// priority, the projected-pixel wanted-skip formula and every promotion
	// requiring proven visibility, effectively unreachable. 300 frames is
	// narrower than the revisit period (a continuously-drawn texture always
	// qualifies at visit time) and wide enough to survive a few seconds of
	// occlusion behind a wall.
	constexpr u32 k_auto_demand_window_frames = 300; // ~5s @ 60 fps
	// "Bound recently, but with no projected-size record" window -
	// dwLastUsedFrame (MarkUsedThisFrame, vkSH_Texture.h) within this many
	// frames keeps a texture at its content-requested floor instead of
	// guessing a demotion from zero signal. Deliberately WIDER than the
	// demand window above: it is the weaker, coarser signal (a bind with no
	// size attached), so it gets the benefit of the doubt for longer.
	constexpr u32 k_auto_recent_frames = 600; // ~10s @ 60 fps
	// Smallest longest-edge the controller will demote a texture to on its own
	// (a content/operator requested_skip may still force lower). Neither
	// demand signal is a size bound: vk_projected_pixels_max is the bounding
	// sphere's screen diameter (r5_vk_demand.cpp) and knows nothing about UV
	// repeat, and "no signal" is just absence of a bind. A tiled terrain/wall
	// texture covering a few projected pixels but repeated across a large
	// surface would otherwise collapse to its 1x1 tail mip. 256 keeps the
	// saving almost whole (a 256 mip chain is ~1/256 of a 4096 one) while
	// bounding that blur; textures at or under 256 are never demoted.
	constexpr u32 k_auto_min_resident_dim = 256;
	// "Stale beyond recent+dwell" - the emergency cold-eviction candidate
	// filter's own staleness bar, well above
	// k_auto_recent_frames alone: a texture only qualifies once it has
	// sat outside BOTH the "recently used" window above AND a full
	// controller dwell period, so a texture the controller only just
	// finished demoting/promoting normally is never immediately re-picked
	// as an emergency target - the same anti-oscillation margin dwell
	// already gives ordinary auto transitions.
	constexpr u32 k_auto_emergency_stale_frames = k_auto_recent_frames + k_auto_dwell_frames; // ~13s @ 60 fps
	// Hysteresis band, in bytes, applied to BOTH headroom terms (raw and
	// target - see AutoPressureSnapshot): a headroom of exactly 0 opens
	// demotion, and a GROWTH promotion needs both headrooms back above this
	// margin. A fixed byte value, not a percentage, keeps the band's meaning
	// identical across GPUs of very different total budget.
	constexpr u64 k_auto_hysteresis_bytes = 64ull << 20; // 64 MiB
	// Reserve components (RT/swapchain/staging-growth/safety-margin) now
	// live on VK_HW::DeviceLocalStreamingBudget (vkHW.cpp) - it is the same
	// reserve baked into the effective streaming target itself, so it has
	// to be computed there once rather than duplicated here and risking the
	// two drifting apart. AutoPressureSnapshot below just reads the
	// breakdown back out.
	//
	// Bounded per-SCAN action budget: a single "one winner per tick" admission
	// would serialize recovery of a large under-resident backlog at the tick
	// cadence (k_auto_tick_interval_frames, ~4 Hz) regardless of how many
	// candidates were found, and the backlog would never converge. Both bounds
	// below are independent accounting from the standing pool
	// (k_auto_candidate_pool_count/_bytes below): the pool bounds OUTSTANDING work
	// across many ticks, these bound the RATE a single scan may admit on top of
	// it. They must rise together: raising only the action count while the pool
	// stays shallow lets the pool's `pool_room_for` check close every lane after
	// the first handful of picks. Ranking stays authoritative: the loop always
	// takes the CURRENT best remaining candidate in each lane and stops the
	// instant one does not fit/fund; it never skips down to a cheaper,
	// lower-ranked one.
	constexpr u32 k_auto_actions_per_scan = 64;
	constexpr u64 k_auto_scan_byte_budget_bytes = 128ull << 20; // 128 MiB requested (promote) + credited (demote-saved) per scan
	// Controller's own standing in-flight footprint cap - independent of
	// pressure headroom (raw_free_bytes / raw_headroom_bytes already answer
	// driver allocation safety): bounds how deep admitted-but-not-yet-
	// published AUTO candidates may pile up if publication lags admission by
	// several ticks. The per-scan action/byte budget above bounds ADMIT
	// RATE; this bounds standing DEPTH. Raised alongside the per-scan action
	// budget (see its own comment) - a demote candidate is typically a
	// single mip step, a few hundred KB to a few MB, so dozens can be
	// in flight at once well inside the byte figure below. Checked against
	// worker_bytes plus undrained completion bytes, which already count
	// toward real VmaBudget::usage the instant the worker allocates - this
	// is a scope bound on the controller itself, never a second subtraction
	// from pressure headroom (that would double-count bytes VmaBudget
	// already reports as used).
	constexpr u64 k_auto_candidate_pool_bytes = 256ull << 20; // 256 MiB
	constexpr u32 k_auto_candidate_pool_count = 64;
	// Demote credit, in bytes: the exact STEADY-STATE saving of an AUTO
	// demotion that has PUBLISHED (not merely been admitted) and has not yet
	// been re-spent on a recovery promotion.
	//
	// This is what makes recovery eligible while usage sits ABOVE the
	// streaming target. Credit redistributes the eventual resident set from
	// cold textures to demanded ones rather than treating the target as an
	// order-dependent load gate. It is deliberately NOT a claim that
	// VmaBudget::usage fell at that instant: the old image can remain in the
	// timeline-retired list for a few frames, so every credit-funded
	// promotion still must fit the CURRENT raw VMA free+slack snapshot.
	//
	// Capped, so a long demote streak (a level unload, say) cannot bank
	// enough to pay for one large overshoot afterwards. Cleared whenever
	// usage is back under target (credit is no longer needed; ordinary
	// headroom promotion governs instead) and at every resume/stop_and_wait
	// bracket.
	//
	// Credit is sized in bytes rather than counting turns: a promotion-per-
	// demotion turn flag would be blind to size (a 4 MB recovery costing the
	// same "turn" as a 200 MB one) and would stop recovering entirely once
	// demotions ran out - the exact state a settled scene reaches.
	constexpr u64 k_auto_credit_cap_bytes = 256ull << 20; // 256 MiB

	u32 s_auto_promotions = 0, s_auto_demotions = 0;
	// Last AUTO-initiated transition, for the `vk_residency auto` status
	// line only - VK_ResidencyTelemetry (vkResidency.h) stays a manual+
	// auto AGGREGATE (both callers share s_promotion_requests etc. already
	// - "no duplicate worker pipeline" applies to counters too).
	shared_str s_auto_last_texture;
	u32 s_auto_last_from_skip = 0, s_auto_last_to_skip = 0, s_auto_last_frame = 0;
	// Live demote credit - see k_auto_credit_cap_bytes above for the contract.
	u64 s_auto_demote_credit_bytes = 0;
	// Monotonic totals for the status line: how much credit the controller has
	// earned and spent all session, so "recovery is starved" and "recovery is
	// funded but nothing wants it" read as different states in the evidence.
	u64 s_auto_credit_earned_bytes = 0, s_auto_credit_spent_bytes = 0;

	// --- Automatic controller scan/rank/emergency telemetry - monotonic
	// totals, see VK_ResidencyTelemetry's own field comments (vkResidency.h)
	// for what each counts. Touched only from r5_vk_residency_auto_scan
	// (render thread), read (under the same lock) by r5_vk_residency_telemetry.
	u32 s_auto_scanned = 0, s_auto_eligible = 0;
	u32 s_auto_demote_candidates = 0, s_auto_promote_candidates = 0;
	// Latest bounded-batch shortfall: sum of (resident_skip - wanted_skip)
	// for all under-resident textures examined in that scan. It names the
	// difference between "no texture currently needs recovery" (0) and
	// "recovery demand exists but the regime/funding prevented it" (>0)
	// without claiming a whole-corpus census.
	u32 s_auto_last_promote_deficit_sum = 0;
	// Bounded-loop telemetry (item: multiple actions per scan). Attempted
	// counts every candidate the loop actually evaluated for admission this
	// session, success or not - "published" (how many of those actually
	// went through) is s_auto_promotions + s_auto_demotions, already
	// tracked above; this is the ONLY genuinely new counter, since
	// duplicating an existing sum under a second name would just be two
	// numbers that can drift. Byte-cap-exhausted counts scans that stopped
	// specifically because k_auto_scan_byte_budget_bytes was reached, as
	// opposed to a lane running out of ranked candidates or hitting no-fit/
	// no-credit - a DIFFERENT stopping reason worth telling apart in the
	// evidence from "nothing left to do".
	u32 s_auto_actions_attempted = 0;
	u32 s_auto_byte_cap_exhausted = 0;
	// Latest scan's own convergence estimate: at THIS scan's admit rate
	// (promotions actually admitted this pass), how many more frames until
	// the promote deficit THIS SAME batch observed would clear. 0 means
	// either no backlog (s_auto_last_promote_deficit_sum == 0) or a backlog
	// exists but this scan admitted no promotions to measure a rate from -
	// never a fabricated rate from zero actions. A per-scan reading, not a
	// smoothed whole-run rate: the batch is a bounded cursor window, not a
	// census, so the honest claim is "at this pass' rate", never "overall".
	u32 s_auto_last_convergence_estimate_frames = 0;
	// Explicit backlog + trend, one pair per pool, so "the batch this scan
	// looked at" and "is that batch's own backlog moving down over
	// successive scans" are both directly readable instead of inferred from
	// action counts alone. Each is a BOUNDED-BATCH sample (this cursor-
	// resumed scan's own candidates only, see k_auto_scan_batch) compared to
	// the SAME sample from the previous scan - never a global corpus
	// census, and never a claim that the cursor revisits the identical
	// texture set tick to tick (it does not - see k_auto_scan_batch's own
	// revisit-period comment). Trend is signed: negative means this pass'
	// backlog fell versus the last one (draining), positive means it grew.
	u32 s_auto_last_demote_backlog = 0;   // this scan's demote candidates left unadmitted when the loop stopped
	s32 s_auto_demote_backlog_trend = 0;
	u32 s_auto_last_promote_backlog = 0;  // this scan's promote deficit (mips) left unresolved when the loop stopped
	s32 s_auto_promote_backlog_trend = 0;
	u32 s_auto_reject_ineligible = 0, s_auto_reject_pending = 0, s_auto_reject_dwell = 0, s_auto_reject_no_fit = 0;
	// --- Promote-gate attribution (see the TODOs at the can_grow hysteresis check
	// and the raw_critical promote-pool gate further down, and
	// log_promote_gate_attribution's comment for how these are reported).
	// Session-cumulative, same "read under s_vk_residency_guard" convention as
	// every other s_auto_* counter above. Mutually exclusive per scan by
	// construction:
	//   - s_auto_gate_no_demand: scans where NO texture was under-resident
	//     (promote_deficit_sum == 0).
	//   - s_auto_gate_raw_critical_suppressed: real deficit existed
	//     (promote_deficit_sum > 0) but raw_critical was true for this scan's
	//     pressure snapshot (read once at scan start, never resampled mid-scan),
	//     so the promote pool was never populated (see "Collected in EVERY regime
	//     except raw_critical" at the promote-pool push).
	//   - s_auto_gate_can_grow_hysteresis: the dead-band hold (0 < headroom <
	//     k_auto_hysteresis_bytes on either term), a whole-batch hold before any
	//     texture is scanned.
	//   - s_auto_gate_credit_underfunded: over_target promote attempts that fit
	//     the raw/pool caps but exceeded remaining_credit ("needs more published
	//     demote credit"), as opposed to any other no-fit reason already folded
	//     into s_auto_reject_no_fit.
	//
	// s_auto_gate_scans_total is the denominator for the three scan-level buckets:
	// incremented once per scan at EITHER classification branch (dead_band, or the
	// no_demand/raw_critical_suppressed check below), monotonic and NEVER reset,
	// unlike s_census_ticks/s_census_raw_critical_ticks, which flush_census zeroes
	// every sweep boundary and which therefore cannot anchor a delta across this
	// closure's 5 s log window. A window's (delta no_demand + delta
	// raw_critical_suppressed + delta hysteresis) versus delta scans_total
	// reconstructs the per-scan mix for scans this throttle skipped logging
	// individually.
	u32 s_auto_gate_scans_total = 0;
	u32 s_auto_gate_no_demand = 0;
	u32 s_auto_gate_raw_critical_suppressed = 0;
	u32 s_auto_gate_can_grow_hysteresis = 0;
	u32 s_auto_gate_credit_underfunded = 0;
	// Demote-direction regime suppression - session-cumulative, mirrors the
	// promote-gate buckets above but for the OTHER lane. The demote_pool
	// push (`if (must_demote)`, at the over-resident branch further down)
	// is gated on the SAME whole-scan regime boolean the promote hysteresis
	// hold is, so an over-resident, otherwise-eligible texture is invisible
	// to `demote candidates` whenever must_demote is false (dead_band OR
	// can_grow), with NO reject_* counter firing for it - dwell/no-fit/
	// ineligible/pending are all per-CANDIDATE tests inside/after ranking,
	// and a texture suppressed here never reaches ranking at all. This is
	// exactly that count: see log_demote_gate_attribution below for how it
	// is reported, and s_census_hist[0] (regime-independent) for the
	// population it is drawn from.
	u32 s_auto_demote_regime_suppressed = 0;
	// Sub-breakdown of s_auto_reject_ineligible above - by far the largest
	// reject bucket - naming WHICH eligibility test fired.
	// One counter per distinct `++reject_ineligible;` site in the scan
	// loop, in source order: user texture or the ref went stale, video/
	// media texture (Theora/AVI/seq/gif - never residency-managed),
	// not yet loaded or still loading, VkImage/Shape() lookup failed (no
	// resident surface to act on), multi-layer or 3D (layers/depth != 1,
	// outside this controller's 2D-mip-chain model), and no mip chain to
	// skip at all (original_mips <= 1).
	u32 s_auto_reject_ineligible_user = 0;
	u32 s_auto_reject_ineligible_media = 0;
	u32 s_auto_reject_ineligible_not_loaded = 0;
	u32 s_auto_reject_ineligible_no_shape = 0;
	u32 s_auto_reject_ineligible_multi_layer = 0;
	u32 s_auto_reject_ineligible_no_mips = 0;
	u32 s_auto_emergency_evictions = 0;
	// A raw-critical tick where a qualifying emergency candidate existed but
	// the fourth eviction-gate condition (no residency worker/completion
	// currently in flight - see r5_vk_residency_auto_scan's own emergency
	// block comment) held it back. Purely observational, monotonic like
	// auto_emergency_evictions above: distinguishes "raw-critical pressure
	// with recovery already underway, evicting would race it" from "raw-
	// critical pressure with genuinely nothing left to try" in the evidence.
	u32 s_auto_emergency_deferred_in_flight = 0;
	// Last no-transition-picked reason and last emergency eviction, for
	// the `vk_residency auto` status line only - string literal only,
	// same "safe across the async boundary" contract Completion::
	// fail_reason already documents; never freed/reallocated text.
	LPCSTR s_auto_last_no_action_reason = "controller has not run yet";
	shared_str s_auto_last_emergency_texture;
	u64 s_auto_last_emergency_bytes = 0;
	u32 s_auto_last_emergency_frame = 0;

	struct Completion
	{
		ref_texture t;
		u32 generation = 0;
		u32 from_skip = 0;
		u32 to_skip = 0;
		VkImage candidate = VK_NULL_HANDLE;
		u32 mem_usage = 0;
		u64 candidate_bytes = 0;
		// Demotion bytes that become spendable credit only AFTER this exact
		// candidate publishes and retires its old image. Banking at admission
		// would be wrong: the old image and candidate coexist until publish, so
		// a recovery admitted in that window could spend memory that had not
		// actually been freed yet.
		u64 published_demote_credit_bytes = 0;
		BOOL ok = FALSE;
		LPCSTR fail_reason = nullptr; // string literal only - safe across the async boundary
	};

	xrCriticalSection s_completion_guard;
	xr_vector<Completion> s_completions;

	// --- Allocator-call attribution (dxdebug, wall-clock throttled) ------
	// Two counters, both scoped to what this file can measure:
	//   - s_alloc_admissions_window: how many times s_residency_tasks.run()
	//     (r5_vk_residency_admit) launched a PPL chore this window. MSVC's
	//     task_group::run<F> allocates that chore via plain `new` (concrt.h
	//     _InternalAlloc) and task_handle<F> (ppl.h) declares no operator new
	//     override, so it resolves to the process-wide overridden global operator
	//     new (xrMemory.h): a real heap allocation per admission, not a
	//     candidate/rejected count. Manual and auto admissions are not
	//     distinguished; both call the same run() site.
	//   - s_alloc_completions_window: how many Completion entries
	//     r5_vk_residency_tick drained this window (publish, discard and failure
	//     all count). Each drained entry causes at least one RendererLog call;
	//     whether a given call allocates depends on the logger's
	//     LogRecord::Message (xrCore/log.h, an xr_string that allocates unless the
	//     body fits its small-string buffer) and on -dxdebug for DedicatedOnly records,
	//     so this is a call count, not a proven allocation count; some completions
	//     emit more than one such call (a published demotion also logs its credit
	//     line).
	// Neither counter is a substitute for the rs_stats "Memory:" line
	// (xrEngine/Stats.cpp, a peak-hold+EMA of the process-wide Memory.stat_calls
	// heap-manager call count, not bytes). Correlating them is deliberately NOT
	// attempted: Memory.stat_calls is a plain (non-atomic) u32 written from every
	// thread that calls new/delete/mem_alloc, including the residency worker pool
	// and the texture loader pool, so an unsynchronized read is not defined
	// behaviour; it would first have to be made atomic (xrCore/xrMemory.h). Both
	// counters here are collected under s_vk_residency_guard/s_completion_guard,
	// the same locks this file uses everywhere else, so they are race-free.
	u32 s_alloc_admissions_window = 0;   // s_residency_tasks.run() launches this window
	u32 s_alloc_completions_window = 0;  // r5_vk_residency_tick drain events this window
	u32 s_last_alloc_attrib_log_ms = 0;

	void push_completion(Completion&& c)
	{
		xrCriticalSectionGuard g(s_completion_guard);
		s_completions.push_back(std::move(c));
	}

	// Recomputes original_mips (lazy, cached forever once known - it is a
	// fixed fact about the asset on disk) and resident_skip (recomputed
	// every call - cheap, one Shape() lookup already done by the caller) for
	// `t`. Caller holds s_vk_residency_guard.
	void refresh_resident_state(CTexture* t, LPCSTR name, u32 current_mips)
	{
		if (0 == t->vk_residency.original_mips)
			t->vk_residency.original_mips = r5_dds_original_mips(name);
		const u32 original = t->vk_residency.original_mips;
		t->vk_residency.resident_skip = (original > current_mips) ? (original - current_mips) : 0;
	}

	// Cancels an in-flight replacement without forgetting the live surface's
	// descriptive mip state. CTexture::Unload owns the real full reset.
	void cancel_residency(CTexture* t)
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		const CTexture::SVkResidency previous = t->vk_residency;
		t->vk_residency = CTexture::SVkResidency();
		t->vk_residency.original_mips = previous.original_mips;
		t->vk_residency.requested_skip = previous.requested_skip;
		t->vk_residency.wanted_skip = previous.wanted_skip;
		t->vk_residency.resident_skip = previous.resident_skip;
		++t->vk_residency_generation;
		++s_stale_discards;
	}

	// Worker body, run on residency_tasks. Never touches t->pSurface or
	// t->vk_residency directly - only reads cName-derived state captured at
	// admission (debug_name) and t->surface_get_raw() (a raw handle read;
	// CTexture::Unload's r5_vk_residency_task_pending wait is what keeps
	// this safe against Unload's own pSurface mutations, same guarantee
	// r5_texture_task_pending gives Load()'s worker). Produces exactly one
	// completion, always - even on failure - so stop_and_wait's drain can
	// account for every admitted texture.
	void r5_vk_residency_build(CTexture* t, u32 generation, u32 from_skip, u32 to_skip,
	                           const shared_str& debug_name, u64 published_demote_credit_bytes, u64& worker_bytes)
	{
		Completion c;
		c.t = ref_texture(t);
		c.generation = generation;
		c.from_skip = from_skip;
		c.to_skip = to_skip;
		c.published_demote_credit_bytes = published_demote_credit_bytes;

		if (to_skip > from_skip)
		{
			// Demotion: GPU-to-GPU copy of the surviving mips out of
			// whatever the texture is CURRENTLY resident at. See
			// VK_TextureRegistry::DemoteMips for why this is safe even if
			// pSurface changed since admission (it pins whatever handle is
			// live at copy time, or fails cleanly if that handle is gone).
			VkImage old_surface = (VkImage)t->surface_get_raw();
			c.candidate = TexturesVK.DemoteMips(old_surface, to_skip - from_skip, *debug_name);
			c.fail_reason = "GPU demote copy failed";
		}
		else
		{
			// Promotion: the surviving image has fewer mips than requested,
			// so the higher-resolution levels must come from disk - reopen
			// the original DDS at the explicit skip, bypassing
			// HeapPressureSkip entirely.
			u32 mem = 0;
			c.candidate = (VkImage)r5_load_dds_explicit_skip(*debug_name, to_skip, mem);
			c.mem_usage = mem;
			c.fail_reason = "DDS reopen failed";
		}
		c.ok = (VK_NULL_HANDLE != c.candidate);
		if (c.ok)
		{
			c.fail_reason = nullptr;
			c.candidate_bytes = TexturesVK.MarkCandidate(c.candidate);
			// DemoteMips reports no byte count; the registry's size for the
			// surviving image is the footprint the publish step records.
			if (to_skip > from_skip)
				c.mem_usage = u32(std::min<u64>(c.candidate_bytes, u32(-1)));
			worker_bytes = c.candidate_bytes;
			if (worker_bytes)
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				s_residency_worker_bytes += worker_bytes;
			}
		}

		push_completion(std::move(c));
	}

	enum class EAdmitResult : u8 { Admitted, NoOpAlready, Rejected };

	// Shared, pointer-based admission core - the SAME atomic generation-
	// bump/Building/enqueue span this file's header comment describes,
	// reused by the operator's r5_vk_residency_request (string lookup then
	// this) and the automatic controller's own scan/rank/admit pass
	// (already holds a strong ref, never a name lookup - "no duplicate
	// worker pipeline"). `is_manual` selects which half of SVkResidency
	// this caller may move: only an operator command sets requested_skip
	// (the content/pressure floor - SH_Texture.h's own field comment); the
	// controller only ever moves wanted_skip/pending_skip/state toward or
	// away from that floor, and additionally stamps
	// auto_last_transition_frame for its own dwell timer. `wanted_to_record`
	// is the value written to SVkResidency::wanted_skip - the operator's
	// own `skip` for a manual call (wanted mirrors requested exactly,
	// single-shot), or the controller's full computed ideal for an auto
	// call (equal to `skip` for the controller's own demote and promote
	// transitions, which both go straight to the computed ideal in one
	// build; pending_skip is the in-flight transition's target).
	// `is_manual` also routes rejection reasons: Msg (console-
	// visible) for the operator, RendererLog DedicatedOnly for the controller -
	// "Logs through RendererLog conventions", not the console, for a
	// caller with no human waiting on a reply.
	EAdmitResult r5_vk_residency_admit(CTexture* t, LPCSTR name, u32 skip, u32 wanted_to_record,
	                                   BOOL is_manual, u64 published_demote_credit_bytes = 0, u32* out_generation = nullptr)
	{
		if (t->flags.bUser)
		{
			if (is_manual) Msg("! vk_residency: '%s' is a $user$ texture - not eligible", name);
			return EAdmitResult::Rejected;
		}
		//	bNoEvict owners (sky env copy, colour-map LUTs) copy the surface
		//	rather than apply it, so dwLastUsedFrame/demand never move and the
		//	texture always looks cold; neither a demotion nor the emergency
		//	Unload may touch it, same as the shared age evictor
		//	(CResourceManager::EvictStalledTextures).
		if (t->bNoEvict)
		{
			if (is_manual) Msg("! vk_residency: '%s' is marked no-evict - not eligible", name);
			return EAdmitResult::Rejected;
		}
		if (t->pTheora || t->pAVI || t->is_seq() || t->is_gif())
		{
			if (is_manual) Msg("! vk_residency: '%s' is a video/seq/gif texture - not eligible", name);
			return EAdmitResult::Rejected;
		}
		if (!t->flags.bLoaded || t->flags.bLoading)
		{
			if (is_manual) Msg("! vk_residency: '%s' is not loaded yet", name);
			return EAdmitResult::Rejected;
		}

		VkImage surface = (VkImage)t->surface_get_raw();
		u32 width = 0, height = 0, mips = 0, layers = 0, depth = 0;
		if (VK_NULL_HANDLE == surface || !TexturesVK.Shape(surface, width, height, mips, layers, depth))
		{
			if (is_manual) Msg("! vk_residency: '%s' has no GPU surface", name);
			return EAdmitResult::Rejected;
		}
		if (layers != 1 || depth != 1)
		{
			if (is_manual) Msg("! vk_residency: '%s' is not a plain 2D texture (layers %u, depth %u) - not eligible", name, layers, depth);
			return EAdmitResult::Rejected;
		}

		// Read-only snapshot range checks below. Final commit guard also
		// validates generation, load state, and surface identity before
		// admitting work.
	u32 original_mips, current_skip, observed_generation;
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		if (CTexture::SVkResidency::Unloading == t->vk_residency.state)
		{
			if (is_manual) Msg("! vk_residency: '%s' unloading - request refused", name);
			return EAdmitResult::Rejected;
		}
		refresh_resident_state(t, name, mips);
		original_mips = t->vk_residency.original_mips;
		current_skip = t->vk_residency.resident_skip;
		observed_generation = t->vk_residency_generation;
	}

		if (original_mips <= 1)
		{
			if (is_manual) Msg("! vk_residency: '%s' has no mip chain to demote/promote", name);
			return EAdmitResult::Rejected;
		}
		if (skip == current_skip)
		{
			if (is_manual) Msg("- vk_residency: '%s' already resident at skip %u", name, skip);
			return EAdmitResult::NoOpAlready;
		}
		if (skip >= original_mips)
		{
			if (is_manual) Msg("! vk_residency: '%s' has %u mips - skip %u would drop them all", name, original_mips, skip);
			return EAdmitResult::Rejected;
		}

		// Single atomic admission: Unloading re-check, admission-open re-check,
		// generation bump, Building state, in-flight-count increment and the
		// task enqueue itself all happen under ONE held s_vk_residency_guard
		// span - see this file's header comment for why splitting this into
		// separate critical sections (state here, pending-count there) leaves a
		// window CTexture::Unload's wait could slip through. Nothing above this
		// point commits anything, so every early return above is a clean no-op.
		u32 generation;
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			if (CTexture::SVkResidency::Unloading == t->vk_residency.state)
			{
				if (is_manual) Msg("! vk_residency: '%s' is unloading - request refused", name);
				return EAdmitResult::Rejected;
			}
			if (!s_residency_tasks_admitted)
			{
				if (is_manual) Msg("! vk_residency: admission closed (level unloading/device resetting)");
				return EAdmitResult::Rejected;
			}

			if (observed_generation != t->vk_residency_generation ||
				!t->flags.bLoaded || t->flags.bLoading ||
				(VkImage)t->surface_get_raw() != surface)
			{
				if (is_manual) Msg("! vk_residency: '%s' changed during admission - request refused", name);
				return EAdmitResult::Rejected;
			}
			generation = ++t->vk_residency_generation;
			if (is_manual)
				t->vk_residency.requested_skip = skip;
			else
				t->vk_residency.auto_last_transition_frame = Device.dwFrame;
			t->vk_residency.wanted_skip = wanted_to_record;
			t->vk_residency.pending_skip = skip;
			t->vk_residency.state = CTexture::SVkResidency::Building;
			++s_residency_pending[t];
			++s_residency_worker_count;
			if (skip < current_skip)
				++s_promotion_requests;
			else
				++s_demotion_requests;

			ref_texture keep(t);
			shared_str debug_name = name;
			s_residency_tasks.run([keep, generation, current_skip, skip, debug_name, published_demote_credit_bytes]()
			{
				struct PendingGuard
				{
					CTexture* t;
					u64 bytes = 0;
					~PendingGuard()
					{
						xrCriticalSectionGuard g(s_vk_residency_guard);
						auto it = s_residency_pending.find(t);
						if (it != s_residency_pending.end() && 0 == --it->second)
							s_residency_pending.erase(it);
						--s_residency_worker_count;
						s_residency_worker_bytes -= bytes;
					}
				} pending_guard{keep._get()};

				r5_vk_residency_build(keep._get(), generation, current_skip, skip, debug_name,
				                       published_demote_credit_bytes, pending_guard.bytes);
			});
			++s_alloc_admissions_window; // still under s_vk_residency_guard - see counter's own comment
		}

		if (is_manual)
			Msg("- vk_residency: '%s' skip %u -> %u requested (gen %u)", name, current_skip, skip, generation);
		// Auto-path admission logs nothing here: r5_vk_residency_auto_scan folds
		// each admission into its admission-event window (out_generation lets
		// the bounded sample carry this generation number), see that window's
		// declaration comment in this file for the accounting. Manual (operator
		// console command) admissions keep the Msg line above - they are
		// operator-paced, never a per-frame automatic source.
		if (out_generation)
			*out_generation = generation;
		return EAdmitResult::Admitted;
	}

	// --- Automatic controller: pressure/headroom -----------------------

	// --- Automatic controller: pressure/headroom -----------------------

	// One pressure/headroom snapshot per auto-tick pass - never per texture.
	//
	// TWO INDEPENDENT SIGNALS, never conflated:
	//
	//   RAW    - the driver's live VmaBudget. Exhausting it means the next
	//            vmaCreateImage FAILS, so this is the emergency-OOM signal and
	//            the only one allowed to authorise a full cold eviction. It
	//            oscillates by hundreds of MB at constant usage, so no policy
	//            target may be derived from it.
	//   TARGET - the EFFECTIVE streaming target (VK_HW::DeviceLocalStreamingBudget):
	//            live raw budget minus reserve by default, bounded above by
	//            r__vk_streaming_budget of the PHYSICAL heap size as a fixed
	//            ceiling. SOFT: see r5_vk_residency_auto_scan's soft-target
	//            invariant for what happens when non-demotable allocations
	//            alone exceed it.
	//
	// Reserve is derived from available telemetry and never added to usage
	// attribution: usage/budget come straight from VmaBudget
	// (authoritative); every reserve term is either an exact registry read or
	// an explicitly labelled conservative estimate, never summed INTO usage
	// itself. Computed ONCE, on VK_HW::DeviceLocalStreamingBudget (vkHW.cpp) -
	// it is the SAME reserve baked into the effective target above, so this
	// snapshot just reads the breakdown back out instead of re-deriving it
	// and risking the two disagreeing.
	struct AutoPressureSnapshot
	{
		BOOL available = FALSE;       // FALSE before vma_allocator exists - "n/a", never a false zero
		BOOL swapchain_known = FALSE; // FALSE = swapchain reserve folded into the fixed fallback, not measured
		BOOL target_clipped = FALSE;  // the live-budget default is below the physical ceiling and bound it
		u64 raw_budget_bytes = 0;      // VmaBudget::budget - the DRIVER's live figure
		u64 usage_bytes = 0;           // VmaBudget::usage - bytes in allocated VkDeviceMemory blocks
		u64 physical_target_bytes = 0; // physical heap * r__vk_streaming_budget - the fixed CEILING
		u64 target_bytes = 0;          // min(raw budget - reserve, physical ceiling) - the effective soft target
		u64 raw_free_bytes = 0;       // raw budget - usage, floored at 0
		u64 raw_headroom_bytes = 0;   // raw_free - reserve, floored at 0 - DRIVER-exhaustion signal
		u64 target_headroom_bytes = 0;// target - usage, floored at 0 - POLICY steering signal
		u64 internal_slack_bytes = 0; // free suballocation ranges inside already-paid VMA blocks
		u64 candidate_fit_hint_bytes = 0; // raw_free + internal_slack; VMA feasibility only, never policy relief
		u64 reserve_bytes = 0;
		u64 rt_reserve = 0; // diagnostic only - already inside usage_bytes, excluded from reserve_bytes (see vkHW.h VK_StreamingReserve)
		u64 swapchain_reserve = 0, staging_growth_reserve = 0, safety_margin = 0;
	};

	AutoPressureSnapshot r5_vk_residency_auto_pressure()
	{
		AutoPressureSnapshot snap;
		u64 target = 0, usage = 0, raw_budget = 0, internal_slack = 0, physical_target = 0;
		VK_StreamingReserve reserve;
		if (!HWVK.DeviceLocalStreamingBudget(target, usage, &raw_budget, &internal_slack, &physical_target, &reserve))
			return snap; // available stays FALSE - allocator not ready yet (raw budget itself unknown)
		// target == 0 here is NOT "unavailable" - it is a legitimate reading
		// once live budget - reserve bottoms out (raw budget consumed by the
		// reserve terms alone): must_demote/raw_critical below still need to
		// see usage sitting at/above a real, if zero, target rather than have
		// the controller silently disable itself at the exact moment
		// emergency demotion is most needed.

		snap.rt_reserve = reserve.rt_bytes;
		snap.swapchain_reserve = reserve.swapchain_bytes;
		snap.swapchain_known = reserve.swapchain_known ? TRUE : FALSE;
		snap.staging_growth_reserve = reserve.staging_growth_bytes;
		snap.safety_margin = reserve.safety_margin_bytes;
		snap.reserve_bytes = reserve.total_bytes;

		snap.raw_budget_bytes = raw_budget;
		snap.usage_bytes = usage;
		snap.physical_target_bytes = physical_target;
		snap.target_bytes = target;
		// target = min(live budget - reserve, physical ceiling), so
		// target < physical_target names exactly "the live-budget-derived
		// default is the binding term this call", without re-deriving that
		// default from raw_budget/reserve a second time here.
		snap.target_clipped = target < physical_target;
		snap.raw_free_bytes = (usage < raw_budget) ? (raw_budget - usage) : 0;
		snap.internal_slack_bytes = internal_slack;
		// Candidate fit is a RAW VMA feasibility hint only - "can this
		// replacement image be allocated at all". The target must not hide
		// usable slack from a demotion build, and this must never be read as
		// policy relief.
		snap.candidate_fit_hint_bytes =
			(u64(-1) - snap.raw_free_bytes < internal_slack) ? u64(-1) : (snap.raw_free_bytes + internal_slack);
		// The reserve covers imminent FIXED growth (swapchain footprint,
		// staging back to its peak) and a fixed safety margin - applied here
		// to the RAW signal too, so this controller and the load-time gate
		// (VK_HW::HeapPressureSkip) never disagree about what "the" reserve
		// currently is. Render-target bytes are NOT part of it: they are
		// already fully inside usage_bytes/raw_free_bytes (RTs are
		// vmaCreateImage'd through the same allocator), so folding them into
		// the reserve too would double-subtract them - see rt_reserve's own
		// field comment above and VK_StreamingReserve (vkHW.h) for the
		// evidence this double-count produced.
		snap.raw_headroom_bytes =
			(snap.raw_free_bytes > snap.reserve_bytes) ? (snap.raw_free_bytes - snap.reserve_bytes) : 0;
		snap.target_headroom_bytes = (usage < target) ? (target - usage) : 0;
		snap.available = TRUE;
		return snap;
	}

	// --- Automatic controller: wanted-skip and ranking ------------------

	// Mirrors EVkDemandFlags (xrRenderPC_R5/r5_vk_demand.h) bit-for-bit -
	// duplicated, not included: vkResidency.cpp (xrRenderVK) sits below
	// xrRenderPC_R5 in the module layering and cannot include its headers,
	// the same reason SH_Texture.h (xrRender, shared) leaves
	// CTexture::vk_demand_flags an opaque u32 rather than typing it against
	// that enum. If r5_vk_demand.h's bit values ever move, this copy must
	// move with them.
	enum { k_demand_landscape = 1u << 0, k_demand_hud = 1u << 1, k_demand_skeleton = 1u << 2, k_demand_emissive = 1u << 3 };

	// Retention priority for RANKING only: category flags affect retention
	// priority, never the wanted-skip visual formula. Higher promotes first /
	// demotes last.
	u32 r5_vk_demand_priority(u32 flags)
	{
		if (flags & k_demand_hud) return 3;
		if (flags & (k_demand_skeleton | k_demand_emissive)) return 2;
		if (flags & k_demand_landscape) return 1;
		return 0;
	}

	// Demand freshness - ONE definition, shared by the wanted-skip formula
	// below and the ranking pass, so a change to the window can never leave
	// the two disagreeing.
	//
	// TRUE when r5_vk_demand_touch_pass (r5_vk_demand.cpp) recorded a real
	// projected size for this texture within k_auto_demand_window_frames. That
	// pass overwrites vk_demand_frame/vk_projected_pixels_max/vk_demand_flags
	// wholesale on a texture's first touch in each new frame, so the stamp is
	// always "the last frame this texture was drawn, and that frame's largest
	// projected size" - never an accumulated all-time maximum, and therefore
	// nothing the controller needs to clear on its own.
	// vk_demand_frame == 0 is "never drawn" and never fresh.
	bool r5_vk_residency_demand_fresh(const CTexture* t, u32 now)
	{
		return 0 != t->vk_demand_frame &&
			(now - t->vk_demand_frame) <= k_auto_demand_window_frames &&
			t->vk_projected_pixels_max > 1.f;
	}

	// Wanted skip for one already-eligible texture.
	// `width`/`height` are Shape()'s CURRENT (post-resident_skip) dims.
	u32 r5_vk_residency_auto_wanted(const CTexture* t, u32 width, u32 height, u32 resident_skip,
	                                u32 requested_skip, u32 original_mips, u32 now)
	{
		const bool fresh_demand = r5_vk_residency_demand_fresh(t, now);
		const bool recently_used = (now - t->dwLastUsedFrame) <= k_auto_recent_frames;

		u32 wanted;
		if (fresh_demand)
		{
			// original_dim: full-resolution (mip 0) dimension, recovered by
			// shifting the CURRENT (post-skip) dimension back up by
			// resident_skip levels - each skip level halved it once at
			// load/publish time, so this exactly inverts that, no second
			// DDS header read.
			const u32 original_dim = _max(width, height) << resident_skip;
			u32 ideal = 0;
			if (original_dim > 0)
			{
				float ratio = float(original_dim) / t->vk_projected_pixels_max;
				while (ratio >= 2.f && ideal + 1 < original_mips)
				{
					ratio *= 0.5f;
					++ideal;
				}
			}
			wanted = ideal;
		}
		else if (recently_used)
		{
			// No fresh per-frame size signal, but genuinely still in play -
			// correctness-conservative: sit at the content-requested floor,
			// neither guess a demotion nor force a promotion.
			wanted = requested_skip;
		}
		else
		{
			// No demand signal at all - maximally demotable; this is the
			// controller's primary demotion pool.
			wanted = original_mips - 1;
		}

		// Demotion only: clamp to the largest skip that still leaves a
		// k_auto_min_resident_dim longest edge. A wanted at or below
		// resident_skip comes from real demand (promotion recovery of a
		// load-time HeapPressureSkip) and is left untouched, and the clamp
		// never lands below resident_skip, so it can neither start a
		// promotion nor undo a smaller content-requested size.
		if (wanted > resident_skip)
		{
			u32 dim_floor_skip = 0;
			for (u32 d = _max(width, height) << resident_skip; (d >> 1) >= k_auto_min_resident_dim; d >>= 1)
				++dim_floor_skip;
			wanted = _max(_min(wanted, dim_floor_skip), resident_skip);
		}
		wanted = _max(wanted, requested_skip);   // never better than the content/operator floor
		wanted = _min(wanted, original_mips - 1); // never past the mip chain
		return wanted;
	}

	// --- Automatic controller: no-action status line -------------------
	// Guarded write for the `vk_residency auto` status line's "why did
	// nothing happen this tick" text - see s_auto_last_no_action_reason's
	// own declaration for the string-literal-only contract.
	void r5_vk_residency_auto_note_no_action(LPCSTR reason)
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		s_auto_last_no_action_reason = reason;
	}

	// Correlated per-sweep telemetry ("VK vram sweep:", flush_census below):
	// the regime classification flush_census needs is computed by THIS SAME
	// function's scan/rank/admit pass, far below (raw_critical/over_target/
	// can_grow/dead_band and friends - REGIME LANE section) - which
	// textually follows flush_census's own definition. A `[&]` lambda
	// capture only binds names already declared at the point its body is
	// parsed, so flush_census cannot name those locals directly (they do
	// not exist yet at that point in the source). This POD type gives
	// r5_vk_residency_auto_scan a variable it CAN declare ahead of
	// flush_census's definition - the capture then has a name to bind to -
	// and populate later, once the regime is known, before flush_census
	// actually runs (the sweep-boundary check that calls it sits after the
	// classification loop). By the time flush_census reads it through the
	// reference capture, the same call's populate step has already run.
	struct R5SweepRegimeSnapshot
	{
		LPCSTR regime_name = "";
		LPCSTR suppressed_by = "";
		s64 raw_headroom_bytes = 0;
		s64 target_headroom_bytes = 0;
		bool form_candidates = false;
		u32 promote_candidates = 0;
		u32 promote_deficit_sum = 0;
		u32 demote_candidates = 0;
		u32 promotion_requests = 0, promotion_publishes = 0, promotion_failures = 0;
		u32 demotion_requests = 0, demotion_publishes = 0, demotion_failures = 0;
	};

	// --- Automatic controller: one throttled scan/rank/admit pass ------
	//
	// Called only from r5_vk_residency_tick, only when r__vk_residency_auto
	// is set, only every k_auto_tick_interval_frames frames. See this
	// file's top-of-file "AUTOMATIC CONTROLLER" section for the full
	// per-step contract.
	void r5_vk_residency_auto_scan()
	{
		// Reset, unload and teardown pause the controller through the existing
		// residency stop/wait: r5_vk_residency_stop_and_wait
		// already closes s_residency_tasks_admitted before draining, and
		// r5_vk_residency_admit already refuses new work while it is
		// closed; checking it here too skips the scan/rank work itself
		// (including SnapshotTextures' creationGuard span) for the whole
		// teardown window, rather than doing it just to have the eventual
		// admit call reject it.
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			if (!s_residency_tasks_admitted)
				return;
		}

		static shared_str s_scan_cursor;
		// Revisit-period evidence. SnapshotTextures leaves the cursor empty
		// once its walk runs off the end of the texture map, so an empty
		// cursor after a non-empty batch is exactly "one full sweep
		// completed". Every demand window in this file is sized against that
		// period (see k_auto_scan_batch), so it has to be MEASURED in the log
		// rather than inferred from an assumed texture count.
		static u32 s_sweep_start_frame = 0, s_sweep_ordinal = 0, s_sweep_textures = 0;
		// Sweep-scoped resident-vs-wanted census. The in-flight gauge
		// (VK_ResidencyTelemetry::*_skip_sum, populated by
		// r5_vk_residency_telemetry below and logged in vkDraw.cpp) only sums
		// PENDING worker entries - it reads 0/0/0/0 whenever nothing is
		// currently building, which is correct for what IT measures (an
		// instantaneous in-flight queue depth) but cannot answer "is the
		// corpus at wanted LOD" at an idle instant. This census instead
		// accumulates over every eligible texture the scan cursor visits
		// across one full SnapshotTextures sweep and reports the total at the
		// SAME sweep-boundary cadence the "VK residency sweep #%u" log below
		// already uses - a steady-state pair of numbers (tracked vs below
		// wanted) answerable from the log alone at any moment.
		static u32 s_census_examined = 0;
		static u32 s_census_below_wanted = 0;
		static u64 s_census_deficit_mips = 0;
		// dxdebug-only: byte-level wanted-vs-resident working-set estimate.
		// Costs one extra VK_TextureRegistry::EstimateBytesAtSkip/ImageBytes
		// lookup (same m_guard lock class Shape() below already takes once
		// per eligible texture) per eligible texture - kept off the default
		// path. Still never per-draw: this whole function only runs on the
		// render thread at k_auto_tick_interval_frames cadence.
		static u64 s_census_wanted_bytes = 0;
		static u64 s_census_resident_bytes = 0;
		// Corpus-wide resident-vs-wanted DISTRIBUTION, not just the two
		// scalars above. `tracked`/`below wanted` above answer "how many are
		// short"; this answers the separate question -
		// whether a DONOR supply (textures sharper than their own wanted skip)
		// exists at all to fund that shortfall. Every existing demote/promote-
		// candidate counter is either BATCH-scoped (k_auto_scan_batch, one
		// classification pass, reset every scan) or GATE-suppressed (demote_pool
		// only forms under must_demote, so a dead_band or can_grow scan reports
		// demote_candidates==0 by construction - nothing is even scored - see
		// the dead_band short-circuit above the classification loop below).
		// Neither is comparable against s_census_examined/s_census_below_wanted,
		// which are SWEEP-scoped (one full SnapshotTextures walk). Accumulating
		// here instead, at the SAME sweep scope and cadence, is the only way to
		// read this against `tracked`/`below wanted` without a scope mismatch.
		//
		// Bucketed on (resident_skip - wanted_skip): [0] `< 0` (OVER-resident -
		// sharper than demand needs, a genuine donor), [1] `== 0` (at target),
		// [2..4] `== 1/2/3` mips short, [5] `>= 4` mips short. Each bucket
		// splits further by column [0]=visible (fresh_demand THIS scan - the
		// SAME freshness flag the ranking loop below uses as its own primary
		// key, see r5_vk_residency_demand_fresh's own comment) and [1]=not.
		// Independent of the "room to demote further" floor the demote_pool
		// push below applies (original_mips - 1) and of must_demote/can_grow/
		// dead_band - this measures whether spare resolution EXISTS in the
		// corpus, not whether this scan's regime would currently act on it.
		static u32 s_census_hist[6][2] = {};
		// Bytes recoverable ACROSS THE WHOLE SWEEP if every bucket-[0] (over-
		// resident) texture were demoted all the way to its OWN wanted skip -
		// current bytes minus EstimateBytesAtSkip(..., wanted, ...), summed
		// PER TEXTURE and only for that bucket. Deliberately never a corpus-
		// wide bytes delta (resident_bytes - wanted_bytes below mixes over- and
		// under-resident textures together, which answers a different, net
		// question). dxdebug-only, same extra-registry-lookup cost reasoning
		// as s_census_wanted_bytes above.
		static u64 s_census_over_resident_bytes = 0;
		// Bounded top-N sample of the SAME over-resident population that
		// funds s_census_over_resident_bytes above, named instead of only
		// summed - "N MB recoverable" with no way to say from WHAT.
		// dxdebug-only, same cost/scope reasoning as
		// s_census_over_resident_bytes; SWEEP-scoped and reset by
		// flush_census exactly like the rest of this census, never a
		// per-scan sample (a texture's over-resident rank rarely changes
		// scan to scan the way an admitted-action sample would). Purely
		// descriptive: it names candidates the regime-independent
		// histogram already counts and carries no admission authority -
		// these are NOT what demote_pool would rank, since demote_pool
		// only exists at all under must_demote (see
		// log_demote_gate_attribution below for whether the current
		// regime would act on any of these).
		// Kept-smallest-out selection: while the sweep is still filling
		// the first k_census_over_resident_top_n slots every candidate is
		// kept; once full, a new candidate only replaces the CURRENT
		// smallest kept entry, and only if it is larger - O(k) per
		// candidate, never a sort of the whole corpus (sorted once, for
		// display, at flush).
		constexpr u32 k_census_over_resident_top_n = 8;
		struct OverResidentSample { string_path name; u32 wanted, resident; u64 recoverable_bytes; };
		static OverResidentSample s_census_over_resident_top[k_census_over_resident_top_n];
		static u32 s_census_over_resident_top_count = 0;
		// Sweep-scoped ineligible-bucket census - FLOOR LANE ("VK vram
		// floor:" in flush_census below). Mirrors the existing SESSION-
		// cumulative s_auto_reject_ineligible_* counters (aggregated a few
		// lines below in the scan loop's own lock-guarded block) but
		// SWEEP-scoped like the rest of this census, so the floor line's
		// denominator is "this one corpus pass", never a growing multi-
		// sweep total. Every bucket carries a real measured
		// VK_TextureRegistry::ImageBytes() figure, never an assumed zero -
		// ImageBytes() itself already returns 0 for VK_NULL_HANDLE or an
		// untracked handle, so it is safe to call unconditionally and it
		// reports the true footprint whenever one exists (a media/video
		// texture or a no_shape handle CAN still be a live, byte-costed
		// VkImage). One extra TexturesVK lookup per REJECTED texture in
		// each bucket - never a second walk of the population.
		static u32 s_census_ineligible_no_mips = 0, s_census_ineligible_multi_layer = 0;
		static u32 s_census_ineligible_no_shape = 0, s_census_ineligible_not_loaded = 0, s_census_ineligible_media = 0;
		static u64 s_census_ineligible_no_mips_bytes = 0, s_census_ineligible_multi_layer_bytes = 0;
		static u64 s_census_ineligible_no_shape_bytes = 0, s_census_ineligible_not_loaded_bytes = 0, s_census_ineligible_media_bytes = 0;
		// Regime duty cycle this sweep - answers "was promotion starved by
		// raw_critical (driver out of budget) or by over_target (soft policy
		// ceiling)" as a direct count, instead of forcing a reader to
		// cross-reference the separate 1 Hz "VK residency pressure:" gauge
		// against wall-clock time by hand.
		static u32 s_census_ticks = 0, s_census_raw_critical_ticks = 0, s_census_over_target_ticks = 0;
		// Publishes the sweep census (see the block comment above) and resets it
		// for the next sweep. Called from the one point this function can
		// observe "the cursor just emptied" - the normal end-of-loop path below.
		// !pressure_ok and dead_band do not skip the classification loop above
		// (see the scan-coverage comment on pressure_ok's declaration further
		// down), so every batch SnapshotTextures hands back is folded into this
		// census; there is no "skipped batch" case to disclose here.
		// Populated below, after the classification loop (REGIME LANE
		// section) determines this tick's regime - declared here, ahead of
		// flush_census's definition, purely so flush_census's [&] capture
		// has a name to bind to (see R5SweepRegimeSnapshot's own comment,
		// above this function). Still holds its default-constructed values
		// on a tick that returns before reaching the populate step below
		// (e.g. !s_vk_residency_guard-gated early exits earlier in this
		// function) - flush_census is never called on such a tick either,
		// so a stale/default snapshot can never reach the new log line.
		R5SweepRegimeSnapshot regime_snapshot;

		static u32 s_last_census_log_ms = 0;
		auto flush_census = [&]()
		{
			// Budget query and FLOOR LANE derivation moved OUT of the 5 s
			// throttle below: the correlated per-sweep record ("VK vram
			// sweep:", SWEEP LANE further down) emits once per COMPLETED
			// SWEEP - every flush_census call - not once per 5 s, and reuses
			// these same values rather than recomputing them, so they must
			// exist unconditionally. The pre-existing "VK vram floor:" line
			// below and its dxdebug detail keep their OWN 5 s throttle and
			// OWN text/values exactly as before - only WHEN these locals are
			// computed changed, never what they compute. DeviceLocalStreaming
			// Budget is a live VmaBudget/heap-size read (vkHW.cpp), not a
			// texture-registry walk - the same call this file already made
			// once per throttle window, now once per completed sweep instead.
			u64 census_target = 0, census_usage = 0, census_raw_budget = 0;
			HWVK.DeviceLocalStreamingBudget(census_target, census_usage, &census_raw_budget);

			// --- FLOOR LANE --------------------------------
			// ATTAINABLE FLOOR: the device-local texture bytes that would
			// remain if every demotion-eligible texture sat at its own
			// wanted skip (eligible_at_wanted, the SAME sum
			// s_census_wanted_bytes below always accumulates) plus
			// the full current cost of every ineligible texture this
			// sweep saw. Decides whether the streaming target is even
			// reachable by demotion alone: floor_vs_target > 0 means it
			// is not, and only structural reclamation (content mip
			// chains, whole-image eviction, array/cube demotion) can
			// close the gap - see this file's header/task context for
			// the full reasoning.
			const u64 ineligible_total_bytes = s_census_ineligible_no_mips_bytes + s_census_ineligible_multi_layer_bytes +
			    s_census_ineligible_no_shape_bytes + s_census_ineligible_not_loaded_bytes + s_census_ineligible_media_bytes;
			const u32 ineligible_total_count = s_census_ineligible_no_mips + s_census_ineligible_multi_layer +
			    s_census_ineligible_no_shape + s_census_ineligible_not_loaded + s_census_ineligible_media;
			const u64 attainable_floor_bytes = s_census_wanted_bytes + ineligible_total_bytes;
			// Deliberately NOT eligible_now - eligible_at_wanted (that
			// whole-population net would mix in under-resident textures,
			// which need MORE bytes at their own wanted than they hold
			// today, understating or hiding real demotion savings).
			// s_census_over_resident_bytes sums current-minus-at-wanted ONLY for the
			// diff<0 (over-resident) subset (see the histogram entry below,
			// unconditional for exactly this field), so it is nonnegative by
			// construction: the "bytes recoverable if demoted to own wanted" figure.
			const u64 recoverable_bytes = s_census_over_resident_bytes;
			const s64 floor_vs_target_delta_bytes = s64(attainable_floor_bytes) - s64(census_target);
			// Not gated on dxdebug: the FLOOR LANE below must emit with NO
			// -dxdebug, so the shared 5 s throttle gates on time alone, and the
			// debug-only detail (histogram, over-resident top-N) sits in its own
			// dxdebug check further down, on this SAME timer (no second timer).
			if (RenderDebug::Throttled(s_last_census_log_ms, 5000))
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				    "VK vram floor: sweep=%u | [all-eligible] eligible_now %u MB | eligible_at_wanted %u MB | "
				    "[over-resident-only] recoverable %u MB | "
				    "ineligible no_mips=%u img/%u MB, multi_layer=%u img/%u MB, no_shape=%u img/%u MB, "
				    "not_loaded=%u img/%u MB, media=%u img/%u MB | ineligible_total %u img/%u MB | "
				    "attainable_floor %u MB | target %u MB | floor_vs_target %d MB",
				    s_sweep_ordinal, u32(s_census_resident_bytes >> 20), u32(s_census_wanted_bytes >> 20),
				    u32(recoverable_bytes >> 20),
				    s_census_ineligible_no_mips, u32(s_census_ineligible_no_mips_bytes >> 20),
				    s_census_ineligible_multi_layer, u32(s_census_ineligible_multi_layer_bytes >> 20),
				    s_census_ineligible_no_shape, u32(s_census_ineligible_no_shape_bytes >> 20),
				    s_census_ineligible_not_loaded, u32(s_census_ineligible_not_loaded_bytes >> 20),
				    s_census_ineligible_media, u32(s_census_ineligible_media_bytes >> 20),
				    ineligible_total_count, u32(ineligible_total_bytes >> 20),
				    u32(attainable_floor_bytes >> 20), u32(census_target >> 20),
				    s32(floor_vs_target_delta_bytes / (1ll << 20)));

				if (RenderDebug::Enabled())
				{
				const double wanted_vs_resident = s_census_resident_bytes
				    ? double(s_census_wanted_bytes) / double(s_census_resident_bytes) : 0.0;
				const double wanted_vs_target = census_target
				    ? double(s_census_wanted_bytes) / double(census_target) : 0.0;
				const double wanted_vs_raw = census_raw_budget
				    ? double(s_census_wanted_bytes) / double(census_raw_budget) : 0.0;
				// EVENT count, not a per-texture census: a texture that
				// reaches wanted, later gets demoted back under fresh
				// pressure, then promoted again counts twice here. No
				// dedup set is kept for a session-lifetime diagnostic -
				// `below wanted` above (from THIS sweep's live scan) is
				// the per-texture-at-this-instant answer; this is "how
				// much promotion transition activity has there been".
				u32 reached_wanted_transitions;
				{
					xrCriticalSectionGuard guard(s_vk_residency_guard);
					reached_wanted_transitions = s_promotion_reached_wanted;
				}
				RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK residency census: sweep #%u | %u tracked, %u below wanted (%u%%), %llu total mip-deficit "
				    "| %u reached-wanted promotion transitions this session | wanted %u MB, resident %u MB "
				    "(wanted/resident %.2fx, wanted/target %.2fx, wanted/raw-budget %.2fx) "
				    "| effective target %u MB, raw budget %u MB "
				    "| regime this sweep: raw-critical %u/%u ticks, over-target %u/%u ticks",
				    s_sweep_ordinal, s_census_examined, s_census_below_wanted,
				    s_census_examined ? u32((u64(s_census_below_wanted) * 100) / s_census_examined) : 0,
				    (unsigned long long)s_census_deficit_mips, reached_wanted_transitions,
				    u32(s_census_wanted_bytes >> 20), u32(s_census_resident_bytes >> 20),
				    wanted_vs_resident, wanted_vs_target, wanted_vs_raw,
				    u32(census_target >> 20), u32(census_raw_budget >> 20),
				    s_census_raw_critical_ticks, s_census_ticks, s_census_over_target_ticks, s_census_ticks);
				RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK residency census histogram: sweep #%u | resident-wanted diff, visible+other counts (v+o) "
				    "| over-resident(<0)=%u+%u (%u MB recoverable if demoted to own wanted) | at-target(0)=%u+%u "
				    "| +1=%u+%u | +2=%u+%u | +3=%u+%u | >=4=%u+%u",
				    s_sweep_ordinal,
				    s_census_hist[0][0], s_census_hist[0][1], u32(s_census_over_resident_bytes >> 20),
				    s_census_hist[1][0], s_census_hist[1][1],
				    s_census_hist[2][0], s_census_hist[2][1],
				    s_census_hist[3][0], s_census_hist[3][1],
				    s_census_hist[4][0], s_census_hist[4][1],
				    s_census_hist[5][0], s_census_hist[5][1]);
				if (s_census_over_resident_top_count)
				{
					std::sort(s_census_over_resident_top, s_census_over_resident_top + s_census_over_resident_top_count,
					    [](const OverResidentSample& a, const OverResidentSample& b)
					    { return a.recoverable_bytes > b.recoverable_bytes; });
					string1024 top_text;
					size_t top_len = 0;
					top_text[0] = 0;
					for (u32 si = 0; si < s_census_over_resident_top_count; ++si)
					{
						const OverResidentSample& s = s_census_over_resident_top[si];
						r5_append_fmt(top_text, sizeof(string1024), top_len,
						    "%s'%s' wanted=%u resident=%u recoverable=%uKB",
						    si ? ", " : "", s.name, s.wanted, s.resident, u32(s.recoverable_bytes >> 10));
					}
					RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
					    "VK residency over-resident top-%u this sweep (by recoverable bytes, sweep-scoped "
					    "one-shot sample, NOT a ranked demote_pool - see 'VK residency demote-gate' for "
					    "whether the current regime would act on any of these): %s",
					    s_census_over_resident_top_count, top_text);
				}
				}
			}

			// --- SWEEP LANE (correlated per-sweep record) ------------------
			// Ties the five independently-throttled lanes above/elsewhere
			// together for THIS completed sweep: sweep ordinal, elapsed_ms
			// and window_ms so this record lines up against any other lane's
			// own timestamp, the regime block (regime_snapshot - populated by
			// the classification loop earlier THIS SAME r5_vk_residency_auto_
			// scan() call, see R5SweepRegimeSnapshot's declaration comment for
			// why a [&] lambda capture cannot name those locals directly), the
			// FLOOR LANE block derived just above (reused, never recomputed),
			// and the loader-skip DELTA since the previous sweep record.
			// Deliberately OUTSIDE the 5 s throttle above (unlike the "VK vram
			// floor:" line and its dxdebug detail, which keep it): flush_
			// census has exactly ONE call site, gated on the sweep cursor
			// emptying, so every call here already IS one completed sweep -
			// throttling this line too would silently drop sweep records
			// whenever sweeps complete faster than 5 s.
			static u32 s_prev_sweep_stamp_ms = 0;
			static bool s_have_prev_sweep = false;
			const u32 sweep_now_ms = Device.dwTimeGlobal;
			// Unsigned MODULAR subtraction - both operands u32, so this stays
			// correct across a wrap of the millisecond clock with no UB. This
			// is a plain elapsed-duration read, not a throttle, so
			// RenderDebug::Throttled does not apply here.
			//
			// The FIRST record is the one exception to "one sweep interval per
			// record": there is no prior sweep to subtract from, so its
			// window_ms spans engine start -> first completed sweep and its
			// skip deltas are cumulative-since-start rather than per-sweep.
			// window_scope says which of the two a record is, so a reader
			// never has to know that the first row means something different -
			// the whole point of this record is that it needs no interpolation.
			const LPCSTR sweep_window_scope = s_have_prev_sweep ? "sweep" : "startup";
			const u32 sweep_window_ms = sweep_now_ms - s_prev_sweep_stamp_ms;
			s_prev_sweep_stamp_ms = sweep_now_ms;
			s_have_prev_sweep = true;

			// Loader-skip totals are session-cumulative and never reset
			// (r5_skip_census_totals, vkSH_Texture.h/.cpp) - subtracting the
			// previous sweep's own snapshot turns them into a DELTA bracketed
			// by sweep_window_ms above. The loader runs on worker threads with
			// its own independent 1 s window (vkSH_Texture.cpp), spread across
			// this whole window rather than sampled at one instant - hence a
			// delta, never an instantaneous read; the log text below says so.
			static u32 s_prev_skip_loads = 0;
			static u32 s_prev_skip_content[3] = {};
			static u32 s_prev_skip_pressure[5] = {};
			static u32 s_prev_skip_total[7] = {};
			u32 skip_loads_now, skip_content_now[3], skip_pressure_now[5], skip_total_now[7];
			r5_skip_census_totals(skip_loads_now, skip_content_now, skip_pressure_now, skip_total_now);
			const u32 skip_loads_delta = skip_loads_now - s_prev_skip_loads;
			u32 skip_content_delta[3], skip_pressure_delta[5], skip_total_delta[7];
			for (u32 i = 0; i < 3; ++i) skip_content_delta[i] = skip_content_now[i] - s_prev_skip_content[i];
			for (u32 i = 0; i < 5; ++i) skip_pressure_delta[i] = skip_pressure_now[i] - s_prev_skip_pressure[i];
			for (u32 i = 0; i < 7; ++i) skip_total_delta[i] = skip_total_now[i] - s_prev_skip_total[i];
			s_prev_skip_loads = skip_loads_now;
			for (u32 i = 0; i < 3; ++i) s_prev_skip_content[i] = skip_content_now[i];
			for (u32 i = 0; i < 5; ++i) s_prev_skip_pressure[i] = skip_pressure_now[i];
			for (u32 i = 0; i < 7; ++i) s_prev_skip_total[i] = skip_total_now[i];

			// Periodic census: dedicated sink only, like the regime: lane.
			RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK vram sweep: sweep=%u | elapsed_ms=%u | window_ms=%u (%s) | "
			    "regime=%s | raw_headroom=%d MB | target_headroom=%d MB | form_candidates=%s | suppressed_by=%s | "
			    "promote_candidates=%u | promote_deficit_sum=%u | demote_candidates=%u | "
			    "promotion_requests=%u promotion_publishes=%u promotion_failures=%u (session totals) | "
			    "demotion_requests=%u demotion_publishes=%u demotion_failures=%u (session totals) | "
			    "eligible_now=%u MB | eligible_at_wanted=%u MB | recoverable=%u MB | "
			    "ineligible_total=%u MB | attainable_floor=%u MB | target=%u MB | floor_vs_target=%d MB | "
			    "skip_delta (loader worker threads, spread across window_ms above, NOT an instantaneous sample): "
			    "skip_loads=%u | content_skip[0]=%u [1]=%u [2]=%u | "
			    "pressure_skip[0]=%u [1]=%u [2]=%u [3]=%u [4]=%u | "
			    "total_skip[0]=%u [1]=%u [2]=%u [3]=%u [4]=%u [5]=%u [6+]=%u",
			    s_sweep_ordinal, sweep_now_ms, sweep_window_ms, sweep_window_scope,
			    regime_snapshot.regime_name,
			    s32(regime_snapshot.raw_headroom_bytes / (1ll << 20)), s32(regime_snapshot.target_headroom_bytes / (1ll << 20)),
			    regime_snapshot.form_candidates ? "true" : "false", regime_snapshot.suppressed_by,
			    regime_snapshot.promote_candidates, regime_snapshot.promote_deficit_sum, regime_snapshot.demote_candidates,
			    regime_snapshot.promotion_requests, regime_snapshot.promotion_publishes, regime_snapshot.promotion_failures,
			    regime_snapshot.demotion_requests, regime_snapshot.demotion_publishes, regime_snapshot.demotion_failures,
			    u32(s_census_resident_bytes >> 20), u32(s_census_wanted_bytes >> 20), u32(recoverable_bytes >> 20),
			    u32(ineligible_total_bytes >> 20),
			    u32(attainable_floor_bytes >> 20), u32(census_target >> 20),
			    s32(floor_vs_target_delta_bytes / (1ll << 20)),
			    skip_loads_delta,
			    skip_content_delta[0], skip_content_delta[1], skip_content_delta[2],
			    skip_pressure_delta[0], skip_pressure_delta[1], skip_pressure_delta[2], skip_pressure_delta[3], skip_pressure_delta[4],
			    skip_total_delta[0], skip_total_delta[1], skip_total_delta[2], skip_total_delta[3], skip_total_delta[4], skip_total_delta[5], skip_total_delta[6]);
			s_census_examined = 0;
			s_census_below_wanted = 0;
			s_census_deficit_mips = 0;
			s_census_wanted_bytes = 0;
			s_census_resident_bytes = 0;
			for (u32 b = 0; b < 6; ++b) { s_census_hist[b][0] = 0; s_census_hist[b][1] = 0; }
			s_census_over_resident_bytes = 0;
			s_census_over_resident_top_count = 0;
			s_census_ticks = 0;
			s_census_raw_critical_ticks = 0;
			s_census_over_target_ticks = 0;
			s_census_ineligible_no_mips = 0;
			s_census_ineligible_multi_layer = 0;
			s_census_ineligible_no_shape = 0;
			s_census_ineligible_not_loaded = 0;
			s_census_ineligible_media = 0;
			s_census_ineligible_no_mips_bytes = 0;
			s_census_ineligible_multi_layer_bytes = 0;
			s_census_ineligible_no_shape_bytes = 0;
			s_census_ineligible_not_loaded_bytes = 0;
			s_census_ineligible_media_bytes = 0;
		};
		xr_vector<ref_texture> batch;
		// Pure allocation-count fix, no behavioural effect: SnapshotTextures
		// (ResourceManager.cpp) does out.clear() then push_back up to
		// batch_size with no upfront reserve() of its own; clear() keeps
		// whatever capacity this vector already has, so reserving here
		// before the call avoids up to ~9 reallocations growing toward a
		// full k_auto_scan_batch=512-entry batch, at most once every
		// k_auto_tick_interval_frames frames.
		batch.reserve(k_auto_scan_batch);
		DEV->SnapshotTextures(s_scan_cursor, k_auto_scan_batch, batch);
		if (batch.empty())
			return;
		s_sweep_textures += u32(batch.size());

		const u32 now = Device.dwFrame;
		if (0 == s_sweep_start_frame)
			s_sweep_start_frame = now;
		if (!s_scan_cursor.size())
		{
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency sweep #%u: %u textures in %u frames (batch %u every %u frames) | "
			    "demand window %u frames, recent window %u frames, dwell %u frames",
			    ++s_sweep_ordinal, s_sweep_textures, now - s_sweep_start_frame,
			    k_auto_scan_batch, k_auto_tick_interval_frames,
			    k_auto_demand_window_frames, k_auto_recent_frames, k_auto_dwell_frames);
			s_sweep_start_frame = now;
			s_sweep_textures = 0;
		}

		const AutoPressureSnapshot pressure = r5_vk_residency_auto_pressure();
		// Scan coverage: the classification loop below is pure texture-state
		// bookkeeping and never reads `pressure`, so it needs no valid snapshot
		// to run. pressure_ok gates only the PRESSURE-DEPENDENT decisions
		// (regime classification, ranking, admission) further down; the
		// scan/census pass always runs whenever SnapshotTextures hands back a
		// non-empty batch, which guarantees a full sweep within
		// ceil(corpus/k_auto_scan_batch) ticks. Returning early here would
		// silently drop the batch from the sweep, because SnapshotTextures has
		// already advanced the cursor and consumed this tick's k_auto_scan_batch
		// entries (the dead-band branch further down has the same constraint).
		const bool pressure_ok = !!pressure.available;
		LPCSTR reason = pressure_ok ? nullptr
		    : "allocator not ready yet - scanned for census only, no actions this tick";

		u64 credit;
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			credit = s_auto_demote_credit_bytes;
		}

		// Gauge telemetry must not depend on an operator timing a console
		// snapshot. Dedicated-only, roughly once per second at 60 fps. Raw and
		// target terms are named separately and never mixed into one
		// percentage - conflating them leaves the evidence ambiguous about
		// which signal moved the skip.
		static u32 last_pressure_log_frame = 0;
		const bool do_periodic_log = (0 == last_pressure_log_frame || now - last_pressure_log_frame >= 60);
		if (do_periodic_log && pressure_ok)
		{
			last_pressure_log_frame = now;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency pressure: usage %u MB | raw budget %u MB (free %u MB, headroom %u MB after %u MB reserve "
			    "= swapchain %u%s + staging-growth %u + safety %u; rt %u MB excluded - already in usage) | "
			    "physical ceiling %u MB, live-budget default %u MB -> effective target %u MB%s (target headroom %u MB) | "
			    "VMA slack %u MB, fit-hint %u MB | demote credit %u MB",
			    u32(pressure.usage_bytes >> 20), u32(pressure.raw_budget_bytes >> 20),
			    u32(pressure.raw_free_bytes >> 20), u32(pressure.raw_headroom_bytes >> 20),
			    u32(pressure.reserve_bytes >> 20), u32(pressure.swapchain_reserve >> 20),
			    pressure.swapchain_known ? "" : "(n/a)", u32(pressure.staging_growth_reserve >> 20),
			    u32(pressure.safety_margin >> 20), u32(pressure.rt_reserve >> 20),
			    u32(pressure.physical_target_bytes >> 20),
			    u32((pressure.raw_budget_bytes > pressure.reserve_bytes ?
			         pressure.raw_budget_bytes - pressure.reserve_bytes : 0) >> 20),
			    u32(pressure.target_bytes >> 20),
			    pressure.target_clipped ? " [live-budget-bound]" : " [ceiling-bound]",
			    u32(pressure.target_headroom_bytes >> 20), u32(pressure.internal_slack_bytes >> 20),
			    u32(pressure.candidate_fit_hint_bytes >> 20), u32(credit >> 20));
			// Block occupancy at the same 1 Hz cadence, but ONLY under
			// -dxdebug: vmaCalculateStatistics walks every live allocation
			// (~20k at level scale) under the allocator's mutexes, and its
			// cost/contention against loader threads is unmeasured on this
			// build. The gauge above stays cheap (vmaGetHeapBudgets is
			// atomic reads); this diagnostic answers the trapped-slack
			// hypothesis: slack high + every block still occupied means
			// demotion slack cannot become external free without compaction;
			// empty blocks appearing means the driver can reclaim on its own.
			if (RenderDebug::Enabled())
			{
				u32 block_count = 0, alloc_count = 0;
				u64 block_bytes = 0, alloc_bytes = 0;
				if (HWVK.DeviceLocalBlockStats(block_count, alloc_count, block_bytes, alloc_bytes))
					RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
					    "VK residency blocks: %u blocks %u MB, %u allocations %u MB",
					    block_count, u32(block_bytes >> 20), alloc_count, u32(alloc_bytes >> 20));
			}
		}

		// --- Automatic controller: per-scan promote-gate attribution -------
		// The reject_ineligible/pending/dwell/no-fit buckets above cannot tell
		// apart WHY a scan produced zero (or few) promotions: raw_critical
		// suppression never touches any of them (see "Collected in EVERY regime
		// except raw_critical" at the promote-pool push further down, where no
		// candidate is even formed), and the hysteresis dead-band hold a few
		// lines down returns before a single texture is scanned. This closure
		// answers that: one line naming all four candidate gates below, plus why
		// the largest existing reject bucket (ineligible) actually rejected.
		//
		// Device.dwTimeGlobal, not do_periodic_log's frame-based cadence:
		// dead_band/!pressure_ok scans can dominate for many consecutive ticks,
		// so a genuinely wall-clock-throttled sink (same pattern as
		// flush_census's s_last_census_log_ms above) is the only way this keeps
		// reporting through a long hold instead of waiting on do_periodic_log's
		// own ~1 Hz frame-count coincidence.
		static u32 s_last_promote_gate_log_ms = 0;
		auto log_promote_gate_attribution = [&](LPCSTR this_scan_note)
		{
			if (!RenderDebug::Enabled() || !RenderDebug::Throttled(s_last_promote_gate_log_ms, 5000))
				return;
			u32 scans_total, raw_crit_supp, hysteresis, no_demand, credit_underfund;
			u32 in_total, in_user, in_media, in_not_loaded, in_no_shape, in_multi_layer, in_no_mips;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				scans_total = s_auto_gate_scans_total;
				raw_crit_supp = s_auto_gate_raw_critical_suppressed;
				hysteresis = s_auto_gate_can_grow_hysteresis;
				no_demand = s_auto_gate_no_demand;
				credit_underfund = s_auto_gate_credit_underfunded;
				in_total = s_auto_reject_ineligible;
				in_user = s_auto_reject_ineligible_user;
				in_media = s_auto_reject_ineligible_media;
				in_not_loaded = s_auto_reject_ineligible_not_loaded;
				in_no_shape = s_auto_reject_ineligible_no_shape;
				in_multi_layer = s_auto_reject_ineligible_multi_layer;
				in_no_mips = s_auto_reject_ineligible_no_mips;
			}
			// The six breakdown terms are an EXHAUSTIVE partition of
			// in_total by construction: every `++reject_ineligible;` site
			// in the scan loop below increments exactly one matching
			// sub-bucket in the same breath (see that loop's six paired
			// `++reject_ineligible; ++reject_ineligible_*;` sites) - so
			// user+media+not_loaded+no_shape+multi_layer+no_mips always
			// sums to in_total exactly. Printed together so the log itself
			// is the sum check, instead of asking a reader to fetch
			// in_total from a different sink (VK_ResidencyTelemetry::
			// auto_reject_ineligible, logged separately in vkDraw.cpp).
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency promote-gate (session totals, %u scans classified): "
			    "raw-critical-suppressed=%u can-grow-hysteresis=%u no-demand=%u "
			    "(remainder %u scans neither) | credit-underfunded=%u events%s | "
			    "ineligible breakdown: total=%u = user/stale=%u + media=%u + not-loaded=%u + no-shape=%u "
			    "+ multi-layer=%u + no-mip-chain=%u",
			    scans_total, raw_crit_supp, hysteresis, no_demand,
			    (scans_total > raw_crit_supp + hysteresis + no_demand)
			        ? (scans_total - raw_crit_supp - hysteresis - no_demand) : 0,
			    credit_underfund, this_scan_note ? this_scan_note : "",
			    in_total, in_user, in_media, in_not_loaded, in_no_shape, in_multi_layer, in_no_mips);
		};


		// --- Automatic controller: per-scan demote-gate attribution --------
		// Sibling of log_promote_gate_attribution above: same session-
		// cumulative convention, own independent throttle timer (either
		// half can dominate the tick pattern on its own). Answers "why
		// does `demote candidates` read 0" when the sweep-scoped
		// over-resident histogram (s_census_hist[0] plus
		// s_census_over_resident_bytes/top-N, flush_census above) reports a
		// large recoverable population: see s_auto_demote_regime_suppressed's
		// own declaration comment for the mechanism. The band terms name
		// the dead-band determination in actual bytes instead of only its
		// name ("both headrooms in dead band" - reason string above).
		static u32 s_last_demote_gate_log_ms = 0;
		auto log_demote_gate_attribution = [&]()
		{
			if (!RenderDebug::Enabled() || !RenderDebug::Throttled(s_last_demote_gate_log_ms, 5000))
				return;
			u32 regime_suppressed;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				regime_suppressed = s_auto_demote_regime_suppressed;
			}
			LPCSTR raw_term = !pressure_ok ? "n/a"
				: (0 == pressure.raw_headroom_bytes) ? "at-zero(must_demote)"
				: (pressure.raw_headroom_bytes < k_auto_hysteresis_bytes) ? "in-band"
				: "clear";
			LPCSTR target_term = !pressure_ok ? "n/a"
				: (0 == pressure.target_headroom_bytes) ? "at-zero(must_demote)"
				: (pressure.target_headroom_bytes < k_auto_hysteresis_bytes) ? "in-band"
				: "clear";
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency demote-gate: regime-suppressed=%u (session total; over-resident, "
			    "otherwise-eligible textures the classification loop saw but never pushed to "
			    "demote_pool because must_demote was false that scan - dwell/no-fit/ineligible/"
			    "pending never fire for these, they never reach ranking) | this scan's band: "
			    "raw headroom %u MB (%s), target headroom %u MB (%s), band width %u MB | compare "
			    "against 'VK residency census histogram' over-resident(<0) for the regime-"
			    "independent population these are drawn from",
			    regime_suppressed,
			    pressure_ok ? u32(pressure.raw_headroom_bytes >> 20) : 0, raw_term,
			    pressure_ok ? u32(pressure.target_headroom_bytes >> 20) : 0, target_term,
			    u32(k_auto_hysteresis_bytes >> 20));
		};


		// --- Regime classification -----------------------------------------
		//
		// raw_critical : the DRIVER is out of budget. The next vmaCreateImage
		//                can fail outright, so this is the ONLY state that
		//                authorises a full cold eviction, and NO promotion of
		//                any kind is legal while it holds.
		// over_target  : usage is at or above the streaming target while the
		//                driver still has room. Demote cold textures and fund
		//                recovery of DEMANDED ones out of what that frees -
		//                redistribution, not growth. Emergency eviction here
		//                would be thrashing a healthy heap over a soft policy
		//                number - a couple of hundred MB over target with
		//                gigabytes of raw headroom still available.
		// can_grow     : both headrooms clear the hysteresis band - ordinary
		//                growth promotion is allowed and needs no credit.
		//
		// SOFT-TARGET INVARIANT: nothing here enforces the target. Render
		// targets, static buffers, the swapchain and the constant rings are
		// not demotable, and a texture is never demoted past its own
		// demand-derived wanted_skip (r5_vk_residency_auto_wanted, which is
		// floored by requested_skip - the content/operator floor). So if the
		// non-demotable set alone exceeds the target, or every eligible
		// texture is already at its wanted skip, over_target simply persists:
		// the controller finds no demote candidate, banks no credit, admits
		// nothing, and reports "target unreachable" as its no-action reason.
		// It does NOT keep demoting toward an unreachable number, and it does
		// NOT escalate to eviction on a soft signal. Deterministic, bounded,
		// and visible in the evidence.
		// The hysteresis dead band must not be where the controller idles at
		// target: with target_headroom anywhere inside the band, promote
		// candidates and deficit can exist while 0 demote candidates form
		// (form_candidates=false) and plenty of raw headroom sits idle, leaving
		// textures blurry for the whole session. So "at target" is not 0 headroom
		// but anywhere inside the band: over_target begins at target_headroom <
		// k_auto_hysteresis_bytes, which is the redistribution regime (demote
		// cold, fund demanded promotions out of the credit). The band still does
		// its anti-oscillation job between over_target and can_grow: growth needs
		// a full band of clear headroom, redistribution runs until it is there.
		// dead_band only covers raw headroom inside the band with the target
		// clear, a genuine driver-margin hold.
		const BOOL raw_critical = pressure_ok && (0 == pressure.raw_headroom_bytes);
		const BOOL over_target = pressure_ok && (pressure.target_headroom_bytes < k_auto_hysteresis_bytes);
		const BOOL must_demote = raw_critical || over_target;
		const BOOL can_grow = pressure_ok && !must_demote &&
			pressure.raw_headroom_bytes >= k_auto_hysteresis_bytes &&
			pressure.target_headroom_bytes >= k_auto_hysteresis_bytes;
		// dead_band: pressure snapshot IS valid but sits in the ambiguous
		// 0..hysteresis band on at least one headroom term - hold, no
		// oscillation at threshold. form_candidates gates ONLY the ranking/
		// admission loop far below; the classification loop right after
		// this block still runs - and still forms demote_pool/promote_pool -
		// in EVERY regime including dead_band and !pressure_ok, so those
		// pools double as an honest "how much backlog exists but was
		// deferred" reading even on a tick that admits nothing (see this
		// function's scan-coverage comment above pressure_ok's declaration).
		const bool dead_band = pressure_ok && !must_demote && !can_grow;
		const bool form_candidates = !!must_demote || !!can_grow;
		++s_census_ticks;
		if (raw_critical) ++s_census_raw_critical_ticks;
		if (over_target) ++s_census_over_target_ticks;
		if (!must_demote)
		{
			// Back under target: freed bytes are no longer scarce, growth
			// promotion is governed by headroom instead, and stale credit must
			// not carry into the NEXT pressure episode as a licence to
			// overshoot without having freed anything for it.
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			s_auto_demote_credit_bytes = 0;
			credit = 0;
		}
		if (dead_band)
			reason = "both headrooms in dead band (0 < headroom < hysteresis) - holding";

		struct DemoteCandidate
		{
			CTexture* t = nullptr;
			VkImage surface = VK_NULL_HANDLE;
			u32 from_skip = 0, to_skip = 0, wanted = 0;
			bool invisible = false;
			u32 age = 0, inv_priority = 0;
			u64 candidate_bytes = 0, saved_bytes = 0;
		};
		struct PromoteCandidate { CTexture* t = nullptr; VkImage surface = VK_NULL_HANDLE; u32 from_skip = 0, to_skip = 0, wanted = 0; bool visible = false; u32 priority = 0, deficit = 0; };
		// Ranked pools, not a single "best" - the bounded admission loop
		// below walks each pool in RANK ORDER and may admit several per
		// scan, so ranking has to survive past the first pick. A texture can
		// appear in at most ONE pool (the over/under-resident branches below
		// are mutually exclusive), so no candidate can ever be admitted
		// twice from these pools alone; the admission loop's own advancing
		// index is the second, independent guarantee against that.
		xr_vector<DemoteCandidate> demote_pool;
		xr_vector<PromoteCandidate> promote_pool;
		// Pure allocation-count fix, no behavioural effect: both pools are
		// bounded by this same scan's batch (at most one candidate per
		// scanned texture, up to k_auto_scan_batch=512), reserved upfront
		// to avoid up to ~9 reallocations apiece growing via push_back with
		// no reserve(), at most once every k_auto_tick_interval_frames
		// frames.
		demote_pool.reserve(k_auto_scan_batch);
		promote_pool.reserve(k_auto_scan_batch);
		// Emergency last-resort candidate: a plain file
		// texture, Idle, loaded, with no fresh demand and stale well beyond
		// both the "recently used" window and a full dwell period -
		// collected in this SAME pass so no second scan is ever needed.
		// Ranked oldest first, then largest bytes, then lowest retention
		// priority (see the loop below for why priority is always 0 here
		// in practice - the tiebreak stays for defensive completeness).
		// Stays single-shot, unlike the pools above: this is a destructive
		// last resort, gated on the whole controller pool being empty, and
		// is never meant to fire more than once per scan.
		struct EmergencyCandidate { CTexture* t = nullptr; u64 bytes = 0; u32 age = 0, priority = 0; } best_emergency;

		u32 scanned = 0, eligible = 0, demote_candidates = 0, promote_candidates = 0;
		u32 reject_ineligible = 0, reject_pending = 0, reject_dwell = 0, reject_no_fit = 0;
		u32 reject_ineligible_user = 0, reject_ineligible_media = 0, reject_ineligible_not_loaded = 0,
		    reject_ineligible_no_shape = 0, reject_ineligible_multi_layer = 0, reject_ineligible_no_mips = 0;
		// FLOOR LANE ("VK vram floor:" per-bucket ineligible MB) - a real
		// measured VkImage byte figure for every bucket, never an assumed
		// zero: ImageBytes() itself already returns 0 for VK_NULL_HANDLE
		// or an untracked handle (VK_TextureRegistry::ImageBytes, m_records
		// lookup miss), so calling it unconditionally is safe and reports
		// the true footprint whenever one exists - a video/gif/seq texture
		// (media) or one whose Shape() lookup failed for a reason other
		// than "never had a surface" (no_shape) CAN still hold a live,
		// byte-costed VkImage. no_mips/multi_layer reuse the `surface`
		// already fetched (and Shape()-verified) at their own reject site
		// below; no_shape/not_loaded/media fetch their own probe handle
		// first, since the loop `continue`s before the shared `surface`
		// fetch for two of them - one extra surface_get_raw() + ImageBytes()
		// per REJECTED texture in these three buckets only, never per
		// scanned/eligible texture as a whole.
		u64 reject_ineligible_no_mips_bytes = 0, reject_ineligible_multi_layer_bytes = 0;
		u64 reject_ineligible_no_shape_bytes = 0, reject_ineligible_not_loaded_bytes = 0, reject_ineligible_media_bytes = 0;
		// Total mip levels this batch is short of what demand asks for - the
		// batch's own "how blurred is the scene right now" census. Counted for
		// EVERY under-resident texture, including the ones raw_critical
		// forbids acting on, so the evidence separates "nothing needs
		// recovery" from "plenty needs recovery and none was allowed".
		u32 promote_deficit_sum = 0;
		u32 demote_regime_suppressed = 0;

		// Snapshot the shared candidate pool BEFORE ranking. Choosing a large
		// candidate and rejecting it afterward could miss a smaller admissible
		// one, then incorrectly fall through to emergency eviction. Mutable:
		// the bounded admission loop below advances these as it commits, so
		// each successive pick is checked against what THIS scan has already
		// spent, not just what prior ticks left outstanding.
		u64 in_flight_bytes;
		u32 in_flight_count;
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			in_flight_bytes = s_residency_worker_bytes;
			in_flight_count = s_residency_worker_count;
		}
		{
			xrCriticalSectionGuard guard(s_completion_guard);
			for (const Completion& c : s_completions)
				in_flight_bytes += c.candidate_bytes;
			in_flight_count += u32(s_completions.size());
		}

		// BATCHED REGISTRY SNAPSHOT: every per-texture TexturesVK read the
		// loop below makes (Shape, ImageBytes, EstimateBytesAtSkip,
		// EstimateDemotedBytes - 3-7 m_guard locks per texture if read one by one) is
		// answered from this one SnapshotForScan call, i.e. ONE m_guard
		// acquisition for the whole batch. Keyed by the surface handle read
		// here; snap_for() below re-snapshots a single entry only if the
		// loop sees a different handle than was gathered (a texture
		// republished mid-scan), so a looked-up value always belongs to the
		// handle the loop is actually deciding on. $user$ textures are
		// rejected before any surface read, so no handle is gathered for them.
		static xr_vector<VK_TextureRegistry::SScanSnapshot> s_scan_snaps; // scan runs on one thread, like this function's other statics
		s_scan_snaps.assign(batch.size(), VK_TextureRegistry::SScanSnapshot());
		for (size_t bi = 0; bi < batch.size(); ++bi)
		{
			CTexture* bt = batch[bi]._get();
			if (bt && !r5_residency_owner_managed(bt))
				s_scan_snaps[bi].image = (VkImage)bt->surface_get_raw();
		}
		TexturesVK.SnapshotForScan(s_scan_snaps.data(), u32(s_scan_snaps.size()));
		auto snap_for = [&](size_t bi, VkImage surface) -> const VK_TextureRegistry::SScanSnapshot&
		{
			VK_TextureRegistry::SScanSnapshot& s = s_scan_snaps[bi];
			if (s.image != surface)
			{
				s = VK_TextureRegistry::SScanSnapshot();
				s.image = surface;
				TexturesVK.SnapshotForScan(&s, 1);
			}
			return s;
		};

		for (size_t bi = 0; bi < batch.size(); ++bi)
		{
			ref_texture& r = batch[bi];
			++scanned;
			CTexture* t = r._get();
			//	bNoEvict is bucketed with $user$: both are owner-managed, never
			//	demoted or cold-evicted by this controller (see the matching
			//	check in r5_vk_residency_admit).
			if (!t || r5_residency_owner_managed(t))
			{
				++reject_ineligible;
				++reject_ineligible_user;
				continue;
			}
			if (t->pTheora || t->pAVI || t->is_seq() || t->is_gif())
			{
				++reject_ineligible;
				++reject_ineligible_media;
				reject_ineligible_media_bytes += snap_for(bi, (VkImage)t->surface_get_raw()).bytes;
				continue;
			}
			if (!t->flags.bLoaded || t->flags.bLoading)
			{
				++reject_ineligible;
				++reject_ineligible_not_loaded;
				reject_ineligible_not_loaded_bytes += snap_for(bi, (VkImage)t->surface_get_raw()).bytes;
				continue;
			}
			// CTexture::Load() sets bLoaded=TRUE at its own exit points
			// (vkSH_Texture.cpp), but the admitting task's own pending-map
			// cleanup (mirrors vk_residency's PendingGuard) runs AFTER
			// Load() returns, on the SAME worker thread - a narrow window
			// where bLoaded is already TRUE and bLoading already FALSE
			// while r5_texture_task_pending(t) is still TRUE. Excluding it
			// here (not just relying on Unload()'s own internal spin-wait
			// on this exact predicate) keeps a texture that just finished
			// - or is still finishing - a normal load task out of ranking
			// entirely, matching the "not pending" emergency-candidate
			// exclusion literally, not merely leaving it safe-but-wasteful.
			if (r5_texture_task_pending(t))
			{
				++reject_pending;
				continue;
			}

			VkImage surface = (VkImage)t->surface_get_raw();
			const VK_TextureRegistry::SScanSnapshot& snap = snap_for(bi, surface);
			if (VK_NULL_HANDLE == surface || !snap.found)
			{
				++reject_ineligible;
				++reject_ineligible_no_shape;
				reject_ineligible_no_shape_bytes += snap.bytes; // found == FALSE and bytes are the same m_records lookup, so this is always 0 here, never assumed
				continue;
			}
			const u32 width = snap.width, height = snap.height, layers = snap.layers, depth = snap.depth;
			if (layers != 1 || depth != 1)
			{
				++reject_ineligible;
				++reject_ineligible_multi_layer;
				reject_ineligible_multi_layer_bytes += snap.bytes;
				continue;
			}

			u32 original_mips, requested_skip, resident_skip, last_transition;
			CTexture::SVkResidency::EState residency_state;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				residency_state = t->vk_residency.state;
				if (CTexture::SVkResidency::Unloading == residency_state ||
					CTexture::SVkResidency::Building == residency_state)
				{
					++reject_pending;
					continue;
				}
				original_mips = t->vk_residency.original_mips;
				requested_skip = t->vk_residency.requested_skip;
				resident_skip = t->vk_residency.resident_skip;
				last_transition = t->vk_residency.auto_last_transition_frame;
			}
			if (original_mips <= 1)
			{
				++reject_ineligible; // no mip chain to act on at all
				++reject_ineligible_no_mips;
				reject_ineligible_no_mips_bytes += snap.bytes;
				continue;
			}
			if (last_transition && (now - last_transition) < k_auto_dwell_frames)
			{
				++reject_dwell;
				continue; // dwell not satisfied
			}

			++eligible;
			++s_census_examined;

			const u32 wanted = r5_vk_residency_auto_wanted(t, width, height, resident_skip, requested_skip, original_mips, now);
			// FLOOR LANE ("VK vram floor:" eligible_now/eligible_at_wanted) needs
			// this pair unconditionally (not only under dxdebug): the same two
			// registry reads per eligible texture (ImageBytes,
			// EstimateBytesAtSkip), answered from the batch snapshot with no lock,
			// so no extra pass over the population.
			s_census_resident_bytes += snap.bytes;
			s_census_wanted_bytes += VK_TextureRegistry::EstimateBytesAtSkipOf(snap, resident_skip, wanted, original_mips);
			const bool fresh_demand = r5_vk_residency_demand_fresh(t, now);
			// Priority only counts when demand is actually fresh - a stale
			// vk_demand_flags must never grant retention priority to a texture
			// with no current evidence of that category.
			const u32 priority = fresh_demand ? r5_vk_demand_priority(t->vk_demand_flags) : 0;
			const u32 age = now - t->dwLastUsedFrame;

			// The demand fields are deliberately NOT cleared here.
			// r5_vk_demand_touch_pass already overwrites vk_demand_frame,
			// vk_projected_pixels_max and vk_demand_flags wholesale on a
			// texture's FIRST touch in each new frame (r5_vk_demand.cpp), so
			// they are per-frame values, not an accumulated all-time maximum -
			// there is nothing here to roll.
			//
			// Clearing them here would destroy the record instead:
			// vk_demand_frame would drop to 0 for every texture the cursor
			// passes, and a texture is rarely both re-drawn AND revisited
			// inside one freshness window, so fresh demand would effectively
			// never fire - taking retention priority, the projected-pixel
			// wanted-skip formula and every promotion gated on proven
			// visibility down with it, which leaves textures permanently
			// blurred.

			// Corpus-wide histogram entry for THIS texture - see s_census_hist's
			// own declaration above for the bucket/scope/dxdebug contract.
			{
				const s32 diff = s32(resident_skip) - s32(wanted);
				const u32 vis = fresh_demand ? 0u : 1u;
				const u32 bucket = (diff < 0) ? 0u : (diff >= 4) ? 5u : u32(diff) + 1u;
				++s_census_hist[bucket][vis];
				if (diff < 0)
				{
					// FLOOR LANE ("VK vram floor:" recoverable field): the
					// byte sum below MUST run with NO -dxdebug, so it is
					// unconditional now - two extra TexturesVK lookups
					// (same m_guard lock class Shape() above already
					// takes) per OVER-RESIDENT eligible texture only, never
					// per scanned/eligible texture as a whole. Only the
					// named top-N sample below (string copies) stays
					// dxdebug-only - it carries no byte total of its own,
					// purely descriptive naming.
					const u64 current_bytes = snap.bytes;
					const u64 at_wanted_bytes = VK_TextureRegistry::EstimateBytesAtSkipOf(snap, resident_skip, wanted, original_mips);
					const u64 recoverable = (current_bytes > at_wanted_bytes) ? (current_bytes - at_wanted_bytes) : 0;
					s_census_over_resident_bytes += recoverable;
					if (RenderDebug::Enabled())
					{
					if (s_census_over_resident_top_count < k_census_over_resident_top_n)
					{
						OverResidentSample& sample = s_census_over_resident_top[s_census_over_resident_top_count++];
						xr_strcpy(sample.name, t->cName.c_str());
						sample.wanted = wanted;
						sample.resident = resident_skip;
						sample.recoverable_bytes = recoverable;
					}
					else
					{
						u32 min_idx = 0;
						for (u32 si = 1; si < k_census_over_resident_top_n; ++si)
							if (s_census_over_resident_top[si].recoverable_bytes <
							    s_census_over_resident_top[min_idx].recoverable_bytes)
								min_idx = si;
						if (recoverable > s_census_over_resident_top[min_idx].recoverable_bytes)
						{
							OverResidentSample& sample = s_census_over_resident_top[min_idx];
							xr_strcpy(sample.name, t->cName.c_str());
							sample.wanted = wanted;
							sample.resident = resident_skip;
							sample.recoverable_bytes = recoverable;
						}
					}
					}
				}
			}
			if (resident_skip < wanted && resident_skip + 1 <= original_mips - 1)
			{
				// OVER-resident relative to demand - sharper than this texture
				// currently needs to be. Only acted on while a headroom is
				// exhausted: under target there is no reason to give mips up.
				if (must_demote)
				{
					// No fit pre-filter here - EVERY over-resident candidate
					// is ranked, same as the promote pool below never
					// pre-filters either. Fit/no-fit is decided once, at the
					// ranked candidate's own turn in the bounded admission
					// loop, so demote_backlog (computed after that loop) is
					// never silently short by candidates this collection
					// pass would otherwise have dropped before anyone ranked
					// them. Trade-off, by design, matching this file's own
					// "stop on no-fit, ranking stays authoritative" contract:
					// one truly oversized candidate ranked first CAN stall
					// the rest of the demote lane for a scan rather than let
					// a cheaper lower-ranked one jump the queue.
					++demote_candidates;
					// Straight to `wanted` in one GPU copy, not one mip per
					// scan: DemoteMips takes the whole delta, and stepping by
					// one re-copied the survivors once per mip, each step
					// sitting out k_auto_dwell_frames plus a cursor revisit.
					// wanted <= original_mips - 1 (r5_vk_residency_auto_wanted
					// clamps it), so the delta always leaves at least one mip.
					const u32 demote_delta = wanted - resident_skip;
					const u64 candidate_bytes = VK_TextureRegistry::EstimateDemotedBytesOf(snap, demote_delta);
					const u64 current_bytes = snap.bytes;
					const u64 saved_bytes = (current_bytes > candidate_bytes) ? (current_bytes - candidate_bytes) : 0;
					demote_pool.push_back(DemoteCandidate{ t, surface, resident_skip, wanted, wanted,
					    !fresh_demand, age, 3 - priority, candidate_bytes, saved_bytes });
				}
				else
				{
					++demote_regime_suppressed;
				}
			}
			else if (resident_skip > wanted)
			{
				// UNDER-resident relative to demand - blurrier than the demand
				// signal asks for, which is exactly the state a load-time
				// HeapPressureSkip leaves a texture in. The recovery pool.
				//
				// TODO: this suppression is INVISIBLE in every existing reject
				// bucket by construction: no promote candidate is formed here at
				// all, so it never touches
				// reject_no_fit/reject_dwell/reject_pending. When raw free
				// (r5_vk_residency_auto_pressure's raw_free_bytes) sits at or
				// below the reserve, raw_headroom_bytes == 0 (raw_critical TRUE)
				// and this branch suppresses, so a scan with zero promote
				// candidates cannot say whether there was genuinely no demand or
				// this suppression hid real demand.
				//
				// s_auto_gate_raw_critical_suppressed
				// (log_promote_gate_attribution, near this function's top) exists
				// for that: it increments only when promote_deficit_sum > 0 (real
				// demand existed THIS scan) AND raw_critical was true for THIS
				// scan's own pressure snapshot (read once at scan start, never
				// resampled mid-scan - see pressure's declaration above), kept
				// separate from s_auto_gate_no_demand (deficit == 0 regardless of
				// regime). Read those two counters instead of re-deriving this
				// from "promote candidates: 0" alone.
				// Collected in EVERY regime except raw_critical, and WITHOUT
				// requiring fresh demand: `wanted` is already demand-derived
				// (it only drops below resident_skip because this texture is
				// drawn, or was bound recently and sits at its content floor),
				// so re-testing fresh demand here just added the requirement
				// that the cursor visit the texture during the same window it
				// was drawn - the requirement that stopped every load-inflated
				// skip from ever coming back. Fresh demand stays the primary
				// RANKING key below instead of an admission gate.
				promote_deficit_sum += resident_skip - wanted;
				++s_census_below_wanted;
				s_census_deficit_mips += (resident_skip - wanted);
				if (!raw_critical)
				{
					++promote_candidates;
					// Straight to `wanted`, not one mip at a time: every promotion
					// re-reads the whole DDS and rebuilds the image
					// (r5_load_dds_explicit_skip), and each step then sits out
					// k_auto_dwell_frames plus a full cursor revisit before the next, so
					// a texture loaded several mips down under load-time pressure would
					// take 10s+ of gameplay to sharpen. One transition per texture,
					// sized for the whole deficit, is one file read and one image.
					promote_pool.push_back(PromoteCandidate{ t, surface, resident_skip, wanted, wanted,
					    fresh_demand, priority, resident_skip - wanted });
				}
			}

			// Emergency candidate - independent of the
			// demote/promote branch above; a texture may qualify for BOTH
			// (e.g. also a demote_pool entry), the two pools
			// serve different last-resort purposes. "plain file texture /
			// not $user$ / not video-seq-gif / loaded" already holds from
			// the eligibility filters above; "not pending/Building/
			// Unloading" from the state check above, and Failed is
			// excluded explicitly (a texture whose last op just failed is
			// not a safe cold-eviction target). "invisible/no fresh
			// demand" is !fresh_demand; "stale beyond recent+dwell" is
			// age >= k_auto_emergency_stale_frames, strictly wider than
			// both k_auto_recent_frames and k_auto_dwell_frames on their
			// own. Do NOT inherit EvictStalledTextures' ui-name/refcount
			// exclusions here: residency keeps the logical CTexture identity
			// alive and reloads on the next real bind, and a cold UI atlas can
			// itself be the resource that is out of memory. Categorical UI or
			// refcount protection can leave free=0 forever. Safety comes from
			// the stronger facts above: no fresh demand and no bind for
			// k_auto_emergency_stale_frames (~13s at 60 fps), Idle,
			// not loading/pending/media/$user$, and a strong snapshot ref while
			// Unload runs. A still-referenced texture merely retains its identity;
			// it does not require resident GPU backing while unused.
			if (CTexture::SVkResidency::Idle == residency_state && 0 != t->dwLastUsedFrame &&
				!fresh_demand && age >= k_auto_emergency_stale_frames)
			{
				const u64 bytes = snap.bytes;
				bool better = !best_emergency.t;
				if (!better && age != best_emergency.age) better = age > best_emergency.age;
				else if (!better && bytes != best_emergency.bytes) better = bytes > best_emergency.bytes;
				else if (!better) better = priority < best_emergency.priority;
				if (better) best_emergency = EmergencyCandidate{ t, bytes, age, priority };
			}
		}

		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			s_auto_scanned += scanned;
			s_auto_eligible += eligible;
			s_auto_demote_candidates += demote_candidates;
			s_auto_demote_regime_suppressed += demote_regime_suppressed;
			s_auto_promote_candidates += promote_candidates;
			s_auto_last_promote_deficit_sum = promote_deficit_sum;
			s_auto_reject_ineligible += reject_ineligible;
			s_auto_reject_ineligible_user += reject_ineligible_user;
			s_auto_reject_ineligible_media += reject_ineligible_media;
			s_auto_reject_ineligible_not_loaded += reject_ineligible_not_loaded;
			s_auto_reject_ineligible_no_shape += reject_ineligible_no_shape;
			s_auto_reject_ineligible_multi_layer += reject_ineligible_multi_layer;
			s_auto_reject_ineligible_no_mips += reject_ineligible_no_mips;
			// FLOOR LANE sweep-scoped mirrors of the five session-cumulative
			// buckets just above - see s_census_ineligible_* declaration
			// near this function's top for why these are separate from
			// s_auto_reject_ineligible_* (sweep-scoped vs. ever-growing
			// session total).
			s_census_ineligible_no_mips += reject_ineligible_no_mips;
			s_census_ineligible_multi_layer += reject_ineligible_multi_layer;
			s_census_ineligible_no_shape += reject_ineligible_no_shape;
			s_census_ineligible_not_loaded += reject_ineligible_not_loaded;
			s_census_ineligible_media += reject_ineligible_media;
			s_census_ineligible_no_mips_bytes += reject_ineligible_no_mips_bytes;
			s_census_ineligible_multi_layer_bytes += reject_ineligible_multi_layer_bytes;
			s_census_ineligible_no_shape_bytes += reject_ineligible_no_shape_bytes;
			s_census_ineligible_not_loaded_bytes += reject_ineligible_not_loaded_bytes;
			s_census_ineligible_media_bytes += reject_ineligible_media_bytes;
			s_auto_reject_pending += reject_pending;
			s_auto_reject_dwell += reject_dwell;
			s_auto_reject_no_fit += reject_no_fit;
			// Gate attribution (see log_promote_gate_attribution near this
			// function's top): mutually exclusive by construction -
			// dead_band covers the hysteresis hold - determined once from
			// the pressure snapshot before the classification loop runs,
			// but classification below still scores EVERY texture in every
			// regime including dead_band (see the scan-coverage comment
			// above pressure_ok's declaration); only the ADMISSION loop
			// further below is skipped when form_candidates is false. no_demand
			// covers "pressure known, nothing was under-resident at all"
			// this scan; the raw_critical branch only applies when real
			// deficit existed for THIS scan's pressure snapshot but
			// raw_critical suppressed pool formation for all of it (see the
			// TODO at the promote-pool push below). A !pressure_ok scan
			// matches none of the three and is counted only in
			// scans_total - log_promote_gate_attribution's own "remainder"
			// term already accounts for that.
			++s_auto_gate_scans_total;
			if (dead_band)
				++s_auto_gate_can_grow_hysteresis;
			else if (pressure_ok && 0 == promote_deficit_sum)
				++s_auto_gate_no_demand;
			else if (raw_critical)
				++s_auto_gate_raw_critical_suppressed;
		}

		// --- REGIME LANE --------------------------------------------------------
		// Own independent throttle timer, same "either lane can dominate the tick
		// pattern" reasoning as
		// log_promote_gate_attribution/log_demote_gate_attribution above.
		// Deliberately NOT gated on dxdebug itself (DedicatedOnly, so it only
		// reaches the dedicated log) and NOT reusing do_periodic_log: that flag's
		// backing timestamp, last_pressure_log_frame, only advances inside
		// `do_periodic_log && pressure_ok` above, so it never advances while
		// pressure is unavailable and would fire this line every scan tick in that
		// window instead of every 1-5 s.
		//
		// Names the regime THIS scan classified into, plus this scan's
		// candidate/deficit counts and the session-cumulative admission outcome
		// counters, so a reader can tell apart:
		//   - "suppressed by regime" (suppressed_by below: dead_band holds the
		//     whole batch, or raw_critical drops every promote candidate before
		//     one is formed - the blind spot the TODO at the promote-pool push
		//     above describes)
		//   - "admitted and failed" (promotion_failures/demotion_failures, session
		//     totals - a real completion-drain failure)
		//   - "no demand" (promote_deficit_sum == 0 this scan)
		// which the reject_ineligible/pending/dwell/no-fit buckets cannot
		// distinguish on their own.
		//
		// raw_headroom/target_headroom are UNCLAMPED signed deltas (raw
		// budget/target minus usage, derived fresh here), not
		// AutoPressureSnapshot's raw_headroom_bytes/target_headroom_bytes, which
		// are floored at 0 for the admission math and would read 0 instead of the
		// true (negative) overshoot. Throttled on the engine clock by
		// RenderDebug::Throttled (wrap-safe; a zero stamp means never fired, so
		// the first scan logs - the load-phase scans are exactly the ones worth
		// seeing).
		// Computed unconditionally, ahead of the 2 s throttle below:
		// R5SweepRegimeSnapshot (regime_snapshot, populated right after) needs
		// THIS tick's values whether or not the throttle lets "VK vram regime:"
		// print this tick, and the throttled block reuses these locals for its own
		// RendererLog call, so there is one computation shared by both sites.
		LPCSTR regime_name = !pressure_ok ? "dead_band"
		    : raw_critical ? "raw_critical" : over_target ? "over_target" : can_grow ? "can_grow" : "dead_band";
		LPCSTR suppressed_by = !pressure_ok ? "pressure_unavailable"
		    : dead_band ? "dead_band"
		    : (0 == promote_deficit_sum) ? "no_demand"
		    : raw_critical ? "raw_critical"
		    : "none";
		const s64 raw_headroom_signed_bytes = pressure_ok
		    ? (s64(pressure.raw_budget_bytes) - s64(pressure.usage_bytes) - s64(pressure.reserve_bytes)) : 0;
		const s64 target_headroom_signed_bytes = pressure_ok
		    ? (s64(pressure.target_bytes) - s64(pressure.usage_bytes)) : 0;
		u32 snap_promotion_requests, snap_promotion_publishes, snap_promotion_failures;
		u32 snap_demotion_requests, snap_demotion_publishes, snap_demotion_failures;
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			snap_promotion_requests = s_promotion_requests;
			snap_promotion_publishes = s_promotion_publishes;
			snap_promotion_failures = s_promotion_failures;
			snap_demotion_requests = s_demotion_requests;
			snap_demotion_publishes = s_demotion_publishes;
			snap_demotion_failures = s_demotion_failures;
		}

		// Populates THIS tick's correlated-sweep snapshot (regime_snapshot,
		// declared ahead of flush_census's definition - see
		// R5SweepRegimeSnapshot's own comment for why) from the locals just
		// computed above. flush_census's [&] capture reads regime_snapshot
		// by reference, so by the time the sweep-boundary check further
		// down calls it, this tick's populate step has already run.
		regime_snapshot.regime_name = regime_name;
		regime_snapshot.suppressed_by = suppressed_by;
		regime_snapshot.raw_headroom_bytes = raw_headroom_signed_bytes;
		regime_snapshot.target_headroom_bytes = target_headroom_signed_bytes;
		regime_snapshot.form_candidates = !!form_candidates;
		regime_snapshot.promote_candidates = promote_candidates;
		regime_snapshot.promote_deficit_sum = promote_deficit_sum;
		regime_snapshot.demote_candidates = demote_candidates;
		regime_snapshot.promotion_requests = snap_promotion_requests;
		regime_snapshot.promotion_publishes = snap_promotion_publishes;
		regime_snapshot.promotion_failures = snap_promotion_failures;
		regime_snapshot.demotion_requests = snap_demotion_requests;
		regime_snapshot.demotion_publishes = snap_demotion_publishes;
		regime_snapshot.demotion_failures = snap_demotion_failures;

		static u32 s_last_regime_log_ms = 0;
		if (RenderDebug::Throttled(s_last_regime_log_ms, 2000))
		{
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK vram regime: regime=%s | raw_headroom=%d MB | target_headroom=%d MB | "
			    "form_candidates=%s | suppressed_by=%s | promote_candidates=%u | promote_deficit_sum=%u | "
			    "demote_candidates=%u | promotion_requests=%u promotion_publishes=%u promotion_failures=%u "
			    "(session totals) | demotion_requests=%u demotion_publishes=%u demotion_failures=%u (session totals)",
			    regime_name, s32(raw_headroom_signed_bytes / (1ll << 20)), s32(target_headroom_signed_bytes / (1ll << 20)),
			    form_candidates ? "true" : "false", suppressed_by,
			    promote_candidates, promote_deficit_sum, demote_candidates,
			    snap_promotion_requests, snap_promotion_publishes, snap_promotion_failures,
			    snap_demotion_requests, snap_demotion_publishes, snap_demotion_failures);
		}

		// Sweep-boundary census publish. The cursor's empty-after-batch check at
		// this function's top already fired the sibling "VK residency sweep #%u"
		// summary BEFORE this batch was scanned (SnapshotTextures leaves the
		// cursor empty as soon as it hands back the sweep's LAST batch), so this
		// call is placed AFTER the scan loop, the first point at which THIS
		// batch's below-wanted/byte totals are folded in. Re-testing the same
		// cursor-empty condition is safe: nothing mutates s_scan_cursor between
		// the two checks. This is the ONLY flush_census call site (!pressure_ok
		// and dead_band do not return early, see the scan-coverage comment above
		// pressure_ok's declaration): every batch SnapshotTextures hands back
		// reaches the scan loop above and is folded in here.
		if (!s_scan_cursor.size())
			flush_census();

		// Rank each pool once, best candidate first - the SAME tie-break
		// chains the previous single-pick design used. The admission loop
		// below always takes the CURRENT head of whichever lane it consults;
		// it never reorders past a blocked head to a cheaper one further
		// down, so visible-demand ranking stays authoritative regardless of
		// how many actions one scan ends up admitting.
		std::sort(demote_pool.begin(), demote_pool.end(), [](const DemoteCandidate& a, const DemoteCandidate& b)
		{
			if (a.invisible != b.invisible) return a.invisible;
			if (a.inv_priority != b.inv_priority) return a.inv_priority > b.inv_priority;
			if (a.saved_bytes != b.saved_bytes) return a.saved_bytes > b.saved_bytes;
			return a.age > b.age;
		});
		std::sort(promote_pool.begin(), promote_pool.end(), [](const PromoteCandidate& a, const PromoteCandidate& b)
		{
			if (a.visible != b.visible) return a.visible;
			if (a.priority != b.priority) return a.priority > b.priority;
			return a.deficit > b.deficit;
		});

		// --- Bounded per-scan admission loop --------------------------------
		//
		// Byte bounds for a single-mip PROMOTION, both from one identity.
		// Promoting prepends exactly one new top level S0 (both dimensions
		// doubled) to the current total T, so new_total = T + S0. S0 is at
		// most 4*S1, where S1 is the CURRENT top level (area quadruples per
		// level, and block-compression rounding only ever makes a SMALLER mip
		// relatively cheaper than the ideal ratio, never the reverse, above
		// the 4x4-block floor); and S1 <= T, being one positive term of the
		// sum that makes up T. Therefore new_total <= 5*T, for ANY current
		// mip count - unlike a flat 4x guess, which under-counts by ~20% for
		// the N=1 shape (one resident level promoting to two) that a texture
		// under active recovery most often has. Two distinct quantities fall
		// out, and they answer different questions, recomputed for EACH
		// promote candidate the loop actually considers (never for the whole
		// pool - most ranked entries below the admitted ones are never
		// priced at all):
		//
		//   candidate bytes = new_total     <= 5*T  - the transient allocation
		//                                             the worker must make
		//   growth bytes    = new_total - T <= 4*T  - the net usage increase
		//                                             once the old image retires
		//
		// The two must not be conflated: charging the 5*T figure against the
		// funding source as well over-charges recovery by a whole T and starves
		// it.
		//
		// This loop repeats the SAME per-candidate decision (raw_critical: demote
		// only; over_target: credit-funded promote first, demote fallback;
		// can_grow: headroom-funded promote only) against RUNNING budgets that
		// shrink with every real admission THIS scan, until an action/byte cap is
		// reached or every open lane is exhausted or blocked. A single ranked pick
		// per tick would serialize recovery of a large under-resident backlog even
		// when the standing worker pool has room for several concurrent builds
		// (see k_auto_actions_per_scan).
		auto pool_room_for = [&](u64 bytes)
		{
			return in_flight_count + 1 <= k_auto_candidate_pool_count &&
				in_flight_bytes < k_auto_candidate_pool_bytes &&
				bytes <= k_auto_candidate_pool_bytes - in_flight_bytes;
		};
		// Transient and steady-state cost of a promotion from `from_skip` to
		// `to_skip`: the new image is 4x per recovered mip; the old one stays
		// alive until the swap publishes, so the transient is old + new.
		auto promote_bytes = [](const PromoteCandidate& cand, u64& out_candidate, u64& out_growth)
		{
			const u64 current_bytes = TexturesVK.ImageBytes(cand.surface);
			const u32 steps = cand.from_skip > cand.to_skip ? cand.from_skip - cand.to_skip : 1;
			u64 new_bytes = current_bytes;
			for (u32 i = 0; i < steps; ++i)
			{
				if (new_bytes > u64(-1) / 4) { new_bytes = u64(-1); break; }
				new_bytes *= 4;
			}
			out_candidate = (new_bytes > u64(-1) - current_bytes) ? u64(-1) : new_bytes + current_bytes;
			out_growth = new_bytes - current_bytes;
		};


		bool demote_lane_open = must_demote && !demote_pool.empty();
		bool promote_lane_open = !raw_critical && !promote_pool.empty();
		size_t i_demote = 0, i_promote = 0;
		u64 remaining_fit_hint = pressure.candidate_fit_hint_bytes;
		u64 remaining_raw_headroom = pressure.raw_headroom_bytes;
		u64 remaining_target_headroom = pressure.target_headroom_bytes;
		u64 remaining_credit = credit;

		u32 actions_admitted = 0, actions_attempted = 0;
		u32 promotions_this_scan = 0;
		u64 bytes_committed = 0; // requested (promote) + credited (demote-saved) bytes admitted this scan
		bool byte_cap_hit = false;

		// --- Admission-event window: per-admission PROMOTE/DEMOTE detail ---
		// An admitted action is the HIGH-VOLUME SUCCESS path (up to
		// k_auto_actions_per_scan per k_auto_tick_interval_frames), so per-event
		// lines would flood the log; a real failure is the completion-drain
		// window's promote/demote-failure counters in r5_vk_residency_tick below,
		// which stay per-event. Every admission instead folds into this ONE
		// window: each still increments a count and a KB total (including the
		// admit-side generation number), and the first k_admit_sample_cap distinct
		// textures per window keep their exact skip transition, generation, byte
		// figure and promote funding mode nameable, with the remainder folded into
		// a "+N more" tail - the same convention r5_bump_fallback_names
		// (vkSH_Texture.cpp) uses for a bounded per-window offender list.
		// s_auto_promotions/s_auto_demotions and the promote/demote
		// request/publish session totals (VK_ResidencyTelemetry) are unaffected by
		// this window; it only adds identity/byte detail those aggregates never
		// carried.
		constexpr u32 k_admit_sample_cap = 4;
		struct AdmitSample { string_path name; u32 from_skip, to_skip, generation, kb; LPCSTR funding_tag; };
		static u32 s_admit_window_demotes = 0, s_admit_window_promotes = 0;
		static u64 s_admit_window_demote_freed_kb = 0, s_admit_window_promote_growth_kb = 0;
		static u64 s_admit_window_credit_spent_kb = 0;
		static u32 s_admit_window_promote_credit_funded = 0, s_admit_window_promote_headroom_funded = 0;
		static AdmitSample s_admit_window_demote_samples[k_admit_sample_cap];
		static AdmitSample s_admit_window_promote_samples[k_admit_sample_cap];
		static u32 s_admit_window_demote_sample_count = 0, s_admit_window_promote_sample_count = 0;
		static u32 s_last_admit_window_log_ms = 0;
		auto format_admit_samples = [](const AdmitSample* samples, u32 sample_count, u32 total_count, string1024& out)
		{
			out[0] = 0;
			size_t len = 0;
			for (u32 i = 0; i < sample_count; ++i)
			{
				const AdmitSample& s = samples[i];
				if (s.funding_tag)
					r5_append_fmt(out, sizeof(string1024), len, "%s'%s' %u->%u gen%u (%uKB,%s)",
					    i ? ", " : " [", s.name, s.from_skip, s.to_skip, s.generation, s.kb, s.funding_tag);
				else
					r5_append_fmt(out, sizeof(string1024), len, "%s'%s' %u->%u gen%u (%uKB)",
					    i ? ", " : " [", s.name, s.from_skip, s.to_skip, s.generation, s.kb);
			}
			if (total_count > sample_count)
				r5_append_fmt(out, sizeof(string1024), len, "%s+%u more",
				    sample_count ? " " : " [", total_count - sample_count);
			if (sample_count || total_count > sample_count)
				r5_append_fmt(out, sizeof(string1024), len, "]");
		};
		if (form_candidates)
		{
		for (;;)
		{
			if (actions_admitted >= k_auto_actions_per_scan)
				break;
			if (bytes_committed >= k_auto_scan_byte_budget_bytes)
			{
				byte_cap_hit = true;
				break;
			}
			if (!demote_lane_open && !promote_lane_open)
				break;

			CTexture* picked = nullptr;
			u32 picked_to_skip = 0, picked_wanted = 0, picked_from_skip = 0, picked_deficit = 0;
			u64 picked_credit_debit = 0, picked_credit_earn = 0, picked_commit_bytes = 0;
			u64 picked_candidate_bytes = 0, picked_saved_or_growth_bytes = 0;
			LPCSTR promote_funding = "n/a";
			bool this_is_demote_pick = false, picked_promote_by_headroom = false;

			if (raw_critical)
			{
				// The DRIVER is out of budget - relief only, never growth. No
				// promote candidate was even collected in this regime.
				if (demote_lane_open)
				{
					const DemoteCandidate& cand = demote_pool[i_demote];
					++actions_attempted;
					if (pool_room_for(cand.candidate_bytes) && cand.candidate_bytes <= remaining_fit_hint)
					{
						picked = cand.t; picked_from_skip = cand.from_skip; picked_to_skip = cand.to_skip;
						picked_wanted = cand.wanted; this_is_demote_pick = true;
						picked_credit_earn = cand.saved_bytes; picked_commit_bytes = cand.saved_bytes;
						picked_candidate_bytes = cand.candidate_bytes; picked_saved_or_growth_bytes = cand.saved_bytes;
					}
					else
					{
						demote_lane_open = false;
						xrCriticalSectionGuard guard(s_vk_residency_guard);
						++s_auto_reject_no_fit;
						reason = "raw budget critical, demote candidate exceeds fit hint/pool cap";
					}
				}
			}
			else if (over_target)
			{
				// Above the soft target while the driver is still healthy, this
				// is redistribution rather than emergency relief. A demanded
				// texture recovers only after already-published demotions fund
				// its net growth - a demote admitted earlier THIS scan has not
				// published yet, so it never inflates remaining_credit here.
				if (promote_lane_open)
				{
					const PromoteCandidate& cand = promote_pool[i_promote];
					++actions_attempted;
					u64 candidate_bytes = 0, growth_bytes = 0;
					promote_bytes(cand, candidate_bytes, growth_bytes);
					const bool allocatable = pool_room_for(candidate_bytes) && candidate_bytes <= remaining_fit_hint &&
						candidate_bytes <= remaining_raw_headroom;
					const bool funded = growth_bytes <= remaining_credit;
					if (allocatable && funded)
					{
						picked = cand.t; picked_from_skip = cand.from_skip; picked_to_skip = cand.to_skip;
						picked_wanted = cand.wanted; picked_deficit = cand.deficit;
						picked_credit_debit = growth_bytes; picked_commit_bytes = growth_bytes;
						picked_candidate_bytes = candidate_bytes; picked_saved_or_growth_bytes = growth_bytes;
						promote_funding = "demote credit";
					}
					else
					{
						promote_lane_open = false;
						xrCriticalSectionGuard guard(s_vk_residency_guard);
						++s_auto_reject_no_fit;
						if (allocatable)
							++s_auto_gate_credit_underfunded;
						reason = allocatable
							? "over target, recovery candidate unfunded (needs more published demote credit)"
							: "over target, recovery candidate exceeds fit hint/pool cap";
					}
				}
				if (!picked && demote_lane_open)
				{
					const DemoteCandidate& cand = demote_pool[i_demote];
					++actions_attempted;
					if (pool_room_for(cand.candidate_bytes) && cand.candidate_bytes <= remaining_fit_hint)
					{
						picked = cand.t; picked_from_skip = cand.from_skip; picked_to_skip = cand.to_skip;
						picked_wanted = cand.wanted; this_is_demote_pick = true;
						picked_credit_earn = cand.saved_bytes; picked_commit_bytes = cand.saved_bytes;
						picked_candidate_bytes = cand.candidate_bytes; picked_saved_or_growth_bytes = cand.saved_bytes;
					}
					else
					{
						demote_lane_open = false;
						xrCriticalSectionGuard guard(s_vk_residency_guard);
						++s_auto_reject_no_fit;
						reason = "over target, demote candidate exceeds fit hint/pool cap";
					}
				}
				if (!picked && !demote_lane_open && !promote_lane_open && !reason)
					reason = "over target is unreachable by demotion - every eligible texture in this batch already sits at its demand-derived skip (SOFT target; see this function's soft-target invariant)";
			}
			else // can_grow
			{
				// Under target with both headrooms clear: ordinary growth, no
				// credit involved. The candidate's transient bytes are checked
				// against the reserve-padded RAW headroom ("can this allocation
				// be made without crowding the next render-target reset"), the
				// net growth against TARGET headroom ("does the resulting
				// steady state stay under the policy ceiling").
				if (promote_lane_open)
				{
					const PromoteCandidate& cand = promote_pool[i_promote];
					++actions_attempted;
					u64 candidate_bytes = 0, growth_bytes = 0;
					promote_bytes(cand, candidate_bytes, growth_bytes);
					if (pool_room_for(candidate_bytes) && candidate_bytes <= remaining_raw_headroom &&
						growth_bytes <= remaining_target_headroom)
					{
						picked = cand.t; picked_from_skip = cand.from_skip; picked_to_skip = cand.to_skip;
						picked_wanted = cand.wanted; picked_deficit = cand.deficit;
						picked_commit_bytes = growth_bytes; promote_funding = "target headroom";
						picked_promote_by_headroom = true;
						picked_candidate_bytes = candidate_bytes; picked_saved_or_growth_bytes = growth_bytes;
					}
					else
					{
						promote_lane_open = false;
						xrCriticalSectionGuard guard(s_vk_residency_guard);
						++s_auto_reject_no_fit;
						reason = "promote candidate exceeds raw/target headroom or pool cap";
					}
				}
				else if (!reason)
					reason = "both headrooms clear, no promote candidate found this batch";
			}

			if (!picked)
			{
				if (!demote_lane_open && !promote_lane_open)
					break;
				continue; // this step closed one lane; the other may still have room
			}

			// This candidate is otherwise resource-fit, but admitting it
			// would itself push the scan past its own byte budget - stop
			// the WHOLE loop here (a scan-wide resource, not a per-lane
			// one) rather than admit it and only notice the overshoot on
			// the NEXT iteration's top-of-loop check. Index untouched: the
			// candidate is deferred, not consumed, so the next scan still
			// ranks it (same or higher, since nothing else changed it).
			// Overflow-safe: picked_commit_bytes can be the saturating
			// u64(-1) sentinel from the promotion byte-bound math above, so
			// this is a subtraction-based comparison, never an addition
			// that sentinel could wrap.
			if (bytes_committed >= k_auto_scan_byte_budget_bytes ||
				picked_commit_bytes > k_auto_scan_byte_budget_bytes - bytes_committed)
			{
				byte_cap_hit = true;
				reason = "scan byte budget reached - remaining ranked candidate deferred to next scan";
				break;
			}
			string_path name;
			xr_strcpy(name, picked->cName.c_str());
			u32 admitted_generation = 0;
			const EAdmitResult admit_result = r5_vk_residency_admit(
				picked, name, picked_to_skip, picked_wanted, FALSE, picked_credit_earn, &admitted_generation);
			// Ranked and locally fit - consumed either way, so a rare
			// admission race (a concurrent Unload flipped Unloading between
			// ranking and here) can never retry the SAME stale candidate
			// forever; only a REAL success below commits the running budgets.
			if (this_is_demote_pick)
			{
				++i_demote;
				if (i_demote >= demote_pool.size()) demote_lane_open = false; // pool exhausted, not a fit failure
			}
			else
			{
				++i_promote;
				if (i_promote >= promote_pool.size()) promote_lane_open = false; // pool exhausted, not a fit failure
			}
			if (EAdmitResult::Admitted != admit_result)
			{
				reason = "ranked candidate was refused by admission (raced with a concurrent Unload)";
				break;
			}

			++in_flight_count;
			in_flight_bytes += picked_candidate_bytes;
			remaining_fit_hint -= _min(remaining_fit_hint, picked_candidate_bytes);
			if (!this_is_demote_pick)
			{
				remaining_raw_headroom -= _min(remaining_raw_headroom, picked_candidate_bytes);
				if (picked_promote_by_headroom)
					remaining_target_headroom -= _min(remaining_target_headroom, picked_saved_or_growth_bytes);
				else
					remaining_credit -= _min(remaining_credit, picked_saved_or_growth_bytes);
			}

			u64 credit_delta = 0;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				if (this_is_demote_pick)
					++s_auto_demotions;
				else
				{
					++s_auto_promotions;
					// pick supplies a debit only after testing it against
					// this iteration's running snapshot above. The render
					// thread is the sole controller writer, so no other auto
					// action can consume it between that test and this
					// admission; clamp anyway as a deterministic fail-safe
					// against future call-site changes.
					credit_delta = _min(picked_credit_debit, s_auto_demote_credit_bytes);
					s_auto_demote_credit_bytes -= credit_delta;
					s_auto_credit_spent_bytes += credit_delta;
				}
				s_auto_last_texture = name;
				s_auto_last_from_skip = picked_from_skip;
				s_auto_last_to_skip = picked_to_skip;
				s_auto_last_frame = now;
				s_auto_last_no_action_reason = nullptr; // last action was a real transition, not a no-action tick
			}
			++actions_admitted;
			bytes_committed += picked_commit_bytes;

			// Ranked-pool telemetry, PLUS the admit-side "admitted (gen %u)" detail,
			// accumulate into the admission-event window declared above the
			// admission loop (see that declaration for the accounting). NOT
			// preserved per-event in the bounded sample: the ranked pool size
			// ("ranked %u"), already a session total via
			// s_auto_demote_candidates/s_auto_promote_candidates
			// (VK_ResidencyTelemetry), and, for promotes, the wanted skip and mip
			// deficit - available on demand via `vk_residency status`, and in
			// aggregate via the backlog fields on the "VK residency actions" log
			// below.
			if (this_is_demote_pick)
			{
				++s_admit_window_demotes;
				s_admit_window_demote_freed_kb += u32(picked_saved_or_growth_bytes >> 10);
				if (s_admit_window_demote_sample_count < k_admit_sample_cap)
				{
					AdmitSample& s = s_admit_window_demote_samples[s_admit_window_demote_sample_count++];
					xr_strcpy(s.name, name);
					s.from_skip = picked_from_skip;
					s.to_skip = picked_to_skip;
					s.generation = admitted_generation;
					s.kb = u32(picked_saved_or_growth_bytes >> 10);
					s.funding_tag = nullptr;
				}
			}
			else
			{
				++promotions_this_scan;
				++s_admit_window_promotes;
				s_admit_window_promote_growth_kb += u32(picked_saved_or_growth_bytes >> 10);
				s_admit_window_credit_spent_kb += u32(credit_delta >> 10);
				if (picked_promote_by_headroom)
					++s_admit_window_promote_headroom_funded;
				else
					++s_admit_window_promote_credit_funded;
				if (s_admit_window_promote_sample_count < k_admit_sample_cap)
				{
					AdmitSample& s = s_admit_window_promote_samples[s_admit_window_promote_sample_count++];
					xr_strcpy(s.name, name);
					s.from_skip = picked_from_skip;
					s.to_skip = picked_to_skip;
					s.generation = admitted_generation;
					s.kb = u32(picked_saved_or_growth_bytes >> 10);
					s.funding_tag = picked_promote_by_headroom ? "hr" : "cr";
				}
			}
		}
		}

		// Explicit backlog + estimated convergence, both scoped to THIS
		// bounded batch (never a global corpus census - see
		// k_auto_scan_batch's revisit-period comment for why the cursor
		// does not see the identical texture set tick to tick). Trend
		// compares this scan's backlog to the PREVIOUS scan's (function-
		// local, render-thread-only statics - same unguarded convention
		// s_scan_cursor above already uses): negative means this pass'
		// backlog fell versus the last one, positive means it grew.
		static u32 s_prev_demote_backlog = 0, s_prev_promote_backlog = 0;
		const u32 demote_backlog = u32(demote_pool.size() - i_demote);
		const u32 promote_backlog = (promote_deficit_sum > promotions_this_scan) ? (promote_deficit_sum - promotions_this_scan) : 0;
		const s32 demote_backlog_trend = s32(demote_backlog) - s32(s_prev_demote_backlog);
		const s32 promote_backlog_trend = s32(promote_backlog) - s32(s_prev_promote_backlog);
		s_prev_demote_backlog = demote_backlog;
		s_prev_promote_backlog = promote_backlog;

		// At THIS scan's own admit rate (mips of deficit actually resolved
		// this pass), how many more frames until `promote_backlog` above
		// would clear. 0 when there is no backlog, or when there is one but
		// this scan admitted no promotions to measure a rate from - never a
		// fabricated rate from zero actions.
		u32 convergence_estimate_frames = 0;
		if (promotions_this_scan > 0 && promote_backlog > 0)
		{
			const u32 scans_to_go = (promote_backlog + promotions_this_scan - 1) / promotions_this_scan;
			convergence_estimate_frames = scans_to_go * k_auto_tick_interval_frames;
		}
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			s_auto_actions_attempted += actions_attempted;
			if (byte_cap_hit)
				++s_auto_byte_cap_exhausted;
			s_auto_last_convergence_estimate_frames = convergence_estimate_frames;
			s_auto_last_demote_backlog = demote_backlog;
			s_auto_demote_backlog_trend = demote_backlog_trend;
			s_auto_last_promote_backlog = promote_backlog;
			s_auto_promote_backlog_trend = promote_backlog_trend;
		}
		if (do_periodic_log)
		{
			// Same ~1 Hz cadence and sink as the pressure gauge above -
			// extends it with this scan's own admission-loop outcome
			// rather than opening a second timer/log source. requests vs
			// publishes (VK_ResidencyTelemetry's own aggregate, read here
			// too) is the direct "does every admitted transition resolve"
			// check; a persistent gap means completions are not draining,
			// never that requests silently vanished.
			u32 promotion_requests, demotion_requests, promotion_publishes, demotion_publishes;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				promotion_requests = s_promotion_requests;
				demotion_requests = s_demotion_requests;
				promotion_publishes = s_promotion_publishes;
				demotion_publishes = s_demotion_publishes;
			}
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency actions: this scan admitted=%u (promote=%u demote=%u) attempted=%u byte-cap-hit=%u | "
			    "requests: promote=%u demote=%u | publishes: promote=%u demote=%u | "
			    "backlog: demote=%u (trend %+d) promote=%u mip%s (trend %+d) converge-est=%uf",
			    actions_admitted, promotions_this_scan, actions_admitted - promotions_this_scan,
			    actions_attempted, u32(byte_cap_hit),
			    promotion_requests, demotion_requests, promotion_publishes, demotion_publishes,
			    demote_backlog, demote_backlog_trend,
			    promote_backlog, promote_backlog == 1 ? "" : "s", promote_backlog_trend,
			    convergence_estimate_frames);
		}
		// Single emitter for every regime: dead_band and !pressure_ok no
		// longer return early (see the scan-coverage comment above), so this
		// is the ONE call site for this diagnostic - every scan that
		// reaches here already updated raw-critical-suppressed/no-demand/
		// dead_band (accumulation block above), credit-underfunded
		// (over_target branch above) and the ineligible sub-buckets (scan
		// loop above), self-throttled on Device.dwTimeGlobal, independent
		// of do_periodic_log's frame cadence.
		log_promote_gate_attribution(dead_band
		    ? " | this scan: hysteresis dead-band hold, no candidates formed"
		    : (!pressure_ok ? " | this scan: allocator not ready, census-only pass" : nullptr));
		log_demote_gate_attribution();

		// Flush the admission-event window declared above this loop - own
		// 5s wall-clock throttle (same cadence as the census/alloc-
		// attribution logs elsewhere in this file), independent of
		// do_periodic_log's ~1 Hz "actions" line above so an admission from
		// any of the several scans between "actions" lines is still
		// represented here, never silently skipped.
		if (RenderDebug::Enabled() && (s_admit_window_demotes || s_admit_window_promotes) &&
		    RenderDebug::Throttled(s_last_admit_window_log_ms, 5000))
		{
			string1024 demote_text, promote_text;
			format_admit_samples(s_admit_window_demote_samples, s_admit_window_demote_sample_count,
			    s_admit_window_demotes, demote_text);
			format_admit_samples(s_admit_window_promote_samples, s_admit_window_promote_sample_count,
			    s_admit_window_promotes, promote_text);
			RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency admit window (~5s): DEMOTE admitted=%u freed<=%u KB total%s | "
			    "PROMOTE admitted=%u growth<=%u KB, funding credit=%u headroom=%u, credit spent %u KB%s",
			    s_admit_window_demotes, u32(s_admit_window_demote_freed_kb), demote_text,
			    s_admit_window_promotes, u32(s_admit_window_promote_growth_kb),
			    s_admit_window_promote_credit_funded, s_admit_window_promote_headroom_funded,
			    u32(s_admit_window_credit_spent_kb), promote_text);
			s_admit_window_demotes = 0; s_admit_window_promotes = 0;
			s_admit_window_demote_freed_kb = 0; s_admit_window_promote_growth_kb = 0;
			s_admit_window_credit_spent_kb = 0;
			s_admit_window_promote_credit_funded = 0; s_admit_window_promote_headroom_funded = 0;
			s_admit_window_demote_sample_count = 0; s_admit_window_promote_sample_count = 0;
		}

		if (actions_admitted)
			return; // this scan already admitted its bounded batch of transitions - never also emergency-evict
		// Last resort: only while RAW DRIVER pressure is critical, only once
		// no admitted transition happened this tick, only when a qualifying
		// emergency candidate actually exists, AND (fourth condition) only
		// while no residency worker or undrained completion is currently in
		// flight (in_flight_count == 0 && in_flight_bytes == 0). That fourth
		// term is a safety gate, not an optimisation: a demote/promote build
		// already admitted this run may be about to publish and retire the
		// very image this branch would otherwise cold-Unload out from under
		// it, or may be mid-copy from the surface this branch would destroy;
		// evicting anyway could race a publish/copy against Unload with no
		// proof the in-flight work has actually finished. Being over the
		// soft physical target is deliberately NOT enough: unloading a cold
		// texture in that state would solve a policy-number overage by
		// destroying quality/load work despite a healthy driver budget.
		// Unload runs with NO lock held ("no lock held across
		// Unload/request/upload") - `best_emergency.t` is kept alive by its
		// own entry in `batch` (a strong ref_texture) for this whole
		// function, so the raw pointer captured during the scan above is
		// still safe to call through here.
		if (raw_critical && 0 == in_flight_count && 0 == in_flight_bytes && best_emergency.t)
		{
			string_path ename;
			xr_strcpy(ename, best_emergency.t->cName.c_str());
			const u64 freed_bytes = best_emergency.bytes;
			const u32 freed_age = best_emergency.age;

			best_emergency.t->Unload();

			u32 eviction_number = 0;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				// Stamped under the SAME lock apply_load's guarded getter
				// reads (r5_vk_residency_emergency_evicted_this_frame): no
				// same-tick reload or request.
				// Encoded as now+1: CTexture::vk_emergency_evicted_frame's
				// own field comment (SH_Texture.h) reserves 0 for "never
				// evicted" - Device.dwFrame can legitimately BE 0 (early in
				// a run), so storing it bare would make an eviction at
				// frame 0 indistinguishable from never-evicted, silently
				// dropping both apply_load's same-tick guard and
				// r5_vk_residency_note_normal_load's post-reload dwell
				// stamp for that one run.
				best_emergency.t->vk_emergency_evicted_frame = now + 1;
				++s_auto_emergency_evictions;
				eviction_number = s_auto_emergency_evictions;
				s_auto_last_emergency_texture = ename;
				s_auto_last_emergency_bytes = freed_bytes;
				s_auto_last_emergency_frame = now;
				// Kept alongside the eviction: why no NORMAL transition
				// ran this tick is still useful context for the status line.
				s_auto_last_no_action_reason = reason;
			}

			// First few actions are main-visible; a long recovery can evict
			// hundreds of cold textures, so keep per-texture detail dedicated
			// afterward and surface every 64th checkpoint. Window summaries still
			// report the exact count.
			const ERendererLogVisibility vis = (eviction_number <= 8 || 0 == (eviction_number & 63))
			    ? ERendererLogVisibility::MainAndDedicated : ERendererLogVisibility::DedicatedOnly;
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, vis,
			    "VK residency auto: emergency cold-evicted '%s' (%u MB, idle %u frames) under RAW critical pressure "
			    "(raw free %u MB, raw headroom %u MB after %u MB reserve, fit-hint %u MB) - "
			    "no safe demotion candidate fit this tick",
			    ename, u32(freed_bytes >> 20), freed_age, u32(pressure.raw_free_bytes >> 20),
			    u32(pressure.raw_headroom_bytes >> 20), u32(pressure.reserve_bytes >> 20),
			    u32(pressure.candidate_fit_hint_bytes >> 20));
			return;
		}
		else if (raw_critical && best_emergency.t)
		{
			// Deferred, not skipped: a qualifying emergency candidate exists
			// and the driver is genuinely out of budget, but the fourth gate
			// condition above (no residency worker/completion in flight) does
			// not hold - recovery already admitted this run may be about to
			// publish or is still mid-copy. Purely observational: no Unload
			// happens on this branch, control falls through exactly as it did
			// before this branch existed (the trailing no-action reason/
			// status-line update below still runs unchanged).
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			++s_auto_emergency_deferred_in_flight;
		}

		if (!reason)
			reason = raw_critical
				? "raw budget critical, no emergency candidate qualified this batch"
				: (over_target
					? "over soft target, no recovery or demotion candidate ready this batch (target remains advisory)"
					: "no candidate ready this tick");
		r5_vk_residency_auto_note_no_action(reason);
	}
} // namespace

bool r5_vk_residency_below_content(const CTexture* t)
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	return t->vk_residency.resident_skip > t->vk_residency.requested_skip;
}

bool r5_vk_residency_task_pending(CTexture* t)
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	return s_residency_pending.find(t) != s_residency_pending.end();
}

// Emergency cold-eviction guard - see the declaration (vkResidency.h)
// and CTexture::vk_emergency_evicted_frame's own field comment
// (SH_Texture.h) for the full contract, including the +1 encoding this
// comparison matches (0 reserved for "never evicted").
bool r5_vk_residency_emergency_evicted_this_frame(CTexture* t)
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	return t->vk_emergency_evicted_frame == Device.dwFrame + 1;
}

void r5_vk_residency_telemetry(VK_ResidencyTelemetry& out)
{
	out = VK_ResidencyTelemetry{};
	{
		xrCriticalSectionGuard guard(s_completion_guard);
		out.completion_count = u32(s_completions.size());
		for (const Completion& c : s_completions)
			out.completion_bytes += c.candidate_bytes;
	}
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		out.worker_count = s_residency_worker_count;
		out.worker_bytes = s_residency_worker_bytes;
		out.promotion_requests = s_promotion_requests;
		out.demotion_requests = s_demotion_requests;
		out.promotion_publishes = s_promotion_publishes;
		out.demotion_publishes = s_demotion_publishes;
		out.promotion_failures = s_promotion_failures;
		out.demotion_failures = s_demotion_failures;
		out.stale_discards = s_stale_discards;
		for (const auto& pending : s_residency_pending)
		{
			const CTexture::SVkResidency& state = pending.first->vk_residency;
			++out.pending_worker_textures;
			out.requested_skip_sum += state.requested_skip;
			out.wanted_skip_sum += state.wanted_skip;
			out.resident_skip_sum += state.resident_skip;
			out.pending_skip_sum += state.pending_skip;
		}
		out.auto_scanned = s_auto_scanned;
		out.auto_eligible = s_auto_eligible;
		out.auto_demote_candidates = s_auto_demote_candidates;
		out.auto_promote_candidates = s_auto_promote_candidates;
		out.auto_reject_ineligible = s_auto_reject_ineligible;
		out.auto_reject_pending = s_auto_reject_pending;
		out.auto_reject_dwell = s_auto_reject_dwell;
		out.auto_reject_no_fit = s_auto_reject_no_fit;
		out.auto_emergency_evictions = s_auto_emergency_evictions;
		out.auto_emergency_deferred_in_flight = s_auto_emergency_deferred_in_flight;
		out.auto_actions_attempted = s_auto_actions_attempted;
		out.auto_byte_cap_exhausted = s_auto_byte_cap_exhausted;
		out.auto_last_convergence_estimate_frames = s_auto_last_convergence_estimate_frames;
		out.auto_last_demote_backlog = s_auto_last_demote_backlog;
		out.auto_demote_backlog_trend = s_auto_demote_backlog_trend;
		out.auto_last_promote_backlog = s_auto_last_promote_backlog;
		out.auto_promote_backlog_trend = s_auto_promote_backlog_trend;
	}
}

BOOL r5_vk_residency_request(LPCSTR texture_name, u32 skip)
{
	string_path name;
	xr_strcpy(name, texture_name);
	fix_texture_name(name);

	CTexture* t = DEV->FindTexture(name);
	if (!t)
	{
		Msg("! vk_residency: unknown texture '%s'", name);
		return FALSE;
	}
	// wanted_to_record == skip: a manual request's wanted mirrors its own
	// requested skip exactly, single-shot - see r5_vk_residency_admit's
	// own declaration comment for why the automatic controller passes a
	// different value here.
	const EAdmitResult r = r5_vk_residency_admit(t, name, skip, skip, /*is_manual*/TRUE);
	return EAdmitResult::Rejected != r; // TRUE for Admitted or the already-at-skip no-op
}

// Automatic-controller prerequisite - see vkResidency.h's own
// declaration for the full contract. Genuinely O(1): `original_mips` is
// supplied by the caller (r5_load_dds's already-open blob), never re-
// derived here - no filesystem I/O runs under s_vk_residency_guard.
void r5_vk_residency_note_normal_load(CTexture* t, u32 content_skip, u32 resident_skip, u32 original_mips)
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	if (0 == t->vk_residency.original_mips)
		t->vk_residency.original_mips = original_mips;
	t->vk_residency.requested_skip = content_skip;
	t->vk_residency.resident_skip = resident_skip;

	// --- Load-time admission telemetry (dxdebug-gated, wall-clock
	// throttled) --------------------------------------------------------
	// content_skip is what the texture's own LOD/reduce_lod_texture_list
	// wanted; resident_skip additionally folds in HeapPressureSkip's raw-
	// pressure term (r5_load_dds, vkSH_Texture.cpp). resident_skip >
	// content_skip is therefore exactly a LOAD-TIME degradation: this
	// texture was admitted blurrier than its own content asked for because
	// raw heap pressure was high at that instant - the failure mode this
	// file's admission control (HeapPressureSkip, vkHW.cpp)
	// targets. Counted here as plain
	// statics, never Interlocked: this whole function already runs under
	// s_vk_residency_guard, so it is already mutually exclusive across every
	// textures_load_tasks worker - no second synchronisation vocabulary
	// needed for a counter this function alone writes.
	++s_load_admission_total;
	if (resident_skip > content_skip)
	{
		++s_load_admission_degraded;
		s_load_admission_degraded_mips += (resident_skip - content_skip);
	}
	if (RenderDebug::Enabled())
	{
		// Device.dwTimeGlobal, not Device.dwFrame: this function runs on a
		// textures_load_tasks WORKER thread (see this function's own
		// declaration comment above), and dwFrame's precise per-frame role
		// makes it unsafe to read cross-thread (see the eviction-dwell
		// comment below). dwTimeGlobal is read from a worker thread
		// elsewhere in this same file family already (r5_bump_fallback_note,
		// vkSH_Texture.cpp) for exactly this coarse "throttle a diagnostic to
		// roughly once every few seconds" purpose - a torn or slightly-stale
		// read only shifts the window by milliseconds, never breaks
		// correctness. Plain static, not Interlocked, for the same "already
		// under s_vk_residency_guard" reason as the counters above.
		static u32 s_last_report_ms = 0;
		if (RenderDebug::Throttled(s_last_report_ms, 5000))
		{
			u64 admit_target = 0, admit_usage = 0, admit_raw_budget = 0;
			HWVK.DeviceLocalStreamingBudget(admit_target, admit_usage, &admit_raw_budget);
			const u32 target_percent = admit_target ? u32((admit_usage * 100) / admit_target) : 0;
			RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK load admission: %u normal loads, %u degraded at load (%u%%), %u extra mip-instances total "
			    "| usage %u MB vs effective target %u MB (%u%% used) "
			    "| session promote %u req/%u pub, demote %u req/%u pub, %u stale discard",
			    s_load_admission_total, s_load_admission_degraded,
			    s_load_admission_total ? u32((u64(s_load_admission_degraded) * 100) / s_load_admission_total) : 0,
			    s_load_admission_degraded_mips,
			    u32(admit_usage >> 20), u32(admit_target >> 20), target_percent,
			    s_promotion_requests, s_promotion_publishes, s_demotion_requests, s_demotion_publishes,
			    s_stale_discards);
		}
	}
	// Idle default: mirrors requested_skip until either an operator
	// command or an auto tick (r__vk_residency_auto) recomputes a real
	// target - same "placeholder" contract wanted_skip's own field
	// comment (SH_Texture.h) has always documented.
	t->vk_residency.wanted_skip = content_skip;
	t->vk_residency.pending_skip = 0;
	// A normal load never races a Building/Unloading state: Load() only
	// reaches this call once bLoaded is about to go TRUE for the first
	// time (or after Unload() reset the whole struct to Idle on a
	// reload), and residency admission itself refuses any texture that is
	// not yet bLoaded - so state is always still Idle here.
	t->vk_residency.state = CTexture::SVkResidency::Idle;

	// Emergency-eviction oscillation guard: controller dwell applies after a
	// normal reload too. A reload that
	// followed an emergency cold-eviction (vk_emergency_evicted_frame
	// nonzero - r5_vk_residency_auto_scan's own emergency step stamps it,
	// under this SAME lock) gets the controller's ordinary dwell timer
	// applied here, as if THIS reload were itself an auto transition -
	// otherwise the very next scan pass would see a freshly-reloaded
	// texture with no dwell record at all and could immediately pick it
	// straight back off again. One-shot: consumed and cleared the first
	// time a reload actually lands, so an unrelated LATER reload does not
	// keep inheriting a stale eviction's dwell forever.
	//
	// Decodes the existing +1-encoded eviction-frame stamp rather than
	// reading Device.dwFrame fresh here: this function runs on a
	// textures_load_tasks WORKER thread (see this function's own
	// declaration comment, vkResidency.h), and Device.dwFrame is a
	// render-thread-owned global with no synchronization against
	// s_vk_residency_guard - reading it from this thread would be a
	// genuine, unguarded cross-thread race, not a theoretical one. The
	// eviction frame is close enough (a reload completes within a
	// handful of frames of the eviction that triggered it) that dwell
	// measured from it, not from "now", still serves the identical
	// anti-oscillation purpose.
	if (t->vk_emergency_evicted_frame)
	{
		t->vk_residency.auto_last_transition_frame = t->vk_emergency_evicted_frame - 1;
		t->vk_emergency_evicted_frame = 0;
	}
}

// See the declaration (vkResidency.h) for why this exists as a field read.
BOOL r5_vk_residency_snapshot(LPCSTR texture_name, VK_ResidencySnapshot& out)
{
	string_path name;
	xr_strcpy(name, texture_name);
	fix_texture_name(name);

	CTexture* t = DEV->FindTexture(name);
	if (!t)
		return FALSE;

	// Residency never admits these categories (see r5_vk_residency_admit) -
	// the snapshot must refuse them the same way instead of reading/refreshing
	// a cached record that was never legitimately populated for them.
	if (r5_residency_owner_managed(t))
		return FALSE;
	if (t->pTheora || t->pAVI || t->is_seq() || t->is_gif())
		return FALSE;

	VkImage surface = (VkImage)t->surface_get_raw();
	u32 width = 0, height = 0, mips = 0, layers = 0, depth = 0;
	const BOOL has_surface = (VK_NULL_HANDLE != surface) && TexturesVK.Shape(surface, width, height, mips, layers, depth);

	static const LPCSTR state_names[] = {"idle", "building", "failed", "unloading"};
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	if (has_surface && CTexture::SVkResidency::Unloading != t->vk_residency.state)
		refresh_resident_state(t, name, mips);
	// The refresh above is the ONLY thing that can retire the zero sentinel
	// for a texture no normal load has bookkept, so a still-zero
	// original_mips here means there is no residency record to report - see
	// the declaration (vkResidency.h) for why that must not be answered with
	// the struct's all-zero Idle default.
	if (0 == t->vk_residency.original_mips)
		return FALSE;

	out.original_mips = t->vk_residency.original_mips;
	out.requested_skip = t->vk_residency.requested_skip;
	out.wanted_skip = t->vk_residency.wanted_skip;
	out.resident_skip = t->vk_residency.resident_skip;
	out.pending_skip = t->vk_residency.pending_skip;
	out.generation = t->vk_residency_generation;
	out.state = state_names[t->vk_residency.state];
	return TRUE;
}

BOOL r5_vk_residency_status(LPCSTR texture_name, LPSTR out, size_t out_size)
{
	// Name fixup is repeated here only so the failure messages name the same
	// fixed-up name a successful line would - the snapshot does its own, and
	// is the single place the guarded read lives.
	string_path name;
	xr_strcpy(name, texture_name);
	fix_texture_name(name);

	VK_ResidencySnapshot snap;
	if (!r5_vk_residency_snapshot(name, snap))
	{
		// The snapshot refuses an unknown name, a $user$ texture, a
		// video/seq/gif texture, and a registered-but-untracked texture all
		// the same way; only the message distinguishes them here, using the
		// exact same admission predicates r5_vk_residency_snapshot checks
		// above, so this lookup stays local instead of widening the
		// snapshot's own return. It is message-only and console-only: a
		// name that resolves here but not inside the snapshot (or the
		// reverse) costs nothing but wording. FindTexture is a registry
		// lookup only - it does not touch texture or residency state.
		CTexture* t = DEV->FindTexture(name);
		if (!t)
			xr_sprintf(out, out_size, "'%s': unknown texture", name);
		else if (t->flags.bUser)
			xr_sprintf(out, out_size, "'%s': not resident - $user$ texture (ineligible for residency)", name);
		else if (t->bNoEvict)
			xr_sprintf(out, out_size, "'%s': not resident - no-evict texture (ineligible for residency)", name);
		else if (t->pTheora || t->pAVI || t->is_seq() || t->is_gif())
			xr_sprintf(out, out_size,
			    "'%s': not resident - video/seq/gif texture (ineligible for residency)", name);
		else
			xr_sprintf(out, out_size,
			    "'%s': no residency record - not resident (never loaded, still loading, or unloading)", name);
		return FALSE;
	}
	xr_sprintf(out, out_size,
	    "'%s': requested=%u wanted=%u resident=%u pending=%u state=%s gen=%u mips=%u",
	    name, snap.requested_skip, snap.wanted_skip, snap.resident_skip,
	    snap.pending_skip, snap.state, snap.generation, snap.original_mips);
	return TRUE;
}

void r5_vk_residency_tick()
{
	xr_vector<Completion> drained;
	{
		xrCriticalSectionGuard g(s_completion_guard);
		if (!s_completions.empty())
			drained.swap(s_completions);
	}

	// --- Completion-event window: discard/success/credit summary --------
	// Three of the four completion outcomes (stale-generation discard,
	// publish success, and a credited demotion's steady-state-credit line)
	// accumulate into render-thread-only statics here (tick() runs once per
	// frame from the render thread only) and are reported as one periodic
	// summary instead of one RendererLog per drained entry; see each
	// outcome's accumulation site below. The FOURTH outcome, a build
	// FAILURE, is genuinely rare (a texture build failing off-thread is
	// abnormal) and its reason string is load-bearing evidence, so it stays
	// an individual Error-severity, MainAndDedicated RendererLog, decimated
	// to dedicated-log-only past the first handful per session (same
	// convention as the emergency-eviction log further up this file) as a
	// safety valve against sustained failures (e.g. driver OOM) turning even
	// that path into a flood. s_promotion_failures/s_demotion_failures
	// (VK_ResidencyTelemetry) still count every failure exactly, and this
	// window's own promote/demote-failure counts summarise them so the
	// window line alone answers "how many failed this window".
	constexpr u32 k_completion_sample_cap = 4;
	struct DiscardSample { string_path name; u32 stale_gen, current_gen; };
	struct SuccessSample { string_path name; u32 to_skip, credit_kb; };
	static u32 s_completion_window_discards = 0;
	static DiscardSample s_completion_window_discard_samples[k_completion_sample_cap];
	static u32 s_completion_window_discard_sample_count = 0;
	static u32 s_completion_window_promote_success = 0, s_completion_window_demote_success = 0;
	static u64 s_completion_window_credit_earned_kb = 0;
	static SuccessSample s_completion_window_promote_samples[k_completion_sample_cap];
	static SuccessSample s_completion_window_demote_samples[k_completion_sample_cap];
	static u32 s_completion_window_promote_sample_count = 0, s_completion_window_demote_sample_count = 0;
	static u32 s_completion_window_promote_fails = 0, s_completion_window_demote_fails = 0;
	static u32 s_last_completion_window_log_ms = 0;
	auto format_discard_samples = [](const DiscardSample* samples, u32 sample_count, u32 total_count, string1024& out)
	{
		out[0] = 0;
		size_t len = 0;
		for (u32 i = 0; i < sample_count; ++i)
			r5_append_fmt(out, sizeof(string1024), len, "%s'%s' gen %u!=%u",
			    i ? ", " : " [", samples[i].name, samples[i].stale_gen, samples[i].current_gen);
		if (total_count > sample_count)
			r5_append_fmt(out, sizeof(string1024), len, "%s+%u more",
			    sample_count ? " " : " [", total_count - sample_count);
		if (sample_count || total_count > sample_count)
			r5_append_fmt(out, sizeof(string1024), len, "]");
	};
	auto format_success_samples = [](const SuccessSample* samples, u32 sample_count, u32 total_count, string1024& out)
	{
		out[0] = 0;
		size_t len = 0;
		for (u32 i = 0; i < sample_count; ++i)
		{
			if (samples[i].credit_kb)
				r5_append_fmt(out, sizeof(string1024), len, "%s'%s'@%u(+%uKB)",
				    i ? ", " : " [", samples[i].name, samples[i].to_skip, samples[i].credit_kb);
			else
				r5_append_fmt(out, sizeof(string1024), len, "%s'%s'@%u",
				    i ? ", " : " [", samples[i].name, samples[i].to_skip);
		}
		if (total_count > sample_count)
			r5_append_fmt(out, sizeof(string1024), len, "%s+%u more",
			    sample_count ? " " : " [", total_count - sample_count);
		if (sample_count || total_count > sample_count)
			r5_append_fmt(out, sizeof(string1024), len, "]");
	};
	for (Completion& c : drained)
	{
		CTexture* t = c.t._get();

		// Freshness check through publish-or-discard is ONE held span of
		// s_vk_residency_guard - see this file's header comment. Holding it
		// across CTexture::surface_set() (which only spins on the SAME
		// texture's flags.bLoading, a bounded CPU-only wait unrelated to
		// this lock) is deliberate: it is what makes "cancel" and "publish"
		// for the same generation mutually exclusive instead of merely
		// close in time.
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		++s_alloc_completions_window; // still under s_vk_residency_guard - see counter's own comment

		if (t->vk_residency_generation != c.generation)
		{
			++s_stale_discards;
			// A newer request, an Unload, or a stop_and_wait drain ran
			// since this build was admitted - never publish, whether the
			// build itself succeeded or not. Benign and can be bursty
			// during level streaming/rapid texture cycling, so it
			// accumulates into the completion-event window declared above
			// this loop (this file's own summary-vs-per-event judgement)
			// instead of one RendererLog per discard - every discard still
			// increments the count and, for the first
			// k_completion_sample_cap distinct textures per window, the
			// exact stale-vs-current generation pair stays nameable.
			if (c.ok)
				TexturesVK.Release(c.candidate);
			++s_completion_window_discards;
			if (s_completion_window_discard_sample_count < k_completion_sample_cap)
			{
				DiscardSample& s = s_completion_window_discard_samples[s_completion_window_discard_sample_count++];
				xr_strcpy(s.name, t->cName.c_str());
				s.stale_gen = c.generation;
				s.current_gen = t->vk_residency_generation;
			}
			continue;
		}

		if (!c.ok)
		{
			u32 fail_number;
			if (c.to_skip < c.from_skip)
			{
				++s_promotion_failures;
				++s_completion_window_promote_fails;
			}
			else
			{
				++s_demotion_failures;
				++s_completion_window_demote_fails;
			}
			fail_number = s_promotion_failures + s_demotion_failures;
			t->vk_residency.state = CTexture::SVkResidency::Failed;
			t->vk_residency.pending_skip = 0;
			// A build failure is genuinely rare and its reason string is
			// load-bearing evidence, so it stays individually visible on
			// Main+Dedicated exactly as before for the first few failures
			// this session and every 64th afterward - same decimation
			// convention the emergency-eviction log further up this file
			// already uses - as a safety valve against a sustained
			// failure storm (e.g. driver OOM) flooding the log the same
			// way the summarised sites above would. Every failure is
			// still counted exactly either way (s_promotion_failures/
			// s_demotion_failures, VK_ResidencyTelemetry, and this
			// window's own promote/demote-failure counts above).
			const ERendererLogVisibility vis = (fail_number <= 8 || 0 == (fail_number & 63))
			    ? ERendererLogVisibility::MainAndDedicated : ERendererLogVisibility::DedicatedOnly;
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, vis,
			    "VK residency: '%s' skip %u -> %u failed (%s) [failure #%u this session]",
			    t->cName.c_str(), c.from_skip, c.to_skip, c.fail_reason ? c.fail_reason : "?", fail_number);
			continue;
		}

		// Publish: surface_set AddRefs the candidate and Releases the OLD
		// pSurface - the old image retires through the existing timeline-
		// based Release()/CollectGarbage() path (VK_TextureRegistry), same
		// as any other texture reload. Dropping our own creation ref
		// afterward matches the contract: "release candidate creation ref
		// after surface_set AddRef". invalidate_desc_cache is explicit on
		// top of that - surface_set's own desc_update() already eagerly
		// refreshes desc.Width/Height/MipLevels, but the contract calls for
		// clearing desc_cache as its own step, not merely as a side effect.
		TexturesVK.ClearCandidate(c.candidate);
		const BOOL demotion = c.to_skip >= c.from_skip;
		if (!demotion)
		{
			++s_promotion_publishes;
			// c.to_skip is what resident_skip is about to become (set just
			// below); wanted_skip is unmodified by this publish, so this
			// compares the transition's OUTCOME against the CURRENT live
			// demand target, not a stale copy - a texture whose demand grew
			// again mid-flight correctly does NOT count as "reached" here.
			if (c.to_skip <= t->vk_residency.wanted_skip)
				++s_promotion_reached_wanted;
		}
		else
			++s_demotion_publishes;
		t->surface_set((ID3DBaseTexture*)c.candidate);
		// The footprint the budget/eviction accounting reads
		// (_GetMemoryUsage, _DumpMemoryUsage, EvictStalledTextures) must follow
		// the resident image, not the size it first loaded at.
		t->flags.MemoryUsage = c.mem_usage;
		t->invalidate_desc_cache();
		TexturesVK.Release(c.candidate);
		u32 credit_earned_kb_this_event = 0;
		if (demotion && c.published_demote_credit_bytes)
		{
			// A demotion's candidate has now replaced the old surface. Its
			// exact steady-state saving becomes recovery credit only HERE,
			// never at admission while both images coexist. The old image may
			// remain timeline-retired for a few frames, so credit is a
			// bounded STEADY-STATE redistribution ledger, not a claim that
			// VmaBudget::usage fell synchronously; every subsequent recovery
			// still has to pass the current raw VMA fit check.
			s_auto_credit_earned_bytes += c.published_demote_credit_bytes;
			const u64 room = (s_auto_demote_credit_bytes < k_auto_credit_cap_bytes)
				? (k_auto_credit_cap_bytes - s_auto_demote_credit_bytes) : 0;
			const u64 credit = _min(c.published_demote_credit_bytes, room);
			s_auto_demote_credit_bytes += credit;
			credit_earned_kb_this_event = u32(credit >> 10);
			s_completion_window_credit_earned_kb += credit_earned_kb_this_event;
		}

		t->vk_residency.resident_skip = c.to_skip;
		t->vk_residency.pending_skip = 0;
		t->vk_residency.state = CTexture::SVkResidency::Idle;
		// Publish success, plus (for a credited demotion) the credit banked
		// above, accumulates into the completion-event window declared at
		// this function's top instead of one (or two, for a credited
		// demotion) RendererLog calls per publish - this is the HIGH-VOLUME
		// SUCCESS path, the FAILURE path just above stays per-event. Every
		// publish still increments a count and, for a credited demotion,
		// the window's credit-earned total; the first
		// k_completion_sample_cap distinct textures per window keep their
		// exact resulting skip (and exact credit banked, for demotions)
		// nameable.
		if (!demotion)
		{
			++s_completion_window_promote_success;
			if (s_completion_window_promote_sample_count < k_completion_sample_cap)
			{
				SuccessSample& s = s_completion_window_promote_samples[s_completion_window_promote_sample_count++];
				xr_strcpy(s.name, t->cName.c_str());
				s.to_skip = c.to_skip;
				s.credit_kb = 0;
			}
		}
		else
		{
			++s_completion_window_demote_success;
			if (s_completion_window_demote_sample_count < k_completion_sample_cap)
			{
				SuccessSample& s = s_completion_window_demote_samples[s_completion_window_demote_sample_count++];
				xr_strcpy(s.name, t->cName.c_str());
				s.to_skip = c.to_skip;
				s.credit_kb = credit_earned_kb_this_event;
			}
		}
	}

	// Flush the completion-event window declared above this loop - own 5s
	// wall-clock throttle (same cadence as the alloc-attribution block
	// right below and the census/admit-window logs elsewhere in this
	// file), independent of the alloc-attribution block's own gate so a
	// quiet window there (no admissions/completions counted) does not
	// suppress this one's discard/success/credit/failure-count summary.
	if (RenderDebug::Enabled() &&
	    (s_completion_window_discards || s_completion_window_promote_success ||
	     s_completion_window_demote_success || s_completion_window_promote_fails ||
	     s_completion_window_demote_fails) &&
	    RenderDebug::Throttled(s_last_completion_window_log_ms, 5000))
	{
		string1024 discard_text, promote_text, demote_text;
		format_discard_samples(s_completion_window_discard_samples, s_completion_window_discard_sample_count,
		    s_completion_window_discards, discard_text);
		format_success_samples(s_completion_window_promote_samples, s_completion_window_promote_sample_count,
		    s_completion_window_promote_success, promote_text);
		format_success_samples(s_completion_window_demote_samples, s_completion_window_demote_sample_count,
		    s_completion_window_demote_success, demote_text);
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK residency completion window (~5s): discarded=%u stale-generation (benign, raced Unload/re-request)%s | "
		    "promote publish=%u%s | demote publish=%u (credit banked +%u KB)%s | "
		    "failures this window: promote=%u demote=%u (reasons in the per-event Error lines above)",
		    s_completion_window_discards, discard_text,
		    s_completion_window_promote_success, promote_text,
		    s_completion_window_demote_success, u32(s_completion_window_credit_earned_kb), demote_text,
		    s_completion_window_promote_fails, s_completion_window_demote_fails);
		s_completion_window_discards = 0;
		s_completion_window_promote_success = 0;
		s_completion_window_demote_success = 0;
		s_completion_window_credit_earned_kb = 0;
		s_completion_window_promote_fails = 0;
		s_completion_window_demote_fails = 0;
		s_completion_window_discard_sample_count = 0;
		s_completion_window_promote_sample_count = 0;
		s_completion_window_demote_sample_count = 0;
	}

	// Allocator-call attribution dump - see the counters' own declaration
	// comment (this file, near s_completions) for exactly what these do
	// and do not measure. dxdebug-gated, wall-clock throttled like the
	// rest of this file's periodic logs; window counters reset on print,
	// so each line is "since the last line", not a running total.
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_last_alloc_attrib_log_ms, 5000))
	{
		// Snapshot-and-zero under s_vk_residency_guard: s_alloc_admissions_
		// window is written from r5_vk_residency_admit, which a manual
		// (operator console command) admission can call from a thread other
		// than this tick's - a plain unlocked read+reset here could lose or
		// misattribute an admission that lands between the two. Format/log
		// only after the guard is released, matching this file's own
		// "never call RendererLog while holding the guard" convention elsewhere
		// (see vkHW.cpp's r5_report_validation for the same split).
		u32 admissions_this_window = 0, completions_this_window = 0;
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			admissions_this_window = s_alloc_admissions_window;
			s_alloc_admissions_window = 0;
			completions_this_window = s_alloc_completions_window;
			s_alloc_completions_window = 0;
		}
		u32 demoted_images = 0;
		u64 demoted_bytes = 0;
		TexturesVK.DemotedStats(demoted_images, demoted_bytes);
		RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK alloc attribution: residency admissions %u (each launches one PPL chore via s_residency_tasks.run) "
		    "+ completions drained %u (each emits >=1 RendererLog call) this ~5s window | "
		    "demoted-to-host-memory images %u, %llu MB cumulative since process start "
		    "(never decremented on free - historical high-water mark, NOT current resident count/bytes) | "
		    "raw Memory.stat_calls correlation not sampled here - see counter comment for why",
		    admissions_this_window, completions_this_window,
		    demoted_images, (unsigned long long)(demoted_bytes >> 20));
	}

	// Automatic controller - throttled, independent of whether THIS frame
	// had any manual/auto completions to drain above - returning early on an
	// empty completion queue would skip the scan on every frame with nothing
	// pending, which is the common case. r__vk_residency_auto off: zero cost
	// beyond this one cvar read, since the auto-off path must incur no policy
	// scan. On: a bounded k_auto_scan_batch-texture pass at most once every
	// k_auto_tick_interval_frames frames OR k_auto_tick_interval_ms
	// milliseconds, whichever elapses first (see that constant's comment for
	// why the frame counter alone starved reclamation under load) - still a
	// "slow render-thread tick", never per-draw, never every frame.
	if (r__vk_residency_auto)
	{
		//	BOTH triggers are measured from the LAST SCAN, and both reset when
		//	one fires - that is what makes this "whichever elapses first"
		//	rather than "either". A modulo counter that kept running would let
		//	a timer-triggered scan be followed a few frames later by a second,
		//	frame-triggered one, which is an ambiguous cadence to measure an
		//	A/B against.
		static u32 s_auto_tick_frames = 0;
		//	Seeded from the first tick's own stamp, so startup cadence is
		//	governed by the frame counter exactly as before rather than by an
		//	instant time trigger against a zero baseline.
		static u32 s_auto_tick_last_ms = Device.dwTimeGlobal;
		const u32 tick_now_ms = Device.dwTimeGlobal;
		++s_auto_tick_frames;
		const bool tick_frame_due = (s_auto_tick_frames >= k_auto_tick_interval_frames);
		//	Unsigned MODULAR subtraction - both operands u32, correct across a
		//	wrap of the millisecond clock with no UB.
		const bool tick_time_due = ((tick_now_ms - s_auto_tick_last_ms) >= k_auto_tick_interval_ms);
		if (tick_frame_due || tick_time_due)
		{
			s_auto_tick_frames = 0;
			s_auto_tick_last_ms = tick_now_ms;
			r5_vk_residency_auto_scan();
		}
	}
}

void r5_vk_residency_resume()
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	s_residency_tasks_admitted = TRUE;
	s_auto_demote_credit_bytes = 0;
	s_auto_last_promote_deficit_sum = 0;
	s_auto_last_demote_backlog = 0;
	s_auto_demote_backlog_trend = 0;
	s_auto_last_promote_backlog = 0;
	s_auto_promote_backlog_trend = 0;
	s_auto_last_convergence_estimate_frames = 0;
}

void r5_vk_residency_stop_and_wait()
{
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		s_residency_tasks_admitted = FALSE;
		s_auto_demote_credit_bytes = 0;
		s_auto_last_promote_deficit_sum = 0;
		s_auto_last_demote_backlog = 0;
		s_auto_demote_backlog_trend = 0;
		s_auto_last_promote_backlog = 0;
		s_auto_promote_backlog_trend = 0;
		s_auto_last_convergence_estimate_frames = 0;
	}
	// Outside the lock: blocks on residency_tasks' own PPL worker threads,
	// never on the caller's own prior work - same contract as
	// r5_texture_tasks_stop_and_wait (vkResourceManager_Resources.cpp). By
	// the time this returns, EVERY task admitted before the flip above has
	// already run r5_vk_residency_build to completion (each worker's
	// PendingGuard only clears after r5_vk_residency_build returns) and
	// pushed exactly one completion - so draining s_completions below
	// covers every texture that was Building when admission closed.
	s_residency_tasks.wait();

	xr_vector<Completion> drained;
	{
		xrCriticalSectionGuard g(s_completion_guard);
		drained.swap(s_completions);
	}
	for (Completion& c : drained)
	{
		if (c.ok)
			TexturesVK.Release(c.candidate);
		// Cancel: no further render-thread tick runs at this teardown
		// point (level unload, device shutdown, vid_restart reset), so this
		// drain IS the only chance to resolve "Building" back to a sane
		// state - reset descriptive fields and bump generation, so status
		// stops claiming a build that will never run and a request admitted
		// after the next resume() cannot collide with this drained
		// completion's generation.
		cancel_residency(c.t._get());
	}

	//	Final controller snapshot, a DedicatedOnly record (printed under -dxdebug).
	//	AFTER the wait+drain above - a snapshot taken at admission-close
	//	would still count in-flight workers/candidate bytes; here every
	//	worker has finished and every completion is drained/cancelled, so
	//	this is the genuine final state, logged before VMA/device teardown.
	if (r__vk_residency_auto)
	{
		//	stop_and_wait runs at EVERY level unload/device reset AND at
		//	final shutdown - a session can log several snapshots with
		//	different states. The ordinal+frame tag
		//	makes each self-identifying: earlier ones are intermediate
		//	(level/reset boundaries), the log's LAST is the session-final
		//	state by construction.
		static u32 s_stop_snapshot_ordinal = 0;
		string1024 status;
		r5_vk_residency_auto_status(status, sizeof(status));
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK residency auto (stop snapshot #%u @frame %u): %s",
		    ++s_stop_snapshot_ordinal, Device.dwFrame, status);
	}
}

void r5_vk_residency_unload_begin(CTexture* t)
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	t->vk_residency = CTexture::SVkResidency();
	t->vk_residency.state = CTexture::SVkResidency::Unloading;
	++t->vk_residency_generation;
}

void r5_vk_residency_unload_end(CTexture* t)
{
	xrCriticalSectionGuard guard(s_vk_residency_guard);
	if (CTexture::SVkResidency::Unloading == t->vk_residency.state)
		t->vk_residency.state = CTexture::SVkResidency::Idle;
}

// `vk_residency auto` console status line - see vkResidency.h's own
// declaration for the contract. Safe off the render thread: every getter
// r5_vk_residency_auto_pressure reads (HWVK/RenderTargetsVK/ConstantRingVK/
// TexturesVK) is already guarded for concurrent access by its own owner,
// same as r5_vk_residency_status already is for SVkResidency.
void r5_vk_residency_auto_status(LPSTR out, size_t out_size)
{
	u32 auto_promotions, auto_demotions, last_frame, last_from, last_to;
	string_path last_texture;
	last_texture[0] = 0;
	u32 emergency_evictions, emergency_deferred_in_flight, last_emergency_frame;
	u64 last_emergency_bytes;
	string_path last_emergency_texture;
	last_emergency_texture[0] = 0;
	u32 scanned, eligible, demote_candidates, promote_candidates;
	u32 last_promote_deficit_sum;
	u32 reject_ineligible, reject_pending, reject_dwell, reject_no_fit;
	u64 credit, credit_earned, credit_spent;
	LPCSTR no_action_reason;
	u32 promotion_requests, demotion_requests, promotion_publishes, demotion_publishes;
	u32 actions_attempted, byte_cap_exhausted, convergence_estimate_frames;
	u32 last_demote_backlog, last_promote_backlog;
	s32 demote_backlog_trend, promote_backlog_trend;
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		auto_promotions = s_auto_promotions;
		auto_demotions = s_auto_demotions;
		last_frame = s_auto_last_frame;
		last_from = s_auto_last_from_skip;
		last_to = s_auto_last_to_skip;
		if (s_auto_last_texture.size())
			xr_strcpy(last_texture, s_auto_last_texture.c_str());

		emergency_evictions = s_auto_emergency_evictions;
		emergency_deferred_in_flight = s_auto_emergency_deferred_in_flight;
		last_emergency_frame = s_auto_last_emergency_frame;
		last_emergency_bytes = s_auto_last_emergency_bytes;
		if (s_auto_last_emergency_texture.size())
			xr_strcpy(last_emergency_texture, s_auto_last_emergency_texture.c_str());

		scanned = s_auto_scanned;
		eligible = s_auto_eligible;
		demote_candidates = s_auto_demote_candidates;
		promote_candidates = s_auto_promote_candidates;
		last_promote_deficit_sum = s_auto_last_promote_deficit_sum;
		reject_ineligible = s_auto_reject_ineligible;
		reject_pending = s_auto_reject_pending;
		reject_dwell = s_auto_reject_dwell;
		reject_no_fit = s_auto_reject_no_fit;
		no_action_reason = s_auto_last_no_action_reason;
		credit = s_auto_demote_credit_bytes;
		credit_earned = s_auto_credit_earned_bytes;
		credit_spent = s_auto_credit_spent_bytes;
		// requests/publishes are the manual+auto AGGREGATE (see
		// VK_ResidencyTelemetry's own field comments) - the SAME counters
		// r5_vk_residency_admit/r5_vk_residency_tick already bump for every
		// call, manual or auto; surfaced here so "does every admitted
		// request eventually publish" is directly readable without cross-
		// referencing a second telemetry call.
		promotion_requests = s_promotion_requests;
		demotion_requests = s_demotion_requests;
		promotion_publishes = s_promotion_publishes;
		demotion_publishes = s_demotion_publishes;
		actions_attempted = s_auto_actions_attempted;
		byte_cap_exhausted = s_auto_byte_cap_exhausted;
		convergence_estimate_frames = s_auto_last_convergence_estimate_frames;
		last_demote_backlog = s_auto_last_demote_backlog;
		demote_backlog_trend = s_auto_demote_backlog_trend;
		last_promote_backlog = s_auto_last_promote_backlog;
		promote_backlog_trend = s_auto_promote_backlog_trend;
	}

	const AutoPressureSnapshot pressure = r5_vk_residency_auto_pressure();
	string512 pressure_part;
	if (!pressure.available)
		xr_strcpy(pressure_part, "n/a (allocator not ready)");
	else
		xr_sprintf(pressure_part, sizeof(pressure_part),
		    "usage=%uMB | raw budget=%uMB raw-free=%uMB raw-headroom=%uMB after reserve=%uMB "
		    "(swapchain=%u%s staging-growth=%u safety=%u; rt=%u excluded - already in usage) | "
		    "physical ceiling=%uMB live-budget default=%uMB -> effective target=%uMB%s target-headroom=%uMB | "
		    "fit-hint=%uMB VMA-slack=%uMB%s",
		    u32(pressure.usage_bytes >> 20), u32(pressure.raw_budget_bytes >> 20),
		    u32(pressure.raw_free_bytes >> 20), u32(pressure.raw_headroom_bytes >> 20),
		    u32(pressure.reserve_bytes >> 20), u32(pressure.swapchain_reserve >> 20),
		    pressure.swapchain_known ? "" : "(n/a)", u32(pressure.staging_growth_reserve >> 20),
		    u32(pressure.safety_margin >> 20), u32(pressure.rt_reserve >> 20),
		    u32(pressure.physical_target_bytes >> 20),
		    u32((pressure.raw_budget_bytes > pressure.reserve_bytes ?
		         pressure.raw_budget_bytes - pressure.reserve_bytes : 0) >> 20),
		    u32(pressure.target_bytes >> 20),
		    pressure.target_clipped ? " [live-budget-bound]" : " [ceiling-bound]",
		    u32(pressure.target_headroom_bytes >> 20), u32(pressure.candidate_fit_hint_bytes >> 20),
		    u32(pressure.internal_slack_bytes >> 20),
		    pressure.swapchain_known ? "" : " [swapchain reserve n/a]");

	string512 transition_part;
	if (last_texture[0])
		xr_sprintf(transition_part, sizeof(transition_part), "last='%s' skip %u->%u @frame %u",
		    last_texture, last_from, last_to, last_frame);
	else
		xr_strcpy(transition_part, "last=none");

	string512 emergency_part;
	if (last_emergency_texture[0])
		xr_sprintf(emergency_part, sizeof(emergency_part), "last_emergency='%s' %uMB @frame %u",
		    last_emergency_texture, u32(last_emergency_bytes >> 20), last_emergency_frame);
	else
		xr_strcpy(emergency_part, "last_emergency=none");

	// Bounded-loop + backlog part - see each field's own comment
	// (VK_ResidencyTelemetry, vkResidency.h) for what it does and does not
	// claim. requests vs publishes lets "every admitted transition
	// eventually resolves" be checked directly (a persistent gap between
	// them means completions are not draining, not that requests are being
	// silently dropped - r5_vk_residency_build always pushes exactly one
	// completion per admission, success or fail).
	string512 loop_part;
	xr_sprintf(loop_part, sizeof(loop_part),
	    "requests: promote=%u demote=%u | publishes: promote=%u demote=%u | "
	    "loop: attempted=%u byte-cap-hit=%u | "
	    "backlog: demote=%u (trend %+d) promote=%u mip%s (trend %+d) converge-est=%uf",
	    promotion_requests, demotion_requests, promotion_publishes, demotion_publishes,
	    actions_attempted, byte_cap_exhausted,
	    last_demote_backlog, demote_backlog_trend,
	    last_promote_backlog, last_promote_backlog == 1 ? "" : "s", promote_backlog_trend,
	    convergence_estimate_frames);

	// Scope labels: "pending" is the
	// in-flight worker count (VK_ResidencyTelemetry::pending_worker_textures'
	// own scope, not a total tracked/resident-texture count), "scan" is
	// this pass' cursor-resumed batch coverage, never a whole-corpus census.
	xr_sprintf(out, out_size,
	    "auto=%s | %s | actions: promote=%u demote=%u emergency-raw-only=%u emergency-deferred-in-flight=%u | "
	    "demote-credit=%uMB (earned=%uMB spent=%uMB cap=%uMB) | %s | %s | %s | "
	    "scan: examined=%u eligible=%u demote-cand=%u recover-cand=%u deficit=%u mip%s | "
	    "reject: ineligible=%u pending=%u dwell=%u no-fit=%u | no-action='%s'",
	    r__vk_residency_auto ? "on" : "off", pressure_part, auto_promotions, auto_demotions, emergency_evictions,
	    emergency_deferred_in_flight,
	    u32(credit >> 20), u32(credit_earned >> 20), u32(credit_spent >> 20), u32(k_auto_credit_cap_bytes >> 20),
	    transition_part, emergency_part, loop_part,
	    scanned, eligible, demote_candidates, promote_candidates, last_promote_deficit_sum,
	    last_promote_deficit_sum == 1 ? "" : "s",
	    reject_ineligible, reject_pending, reject_dwell, reject_no_fit,
	    no_action_reason ? no_action_reason : "n/a");
}
