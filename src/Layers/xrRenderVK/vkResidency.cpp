// vkResidency.cpp : manual residency requests plus the automatic demand-aware residency controller
// layered on them. The shared pipeline contract is in vkResidency.h; the sections below cover what is
// unique to each half.
//
// Locking: s_vk_residency_guard is the one lock for all shared state in this file: every field of
// CTexture::vk_residency (including vk_residency_generation; see SH_Texture.h's SVkResidency comment for
// why a plain u32 under this lock is correct where a lock-free atomic alone is not), whether
// residency_tasks is admitting new work, and the per-texture in-flight-worker count CTexture::Unload's
// wait spins on. One lock rather than the admission-vs-state split of textures_load_tasks
// (vkResourceManager_Resources.cpp) is deliberate: the admission decision (generation bump + Building
// state + in-flight-count increment + task enqueue), CTexture::Unload's cancellation (Unloading state +
// generation bump) and its wait (task_pending check) must be atomic with each other. A two-lock design
// leaves a window between "this request committed to a worker" (state == Building) and "that worker is
// visible to Unload's wait" that it cannot close without another handshake. Held for each decision in
// full, it makes "a worker touches pSurface" and "Unload tears pSurface down" strictly ordered. The
// automatic controller's file-local bookkeeping (scan cursor, auto action counters, last-auto-action
// snapshot for the console status line) is touched only from the render thread's tick plus the
// console's status read, and rides the same lock.
//
// task_group::run() only schedules a lambda, so holding this lock across the enqueue (admission and the
// tick's publish/discard both do) costs nothing blocking, as with s_texture_task_guard around
// r5_texture_task_admit_load's textures_load_tasks.run().
//
// Automatic controller overview (detail sits beside each piece below): r5_vk_residency_tick, called
// once per frame from CRenderDeviceRenderR5::Begin to drain manual completions, also drives a throttled
// scan/rank/admit pass every k_auto_tick_interval_frames: never per-draw, never a full census in one
// call (a bounded, cursor-resumed batch, like CResourceManager::EvictStalledTextures). Each pass:
// (a) snapshots a bounded batch of strong texture refs with creationGuard released before any policy
//     read (CResourceManager::SnapshotTextures);
// (b) computes one pressure/headroom snapshot for the pass (r5_vk_residency_auto_pressure) from
//     VmaBudget plus a measured reserve;
// (c) computes each eligible texture's wanted_skip from its render-thread demand fields
//     (CTexture::vk_demand_*, SH_Texture.h) or a conservative recency fallback;
// (d) ranks demotion/promotion candidates and admits a bounded batch of transitions
//     (k_auto_actions_per_scan actions or k_auto_scan_byte_budget_bytes requested/credited bytes,
//     whichever binds first; see the "Bounded per-scan admission loop" comment in
//     r5_vk_residency_auto_scan) through the same r5_vk_residency_admit core the manual command uses:
//     never a second worker pipeline, never a string lookup.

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
#include "vkGpuProfiler.h" // emergency-eviction counter
#include "../xrRender/ResourceManager.h" // CResourceManager::SnapshotTextures
#include "../xrRender/dxRenderDeviceRender.h" // DEV

// Bounded printf-append: formats into buf[len..cap) and advances `len` by what was stored. xr_sprintf
// returns -1 on truncation, so the `len += xr_sprintf(...)` idiom turns an overlong line into a negative
// offset (a write before the buffer on the next call). Here a truncated or failed format leaves `len`
// at the NUL, the buffer terminated, and later appends no-ops.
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

// A HUD model's texture (CTexture::m_vk_eager) is exempt from automatic demotion and cold eviction
// only. Its shaders (BaS reticles) read a fixed mip-0 window, so a demotion shifts the image instead
// of blurring it, and a cold eviction leaves the reticle on the fallback view. It stays a promotion
// candidate: a texture first loaded for a world model under VRAM pressure keeps its skipped mips
// until the HUD load flags it, and only promotion can bring them back. The manual vk_residency
// command and the status query reach it like any other texture.
static bool r5_residency_hud_exempt(const CTexture* t)
{
	return t->m_vk_eager.load(std::memory_order_relaxed);
}

void fix_texture_name(LPSTR fn); // vkSH_Texture.cpp; forward-declared as in vkResourceManager_Resources.cpp

namespace
{
	xrCriticalSection s_vk_residency_guard;

	BOOL s_residency_tasks_admitted = TRUE;
	xr_task_group s_residency_tasks;
	// Textures with one or more residency builds admitted and not yet finished, keyed to an in-flight
	// count rather than a bool: a newer request's generation cancels an older build's eventual publish
	// (see the freshness check in r5_vk_residency_tick) but does not stop it running, so two workers can
	// be in flight for the same texture, and a bool map would have the second worker's PendingGuard erase
	// the entry while the first is still reading t->surface_get_raw(). Incremented in the same critical
	// section that admits the task (r5_vk_residency_request), decremented (erased at 0) by the worker's
	// PendingGuard on every exit, never by the render-thread tick (see r5_vk_residency_task_pending in
	// vkResidency.h).
	xr_unordered_map<CTexture*, u32> s_residency_pending;
	u32 s_residency_worker_count = 0;
	u64 s_residency_worker_bytes = 0;
	u32 s_promotion_requests = 0, s_demotion_requests = 0;
	u32 s_promotion_publishes = 0, s_demotion_publishes = 0;
	// An auto promotion is sized straight to the texture's wanted skip (see the promote-pool push in
	// r5_vk_residency_auto_scan), so it normally publishes once; a manual vk_residency command may name
	// any intermediate skip. Separate from s_promotion_publishes: "how many promote steps happened" and
	// "how many publishes landed at the current live wanted skip" are different questions. An event count,
	// not a per-texture census: a texture that reaches wanted, drops under fresh pressure and reaches it
	// again counts twice. Compared against t->vk_residency.wanted_skip at the instant the publish applies
	// c.to_skip to resident_skip, under the same s_vk_residency_guard span (see the completion-drain
	// loop).
	u32 s_promotion_reached_wanted = 0;
	u32 s_promotion_failures = 0, s_demotion_failures = 0;
	u32 s_stale_discards = 0;
	// Load-time admission telemetry (contract: r5_vk_residency_note_normal_load). Monotonic session totals
	// under s_vk_residency_guard: how many textures the load path degraded below their own content skip
	// because of raw heap pressure, versus how many the controller promoted back (s_promotion_publishes
	// answers the second half).
	u32 s_load_admission_total = 0;
	u32 s_load_admission_degraded = 0;
	u32 s_load_admission_degraded_mips = 0;

	// --- Automatic controller state -------------------------------------
	// All bookkeeping here is touched only from the render thread's tick or read by the console's
	// `vk_residency auto` status line; both go through s_vk_residency_guard (file header: one lock).
	//
	// Every constant below is fixed, not a cvar. The shared r__vk_streaming_budget ceiling belongs to
	// both this controller and the load-time gate, so it is not duplicated in this policy.

	// Tick cadence: the scan/rank/admit pass runs on whichever comes first, every Kth
	// r5_vk_residency_tick() call or once the wall-clock interval has elapsed; never per-draw. A frame
	// counter alone is not enough: when frame time collapses under memory pressure the reclamation rate
	// collapses with it, exactly when it is needed most. 250 ms is the 60 fps equivalent of 15 frames, so
	// the steady-state cadence is unchanged and only sub-60 fps behaviour differs.
	constexpr u32 k_auto_tick_interval_frames = 15;
	constexpr u32 k_auto_tick_interval_ms = 250;
	// Bounded per-tick enumeration batch, a cursor-resumed walk like ps_r__tex_evict_batch_size's
	// (ResourceManager.cpp EvictStalledTextures), so a texture set of any size is covered across many
	// ticks. Sized for a revisit period, not per-tick cost: the cursor must return to a texture often
	// enough that the demand windows below still mean something. revisit = (textures / batch) * interval
	// frames; a batch small enough to push that past the demand windows would stop the controller ever
	// seeing a texture as "in demand" (see k_auto_demand_window_frames). Per-frame cost is batch/interval
	// textures, each a few field reads plus one Shape() map lookup; the byte estimators run only for
	// ranked candidates.
	constexpr u32 k_auto_scan_batch = 512;
	// Dwell: minimum frames between two auto-initiated transitions on the same texture, either direction.
	// A manual vk_residency command is never subject to it.
	constexpr u32 k_auto_dwell_frames = 180; // ~3s @ 60 fps
	// Demand window: a texture is "in demand" when r5_vk_demand_touch_pass (r5_vk_demand.cpp) stamped
	// vk_demand_frame within this many frames. The stamp is self-clearing per frame (the pass overwrites
	// frame/pixels/flags wholesale on a texture's first touch in a new frame), so vk_demand_frame is
	// exactly "the last frame this texture was drawn", never an accumulated maximum. It must be read
	// against the cursor revisit period above, not a single frame: the scan looks at a given texture only
	// every few hundred frames, so a window of a couple of frames would pass only if the cursor landed
	// on a texture in the same frames it was drawn, making fresh demand (and with it retention priority,
	// the projected-pixel wanted-skip formula and every promotion requiring proven visibility)
	// effectively unreachable. The window is narrower than the revisit period (a continuously drawn
	// texture always qualifies at visit time) and wide enough to survive a few seconds of occlusion
	// behind a wall.
	constexpr u32 k_auto_demand_window_frames = 300; // ~5s @ 60 fps
	// "Bound recently, but with no projected-size record" window: dwLastUsedFrame (MarkUsedThisFrame,
	// vkSH_Texture.h) within this many frames keeps a texture at its content-requested floor instead of
	// guessing a demotion from zero signal. Wider than the demand window: it is the weaker, coarser
	// signal (a bind with no size attached), so it gets the benefit of the doubt for longer.
	constexpr u32 k_auto_recent_frames = 600; // ~10s @ 60 fps
	// Smallest longest-edge the controller will demote a texture to on its own (a content/operator
	// requested_skip may still force lower). Neither demand signal is a size bound: the projected pixel
	// size is the bounding sphere's screen diameter and knows nothing about UV repeat, and "no signal" is
	// just absence of a bind. A tiled terrain/wall texture covering a few projected pixels but repeated
	// across a large surface would otherwise collapse to its 1x1 tail mip. 256 keeps the saving almost
	// whole (a 256 mip chain is ~1/256 of a 4096 one) while bounding that blur; textures at or under 256
	// are never demoted.
	constexpr u32 k_auto_min_resident_dim = 256;
	// Staleness bar of the emergency cold-eviction candidate filter, well above k_auto_recent_frames: a
	// texture qualifies only once it has sat outside both the "recently used" window and a full dwell
	// period, so a texture the controller just finished demoting/promoting is never immediately re-picked
	// as an emergency target (the anti-oscillation margin dwell gives ordinary auto transitions).
	constexpr u32 k_auto_emergency_stale_frames = k_auto_recent_frames + k_auto_dwell_frames; // ~13s @ 60 fps
	// Hysteresis band, in bytes, on both headroom terms (raw and target; see AutoPressureSnapshot): a
	// headroom of exactly 0 opens demotion, and a growth promotion needs both headrooms back above this
	// margin. A fixed byte value keeps the band's meaning identical across GPUs of very different budget.
	constexpr u64 k_auto_hysteresis_bytes = 64ull << 20; // 64 MiB
	// The reserve components (RT/swapchain/staging-growth/safety-margin) live on
	// VK_HW::DeviceLocalStreamingBudget (vkHW.cpp): the same reserve is baked into the effective
	// streaming target, so it is computed there once and AutoPressureSnapshot reads the breakdown back.
	//
	// Bounded per-scan action budget: admitting one winner per tick would serialize recovery of a large
	// under-resident backlog at the tick cadence and the backlog would never converge. Both bounds below
	// are independent of the standing pool (k_auto_candidate_pool_count/_bytes): the pool bounds
	// outstanding work across ticks, these bound the rate one scan may admit on top of it. They must rise
	// together: raising only the action count while the pool stays shallow lets the pool's
	// `pool_room_for` check close every lane after the first handful of picks. Ranking stays
	// authoritative: the loop takes the current best remaining candidate in each lane and stops the
	// instant one does not fit/fund; it never skips down to a cheaper, lower-ranked one.
	constexpr u32 k_auto_actions_per_scan = 64;
	constexpr u64 k_auto_scan_byte_budget_bytes = 128ull << 20; // 128 MiB requested (promote) + credited (demote-saved) per scan
	// The controller's own standing in-flight footprint cap, independent of pressure headroom
	// (raw_free_bytes / raw_headroom_bytes already answer driver allocation safety): bounds how deep
	// admitted-but-not-yet-published auto candidates may pile up if publication lags admission. The
	// per-scan action/byte budget bounds admit rate; this bounds standing depth. A demote candidate is
	// typically a single mip step, a few hundred KB to a few MB, so dozens can be in flight inside the
	// byte figure. Checked against worker_bytes plus undrained completion bytes, which already count in
	// real VmaBudget::usage once the worker allocates; it is a scope bound on the controller, never a
	// second subtraction from pressure headroom (that would double-count).
	constexpr u64 k_auto_candidate_pool_bytes = 256ull << 20; // 256 MiB
	constexpr u32 k_auto_candidate_pool_count = 64;
	// Demote credit, in bytes: the exact steady-state saving of an auto demotion that has published (not
	// merely been admitted) and has not yet been re-spent on a recovery promotion.
	//
	// It makes recovery eligible while usage sits above the streaming target: credit redistributes the
	// eventual resident set from cold textures to demanded ones rather than treating the target as an
	// order-dependent load gate. It does not claim VmaBudget::usage fell at that instant (the old image
	// can stay in the timeline-retired list for a few frames), so every credit-funded promotion must
	// still fit the current raw VMA free+slack snapshot.
	//
	// Capped, so a long demote streak (a level unload) cannot bank enough to pay for one large overshoot
	// afterwards. Cleared whenever usage is back under target (ordinary headroom promotion governs
	// then) and at every resume/stop_and_wait bracket.
	//
	// Credit is sized in bytes rather than counting turns: a promotion-per-demotion turn flag would be
	// blind to size (a 4 MB recovery costing the same turn as a 200 MB one) and would stop recovering
	// once demotions ran out, the state a settled scene reaches.
	constexpr u64 k_auto_credit_cap_bytes = 256ull << 20; // 256 MiB

	u32 s_auto_promotions = 0, s_auto_demotions = 0;
	// Last auto-initiated transition, for the `vk_residency auto` status line only. VK_ResidencyTelemetry
	// (vkResidency.h) stays a manual+auto aggregate: both callers share s_promotion_requests etc.
	shared_str s_auto_last_texture;
	u32 s_auto_last_from_skip = 0, s_auto_last_to_skip = 0, s_auto_last_frame = 0;
	// Live demote credit (contract at k_auto_credit_cap_bytes).
	u64 s_auto_demote_credit_bytes = 0;
	// Monotonic totals for the status line: credit earned and spent all session, so "recovery is starved"
	// and "recovery is funded but nothing wants it" read as different states.
	u64 s_auto_credit_earned_bytes = 0, s_auto_credit_spent_bytes = 0;

	// --- Automatic controller scan/rank/emergency telemetry: monotonic totals (see the field comments of
	// VK_ResidencyTelemetry in vkResidency.h). Touched only from r5_vk_residency_auto_scan (render
	// thread), read under the same lock by r5_vk_residency_telemetry.
	u32 s_auto_scanned = 0, s_auto_eligible = 0;
	u32 s_auto_demote_candidates = 0, s_auto_promote_candidates = 0;
	// Latest bounded-batch shortfall: sum of (resident_skip - wanted_skip) over the under-resident
	// textures that scan examined. It separates "no texture currently needs recovery" (0) from "recovery
	// demand exists but the regime/funding prevented it" (>0) without claiming a whole-corpus census.
	u32 s_auto_last_promote_deficit_sum = 0;
	// Bounded-loop telemetry. Attempted counts every candidate the loop evaluated for admission this
	// session, success or not; "published" is s_auto_promotions + s_auto_demotions, already tracked
	// above. Byte-cap-exhausted counts scans that stopped because k_auto_scan_byte_budget_bytes was
	// reached, as opposed to a lane running out of ranked candidates or hitting no-fit/no-credit.
	u32 s_auto_actions_attempted = 0;
	u32 s_auto_byte_cap_exhausted = 0;
	// Latest scan's convergence estimate: at this scan's admit rate (promotions admitted this pass), how
	// many more frames until the promote deficit this same batch observed would clear. 0 means no backlog
	// (s_auto_last_promote_deficit_sum == 0) or a backlog with no promotions admitted this scan to
	// measure a rate from; never a rate fabricated from zero actions. A per-scan reading, not a smoothed
	// whole-run rate: the batch is a bounded cursor window, not a census.
	u32 s_auto_last_convergence_estimate_frames = 0;
	// Backlog and trend, one pair per pool. Each backlog is a bounded-batch sample (this cursor-resumed
	// scan's own candidates only, see k_auto_scan_batch) compared with the same sample from the previous
	// scan; it is not a corpus census and does not claim the cursor revisits the identical texture set
	// tick to tick. Trend is signed: negative means this pass' backlog fell (draining), positive means it
	// grew.
	u32 s_auto_last_demote_backlog = 0;   // this scan's demote candidates left unadmitted when the loop stopped
	s32 s_auto_demote_backlog_trend = 0;
	u32 s_auto_last_promote_backlog = 0;  // this scan's promote deficit (mips) left unresolved when the loop stopped
	s32 s_auto_promote_backlog_trend = 0;
	u32 s_auto_reject_ineligible = 0, s_auto_reject_pending = 0, s_auto_reject_dwell = 0, s_auto_reject_no_fit = 0;
	// --- Promote-gate attribution (reported by log_promote_gate_attribution). Session-cumulative, read
	// under s_vk_residency_guard like every s_auto_* counter. Mutually exclusive per scan:
	//   - s_auto_gate_no_demand: no texture was under-resident (promote_deficit_sum == 0).
	//   - s_auto_gate_raw_critical_suppressed: a real deficit existed (promote_deficit_sum > 0) but
	//     raw_critical was true for this scan's pressure snapshot (read once at scan start), so the
	//     promote pool was never populated (see the promote-pool push in auto_scan_regime_lane).
	//   - s_auto_gate_can_grow_hysteresis: the dead-band hold (0 < headroom < k_auto_hysteresis_bytes on
	//     either term), a whole-batch hold before any texture is scanned.
	//   - s_auto_gate_credit_underfunded: over_target promote attempts that fit the raw/pool caps but
	//     exceeded remaining_credit ("needs more published demote credit"), as opposed to any other
	//     no-fit reason folded into s_auto_reject_no_fit.
	//
	// s_auto_gate_scans_total is the denominator for the three scan-level buckets: incremented once per
	// scan at either classification branch (dead_band, or the no_demand/raw_critical_suppressed check),
	// monotonic and never reset, unlike s_census_ticks/s_census_raw_critical_ticks, which flush_census
	// zeroes every sweep boundary and which therefore cannot anchor a delta across the 5 s log window.
	// A window's (delta no_demand + delta raw_critical_suppressed + delta hysteresis) versus delta
	// scans_total reconstructs the per-scan mix for scans the throttle skipped logging.
	u32 s_auto_gate_scans_total = 0;
	u32 s_auto_gate_no_demand = 0;
	u32 s_auto_gate_raw_critical_suppressed = 0;
	u32 s_auto_gate_can_grow_hysteresis = 0;
	u32 s_auto_gate_credit_underfunded = 0;
	// Demote-direction regime suppression, session-cumulative; mirrors the promote-gate buckets for the
	// other lane. The demote_pool push (`if (must_demote)`, at the over-resident branch) is gated on the
	// same whole-scan regime boolean as the promote hysteresis hold, so an over-resident, otherwise
	// eligible texture is invisible to the demote candidates whenever must_demote is false (dead_band or
	// can_grow), with no reject_* counter firing: dwell/no-fit/ineligible/pending are per-candidate tests
	// inside or after ranking, and a texture suppressed here never reaches ranking. This is that count
	// (reported by log_demote_gate_attribution); s_census_hist[0] is the regime-independent population it
	// is drawn from.
	u32 s_auto_demote_regime_suppressed = 0;
	// Sub-breakdown of s_auto_reject_ineligible (by far the largest reject bucket) naming which
	// eligibility test fired, one counter per `++reject_ineligible;` site in the scan loop, in source
	// order: user texture or stale ref; video/media texture (Theora/AVI/seq/gif, never
	// residency-managed); not yet loaded or still loading; VkImage/Shape() lookup failed (no resident
	// surface to act on); multi-layer or 3D (outside the 2D-mip-chain model); no mip chain to skip
	// (original_mips <= 1).
	u32 s_auto_reject_ineligible_user = 0;
	u32 s_auto_reject_ineligible_media = 0;
	u32 s_auto_reject_ineligible_not_loaded = 0;
	u32 s_auto_reject_ineligible_no_shape = 0;
	u32 s_auto_reject_ineligible_multi_layer = 0;
	u32 s_auto_reject_ineligible_no_mips = 0;
	u32 s_auto_emergency_evictions = 0;
	// A raw-critical tick where a qualifying emergency candidate existed but the fourth eviction-gate
	// condition (no residency worker/completion in flight; see the emergency block in
	// r5_vk_residency_auto_scan) held it back. Observational, monotonic like auto_emergency_evictions:
	// it separates "raw-critical pressure with recovery underway, evicting would race it" from "raw-critical
	// pressure with nothing left to try".
	u32 s_auto_emergency_deferred_in_flight = 0;
	// Last no-transition-picked reason and last emergency eviction, for the `vk_residency auto` status
	// line only: string literals only, the same async-boundary safety as Completion::fail_reason.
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
		// Demotion bytes that become spendable credit only after this candidate publishes and retires its
		// old image. Banking at admission would be wrong: the old image and the candidate coexist until
		// publish, so a recovery admitted in that window could spend memory not yet freed.
		u64 published_demote_credit_bytes = 0;
		// Credit this promotion's admission debited from s_auto_demote_credit_bytes. Handed back if the
		// build fails or is discarded: nothing was recovered, so the credit is still owed.
		u64 spent_credit_bytes = 0;
		BOOL ok = FALSE;
		LPCSTR fail_reason = nullptr; // string literal only - safe across the async boundary
	};

	xrCriticalSection s_completion_guard;
	xr_vector<Completion> s_completions;

	// --- Allocator-call attribution (-dxdebug/-vkdebug, wall-clock throttled) ------
	// Two counters, both scoped to what this file can measure:
	//   - s_alloc_admissions_window: how many times s_residency_tasks.run() (r5_vk_residency_admit)
	//     launched a PPL chore this window. MSVC's task_group::run<F> allocates the chore with plain
	//     `new` (concrt.h _InternalAlloc) and task_handle<F> (ppl.h) declares no operator new override,
	//     so it resolves to the process-wide overridden global operator new (xrMemory.h): a real heap
	//     allocation per admission. Manual and auto admissions are not distinguished.
	//   - s_alloc_completions_window: how many Completion entries r5_vk_residency_tick drained this
	//     window (publish, discard and failure all count). Each causes at least one RendererLog call;
	//     whether a call allocates depends on LogRecord::Message (xrCore/log.h, an xr_string that
	//     allocates unless the body fits its small-string buffer) and on -dxdebug/-vkdebug for
	//     DedicatedOnly records, so this is a call count, not a proven allocation count.
	// Neither counter substitutes for the rs_stats "Memory:" line (xrEngine/Stats.cpp, a peak-hold+EMA of
	// the process-wide Memory.stat_calls). That counter is a plain (non-atomic) u32 written from every
	// thread that allocates, so correlating with it would first need it made atomic (xrCore/xrMemory.h).
	// Both counters here are collected under s_vk_residency_guard/s_completion_guard and are race-free.
	u32 s_alloc_admissions_window = 0;   // s_residency_tasks.run() launches this window
	u32 s_alloc_completions_window = 0;  // r5_vk_residency_tick drain events this window
	u32 s_last_alloc_attrib_log_ms = 0;

	void push_completion(Completion&& c)
	{
		xrCriticalSectionGuard g(s_completion_guard);
		s_completions.push_back(std::move(c));
	}

	// Recomputes original_mips (lazy, cached once known: a fixed fact about the asset on disk) and
	// resident_skip (every call; one Shape() lookup the caller already did) for `t`. Caller holds
	// s_vk_residency_guard.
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

	// Worker body, run on residency_tasks. Never touches t->pSurface or t->vk_residency directly: it
	// reads only cName-derived state captured at admission (debug_name) and t->surface_get_raw() (a raw
	// handle read; CTexture::Unload's r5_vk_residency_task_pending wait keeps it safe against Unload's
	// pSurface mutations, as r5_texture_task_pending does for Load()'s worker). Produces exactly one
	// completion, even on failure, so stop_and_wait's drain accounts for every admitted texture.
	void r5_vk_residency_build(CTexture* t, u32 generation, u32 from_skip, u32 to_skip,
	                           const shared_str& debug_name, u64 published_demote_credit_bytes,
	                           u64 spent_credit_bytes, u64& worker_bytes)
	{
		PROF_EVENT("VK::ResidencyBuildMips", PROF_CAT(Streaming));
		Completion c;
		c.t = ref_texture(t);
		c.generation = generation;
		c.from_skip = from_skip;
		c.to_skip = to_skip;
		c.published_demote_credit_bytes = published_demote_credit_bytes;
		c.spent_credit_bytes = spent_credit_bytes;

		if (to_skip > from_skip)
		{
			// Demotion: GPU-to-GPU copy of the surviving mips out of whatever the texture is resident at
			// now. DemoteMips pins whatever handle is live at copy time, or fails cleanly if gone, so
			// this is safe even if pSurface changed since admission.
			VkImage old_surface = (VkImage)t->surface_get_raw();
			c.candidate = TexturesVK.DemoteMips(old_surface, to_skip - from_skip, *debug_name);
			c.fail_reason = "GPU demote copy failed";
		}
		else
		{
			// Promotion: the surviving image has fewer mips than requested, so the higher-resolution
			// levels come from disk: reopen the original DDS at the explicit skip, bypassing
			// HeapPressureSkip.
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
			// DemoteMips reports no byte count; the registry's size for the surviving image is the
			// footprint the publish step records.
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

	// Shared pointer-based admission core: the atomic generation-bump/Building/enqueue span described in
	// the file header, used by the operator's r5_vk_residency_request (string lookup, then this) and the
	// controller's scan/rank/admit pass (holds a strong ref, no name lookup). `is_manual` selects which
	// half of SVkResidency the caller may move: only an operator command sets requested_skip (the
	// content/pressure floor, see SH_Texture.h); the controller moves wanted_skip/pending_skip/state
	// toward or away from that floor and stamps auto_last_transition_frame for its dwell timer.
	// `wanted_to_record` is written to SVkResidency::wanted_skip: the operator's own `skip` for a manual
	// call (wanted mirrors requested), or the controller's full computed ideal (equal to `skip` for its
	// demote and promote transitions, which both go straight to the ideal in one build; pending_skip is
	// the in-flight transition's target). `is_manual` also routes rejection reasons: Msg (console-visible)
	// for the operator, RendererLog DedicatedOnly for the controller, which has no human waiting on a
	// reply.
	EAdmitResult r5_vk_residency_admit(CTexture* t, LPCSTR name, u32 skip, u32 wanted_to_record,
	                                   BOOL is_manual, u64 published_demote_credit_bytes = 0,
	                                   u64 spent_credit_bytes = 0, u32* out_generation = nullptr)
	{
		if (t->flags.bUser)
		{
			if (is_manual) Msg("! vk_residency: '%s' is a $user$ texture - not eligible", name);
			return EAdmitResult::Rejected;
		}
		//	bNoEvict owners (sky env copy, colour-map LUTs) copy the surface rather than apply it, so
		//	dwLastUsedFrame/demand never move and the texture always looks cold; neither a demotion nor the
		//	emergency Unload may touch it, as for the shared age evictor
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

		// Read-only snapshot range checks below. The final commit guard also validates generation, load
		// state and surface identity before admitting work.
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
			s_residency_tasks.run([keep, generation, current_skip, skip, debug_name, published_demote_credit_bytes,
			                       spent_credit_bytes]()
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
				                       published_demote_credit_bytes, spent_credit_bytes, pending_guard.bytes);
			});
			++s_alloc_admissions_window; // still under s_vk_residency_guard - see counter's own comment
		}

		if (is_manual)
			Msg("- vk_residency: '%s' skip %u -> %u requested (gen %u)", name, current_skip, skip, generation);
		// Auto-path admission logs nothing here: r5_vk_residency_auto_scan folds each admission into its
		// admission-event window (out_generation lets the bounded sample carry the generation number; see
		// the window's declaration). Manual admissions keep the Msg line above: they are operator-paced,
		// never a per-frame automatic source.
		if (out_generation)
			*out_generation = generation;
		return EAdmitResult::Admitted;
	}

	// --- Automatic controller: pressure/headroom -----------------------

	// One pressure/headroom snapshot per auto-tick pass, never per texture. Two independent signals,
	// never conflated:
	//   RAW    - the driver's live VmaBudget. Exhausting it means the next vmaCreateImage fails, so this
	//            is the emergency-OOM signal and the only one allowed to authorise a full cold eviction.
	//            It oscillates by hundreds of MB at constant usage, so no policy target may derive from it.
	//   TARGET - the effective streaming target (VK_HW::DeviceLocalStreamingBudget): live raw budget
	//            minus reserve by default, bounded above by r__vk_streaming_budget of the physical heap
	//            size as a fixed ceiling. Soft: see the soft-target invariant in
	//            r5_vk_residency_auto_scan for what happens when non-demotable allocations alone exceed it.
	//
	// usage/budget come straight from VmaBudget (authoritative); every reserve term is an exact registry
	// read or a labelled conservative estimate and is never summed into usage. The reserve is computed
	// once, on VK_HW::DeviceLocalStreamingBudget (vkHW.cpp), because it is the same reserve baked into
	// the effective target; this snapshot reads the breakdown back instead of re-deriving it.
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
		// target == 0 is not "unavailable": it is legitimate once live budget - reserve bottoms out (the
		// reserve terms alone consume the raw budget). must_demote/raw_critical must still see usage at
		// or above a real, if zero, target rather than have the controller disable itself exactly when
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
		// target = min(live budget - reserve, physical ceiling), so target < physical_target names "the
		// live-budget-derived default is the binding term" without re-deriving it.
		snap.target_clipped = target < physical_target;
		snap.raw_free_bytes = (usage < raw_budget) ? (raw_budget - usage) : 0;
		snap.internal_slack_bytes = internal_slack;
		// Candidate fit is a raw VMA feasibility hint only ("can this replacement image be allocated at
		// all"). The target must not hide usable slack from a demotion build, and this is never policy
		// relief.
		snap.candidate_fit_hint_bytes =
			(u64(-1) - snap.raw_free_bytes < internal_slack) ? u64(-1) : (snap.raw_free_bytes + internal_slack);
		// The reserve covers the swapchain footprint (not VMA-tracked) and a fixed safety margin; staging
		// growth is host memory and excluded. It is applied to the raw signal too, so this controller and
		// the load-time gate (VK_HW::HeapPressureSkip) agree on the reserve. Render-target bytes are not
		// part of it: they are already inside usage_bytes/raw_free_bytes (RTs are vmaCreateImage'd through
		// the same allocator), and folding them into the reserve would double-subtract them (see
		// rt_reserve and VK_StreamingReserve in vkHW.h).
		snap.raw_headroom_bytes =
			(snap.raw_free_bytes > snap.reserve_bytes) ? (snap.raw_free_bytes - snap.reserve_bytes) : 0;
		snap.target_headroom_bytes = (usage < target) ? (target - usage) : 0;
		snap.available = TRUE;
		return snap;
	}

	// --- Automatic controller: wanted-skip and ranking ------------------

	// Retention priority for ranking only: category flags affect retention priority, never the
	// wanted-skip visual formula. Higher promotes first / demotes last.
	u32 r5_vk_demand_priority(u32 flags)
	{
		if (flags & vkDemandHUD) return 3;
		if (flags & (vkDemandSkeleton | vkDemandEmissive)) return 2;
		if (flags & vkDemandLandscape) return 1;
		return 0;
	}

	// Demand freshness, one definition shared by the wanted-skip formula and the ranking pass so a
	// window change cannot leave them disagreeing. TRUE when r5_vk_demand_touch_pass (r5_vk_demand.cpp)
	// recorded a projected size for this texture within k_auto_demand_window_frames. That pass overwrites
	// vk_demand_frame/vk_projected_pixels_max/vk_demand_flags wholesale on a texture's first touch in
	// each new frame, so the stamp is the last frame the texture was drawn and that frame's largest
	// projected size, never an all-time maximum; the controller clears nothing. vk_demand_frame == 0 is
	// "never drawn" and never fresh.
	bool r5_vk_residency_demand_fresh(const CTexture* t, u32 now)
	{
		return 0 != t->vk_demand_frame &&
			(now - t->vk_demand_frame) <= k_auto_demand_window_frames &&
			t->vk_projected_pixels_max > 1.f;
	}

	// Wanted skip for one already-eligible texture. `width`/`height` are Shape()'s current
	// (post-resident_skip) dimensions.
	u32 r5_vk_residency_auto_wanted(const CTexture* t, u32 width, u32 height, u32 resident_skip,
	                                u32 requested_skip, u32 original_mips, u32 now)
	{
		const bool fresh_demand = r5_vk_residency_demand_fresh(t, now);
		const bool recently_used = (now - t->dwLastUsedFrame) <= k_auto_recent_frames;

		u32 wanted;
		if (fresh_demand)
		{
			// original_dim: the full-resolution (mip 0) dimension, recovered by shifting the current
			// (post-skip) dimension up by resident_skip levels (each skip halved it once); no second DDS
			// header read.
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
			// No fresh per-frame size signal but still in play: sit at the content-requested floor,
			// neither guessing a demotion nor forcing a promotion.
			wanted = requested_skip;
		}
		else
		{
			// No demand signal at all: maximally demotable, the controller's primary demotion pool.
			wanted = original_mips - 1;
		}

		// Demotion only: clamp to the largest skip that still leaves a k_auto_min_resident_dim longest
		// edge. A wanted at or below resident_skip comes from real demand (recovery of a load-time
		// HeapPressureSkip) and is left untouched, and the clamp never lands below resident_skip, so it
		// can neither start a promotion nor undo a smaller content-requested size.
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
	// Guarded write for the `vk_residency auto` status line's "why did nothing happen" text (string
	// literals only; see s_auto_last_no_action_reason).
	void r5_vk_residency_auto_note_no_action(LPCSTR reason)
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		s_auto_last_no_action_reason = reason;
	}

	// Regime classification handed to flush_census. It is computed by r5_vk_residency_auto_scan's
	// scan/rank/admit pass (raw_critical/over_target/can_grow/dead_band; see auto_scan_regime_lane), which
	// runs after flush_census is defined, so flush_census takes this POD by reference: the scan fills it
	// once the regime is known, before the sweep-boundary check calls flush_census.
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

	shared_str s_scan_cursor;
	// Revisit-period evidence. SnapshotTextures leaves the cursor empty once its walk runs off the end of
	// the texture map, so an empty cursor after a non-empty batch means one full sweep completed. Every
	// demand window in this file is sized against that period (see k_auto_scan_batch), so it is measured
	// in the log rather than inferred from an assumed texture count.
	u32 s_sweep_start_frame = 0, s_sweep_ordinal = 0, s_sweep_textures = 0;
	// Sweep-scoped resident-vs-wanted census. The in-flight gauge (VK_ResidencyTelemetry::*_skip_sum,
	// logged in vkDraw.cpp) sums only pending worker entries, so it reads 0 whenever nothing is
	// building and cannot say whether the corpus is at wanted LOD at an idle instant. This census
	// accumulates over every eligible texture the scan cursor visits across one full SnapshotTextures
	// sweep and reports at the sweep-boundary cadence of the "VK residency sweep #%u" log: a steady-state
	// pair (tracked vs below wanted).
	u32 s_census_examined = 0;
	u32 s_census_below_wanted = 0;
	u64 s_census_deficit_mips = 0;
	// -dxdebug/-vkdebug only: byte-level wanted-vs-resident working-set estimate. One extra
	// VK_TextureRegistry::EstimateBytesAtSkip/ImageBytes lookup (the m_guard lock class Shape() already
	// takes) per eligible texture, kept off the default path; still render-thread only, at the
	// k_auto_tick_interval_frames cadence.
	u64 s_census_wanted_bytes = 0;
	u64 s_census_resident_bytes = 0;
	// Corpus-wide resident-vs-wanted distribution. `tracked`/`below wanted` say how many textures are
	// short; this says whether a donor supply (textures sharper than their own wanted skip) exists to
	// fund the shortfall. The per-scan demote/promote candidate counters are batch-scoped
	// (k_auto_scan_batch, reset every scan) or gate-suppressed (demote_pool forms only under must_demote,
	// so a dead_band or can_grow scan reports demote_candidates == 0 by construction), so neither is
	// comparable with the sweep-scoped s_census_examined/s_census_below_wanted. Accumulating at sweep
	// scope is the only way to read this against them.
	//
	// Bucketed on (resident_skip - wanted_skip): [0] < 0 (over-resident, sharper than demand needs, a
	// genuine donor), [1] == 0 (at target), [2..4] == 1/2/3 mips short, [5] >= 4 mips short. Column
	// [0] = visible (fresh_demand this scan, the freshness flag the ranking loop uses as its primary key,
	// see r5_vk_residency_demand_fresh), [1] = not. Independent of the "room to demote further" floor
	// (original_mips - 1) and of must_demote/can_grow/dead_band: it measures whether spare resolution
	// exists in the corpus, not whether this scan's regime would act on it.
	u32 s_census_hist[6][2] = {};
	// Bytes recoverable across the whole sweep if every bucket-[0] (over-resident) texture were demoted
	// to its own wanted skip: current bytes minus EstimateBytesAtSkip(..., wanted, ...), summed per
	// texture and only for that bucket. Never a corpus-wide bytes delta (resident_bytes - wanted_bytes
	// mixes over- and under-resident textures and answers a different, net question).
	// -dxdebug/-vkdebug only, same extra-lookup cost as s_census_wanted_bytes.
	u64 s_census_over_resident_bytes = 0;
	// Bounded top-N sample of the over-resident population behind s_census_over_resident_bytes, named
	// instead of only summed. -dxdebug/-vkdebug only; sweep-scoped and reset by flush_census like the
	// rest of this census. Descriptive only, with no admission authority: these are not what demote_pool
	// would rank (demote_pool exists only under must_demote; see log_demote_gate_attribution for whether
	// the current regime would act on any of them). Kept-smallest-out selection: while the first
	// k_census_over_resident_top_n slots fill, every candidate is kept; once full a candidate replaces
	// the current smallest kept entry only if larger. O(k) per candidate, never a sort of the corpus
	// (sorted once, for display, at flush).
	constexpr u32 k_census_over_resident_top_n = 8;
	struct OverResidentSample { string_path name; u32 wanted, resident; u64 recoverable_bytes; };
	OverResidentSample s_census_over_resident_top[k_census_over_resident_top_n];
	u32 s_census_over_resident_top_count = 0;
	// Sweep-scoped ineligible-bucket census for the "VK vram floor:" line in flush_census. It mirrors the
	// session-cumulative s_auto_reject_ineligible_* counters but is sweep-scoped, so the floor line's
	// denominator is one corpus pass, never a multi-sweep total. Every bucket carries a measured
	// VK_TextureRegistry::ImageBytes() figure, never an assumed zero (ImageBytes returns 0 for
	// VK_NULL_HANDLE or an untracked handle, and a media texture or a no_shape handle can still be a
	// live, byte-costed VkImage). One extra TexturesVK lookup per rejected texture, never a second walk.
	u32 s_census_ineligible_no_mips = 0, s_census_ineligible_multi_layer = 0;
	u32 s_census_ineligible_no_shape = 0, s_census_ineligible_not_loaded = 0, s_census_ineligible_media = 0;
	u64 s_census_ineligible_no_mips_bytes = 0, s_census_ineligible_multi_layer_bytes = 0;
	u64 s_census_ineligible_no_shape_bytes = 0, s_census_ineligible_not_loaded_bytes = 0, s_census_ineligible_media_bytes = 0;
	// Regime duty cycle this sweep: a direct count answering "was promotion starved by raw_critical
	// (driver out of budget) or by over_target (soft policy ceiling)", without cross-referencing the 1 Hz
	// "VK residency pressure:" gauge against wall-clock time.
	u32 s_census_ticks = 0, s_census_raw_critical_ticks = 0, s_census_over_target_ticks = 0;

	// The sweep cursor and the sweep-scoped census describe the texture set of the level being scanned.
	// flush_census starts the census over after every completed sweep, and level unload
	// (r5_vk_residency_stop_and_wait) drops the partial sweep so a sweep never mixes two levels'
	// textures. s_sweep_ordinal is a session log counter and stays.
	void reset_census()
	{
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
	}

	void reset_sweep_state()
	{
		s_scan_cursor = shared_str();
		s_sweep_start_frame = 0;
		s_sweep_textures = 0;
		reset_census();
	}

	// --- Automatic controller: scan phases -----------------------------
	//
	// r5_vk_residency_auto_scan is the phase sequence. State the phases share within one call lives in
	// the structs declared here; the sweep cursor, the sweep-scoped census and the admission-event window
	// stay file-scope.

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
	struct EmergencyCandidate { CTexture* t = nullptr; u64 bytes = 0; u32 age = 0, priority = 0; };

	// Regime classification of one scan, derived once from the pressure snapshot.
	struct AutoScanRegime
	{
		BOOL raw_critical, over_target, must_demote, can_grow;
		bool dead_band, form_candidates;
	};

	// Per-scan classification tally: filled by the per-texture loop, published
	// to the session counters by auto_scan_publish_tallies.
	struct AutoScanTally
	{
		u32 scanned = 0, eligible = 0, demote_candidates = 0, promote_candidates = 0;
		u32 reject_ineligible = 0, reject_pending = 0, reject_dwell = 0, reject_no_fit = 0;
		u32 reject_ineligible_user = 0, reject_ineligible_media = 0, reject_ineligible_not_loaded = 0,
		    reject_ineligible_no_shape = 0, reject_ineligible_multi_layer = 0, reject_ineligible_no_mips = 0;
		// Floor-lane ineligible bytes: a measured VkImage byte figure for every bucket (see
		// s_census_ineligible_*_bytes). no_mips/multi_layer reuse the `surface` fetched (and
		// Shape()-verified) at their reject site; no_shape/not_loaded/media fetch their own probe handle,
		// since the loop continues before the shared `surface` fetch for two of them. One extra
		// surface_get_raw() + ImageBytes() per rejected texture in those three buckets only.
		u64 reject_ineligible_no_mips_bytes = 0, reject_ineligible_multi_layer_bytes = 0;
		u64 reject_ineligible_no_shape_bytes = 0, reject_ineligible_not_loaded_bytes = 0, reject_ineligible_media_bytes = 0;
		// Total mip levels this batch is short of what demand asks for: the batch's "how blurred is the
		// scene" census. Counted for every under-resident texture, including those raw_critical forbids
		// acting on, so the evidence separates "nothing needs recovery" from "plenty needs recovery and
		// none was allowed".
		u32 promote_deficit_sum = 0;
		u32 demote_regime_suppressed = 0;
	};

	// Outcome of the bounded admission loop, read by the telemetry, the emergency
	// gate and the no-action reason.
	struct AutoScanAdmission
	{
		u32 actions_admitted = 0, actions_attempted = 0;
		u32 promotions_this_scan = 0;
		u32 promoted_mips = 0; // mips of promote_deficit_sum that this scan's admitted promotions resolve
		bool byte_cap_hit = false;
		size_t i_demote = 0;
	};

	// --- Admission-event window: per-admission PROMOTE/DEMOTE detail ---
	// An admitted action is the high-volume success path (up to k_auto_actions_per_scan per
	// k_auto_tick_interval_frames), so per-event lines would flood the log; a real failure is counted
	// per event in the completion-drain window of r5_vk_residency_tick. Every admission instead folds
	// into this one window: each increments a count and a KB total (including the admit-side generation
	// number), and the first k_admit_sample_cap distinct textures per window keep their exact skip
	// transition, generation, byte figure and promote funding mode, with the remainder folded into a
	// "+N more" tail (the convention of r5_bump_fallback_names in vkSH_Texture.cpp). The session totals
	// (s_auto_promotions/s_auto_demotions, VK_ResidencyTelemetry) are unaffected; the window only adds
	// identity/byte detail they never carried.
	constexpr u32 k_admit_sample_cap = 4;
	struct AdmitSample { string_path name; u32 from_skip, to_skip, generation, kb; LPCSTR funding_tag; };
	u32 s_admit_window_demotes = 0, s_admit_window_promotes = 0;
	u64 s_admit_window_demote_freed_kb = 0, s_admit_window_promote_growth_kb = 0;
	u64 s_admit_window_credit_spent_kb = 0;
	u32 s_admit_window_promote_credit_funded = 0, s_admit_window_promote_headroom_funded = 0;
	AdmitSample s_admit_window_demote_samples[k_admit_sample_cap];
	AdmitSample s_admit_window_promote_samples[k_admit_sample_cap];
	u32 s_admit_window_demote_sample_count = 0, s_admit_window_promote_sample_count = 0;

	// Previous scan's backlogs, the baseline of the trend figures (render-thread-only, unguarded like
	// s_scan_cursor).
	u32 s_prev_demote_backlog = 0, s_prev_promote_backlog = 0;

	// Admission telemetry baselines and the event window describe the texture set of one level; a level
	// unload or device reset starts them over so the first trend and window lines of the next level do
	// not mix in the previous one.
	void reset_admission_telemetry()
	{
		s_prev_demote_backlog = 0;
		s_prev_promote_backlog = 0;
		s_admit_window_demotes = 0; s_admit_window_promotes = 0;
		s_admit_window_demote_freed_kb = 0; s_admit_window_promote_growth_kb = 0;
		s_admit_window_credit_spent_kb = 0;
		s_admit_window_promote_credit_funded = 0; s_admit_window_promote_headroom_funded = 0;
		s_admit_window_demote_sample_count = 0; s_admit_window_promote_sample_count = 0;
	}

	// Publishes the sweep census and resets it for the next sweep. Called from the one point that can
	// observe "the cursor just emptied": the normal end of the scan loop. !pressure_ok and dead_band do
	// not skip the classification loop (see the scan-coverage comment on pressure_ok), so every batch
	// SnapshotTextures hands back is folded into the census; there is no skipped-batch case to disclose.
	void flush_census(const R5SweepRegimeSnapshot& regime_snapshot)
	{
		static u32 s_last_census_log_ms = 0;
		// The budget query and floor-lane derivation sit outside the 5 s throttle below: the correlated
		// per-sweep record ("VK vram sweep:") emits once per completed sweep (every flush_census call),
		// not once per 5 s, and reuses these values. The "VK vram floor:" line and its detail keep their
		// own 5 s throttle. DeviceLocalStreamingBudget is a live VmaBudget/heap-size read (vkHW.cpp), not a
		// texture-registry walk.
		u64 census_target = 0, census_usage = 0, census_raw_budget = 0;
		HWVK.DeviceLocalStreamingBudget(census_target, census_usage, &census_raw_budget);

		// --- Floor lane --------------------------------
		// Attainable floor: the device-local texture bytes that would remain if every
		// demotion-eligible texture sat at its own wanted skip (eligible_at_wanted, the sum
		// s_census_wanted_bytes accumulates) plus the full current cost of every ineligible texture this
		// sweep saw. It decides whether the streaming target is reachable by demotion alone:
		// floor_vs_target > 0 means it is not, and only structural reclamation (content mip chains,
		// whole-image eviction, array/cube demotion) can close the gap.
		const u64 ineligible_total_bytes = s_census_ineligible_no_mips_bytes + s_census_ineligible_multi_layer_bytes +
		    s_census_ineligible_no_shape_bytes + s_census_ineligible_not_loaded_bytes + s_census_ineligible_media_bytes;
		const u32 ineligible_total_count = s_census_ineligible_no_mips + s_census_ineligible_multi_layer +
		    s_census_ineligible_no_shape + s_census_ineligible_not_loaded + s_census_ineligible_media;
		const u64 attainable_floor_bytes = s_census_wanted_bytes + ineligible_total_bytes;
		// Deliberately not eligible_now - eligible_at_wanted: that whole-population net would mix in
		// under-resident textures, which need more bytes at their own wanted than they hold, hiding real
		// demotion savings. s_census_over_resident_bytes sums current-minus-at-wanted only for the
		// over-resident subset (unconditionally accumulated for this field), so it is nonnegative by
		// construction: the bytes recoverable if demoted to own wanted.
		const u64 recoverable_bytes = s_census_over_resident_bytes;
		const s64 floor_vs_target_delta_bytes = s64(attainable_floor_bytes) - s64(census_target);
		// The floor line and the census detail below (histogram, over-resident top-N) share one 5 s timer
		// and print only under -dxdebug/-vkdebug.
		if (RenderDebug::Enabled() && RenderDebug::Throttled(s_last_census_log_ms, 5000))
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

			const double wanted_vs_resident = s_census_resident_bytes
			    ? double(s_census_wanted_bytes) / double(s_census_resident_bytes) : 0.0;
			const double wanted_vs_target = census_target
			    ? double(s_census_wanted_bytes) / double(census_target) : 0.0;
			const double wanted_vs_raw = census_raw_budget
			    ? double(s_census_wanted_bytes) / double(census_raw_budget) : 0.0;
			// An event count, not a per-texture census: a texture that reaches wanted, is demoted back
			// under fresh pressure and promoted again counts twice. `below wanted` above (this sweep's
			// live scan) is the per-texture answer; this is how much promotion transition activity there
			// has been.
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

		// --- Sweep lane (correlated per-sweep record) ------------------
		// Ties the independently throttled lanes together for this completed sweep: sweep ordinal,
		// elapsed_ms and window_ms so the record lines up against any other lane's timestamp, the regime
		// block (regime_snapshot, populated by the classification loop earlier in the same
		// r5_vk_residency_auto_scan call; see R5SweepRegimeSnapshot), the floor-lane block derived above
		// (reused, never recomputed), and the loader-skip delta since the previous sweep record.
		// Deliberately outside the 5 s throttle above (unlike the "VK vram floor:" line and its detail,
		// which keep it): flush_census has one call site, gated on the sweep cursor emptying, so every
		// call is one completed sweep, and throttling this line would drop sweep records whenever sweeps
		// complete faster than 5 s.
		static u32 s_prev_sweep_stamp_ms = 0;
		static bool s_have_prev_sweep = false;
		const u32 sweep_now_ms = Device.dwTimeGlobal;
		// Unsigned modular subtraction: both operands are u32, so this stays correct across a wrap of the
		// millisecond clock with no UB. A plain elapsed-duration read, not a throttle, so
		// RenderDebug::Throttled does not apply.
		//
		// The first record is the exception to "one sweep interval per record": there is no prior sweep to
		// subtract from, so its window_ms spans engine start to the first completed sweep and its skip
		// deltas are cumulative since start. window_scope says which of the two a record is, so a reader
		// never has to know the first row means something different.
		const LPCSTR sweep_window_scope = s_have_prev_sweep ? "sweep" : "startup";
		const u32 sweep_window_ms = sweep_now_ms - s_prev_sweep_stamp_ms;
		s_prev_sweep_stamp_ms = sweep_now_ms;
		s_have_prev_sweep = true;

		// Loader-skip totals are session-cumulative and never reset (r5_skip_census_totals,
		// vkSH_Texture.h/.cpp); subtracting the previous sweep's snapshot gives a delta bracketed by
		// sweep_window_ms. The loader runs on worker threads with its own 1 s window (vkSH_Texture.cpp),
		// spread across this whole window rather than sampled at one instant, hence a delta, never an
		// instantaneous read; the log text says so.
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
		reset_census();
	}

	// --- Automatic controller: per-scan promote-gate attribution -------
	// The reject_ineligible/pending/dwell/no-fit buckets cannot say why a scan produced zero or few
	// promotions: raw_critical suppression touches none of them (no candidate is formed; see the
	// promote-pool push in auto_scan_collect_candidates), and the hysteresis dead-band hold returns
	// before a single texture is scanned. This function names all four candidate gates in one line, plus
	// why the largest reject bucket (ineligible) rejected.
	//
	// Throttled on Device.dwTimeGlobal, not do_periodic_log's frame-based cadence: dead_band/!pressure_ok
	// scans can dominate many consecutive ticks, and only a wall-clock-throttled sink (as
	// flush_census's s_last_census_log_ms) keeps reporting through a long hold.
	void log_promote_gate_attribution(LPCSTR this_scan_note)
	{
		static u32 s_last_promote_gate_log_ms = 0;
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
		// The six breakdown terms partition in_total exactly: every `++reject_ineligible;` site in the
		// scan loop increments one matching sub-bucket alongside it, so
		// user+media+not_loaded+no_shape+multi_layer+no_mips always sums to in_total. Printed together so
		// the log itself is the sum check (VK_ResidencyTelemetry::auto_reject_ineligible is logged
		// separately in vkDraw.cpp).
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
	}

	// --- Automatic controller: per-scan demote-gate attribution --------
	// Sibling of log_promote_gate_attribution: same session-cumulative convention, own throttle timer
	// (either half can dominate the tick pattern). Answers "why does `demote candidates` read 0" when the
	// sweep-scoped over-resident histogram (s_census_hist[0], s_census_over_resident_bytes/top-N in
	// flush_census) reports a large recoverable population; the mechanism is at
	// s_auto_demote_regime_suppressed. The band terms give the dead-band determination in bytes, beyond
	// its name ("both headrooms in dead band").
	void log_demote_gate_attribution(bool pressure_ok, const AutoPressureSnapshot& pressure)
	{
		static u32 s_last_demote_gate_log_ms = 0;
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
	}

	// Phase: advance the sweep cursor by one batch and publish the sweep summary
	// when the cursor just wrapped. False = empty batch, nothing to scan.
	bool auto_scan_take_batch(xr_vector<ref_texture>& batch, u32& now)
	{
		// Allocation-count only, no behavioural effect: SnapshotTextures (ResourceManager.cpp) clears and
		// push_backs up to batch_size with no reserve() of its own, and clear() keeps capacity, so
		// reserving here avoids repeated reallocations growing toward a full k_auto_scan_batch-entry batch.
		batch.reserve(k_auto_scan_batch);
		DEV->SnapshotTextures(s_scan_cursor, k_auto_scan_batch, batch);
		if (batch.empty())
			return false;
		s_sweep_textures += u32(batch.size());

		now = Device.dwFrame;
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
		return true;
	}

	// Phase: ~1 Hz pressure gauge. Returns do_periodic_log for the later actions line.
	bool auto_scan_log_pressure_gauge(const AutoPressureSnapshot& pressure, bool pressure_ok, u64 credit, u32 now)
	{
		// Gauge telemetry must not depend on an operator timing a console snapshot. DedicatedOnly, roughly
		// once per second at 60 fps. Raw and target terms are named separately and never mixed into one
		// percentage: conflating them leaves it ambiguous which signal moved the skip.
		static u32 last_pressure_log_frame = 0;
		const bool do_periodic_log = (0 == last_pressure_log_frame || now - last_pressure_log_frame >= 60);
		if (do_periodic_log && pressure_ok)
		{
			last_pressure_log_frame = now;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK residency pressure: usage %u MB | raw budget %u MB (free %u MB, headroom %u MB after %u MB reserve "
			    "= swapchain %u%s + safety %u; staging-growth %u MB excluded - host memory; rt %u MB excluded - already in usage) | "
			    "physical ceiling %u MB, live-budget default %u MB -> effective target %u MB%s (target headroom %u MB) | "
			    "VMA slack %u MB, fit-hint %u MB | demote credit %u MB",
			    u32(pressure.usage_bytes >> 20), u32(pressure.raw_budget_bytes >> 20),
			    u32(pressure.raw_free_bytes >> 20), u32(pressure.raw_headroom_bytes >> 20),
			    u32(pressure.reserve_bytes >> 20), u32(pressure.swapchain_reserve >> 20),
			    pressure.swapchain_known ? "" : "(n/a)", u32(pressure.safety_margin >> 20),
			    u32(pressure.staging_growth_reserve >> 20), u32(pressure.rt_reserve >> 20),
			    u32(pressure.physical_target_bytes >> 20),
			    u32((pressure.raw_budget_bytes > pressure.reserve_bytes ?
			         pressure.raw_budget_bytes - pressure.reserve_bytes : 0) >> 20),
			    u32(pressure.target_bytes >> 20),
			    pressure.target_clipped ? " [live-budget-bound]" : " [ceiling-bound]",
			    u32(pressure.target_headroom_bytes >> 20), u32(pressure.internal_slack_bytes >> 20),
			    u32(pressure.candidate_fit_hint_bytes >> 20), u32(credit >> 20));
			// Block occupancy at the same 1 Hz cadence, only under -dxdebug/-vkdebug: vmaCalculateStatistics
			// walks every live allocation (~20k at level scale) under the allocator's mutexes, with
			// unmeasured cost/contention against loader threads. The gauge above stays cheap
			// (vmaGetHeapBudgets is atomic reads). This answers the trapped-slack question: slack high with
			// every block still occupied means demotion slack cannot become external free without
			// compaction; empty blocks appearing means the driver can reclaim on its own.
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
		return do_periodic_log;
	}

	// Phase: classify this scan's regime from the pressure snapshot (and age out stale credit).
	AutoScanRegime auto_scan_classify_regime(const AutoPressureSnapshot& pressure, bool pressure_ok, u64& credit, LPCSTR& reason)
	{
		// --- Regime classification -----------------------------------------
		//
		// raw_critical : the driver is out of budget. The next vmaCreateImage can fail outright, so this
		//                is the only state that authorises a full cold eviction, and no promotion of any
		//                kind is legal while it holds.
		// over_target  : usage is at or above the streaming target while the driver still has room.
		//                Demote cold textures and fund recovery of demanded ones out of what that frees
		//                (redistribution, not growth). Emergency eviction here would thrash a healthy
		//                heap over a soft policy number.
		// can_grow     : both headrooms clear the hysteresis band; ordinary growth promotion is allowed
		//                and needs no credit.
		//
		// Soft-target invariant: nothing here enforces the target. Render targets, static buffers, the
		// swapchain and the constant rings are not demotable, and a texture is never demoted past its
		// demand-derived wanted_skip (r5_vk_residency_auto_wanted, floored by requested_skip, the
		// content/operator floor). If the non-demotable set alone exceeds the target, or every eligible
		// texture is already at its wanted skip, over_target persists: the controller finds no demote
		// candidate, banks no credit, admits nothing and reports "target unreachable" as its no-action
		// reason. It does not keep demoting toward an unreachable number and does not escalate to
		// eviction on a soft signal.
		//
		// The hysteresis dead band must not be where the controller idles at target: with
		// target_headroom anywhere inside the band, promote candidates and deficit could exist while no
		// demote candidates form (form_candidates=false) and raw headroom sits idle, leaving textures
		// blurry for the session. So "at target" is anywhere inside the band: over_target begins at
		// target_headroom < k_auto_hysteresis_bytes, the redistribution regime. The band still prevents
		// oscillation between over_target and can_grow: growth needs a full band of clear headroom,
		// redistribution runs until it is there. dead_band covers only raw headroom inside the band with
		// the target clear, a genuine driver-margin hold.
		const BOOL raw_critical = pressure_ok && (0 == pressure.raw_headroom_bytes);
		const BOOL over_target = pressure_ok && (pressure.target_headroom_bytes < k_auto_hysteresis_bytes);
		const BOOL must_demote = raw_critical || over_target;
		const BOOL can_grow = pressure_ok && !must_demote &&
			pressure.raw_headroom_bytes >= k_auto_hysteresis_bytes &&
			pressure.target_headroom_bytes >= k_auto_hysteresis_bytes;
		// dead_band: the pressure snapshot is valid but sits in the ambiguous 0..hysteresis band on at
		// least one headroom term; hold, no oscillation at threshold. form_candidates gates only the
		// ranking/admission loop; the classification loop still runs, and still forms
		// demote_pool/promote_pool, in every regime including dead_band and !pressure_ok, so those pools
		// double as an honest "backlog exists but was deferred" reading on a tick that admits nothing (see
		// the scan-coverage comment above pressure_ok's declaration).
		const bool dead_band = pressure_ok && !must_demote && !can_grow;
		const bool form_candidates = !!must_demote || !!can_grow;
		++s_census_ticks;
		if (raw_critical) ++s_census_raw_critical_ticks;
		if (over_target) ++s_census_over_target_ticks;
		if (!must_demote)
		{
			// Back under target: freed bytes are no longer scarce, growth promotion is governed by
			// headroom, and stale credit must not carry into the next pressure episode as a licence to
			// overshoot without having freed anything for it.
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			s_auto_demote_credit_bytes = 0;
			credit = 0;
		}
		if (dead_band)
			reason = "both headrooms in dead band (0 < headroom < hysteresis) - holding";

		return AutoScanRegime{ raw_critical, over_target, must_demote, can_grow, dead_band, form_candidates };
	}

	// Phase: snapshot the in-flight residency pool (workers + undrained completions).
	void auto_scan_snapshot_in_flight(u64& in_flight_bytes, u32& in_flight_count)
	{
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
	}

		// Corpus-wide histogram entry for this texture (bucket/scope/-dxdebug contract: s_census_hist).
	void census_note_resident_vs_wanted(const CTexture* t, const VK_TextureRegistry::SScanSnapshot& snap, u32 resident_skip, u32 wanted,
	    u32 original_mips, bool fresh_demand)
	{
		const s32 diff = s32(resident_skip) - s32(wanted);
		const u32 vis = fresh_demand ? 0u : 1u;
		const u32 bucket = (diff < 0) ? 0u : (diff >= 4) ? 5u : u32(diff) + 1u;
		++s_census_hist[bucket][vis];
		if (diff < 0)
		{
			// Feeds the floor line's recoverable field; the byte sum reads the batch snapshot, so it costs
			// no registry lookup. Only the named top-N sample below (string copies) is limited to
			// -dxdebug/-vkdebug.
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

	// Phase: put one eligible texture into the demote pool (over-resident, only while a headroom is
	// exhausted) or the promote pool (under-resident, never under raw_critical).
	void auto_scan_collect_candidates(CTexture* t, VkImage surface, const VK_TextureRegistry::SScanSnapshot& snap, u32 resident_skip, u32 wanted,
	    u32 original_mips, bool fresh_demand, u32 priority, u32 age, const AutoScanRegime& regime, AutoScanTally& tally,
	    xr_vector<DemoteCandidate>& demote_pool, xr_vector<PromoteCandidate>& promote_pool)
	{
		if (resident_skip < wanted && resident_skip + 1 <= original_mips - 1)
		{
			// Over-resident relative to demand: sharper than this texture currently needs. Acted on only
			// while a headroom is exhausted; under target there is no reason to give mips up.
			if (regime.must_demote)
			{
				// No fit pre-filter: every over-resident candidate is ranked, as in the promote pool.
				// Fit/no-fit is decided once, at the ranked candidate's own turn in the bounded admission
				// loop, so demote_backlog (computed after that loop) is never short by candidates this
				// pass would otherwise have dropped before ranking. The trade-off, by design ("stop on
				// no-fit, ranking stays authoritative"): one truly oversized candidate ranked first can
				// stall the rest of the demote lane for a scan rather than let a cheaper lower-ranked one
				// jump the queue.
				++tally.demote_candidates;
				// Straight to `wanted` in one GPU copy, not one mip per scan: DemoteMips takes the whole
				// delta, and stepping by one would re-copy the survivors once per mip, each step sitting out
				// k_auto_dwell_frames plus a cursor revisit. wanted <= original_mips - 1
				// (r5_vk_residency_auto_wanted clamps it), so the delta always leaves at least one mip.
				const u32 demote_delta = wanted - resident_skip;
				const u64 candidate_bytes = VK_TextureRegistry::EstimateDemotedBytesOf(snap, demote_delta);
				const u64 current_bytes = snap.bytes;
				const u64 saved_bytes = (current_bytes > candidate_bytes) ? (current_bytes - candidate_bytes) : 0;
				demote_pool.push_back(DemoteCandidate{ t, surface, resident_skip, wanted, wanted,
				    !fresh_demand, age, 3 - priority, candidate_bytes, saved_bytes });
			}
			else
			{
				++tally.demote_regime_suppressed;
			}
		}
		else if (resident_skip > wanted)
		{
			// Under-resident relative to demand: blurrier than the demand signal asks for, the state a
			// load-time HeapPressureSkip leaves a texture in. The recovery pool.
			//
			// No promote candidate forms when raw free (r5_vk_residency_auto_pressure's raw_free_bytes)
			// is at or below the reserve (raw_headroom_bytes == 0, raw_critical TRUE), so this suppression
			// never touches reject_no_fit/reject_dwell/reject_pending. It is counted by
			// s_auto_gate_raw_critical_suppressed (reported by log_promote_gate_attribution), which
			// increments only when promote_deficit_sum > 0 (real demand this scan) and raw_critical held
			// for this scan's pressure snapshot (read once at scan start, never resampled mid-scan),
			// separately from s_auto_gate_no_demand (deficit == 0 regardless of regime).
			// Collected in every regime except raw_critical, and without requiring fresh demand: `wanted`
			// is already demand-derived (it drops below resident_skip only because the texture is drawn,
			// or was bound recently and sits at its content floor), and re-testing fresh demand would
			// require the cursor to visit the texture in the same window it was drawn, which stops
			// load-inflated skips ever coming back. Fresh demand is the primary ranking key below, not an
			// admission gate.
			tally.promote_deficit_sum += resident_skip - wanted;
			++s_census_below_wanted;
			s_census_deficit_mips += (resident_skip - wanted);
			if (!regime.raw_critical)
			{
				++tally.promote_candidates;
				// Straight to `wanted`, not one mip at a time: every promotion re-reads the whole DDS and
				// rebuilds the image (r5_load_dds_explicit_skip), and each step would sit out
				// k_auto_dwell_frames plus a full cursor revisit, so a texture loaded several mips down
				// under load-time pressure would take 10s+ of gameplay to sharpen. One transition sized for
				// the whole deficit is one file read and one image.
				promote_pool.push_back(PromoteCandidate{ t, surface, resident_skip, wanted, wanted,
				    fresh_demand, priority, resident_skip - wanted });
			}
		}
	}

	// Phase: examine every texture of the batch: reject, census, collect pool candidates and the
	// emergency candidate.
	void auto_scan_classify_batch(xr_vector<ref_texture>& batch, u32 now, const AutoScanRegime& regime, AutoScanTally& tally,
	    xr_vector<DemoteCandidate>& demote_pool, xr_vector<PromoteCandidate>& promote_pool, EmergencyCandidate& best_emergency)
	{
		// Batched registry snapshot: every per-texture TexturesVK read the loop makes (Shape,
		// ImageBytes, EstimateBytesAtSkip, EstimateDemotedBytes) is answered from this one
		// SnapshotForScan call, one m_guard acquisition for the whole batch. Keyed by the surface handle
		// read here; snap_for() re-snapshots a single entry only if the loop sees a different handle than
		// was gathered (a texture republished mid-scan), so a looked-up value always belongs to the handle
		// being decided on. $user$ textures are rejected before any surface read, so no handle is
		// gathered for them.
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
			++tally.scanned;
			CTexture* t = r._get();
			//	bNoEvict is bucketed with $user$: both are owner-managed, never demoted or cold-evicted by
			//	this controller (see the matching check in r5_vk_residency_admit).
			if (!t || r5_residency_owner_managed(t))
			{
				++tally.reject_ineligible;
				++tally.reject_ineligible_user;
				continue;
			}
			if (t->pTheora || t->pAVI || t->is_seq() || t->is_gif())
			{
				++tally.reject_ineligible;
				++tally.reject_ineligible_media;
				tally.reject_ineligible_media_bytes += snap_for(bi, (VkImage)t->surface_get_raw()).bytes;
				continue;
			}
			if (!t->flags.bLoaded || t->flags.bLoading)
			{
				++tally.reject_ineligible;
				++tally.reject_ineligible_not_loaded;
				tally.reject_ineligible_not_loaded_bytes += snap_for(bi, (VkImage)t->surface_get_raw()).bytes;
				continue;
			}
			// CTexture::Load() sets bLoaded=TRUE at its own exit points (vkSH_Texture.cpp), but the
			// admitting task's pending-map cleanup runs after Load() returns, on the same worker thread:
			// a narrow window where bLoaded is TRUE and bLoading FALSE while r5_texture_task_pending(t) is
			// still TRUE. Excluding it here (not only relying on Unload()'s spin-wait on that predicate)
			// keeps a texture still finishing a normal load task out of ranking entirely, matching the
			// "not pending" emergency-candidate exclusion.
			if (r5_texture_task_pending(t))
			{
				++tally.reject_pending;
				continue;
			}

			VkImage surface = (VkImage)t->surface_get_raw();
			const VK_TextureRegistry::SScanSnapshot& snap = snap_for(bi, surface);
			if (VK_NULL_HANDLE == surface || !snap.found)
			{
				++tally.reject_ineligible;
				++tally.reject_ineligible_no_shape;
				tally.reject_ineligible_no_shape_bytes += snap.bytes; // found == FALSE: the same m_records lookup, so always 0 here
				continue;
			}
			const u32 width = snap.width, height = snap.height, layers = snap.layers, depth = snap.depth;
			if (layers != 1 || depth != 1)
			{
				++tally.reject_ineligible;
				++tally.reject_ineligible_multi_layer;
				tally.reject_ineligible_multi_layer_bytes += snap.bytes;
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
					++tally.reject_pending;
					continue;
				}
				original_mips = t->vk_residency.original_mips;
				requested_skip = t->vk_residency.requested_skip;
				resident_skip = t->vk_residency.resident_skip;
				last_transition = t->vk_residency.auto_last_transition_frame;
			}
			if (original_mips <= 1)
			{
				++tally.reject_ineligible; // no mip chain to act on at all
				++tally.reject_ineligible_no_mips;
				tally.reject_ineligible_no_mips_bytes += snap.bytes;
				continue;
			}
			if (last_transition && (now - last_transition) < k_auto_dwell_frames)
			{
				++tally.reject_dwell;
				continue; // dwell not satisfied
			}

			++tally.eligible;
			++s_census_examined;

			// A HUD texture is never a demotion or emergency-eviction candidate (r5_residency_hud_exempt):
			// its wanted skip is clamped to at most resident_skip, which is the content/operator floor
			// when it is under-resident (promotion target) and resident_skip itself otherwise, so
			// neither the over-resident branch, the census recoverable sum, nor the floor lane's
			// at-wanted bytes can see it as reclaimable.
			const bool hud_exempt = r5_residency_hud_exempt(t);
			const u32 wanted = hud_exempt
				? _min(requested_skip, resident_skip)
				: r5_vk_residency_auto_wanted(t, width, height, resident_skip, requested_skip, original_mips, now);
			// The floor lane ("VK vram floor:" eligible_now/eligible_at_wanted) and the per-sweep record
			// read this pair; both values come from the batch snapshot with no lock.
			s_census_resident_bytes += snap.bytes;
			s_census_wanted_bytes += VK_TextureRegistry::EstimateBytesAtSkipOf(snap, resident_skip, wanted, original_mips);
			const bool fresh_demand = r5_vk_residency_demand_fresh(t, now);
			// Priority counts only when demand is fresh: a stale vk_demand_flags must never grant
			// retention priority to a texture with no current evidence of that category.
			const u32 priority = fresh_demand ? r5_vk_demand_priority(t->vk_demand_flags) : 0;
			const u32 age = now - t->dwLastUsedFrame;

			// The demand fields are deliberately not cleared here. r5_vk_demand_touch_pass overwrites
			// vk_demand_frame, vk_projected_pixels_max and vk_demand_flags wholesale on a texture's first
			// touch in each new frame (r5_vk_demand.cpp), so they are per-frame values, not an all-time
			// maximum. Clearing them would destroy the record: vk_demand_frame would drop to 0 for every
			// texture the cursor passes, and a texture is rarely both re-drawn and revisited inside one
			// freshness window, so fresh demand would never fire, taking retention priority, the
			// projected-pixel wanted-skip formula and every visibility-gated promotion with it and leaving
			// textures permanently blurred.

			census_note_resident_vs_wanted(t, snap, resident_skip, wanted, original_mips, fresh_demand);
			auto_scan_collect_candidates(t, surface, snap, resident_skip, wanted, original_mips, fresh_demand, priority, age,
			    regime, tally, demote_pool, promote_pool);

			// Emergency candidate, independent of the demote/promote branch above (a texture may qualify
			// for both; the pools serve different last-resort purposes). "Plain file texture / not $user$ /
			// not video-seq-gif / loaded" holds from the eligibility filters above, "not
			// pending/Building/Unloading" from the state check, and Failed is excluded explicitly (a
			// texture whose last op just failed is not a safe cold-eviction target). "Invisible" is
			// !fresh_demand; "stale beyond recent+dwell" is age >= k_auto_emergency_stale_frames. Do not
			// inherit EvictStalledTextures' ui-name/refcount exclusions: residency keeps the logical
			// CTexture identity alive and reloads on the next real bind, and a cold UI atlas can itself be
			// the resource that is out of memory; categorical UI or refcount protection can leave free=0
			// forever. Safety comes from the facts above (no fresh demand, no bind for
			// k_auto_emergency_stale_frames, Idle, not loading/pending/media/$user$) and a strong snapshot
			// ref while Unload runs. A still-referenced texture retains its identity and needs no
			// resident GPU backing while unused.
			if (!hud_exempt && CTexture::SVkResidency::Idle == residency_state && 0 != t->dwLastUsedFrame &&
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
	}

	// Phase: fold this scan's tally into the session counters and the sweep-scoped census.
	void auto_scan_publish_tallies(const AutoScanTally& tally, bool pressure_ok, const AutoScanRegime& regime)
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		s_auto_scanned += tally.scanned;
		s_auto_eligible += tally.eligible;
		s_auto_demote_candidates += tally.demote_candidates;
		s_auto_demote_regime_suppressed += tally.demote_regime_suppressed;
		s_auto_promote_candidates += tally.promote_candidates;
		s_auto_last_promote_deficit_sum = tally.promote_deficit_sum;
		s_auto_reject_ineligible += tally.reject_ineligible;
		s_auto_reject_ineligible_user += tally.reject_ineligible_user;
		s_auto_reject_ineligible_media += tally.reject_ineligible_media;
		s_auto_reject_ineligible_not_loaded += tally.reject_ineligible_not_loaded;
		s_auto_reject_ineligible_no_shape += tally.reject_ineligible_no_shape;
		s_auto_reject_ineligible_multi_layer += tally.reject_ineligible_multi_layer;
		s_auto_reject_ineligible_no_mips += tally.reject_ineligible_no_mips;
		// Floor-lane sweep-scoped mirrors of the session-cumulative buckets above (see
		// s_census_ineligible_*: sweep-scoped vs ever-growing session total).
		s_census_ineligible_no_mips += tally.reject_ineligible_no_mips;
		s_census_ineligible_multi_layer += tally.reject_ineligible_multi_layer;
		s_census_ineligible_no_shape += tally.reject_ineligible_no_shape;
		s_census_ineligible_not_loaded += tally.reject_ineligible_not_loaded;
		s_census_ineligible_media += tally.reject_ineligible_media;
		s_census_ineligible_no_mips_bytes += tally.reject_ineligible_no_mips_bytes;
		s_census_ineligible_multi_layer_bytes += tally.reject_ineligible_multi_layer_bytes;
		s_census_ineligible_no_shape_bytes += tally.reject_ineligible_no_shape_bytes;
		s_census_ineligible_not_loaded_bytes += tally.reject_ineligible_not_loaded_bytes;
		s_census_ineligible_media_bytes += tally.reject_ineligible_media_bytes;
		s_auto_reject_pending += tally.reject_pending;
		s_auto_reject_dwell += tally.reject_dwell;
		s_auto_reject_no_fit += tally.reject_no_fit;
		// Gate attribution (see log_promote_gate_attribution), mutually exclusive by construction:
		// dead_band is the hysteresis hold, determined once from the pressure snapshot before the
		// classification loop, but classification still scores every texture in every regime including
		// dead_band (see the scan-coverage comment above pressure_ok's declaration); only the admission
		// loop is skipped when form_candidates is false. no_demand covers "pressure known, nothing
		// under-resident this scan"; the raw_critical branch (s_auto_gate_raw_critical_suppressed)
		// applies only when real deficit existed for this scan's snapshot but raw_critical suppressed pool
		// formation for all of it. A !pressure_ok scan matches none of the three and is counted only in
		// scans_total (log_promote_gate_attribution's "remainder" term accounts for it).
		++s_auto_gate_scans_total;
		if (regime.dead_band)
			++s_auto_gate_can_grow_hysteresis;
		else if (pressure_ok && 0 == tally.promote_deficit_sum)
			++s_auto_gate_no_demand;
		else if (regime.raw_critical)
			++s_auto_gate_raw_critical_suppressed;
	}

	// Phase: REGIME LANE - derive the headroom/regime figures, populate the sweep snapshot, log them.
	void auto_scan_regime_lane(const AutoPressureSnapshot& pressure, bool pressure_ok, const AutoScanRegime& regime,
	    const AutoScanTally& tally, R5SweepRegimeSnapshot& regime_snapshot)
	{
		// --- REGIME LANE --------------------------------------------------------
		// Own throttle timer: either lane can dominate the tick pattern, as with
		// log_promote_gate_attribution/log_demote_gate_attribution. Not gated on -dxdebug itself
		// (DedicatedOnly, so it reaches only the dedicated log) and does not reuse do_periodic_log: that
		// flag's timestamp, last_pressure_log_frame, advances only inside `do_periodic_log &&
		// pressure_ok`, so while pressure is unavailable it would fire this line every scan tick instead
		// of every 1-5 s.
		//
		// Names the regime this scan classified into, plus its candidate/deficit counts and the
		// session-cumulative admission outcome counters, so a reader can tell apart:
		//   - "suppressed by regime" (suppressed_by below: dead_band holds the whole batch, or
		//     raw_critical drops every promote candidate before one forms, counted by
		//     s_auto_gate_raw_critical_suppressed)
		//   - "admitted and failed" (promotion_failures/demotion_failures, session totals: a real
		//     completion-drain failure)
		//   - "no demand" (promote_deficit_sum == 0 this scan)
		// which the reject_ineligible/pending/dwell/no-fit buckets cannot distinguish.
		//
		// raw_headroom/target_headroom are unclamped signed deltas (raw budget/target minus usage,
		// derived here), not AutoPressureSnapshot's raw_headroom_bytes/target_headroom_bytes, which are
		// floored at 0 for the admission math and would read 0 instead of the true negative overshoot.
		// Throttled on the engine clock by RenderDebug::Throttled (wrap-safe; a zero stamp means never
		// fired, so the first scan logs, and the load-phase scans are the ones worth seeing).
		// Computed unconditionally, ahead of the 2 s throttle below: regime_snapshot (populated right
		// after) needs this tick's values whether or not "VK vram regime:" prints this tick, and the
		// throttled block reuses these locals.
		LPCSTR regime_name = !pressure_ok ? "dead_band"
		    : regime.raw_critical ? "raw_critical" : regime.over_target ? "over_target" : regime.can_grow ? "can_grow" : "dead_band";
		LPCSTR suppressed_by = !pressure_ok ? "pressure_unavailable"
		    : regime.dead_band ? "dead_band"
		    : (0 == tally.promote_deficit_sum) ? "no_demand"
		    : regime.raw_critical ? "raw_critical"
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

		// Populates this tick's correlated-sweep snapshot (see R5SweepRegimeSnapshot) from the locals
		// above; flush_census, called later by the sweep-boundary check, reads it by reference.
		regime_snapshot.regime_name = regime_name;
		regime_snapshot.suppressed_by = suppressed_by;
		regime_snapshot.raw_headroom_bytes = raw_headroom_signed_bytes;
		regime_snapshot.target_headroom_bytes = target_headroom_signed_bytes;
		regime_snapshot.form_candidates = !!regime.form_candidates;
		regime_snapshot.promote_candidates = tally.promote_candidates;
		regime_snapshot.promote_deficit_sum = tally.promote_deficit_sum;
		regime_snapshot.demote_candidates = tally.demote_candidates;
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
			    regime.form_candidates ? "true" : "false", suppressed_by,
			    tally.promote_candidates, tally.promote_deficit_sum, tally.demote_candidates,
			    snap_promotion_requests, snap_promotion_publishes, snap_promotion_failures,
			    snap_demotion_requests, snap_demotion_publishes, snap_demotion_failures);
		}
	}

	void auto_scan_rank_pools(xr_vector<DemoteCandidate>& demote_pool, xr_vector<PromoteCandidate>& promote_pool)
	{
		// Rank each pool once, best candidate first. The admission loop below always takes the current
		// head of the lane it consults and never reorders past a blocked head to a cheaper one further
		// down, so visible-demand ranking stays authoritative however many actions one scan admits.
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
	}

	// Phase: bounded per-scan admission loop (demote / promote lanes against running budgets).
	void auto_scan_admit_ranked(const AutoPressureSnapshot& pressure, const AutoScanRegime& regime, u64 credit,
	    const xr_vector<DemoteCandidate>& demote_pool, const xr_vector<PromoteCandidate>& promote_pool,
	    u64& in_flight_bytes, u32& in_flight_count, LPCSTR& reason, u32 now, AutoScanAdmission& adm)
	{
		// --- Bounded per-scan admission loop --------------------------------
		//
		// Byte bounds for a promotion. Promoting by one mip prepends one new top level S0 (both
		// dimensions doubled) to the current total T, so new_total = T + S0. S0 is at most 4*S1, where
		// S1 is the current top level (area quadruples per level, and block-compression rounding only
		// makes a smaller mip relatively cheaper than the ideal ratio, never the reverse, above the 4x4
		// block floor); and S1 <= T, being one positive term of T. Therefore new_total <= 5*T for any
		// current mip count, and promote_bytes below prices a k-mip promotion at T*4^k, which bounds
		// new_total the same way. Two quantities fall out and answer different questions, recomputed for
		// each promote candidate the loop considers (never the whole pool):
		//
		//   candidate bytes = new_total     - the new image the worker allocates; charged against
		//                                     free-memory headroom, the fit hint and the in-flight pool cap
		//   growth bytes    = new_total - T - the net usage increase once the old image retires; charged
		//                                     against target headroom or demote credit
		//
		// The old image is already resident, so the driver's free-memory figure already excludes it: only
		// the new image must fit in what is free, and the pool cap counts only the new image the worker
		// builds (the quantity MarkCandidate reports for in-flight work). Charging old + new would count
		// the resident T against headroom twice and starve recovery; charging new_total against the
		// funding source would over-charge recovery by a whole T. The two figures must not be conflated.
		//
		// The loop repeats the same per-candidate decision (raw_critical: demote only; over_target:
		// credit-funded promote first, demote fallback; can_grow: headroom-funded promote only) against
		// running budgets that shrink with every real admission this scan, until an action/byte cap is
		// reached or every open lane is exhausted or blocked. A single pick per tick would serialize
		// recovery of a large under-resident backlog even when the standing worker pool has room for
		// several concurrent builds (see k_auto_actions_per_scan).
		auto pool_room_for = [&](u64 bytes)
		{
			return in_flight_count + 1 <= k_auto_candidate_pool_count &&
				in_flight_bytes < k_auto_candidate_pool_bytes &&
				bytes <= k_auto_candidate_pool_bytes - in_flight_bytes;
		};
		// Cost of a promotion from `from_skip` to `to_skip`: the new image is 4x per recovered mip.
		// out_candidate is the new image alone (what the worker allocates; the old image is already in the
		// driver's usage), out_growth is new minus old (net usage once the swap publishes).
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
			out_candidate = new_bytes;
			out_growth = new_bytes - current_bytes;
		};


		bool demote_lane_open = regime.must_demote && !demote_pool.empty();
		bool promote_lane_open = !regime.raw_critical && !promote_pool.empty();
		size_t i_promote = 0;
		u64 remaining_fit_hint = pressure.candidate_fit_hint_bytes;
		u64 remaining_raw_headroom = pressure.raw_headroom_bytes;
		u64 remaining_target_headroom = pressure.target_headroom_bytes;
		u64 remaining_credit = credit;

		u64 bytes_committed = 0; // requested (promote) + credited (demote-saved) bytes admitted this scan

		if (regime.form_candidates)
		{
		for (;;)
		{
			if (adm.actions_admitted >= k_auto_actions_per_scan)
				break;
			if (bytes_committed >= k_auto_scan_byte_budget_bytes)
			{
				adm.byte_cap_hit = true;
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

			if (regime.raw_critical)
			{
				// The driver is out of budget: relief only, never growth. No promote candidate was
				// collected in this regime.
				if (demote_lane_open)
				{
					const DemoteCandidate& cand = demote_pool[adm.i_demote];
					++adm.actions_attempted;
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
			else if (regime.over_target)
			{
				// Above the soft target while the driver is healthy: redistribution, not emergency relief.
				// A demanded texture recovers only after already-published demotions fund its net growth; a
				// demote admitted earlier this scan has not published, so it never inflates remaining_credit.
				if (promote_lane_open)
				{
					const PromoteCandidate& cand = promote_pool[i_promote];
					++adm.actions_attempted;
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
					const DemoteCandidate& cand = demote_pool[adm.i_demote];
					++adm.actions_attempted;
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
				// Under target with both headrooms clear: ordinary growth, no credit. The candidate's
				// transient bytes are checked against the reserve-padded raw headroom ("can this allocation
				// be made without crowding the next render-target reset"), the net growth against target
				// headroom ("does the steady state stay under the policy ceiling").
				if (promote_lane_open)
				{
					const PromoteCandidate& cand = promote_pool[i_promote];
					++adm.actions_attempted;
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

			// This candidate is resource-fit, but admitting it would push the scan past its own byte
			// budget: stop the whole loop (a scan-wide resource, not a per-lane one) rather than admit it
			// and notice the overshoot on the next iteration. The index is untouched: the candidate is
			// deferred, not consumed, so the next scan still ranks it. Overflow-safe: picked_commit_bytes
			// can be the saturating u64(-1) sentinel from the promotion byte-bound math, so this is a
			// subtraction-based comparison, never an addition that sentinel could wrap.
			if (bytes_committed >= k_auto_scan_byte_budget_bytes ||
				picked_commit_bytes > k_auto_scan_byte_budget_bytes - bytes_committed)
			{
				adm.byte_cap_hit = true;
				reason = "scan byte budget reached - remaining ranked candidate deferred to next scan";
				break;
			}
			string_path name;
			xr_strcpy(name, picked->cName.c_str());
			u32 admitted_generation = 0;
			const EAdmitResult admit_result = r5_vk_residency_admit(
				picked, name, picked_to_skip, picked_wanted, FALSE, picked_credit_earn, picked_credit_debit,
				&admitted_generation);
			// Ranked and locally fit, so consumed either way: a rare admission race (a concurrent Unload
			// flipped Unloading between ranking and here) can never retry the same stale candidate forever.
			// Only a real success below commits the running budgets.
			if (this_is_demote_pick)
			{
				++adm.i_demote;
				if (adm.i_demote >= demote_pool.size()) demote_lane_open = false; // pool exhausted, not a fit failure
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
					// The pick supplies a debit only after testing it against this iteration's running
					// snapshot above. The render thread is the sole controller writer, so no other auto
					// action can consume it between that test and this admission; clamp anyway as a
					// deterministic fail-safe against call-site changes.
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
			++adm.actions_admitted;
			bytes_committed += picked_commit_bytes;

			// Ranked-pool telemetry and the admit-side "admitted (gen %u)" detail accumulate into the
			// admission-event window declared above the admission loop. Not kept per event in the bounded
			// sample: the ranked pool size ("ranked %u"), already a session total via
			// s_auto_demote_candidates/s_auto_promote_candidates (VK_ResidencyTelemetry), and for promotes
			// the wanted skip and mip deficit, available on demand via `vk_residency status` and in
			// aggregate via the backlog fields on the "VK residency actions" log below.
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
				++adm.promotions_this_scan;
				adm.promoted_mips += picked_deficit;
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
	}

	// Phase: backlog / convergence telemetry and the ~1 Hz actions line.
	void auto_scan_publish_admission_telemetry(const xr_vector<DemoteCandidate>& demote_pool, u32 promote_deficit_sum,
	    const AutoScanAdmission& adm, bool do_periodic_log)
	{
		// Explicit backlog + estimated convergence, both scoped to this bounded batch (never a corpus
		// census; see k_auto_scan_batch for why the cursor does not see the identical texture set tick to
		// tick). Trend compares this scan's backlog with the previous scan's (s_prev_*_backlog):
		// negative means this pass' backlog fell, positive means it grew.
		const u32 demote_backlog = u32(demote_pool.size() - adm.i_demote);
		const u32 promote_backlog = (promote_deficit_sum > adm.promoted_mips) ? (promote_deficit_sum - adm.promoted_mips) : 0;
		const s32 demote_backlog_trend = s32(demote_backlog) - s32(s_prev_demote_backlog);
		const s32 promote_backlog_trend = s32(promote_backlog) - s32(s_prev_promote_backlog);
		s_prev_demote_backlog = demote_backlog;
		s_prev_promote_backlog = promote_backlog;

		// At this scan's own admit rate (mips of deficit actually resolved this pass), how many more
		// frames until `promote_backlog` would clear. 0 when there is no backlog or this scan admitted no
		// promotions to measure a rate from.
		u32 convergence_estimate_frames = 0;
		if (adm.promoted_mips > 0 && promote_backlog > 0)
		{
			const u32 scans_to_go = (promote_backlog + adm.promoted_mips - 1) / adm.promoted_mips;
			convergence_estimate_frames = scans_to_go * k_auto_tick_interval_frames;
		}
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			s_auto_actions_attempted += adm.actions_attempted;
			if (adm.byte_cap_hit)
				++s_auto_byte_cap_exhausted;
			s_auto_last_convergence_estimate_frames = convergence_estimate_frames;
			s_auto_last_demote_backlog = demote_backlog;
			s_auto_demote_backlog_trend = demote_backlog_trend;
			s_auto_last_promote_backlog = promote_backlog;
			s_auto_promote_backlog_trend = promote_backlog_trend;
		}
		if (do_periodic_log)
		{
			// Same ~1 Hz cadence and sink as the pressure gauge above: extends it with this scan's
			// admission-loop outcome instead of a second timer/log source. requests vs publishes
			// (VK_ResidencyTelemetry's aggregate) is the direct "does every admitted transition resolve"
			// check; a persistent gap means completions are not draining, not that requests vanished.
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
			    adm.actions_admitted, adm.promotions_this_scan, adm.actions_admitted - adm.promotions_this_scan,
			    adm.actions_attempted, u32(adm.byte_cap_hit),
			    promotion_requests, demotion_requests, promotion_publishes, demotion_publishes,
			    demote_backlog, demote_backlog_trend,
			    promote_backlog, promote_backlog == 1 ? "" : "s", promote_backlog_trend,
			    convergence_estimate_frames);
		}
	}

	// Phase: flush the admission-event window (own 5 s throttle).
	void flush_admit_window()
	{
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
		// Flush the admission-event window with its own 5 s wall-clock throttle (the cadence of the
		// census/alloc-attribution logs), independent of do_periodic_log's ~1 Hz "actions" line, so an
		// admission from any scan between "actions" lines is still represented.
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
	}

	// Phase: last-resort cold eviction under RAW critical pressure. True = evicted, the scan is done.
	bool auto_scan_emergency_evict(const EmergencyCandidate& best_emergency, u32 in_flight_count, u64 in_flight_bytes,
	    const AutoScanRegime& regime, const AutoPressureSnapshot& pressure, LPCSTR reason, u32 now)
	{
		// Last resort: only while raw driver pressure is critical, only once no admitted transition
		// happened this tick, only when a qualifying emergency candidate exists, and (fourth condition)
		// only while no residency worker or undrained completion is in flight (in_flight_count == 0 &&
		// in_flight_bytes == 0). That term is a safety gate, not an optimisation: an already-admitted
		// demote/promote build may be about to publish and retire the very image this branch would
		// cold-Unload out from under it, or may be mid-copy from the surface this branch would destroy,
		// and evicting anyway could race a publish/copy against Unload with no proof the in-flight work
		// has finished. Being over the soft physical target is deliberately not enough: unloading a cold
		// texture then would solve a policy-number overage by destroying quality/load work despite a
		// healthy driver budget. Unload runs with no lock held (no lock across Unload/request/upload);
		// `best_emergency.t` is kept alive by its own entry in `batch` (a strong ref_texture) for this
		// whole function, so the raw pointer captured during the scan is safe to call through.
		if (regime.raw_critical && 0 == in_flight_count && 0 == in_flight_bytes && best_emergency.t)
		{
			string_path ename;
			xr_strcpy(ename, best_emergency.t->cName.c_str());
			const u64 freed_bytes = best_emergency.bytes;
			const u32 freed_age = best_emergency.age;

			best_emergency.t->Unload();

			u32 eviction_number = 0;
			{
				xrCriticalSectionGuard guard(s_vk_residency_guard);
				// Stamped under the same lock apply_load's guarded getter reads
				// (r5_vk_residency_emergency_evicted_this_frame): no same-tick reload or request. Encoded
				// as now+1: CTexture::vk_emergency_evicted_frame (SH_Texture.h) reserves 0 for "never
				// evicted", and Device.dwFrame can legitimately be 0 early in a run, so storing it bare
				// would make an eviction at frame 0 indistinguishable from never-evicted, dropping both
				// apply_load's same-tick guard and r5_vk_residency_note_normal_load's post-reload dwell
				// stamp.
				best_emergency.t->vk_emergency_evicted_frame = now + 1;
				++s_auto_emergency_evictions;
				eviction_number = s_auto_emergency_evictions;
				s_auto_last_emergency_texture = ename;
				s_auto_last_emergency_bytes = freed_bytes;
				s_auto_last_emergency_frame = now;
				// Kept alongside the eviction: why no normal transition ran this tick is still useful
				// context for the status line.
				s_auto_last_no_action_reason = reason;
			}

			// The first few actions are main-visible; a long recovery can evict hundreds of cold
			// textures, so per-texture detail goes dedicated afterward with every 64th checkpoint
			// surfaced. Window summaries report the exact count.
			const ERendererLogVisibility vis = (eviction_number <= 8 || 0 == (eviction_number & 63))
			    ? ERendererLogVisibility::MainAndDedicated : ERendererLogVisibility::DedicatedOnly;
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, vis,
			    "VK residency auto: emergency cold-evicted '%s' (%u MB, idle %u frames) under RAW critical pressure "
			    "(raw free %u MB, raw headroom %u MB after %u MB reserve, fit-hint %u MB) - "
			    "no safe demotion candidate fit this tick",
			    ename, u32(freed_bytes >> 20), freed_age, u32(pressure.raw_free_bytes >> 20),
			    u32(pressure.raw_headroom_bytes >> 20), u32(pressure.reserve_bytes >> 20),
			    u32(pressure.candidate_fit_hint_bytes >> 20));
			vkGpuProfiler::NoteEmergencyEviction();
#if XR_PROFILER_ENABLED
			{
				char prof_msg[320];
				xr_sprintf(prof_msg, sizeof(prof_msg), "VK emergency VRAM eviction #%u: '%s' (%u MB, idle %u frames)",
				    eviction_number, ename, u32(freed_bytes >> 20), freed_age);
				PROF_MSG_C(prof_msg, 0xFF4444);
			}
#endif
			return true;
		}
		else if (regime.raw_critical && best_emergency.t)
		{
			// Deferred, not skipped: a qualifying emergency candidate exists and the driver is out of
			// budget, but the fourth gate condition (no residency worker/completion in flight) does not
			// hold; recovery already admitted may be about to publish or is mid-copy. Observational only: no
			// Unload happens here and control falls through to the trailing no-action reason below.
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			++s_auto_emergency_deferred_in_flight;
		}

		return false;
	}

	// --- Automatic controller: one throttled scan/rank/admit pass ------
	//
	// Called only from r5_vk_residency_tick, every k_auto_tick_interval_frames frames. The per-step
	// contract is the "Automatic controller overview" in this file's header.
	void r5_vk_residency_auto_scan()
	{
		PROF_EVENT("VK::ResidencyAutoScan", PROF_CAT(Streaming));
		// Reset, unload and teardown pause the controller through the residency stop/wait:
		// r5_vk_residency_stop_and_wait closes s_residency_tasks_admitted before draining, and
		// r5_vk_residency_admit refuses new work while it is closed. Checking it here too skips the
		// scan/rank work itself (including SnapshotTextures' creationGuard span) for the whole teardown
		// window instead of doing it only to have the admit call reject it.
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			if (!s_residency_tasks_admitted)
				return;
		}

		// Populated below, after the classification loop determines this tick's regime (see
		// auto_scan_regime_lane). Declared here so flush_census can take it by reference. A tick that
		// returns before the populate step leaves the default-constructed values, but flush_census is not
		// called on such a tick either, so a default snapshot never reaches the log line.
		R5SweepRegimeSnapshot regime_snapshot;

		xr_vector<ref_texture> batch;
		u32 now = 0;
		if (!auto_scan_take_batch(batch, now))
			return;

		const AutoPressureSnapshot pressure = r5_vk_residency_auto_pressure();
		// Scan coverage: the classification loop below is pure texture-state bookkeeping and never reads
		// `pressure`, so it needs no valid snapshot to run. pressure_ok gates only the
		// pressure-dependent decisions (regime classification, ranking, admission) further down; the
		// scan/census pass runs whenever SnapshotTextures hands back a non-empty batch, which guarantees a
		// full sweep within ceil(corpus/k_auto_scan_batch) ticks. Returning early here would drop the
		// batch from the sweep, because SnapshotTextures has already advanced the cursor and consumed this
		// tick's k_auto_scan_batch entries (the dead-band branch below has the same constraint).
		const bool pressure_ok = !!pressure.available;
		LPCSTR reason = pressure_ok ? nullptr
		    : "allocator not ready yet - scanned for census only, no actions this tick";

		u64 credit;
		{
			xrCriticalSectionGuard guard(s_vk_residency_guard);
			credit = s_auto_demote_credit_bytes;
		}

		const bool do_periodic_log = auto_scan_log_pressure_gauge(pressure, pressure_ok, credit, now);

		const AutoScanRegime regime = auto_scan_classify_regime(pressure, pressure_ok, credit, reason);

		// Ranked pools, not a single "best": the bounded admission loop walks each pool in rank order and
		// may admit several per scan, so ranking must survive past the first pick. A texture appears in at
		// most one pool (the over/under-resident branches are mutually exclusive), so no candidate can be
		// admitted twice from these pools alone; the admission loop's advancing index is the second,
		// independent guarantee.
		xr_vector<DemoteCandidate> demote_pool;
		xr_vector<PromoteCandidate> promote_pool;
		// Allocation-count only: both pools are bounded by this scan's batch (at most one candidate per
		// scanned texture, up to k_auto_scan_batch), so reserve upfront instead of growing via push_back.
		demote_pool.reserve(k_auto_scan_batch);
		promote_pool.reserve(k_auto_scan_batch);
		// Emergency last-resort candidate: a plain file texture, Idle, loaded, with no fresh demand and
		// stale well beyond both the "recently used" window and a full dwell period, collected in this same
		// pass so no second scan is needed. Ranked oldest first, then largest bytes, then lowest retention
		// priority (priority is always 0 here in practice; the tiebreak stays for completeness). Single
		// shot, unlike the pools above: a destructive last resort, gated on the whole controller pool
		// being empty, and never meant to fire more than once per scan.
		EmergencyCandidate best_emergency;

		AutoScanTally tally;

		// Snapshot the shared candidate pool before ranking: choosing a large candidate and rejecting it
		// afterward could miss a smaller admissible one and wrongly fall through to emergency eviction.
		// Mutable: the bounded admission loop advances these as it commits, so each pick is checked
		// against what this scan has already spent, not just what prior ticks left outstanding.
		u64 in_flight_bytes;
		u32 in_flight_count;
		auto_scan_snapshot_in_flight(in_flight_bytes, in_flight_count);

		auto_scan_classify_batch(batch, now, regime, tally, demote_pool, promote_pool, best_emergency);

		auto_scan_publish_tallies(tally, pressure_ok, regime);

		auto_scan_regime_lane(pressure, pressure_ok, regime, tally, regime_snapshot);

		// Sweep-boundary census publish. The cursor-empty check at the top of this function already fired
		// the "VK residency sweep #%u" summary before this batch was scanned (SnapshotTextures leaves the
		// cursor empty as soon as it hands back the sweep's last batch), so this call goes after the scan
		// loop, the first point where this batch's below-wanted/byte totals are folded in. Re-testing the
		// same condition is safe: nothing mutates s_scan_cursor between the two checks. This is the only
		// flush_census call site (!pressure_ok and dead_band do not return early; see the scan-coverage
		// comment above).
		if (!s_scan_cursor.size())
			flush_census(regime_snapshot);

		auto_scan_rank_pools(demote_pool, promote_pool);

		AutoScanAdmission adm;
		auto_scan_admit_ranked(pressure, regime, credit, demote_pool, promote_pool, in_flight_bytes, in_flight_count, reason, now, adm);

		auto_scan_publish_admission_telemetry(demote_pool, tally.promote_deficit_sum, adm, do_periodic_log);

		// Single emitter for every regime: dead_band and !pressure_ok do not return early (see the
		// scan-coverage comment above), so every scan reaching here has updated the gate counters
		// (raw-critical-suppressed/no-demand/dead_band in the accumulation block, credit-underfunded in the
		// over_target branch, the ineligible sub-buckets in the scan loop). Self-throttled on
		// Device.dwTimeGlobal, independent of do_periodic_log's frame cadence.
		log_promote_gate_attribution(regime.dead_band
		    ? " | this scan: hysteresis dead-band hold, no candidates formed"
		    : (!pressure_ok ? " | this scan: allocator not ready, census-only pass" : nullptr));
		log_demote_gate_attribution(pressure_ok, pressure);

		flush_admit_window();

		if (adm.actions_admitted)
			return; // this scan already admitted its bounded batch of transitions: never also emergency-evict
		if (auto_scan_emergency_evict(best_emergency, in_flight_count, in_flight_bytes, regime, pressure, reason, now))
			return;

		if (!reason)
			reason = regime.raw_critical
				? "raw budget critical, no emergency candidate qualified this batch"
				: (regime.over_target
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

// Emergency cold-eviction guard (contract: vkResidency.h and CTexture::vk_emergency_evicted_frame in
// SH_Texture.h), including the +1 encoding this comparison matches (0 reserved for "never evicted").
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
	// wanted_to_record == skip: a manual request's wanted mirrors its own requested skip, single-shot
	// (see r5_vk_residency_admit for why the automatic controller passes a different value).
	const EAdmitResult r = r5_vk_residency_admit(t, name, skip, skip, /*is_manual*/TRUE);
	return EAdmitResult::Rejected != r; // TRUE for Admitted or the already-at-skip no-op
}

// Counters the load-admission line prints, copied under s_vk_residency_guard and logged after release.
struct LoadAdmissionReport
{
	u32 total, degraded, degraded_mips;
	u32 promote_requests, promote_publishes, demote_requests, demote_publishes, stale_discards;
};

// The guarded half of r5_vk_residency_note_normal_load; the caller holds
// s_vk_residency_guard. Returns TRUE when `report` was filled because a
// load-admission line is due.
static bool r5_note_normal_load_locked(CTexture* t, u32 content_skip, u32 resident_skip, u32 original_mips,
                                       LoadAdmissionReport& report)
{
	bool report_due = false;
	if (0 == t->vk_residency.original_mips)
		t->vk_residency.original_mips = original_mips;
	t->vk_residency.requested_skip = content_skip;
	t->vk_residency.resident_skip = resident_skip;

	// --- Load-time admission telemetry (-dxdebug/-vkdebug gated, wall-clock throttled) ---------------
	// content_skip is what the texture's own LOD/reduce_lod_texture_list wanted; resident_skip also
	// folds in HeapPressureSkip's raw-pressure term (r5_load_dds, vkSH_Texture.cpp). resident_skip >
	// content_skip is therefore a load-time degradation: the texture was admitted blurrier than its
	// content asked because raw heap pressure was high at that instant, the failure mode
	// HeapPressureSkip (vkHW.cpp) targets. Plain statics, not Interlocked: this function runs under
	// s_vk_residency_guard, which already excludes every textures_load_tasks worker.
	++s_load_admission_total;
	if (resident_skip > content_skip)
	{
		++s_load_admission_degraded;
		s_load_admission_degraded_mips += (resident_skip - content_skip);
	}
	if (RenderDebug::Enabled())
	{
		// Device.dwTimeGlobal, not Device.dwFrame: this runs on a textures_load_tasks worker thread, and
		// dwFrame is unsafe to read cross-thread (see the eviction-dwell comment below). dwTimeGlobal is
		// read from a worker elsewhere in this file family already (r5_bump_fallback_note,
		// vkSH_Texture.cpp) to throttle a diagnostic to every few seconds; a torn or slightly stale read
		// only shifts the window by milliseconds. Plain static for the same under-guard reason as the
		// counters above.
		static u32 s_last_report_ms = 0;
		if (RenderDebug::Throttled(s_last_report_ms, 5000))
		{
			report = {s_load_admission_total, s_load_admission_degraded, s_load_admission_degraded_mips,
			          s_promotion_requests, s_promotion_publishes, s_demotion_requests, s_demotion_publishes,
			          s_stale_discards};
			report_due = true;
		}
	}
	// Idle default: mirrors requested_skip until an operator command or an auto tick computes a real
	// target (the placeholder contract of wanted_skip in SH_Texture.h).
	t->vk_residency.wanted_skip = content_skip;
	t->vk_residency.pending_skip = 0;
	// A normal load never races a Building/Unloading state: Load() reaches this call only once bLoaded
	// is about to go TRUE for the first time (or after Unload() reset the whole struct to Idle on a
	// reload), and admission refuses any texture not yet bLoaded, so state is always Idle here.
	t->vk_residency.state = CTexture::SVkResidency::Idle;

	// Emergency-eviction oscillation guard: controller dwell applies after a normal reload too. A reload
	// that followed an emergency cold-eviction (vk_emergency_evicted_frame nonzero, stamped under this
	// same lock by r5_vk_residency_auto_scan's emergency step) gets the controller's ordinary dwell
	// timer applied as if this reload were itself an auto transition; otherwise the next scan would see
	// a freshly reloaded texture with no dwell record and could pick it straight back off. One-shot:
	// consumed and cleared the first time a reload lands, so a later unrelated reload does not inherit a
	// stale eviction's dwell.
	//
	// Decodes the +1-encoded eviction-frame stamp instead of reading Device.dwFrame: this runs on a
	// textures_load_tasks worker thread (see vkResidency.h), and Device.dwFrame is a render-thread
	// global with no synchronization against s_vk_residency_guard, so reading it here would be a real
	// cross-thread race. A reload completes within a handful of frames of the eviction that triggered
	// it, so dwell measured from the eviction serves the same anti-oscillation purpose.
	if (t->vk_emergency_evicted_frame)
	{
		t->vk_residency.auto_last_transition_frame = t->vk_emergency_evicted_frame - 1;
		t->vk_emergency_evicted_frame = 0;
	}
	return report_due;
}

// Automatic-controller prerequisite (contract: vkResidency.h). O(1): `original_mips` is supplied by
// the caller (r5_load_dds's already-open blob), never re-derived, so no filesystem I/O runs under
// s_vk_residency_guard. The budget query and the log line, which take other locks, run after it is
// released.
void r5_vk_residency_note_normal_load(CTexture* t, u32 content_skip, u32 resident_skip, u32 original_mips)
{
	LoadAdmissionReport report{};
	bool report_due;
	{
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		report_due = r5_note_normal_load_locked(t, content_skip, resident_skip, original_mips, report);
	}
	if (!report_due)
		return;

	u64 admit_target = 0, admit_usage = 0, admit_raw_budget = 0;
	HWVK.DeviceLocalStreamingBudget(admit_target, admit_usage, &admit_raw_budget);
	const u32 target_percent = admit_target ? u32((admit_usage * 100) / admit_target) : 0;
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK load admission: %u normal loads, %u degraded at load (%u%%), %u extra mip-instances total "
	    "| usage %u MB vs effective target %u MB (%u%% used) "
	    "| session promote %u req/%u pub, demote %u req/%u pub, %u stale discard",
	    report.total, report.degraded,
	    report.total ? u32((u64(report.degraded) * 100) / report.total) : 0,
	    report.degraded_mips,
	    u32(admit_usage >> 20), u32(admit_target >> 20), target_percent,
	    report.promote_requests, report.promote_publishes, report.demote_requests, report.demote_publishes,
	    report.stale_discards);
}

// Contract: vkResidency.h (why this exists as a field read).
BOOL r5_vk_residency_snapshot(LPCSTR texture_name, VK_ResidencySnapshot& out)
{
	string_path name;
	xr_strcpy(name, texture_name);
	fix_texture_name(name);

	CTexture* t = DEV->FindTexture(name);
	if (!t)
		return FALSE;

	// Residency never admits these categories (see r5_vk_residency_admit), so the snapshot refuses
	// them the same way instead of reading a cached record never legitimately populated for them.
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
	// The refresh above is the only thing that can retire the zero sentinel for a texture no normal
	// load has bookkept, so a still-zero original_mips means no residency record to report (see
	// vkResidency.h for why that must not be answered with the struct's all-zero Idle default).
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
	// Name fixup is repeated only so failure messages name the same fixed-up name a successful line
	// would; the snapshot does its own and is the single place the guarded read lives.
	string_path name;
	xr_strcpy(name, texture_name);
	fix_texture_name(name);

	VK_ResidencySnapshot snap;
	if (!r5_vk_residency_snapshot(name, snap))
	{
		// The snapshot refuses an unknown name, a $user$ texture, a video/seq/gif texture and a
		// registered-but-untracked texture alike; only the message distinguishes them here, using the
		// same admission predicates as r5_vk_residency_snapshot, so this lookup stays local instead of
		// widening the snapshot's return. Message-only and console-only: a name that resolves here but
		// not inside the snapshot (or the reverse) costs only wording. FindTexture is a registry lookup
		// and touches no texture or residency state.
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
	// Three of the four completion outcomes (stale-generation discard, publish success, a credited
	// demotion's credit line) accumulate into render-thread-only statics here (tick() runs once per
	// frame from the render thread) and are reported as one periodic summary instead of a RendererLog
	// per drained entry. The fourth, a build failure, is rare (a texture build failing off-thread is
	// abnormal) and its reason string is load-bearing evidence, so it stays an individual Error,
	// MainAndDedicated RendererLog, decimated to dedicated-only past the first handful per session
	// (the emergency-eviction log's convention) so sustained failures (e.g. driver OOM) cannot flood
	// it. s_promotion_failures/s_demotion_failures (VK_ResidencyTelemetry) count every failure
	// exactly, and this window's promote/demote-failure counts summarise them.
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
	//	Hands back the credit a failed or discarded promotion's admission debited. Caller holds
	//	s_vk_residency_guard. Bounded by what was ever spent and by the cap, so a refund landing after
	//	the credit was cleared (usage back under target) cannot bank more than a promotion could have
	//	spent; the next scan clears it again if it is no longer needed.
	auto refund_spent_credit = [](u64 spent)
	{
		const u64 refund = _min(spent, s_auto_credit_spent_bytes);
		const u64 room = (s_auto_demote_credit_bytes < k_auto_credit_cap_bytes)
			? (k_auto_credit_cap_bytes - s_auto_demote_credit_bytes) : 0;
		s_auto_credit_spent_bytes -= refund;
		s_auto_demote_credit_bytes += _min(refund, room);
	};
	//	A build failure is reported after s_vk_residency_guard is released:
	//	logging may take the logger's lock, and this file never does that while
	//	holding the guard.
	struct FailureReport
	{
		shared_str name;
		u32 from_skip, to_skip, number;
		LPCSTR reason;
		ERendererLogVisibility vis;
	};
	xr_vector<FailureReport> failure_reports;
	for (Completion& c : drained)
	{
		CTexture* t = c.t._get();

		// Freshness check through publish-or-discard is one held span of s_vk_residency_guard (file
		// header). Holding it across CTexture::surface_set() (which spins only on the same texture's
		// flags.bLoading, a bounded CPU-only wait unrelated to this lock) is deliberate: it makes
		// "cancel" and "publish" for the same generation mutually exclusive instead of merely close in
		// time.
		xrCriticalSectionGuard guard(s_vk_residency_guard);
		++s_alloc_completions_window; // under s_vk_residency_guard (see the counter)

		if (t->vk_residency_generation != c.generation)
		{
			++s_stale_discards;
			// A newer request, an Unload or a stop_and_wait drain ran since this build was admitted:
			// never publish, whether the build succeeded or not. Benign and can be bursty during level
			// streaming/rapid texture cycling, so it accumulates into the completion-event window instead
			// of one RendererLog per discard; every discard increments the count and, for the first
			// k_completion_sample_cap distinct textures per window, the stale-vs-current generation pair
			// stays nameable.
			if (c.ok)
				TexturesVK.Release(c.candidate);
			refund_spent_credit(c.spent_credit_bytes);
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
			// A build failure is rare and its reason string is load-bearing evidence, so it stays
			// individually visible on Main+Dedicated for the first few failures this session and every
			// 64th afterward (the emergency-eviction log's decimation), as a safety valve against a
			// sustained failure storm (e.g. driver OOM). Every failure is counted exactly either way
			// (s_promotion_failures/s_demotion_failures and this window's counts).
			const ERendererLogVisibility vis = (fail_number <= 8 || 0 == (fail_number & 63))
			    ? ERendererLogVisibility::MainAndDedicated : ERendererLogVisibility::DedicatedOnly;
			refund_spent_credit(c.spent_credit_bytes);
			failure_reports.push_back(FailureReport{t->cName, c.from_skip, c.to_skip, fail_number,
			    c.fail_reason ? c.fail_reason : "?", vis});
			continue;
		}

		// Publish: surface_set AddRefs the candidate and Releases the old pSurface; the old image retires
		// through the timeline-based Release()/CollectGarbage() path (VK_TextureRegistry), as for any
		// texture reload. Dropping our creation ref afterward matches the contract "release candidate
		// creation ref after surface_set AddRef". invalidate_desc_cache is an explicit step on top:
		// surface_set's desc_update() already refreshes desc.Width/Height/MipLevels, but the contract
		// clears desc_cache as its own step, not as a side effect.
		TexturesVK.ClearCandidate(c.candidate);
		const BOOL demotion = c.to_skip >= c.from_skip;
		if (!demotion)
		{
			++s_promotion_publishes;
			// c.to_skip is what resident_skip is about to become (set below); wanted_skip is unmodified
			// by this publish, so this compares the transition's outcome against the current live demand
			// target, not a stale copy: a texture whose demand grew mid-flight correctly does not count
			// as "reached".
			if (c.to_skip <= t->vk_residency.wanted_skip)
				++s_promotion_reached_wanted;
		}
		else
			++s_demotion_publishes;
		t->surface_set((ID3DBaseTexture*)c.candidate);
		// The footprint the budget/eviction accounting reads (_GetMemoryUsage, _DumpMemoryUsage,
		// EvictStalledTextures) must follow the resident image, not the size it first loaded at.
		t->flags.MemoryUsage = c.mem_usage;
		t->invalidate_desc_cache();
		TexturesVK.Release(c.candidate);
		u32 credit_earned_kb_this_event = 0;
		if (demotion && c.published_demote_credit_bytes)
		{
			// A demotion's candidate has now replaced the old surface. Its exact steady-state saving
			// becomes recovery credit only here, never at admission while both images coexist. The old
			// image may stay timeline-retired for a few frames, so credit is a bounded steady-state
			// redistribution ledger, not a claim that VmaBudget::usage fell synchronously; every later
			// recovery still has to pass the current raw VMA fit check.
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
		// Publish success, plus (for a credited demotion) the credit banked above, accumulates into the
		// completion-event window declared at this function's top instead of one or two RendererLog calls
		// per publish: this is the high-volume success path, while the failure path above stays
		// per-event. Every publish increments a count and, for a credited demotion, the window's
		// credit-earned total; the first k_completion_sample_cap distinct textures per window keep their
		// exact resulting skip (and credit banked, for demotions) nameable.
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

	for (const FailureReport& f : failure_reports)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, f.vis,
		    "VK residency: '%s' skip %u -> %u failed (%s) [failure #%u this session]",
		    f.name.c_str(), f.from_skip, f.to_skip, f.reason, f.number);

	// Flush the completion-event window declared above this loop, with its own 5 s wall-clock throttle
	// (the cadence of the alloc-attribution block below and the census/admit-window logs), independent
	// of the alloc-attribution block's gate so a quiet window there does not suppress this summary.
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

	// Allocator-call attribution dump (what the counters do and do not measure: see their declaration
	// near s_alloc_admissions_window). -dxdebug/-vkdebug gated, wall-clock throttled like this file's
	// other periodic logs; window counters reset on print, so each line is "since the last line".
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_last_alloc_attrib_log_ms, 5000))
	{
		// Snapshot-and-zero under s_vk_residency_guard: s_alloc_admissions_window is written from
		// r5_vk_residency_admit, which a manual (console command) admission can call from a thread other
		// than this tick's, so a plain unlocked read+reset could lose or misattribute an admission.
		// Format and log after the guard is released ("never call RendererLog while holding the guard").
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

	// Automatic controller: throttled, and independent of whether this frame had completions to drain
	// (returning early on an empty completion queue would skip the scan on every frame with nothing
	// pending, the common case). A bounded k_auto_scan_batch-texture pass runs at most once every
	// k_auto_tick_interval_frames frames or k_auto_tick_interval_ms milliseconds, whichever elapses
	// first (see that constant for why the frame counter alone starved reclamation under load); never
	// per-draw. Both triggers are measured from the last scan and both reset when one fires, which
	// makes this "whichever elapses first" rather than "either": a modulo counter that kept running
	// would let a timer-triggered scan be followed a few frames later by a frame-triggered one, an
	// ambiguous cadence.
	static u32 s_auto_tick_frames = 0;
	//	Seeded from the first tick's own stamp, so startup cadence is governed by the frame counter
	//	rather than an instant time trigger against a zero baseline.
	static u32 s_auto_tick_last_ms = Device.dwTimeGlobal;
	const u32 tick_now_ms = Device.dwTimeGlobal;
	++s_auto_tick_frames;
	const bool tick_frame_due = (s_auto_tick_frames >= k_auto_tick_interval_frames);
	//	Unsigned modular subtraction: correct across a wrap of the millisecond clock with no UB.
	const bool tick_time_due = ((tick_now_ms - s_auto_tick_last_ms) >= k_auto_tick_interval_ms);
	if (tick_frame_due || tick_time_due)
	{
		s_auto_tick_frames = 0;
		s_auto_tick_last_ms = tick_now_ms;
		r5_vk_residency_auto_scan();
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
	// Level unload and device reset end the texture set the sweep was walking. The scan
	// runs on this same thread (the tick), so the sweep state needs no lock.
	reset_sweep_state();
	reset_admission_telemetry();
	// Outside the lock: blocks on residency_tasks' PPL worker threads, never on the caller's own prior
	// work (as r5_texture_tasks_stop_and_wait, vkResourceManager_Resources.cpp). On return every task
	// admitted before the flip above has run r5_vk_residency_build to completion (each worker's
	// PendingGuard clears only after it returns) and pushed exactly one completion, so draining
	// s_completions below covers every texture that was Building when admission closed.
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
		// Cancel: no further render-thread tick runs at this teardown point (level unload, device
		// shutdown, vid_restart reset), so this drain is the only chance to resolve "Building" back to a
		// sane state: reset descriptive fields and bump the generation, so status stops claiming a build
		// that will never run and a request admitted after the next resume() cannot collide with this
		// completion's generation.
		cancel_residency(c.t._get());
	}

	//	Final controller snapshot, a DedicatedOnly record (printed under -dxdebug/-vkdebug). After the
	//	wait+drain above: a snapshot at admission-close would still count in-flight workers/candidate
	//	bytes, while here every worker has finished and every completion is drained, so it is the true
	//	final state, logged before VMA/device teardown. stop_and_wait runs at every level unload and
	//	device reset as well as final shutdown, so a session can log several snapshots; the ordinal+frame
	//	tag makes each self-identifying (the log's last is the session-final state).
	static u32 s_stop_snapshot_ordinal = 0;
	string1024 status;
	r5_vk_residency_auto_status(status, sizeof(status));
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK residency auto (stop snapshot #%u @frame %u): %s",
	    ++s_stop_snapshot_ordinal, Device.dwFrame, status);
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

// `vk_residency auto` console status line (contract: vkResidency.h). Safe off the render thread: every
// getter r5_vk_residency_auto_pressure reads (HWVK/RenderTargetsVK/ConstantRingVK/TexturesVK) is
// guarded by its own owner, as r5_vk_residency_status is for SVkResidency.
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
		// requests/publishes are the manual+auto aggregate (VK_ResidencyTelemetry): the counters
		// r5_vk_residency_admit/r5_vk_residency_tick bump for every call, surfaced here so "does every
		// admitted request eventually publish" is readable without a second telemetry call.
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
		    "(swapchain=%u%s safety=%u; staging-growth=%u excluded - host memory; rt=%u excluded - already in usage) | "
		    "physical ceiling=%uMB live-budget default=%uMB -> effective target=%uMB%s target-headroom=%uMB | "
		    "fit-hint=%uMB VMA-slack=%uMB%s",
		    u32(pressure.usage_bytes >> 20), u32(pressure.raw_budget_bytes >> 20),
		    u32(pressure.raw_free_bytes >> 20), u32(pressure.raw_headroom_bytes >> 20),
		    u32(pressure.reserve_bytes >> 20), u32(pressure.swapchain_reserve >> 20),
		    pressure.swapchain_known ? "" : "(n/a)", u32(pressure.safety_margin >> 20),
		    u32(pressure.staging_growth_reserve >> 20), u32(pressure.rt_reserve >> 20),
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

	// Bounded-loop + backlog part (field semantics: VK_ResidencyTelemetry, vkResidency.h). requests vs
	// publishes lets "every admitted transition resolves" be checked directly: a persistent gap means
	// completions are not draining, not that requests vanished (r5_vk_residency_build always pushes
	// exactly one completion per admission, success or fail).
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

	// Scope labels: "pending" is the in-flight worker count (VK_ResidencyTelemetry::
	// pending_worker_textures' scope, not a total tracked/resident-texture count); "scan" is this pass'
	// cursor-resumed batch coverage, never a whole-corpus census.
	xr_sprintf(out, out_size,
	    "%s | actions: promote=%u demote=%u emergency-raw-only=%u emergency-deferred-in-flight=%u | "
	    "demote-credit=%uMB (earned=%uMB spent=%uMB cap=%uMB) | %s | %s | %s | "
	    "scan: examined=%u eligible=%u demote-cand=%u recover-cand=%u deficit=%u mip%s | "
	    "reject: ineligible=%u pending=%u dwell=%u no-fit=%u | no-action='%s'",
	    pressure_part, auto_promotions, auto_demotions, emergency_evictions,
	    emergency_deferred_in_flight,
	    u32(credit >> 20), u32(credit_earned >> 20), u32(credit_spent >> 20), u32(k_auto_credit_cap_bytes >> 20),
	    transition_part, emergency_part, loop_part,
	    scanned, eligible, demote_candidates, promote_candidates, last_promote_deficit_sum,
	    last_promote_deficit_sum == 1 ? "" : "s",
	    reject_ineligible, reject_pending, reject_dwell, reject_no_fit,
	    no_action_reason ? no_action_reason : "n/a");
}
