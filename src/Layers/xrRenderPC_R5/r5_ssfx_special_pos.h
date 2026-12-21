// SSS24 special position buffer on R5: `$user$ssfx_pos_special` (R4's rt_ssfx_pos_special) and the
// full-screen pass that fills it. Counterpart of R4's CRenderTarget::phase_ssfx_special_pos
// (r4_rendertarget_phase_ssfx.cpp).
//
// Output per pixel: float4(ssfx_pack_float2_f16(normal), Pdepth_noHUD, P.z, MatID), read by name as
// `s_pos_special` (smp_nofilter Sample/Load) in ssfx_sss, ssfx_sss_ext and ssfx_ao through
// screenspace_shadows.h. Without it those three read the 1x1 stand-in, every depth tap is 0, and
// SSS contact shadows and SSFX AO contribute nothing. The target must be A16B16G16R16F: the packed
// normal is a half-float bit pattern.
//
// The shader is the Lua script r3\ssfx_special_pos.s (begin("stub_screen_space", "ssfx_special_pos"),
// s_position = $user$position, s_position2 = $user$accum, s_mat_id = $user$ssfx_motion_vectors),
// created by name like R4 does. Only SSS24 ships it; an SSS23 install has ssfx_core but no such script.
//
// Gating: RImplementation.o.ssfx_core, r3\ssfx_special_pos.ps and r3\ssfx_special_pos.s present in
// $game_shaders$, and the script library holding "ssfx_special_pos". When any is missing the module
// creates nothing and every function below is a cheap no-op.
//
// Lifecycle (single owner): create from CRenderTarget::Create(), destroy from CRenderTarget::Destroy();
// the resource manager's reset destroys and recreates the target through those, so there is no
// release hook. Create runs outside BeginFrame and records no GPU work: the first clear is prime().
//
// Pre-HUD Position snapshot: pos_special's `.y` (Pdepth_noHUD) is read from `s_position2.z`, and
// `s_position2` is `$user$accum`. As in R4's CRender::Render, rt_Accumulator receives a copy of
// rt_Position before the HUD weapon is drawn, so that depth excludes the weapon.
// CRenderTarget::gbuffer_prehud_snapshot records the copy (called from
// CRender::render_gbuffer_hud_lods, after the dynamic and particle G-buffer draws and before the HUD).
// Only rt_Accumulator.z is consumed. The accumulator is scratch at that point: phase_accumulate
// re-clears it before the first light (m_accum_cleared_frame), so the draw below must run before that
// clear (it does, in the R5P_ssfx_data block of CRender::render_gbuffer_finish).
//
// The snapshot and r5_ssfx_special_pos_draw() must be paired on the same frame: the accumulator holds
// last frame's light accumulation until the snapshot overwrites it, so a draw on a frame without a
// snapshot writes that garbage into `.y`. gbuffer_prehud_snapshot returns TRUE only when the copy was
// recorded, and the draw runs only then. Take the snapshot only when r5_ssfx_special_pos_active();
// otherwise it is a wasted full-target read and write and a needless scope break.
#pragma once

class CRT;

// Creates the A16B16G16R16F w x h target `$user$ssfx_pos_special` and its shader when the module's
// gate holds. Returns true when the module is active afterwards; false (and nothing created, no
// VRAM) when gated off or on failure, logged once. Idempotent after a successful create. Call from
// CRenderTarget::Create(), outside BeginFrame.
bool r5_ssfx_special_pos_create(u32 w, u32 h);

// Releases the shader, the quad geometry and the target, and resets the primed flag. Safe when
// nothing was created. Call from CRenderTarget::Destroy().
void r5_ssfx_special_pos_destroy();

// One-time zero fill of the target (all mips) so it is never sampled in UNDEFINED layout (the
// first frames, a dry level before the first draw). Needs a frame being recorded: a no-op unless
// FrameLoopVK.m_frame_valid, and cheap once primed. Call once per frame from
// CRenderTarget::phase_frame_begin() after BeginFrame, before any draw; the draw also primes.
void r5_ssfx_special_pos_prime();

// Runs the full-screen pass into the target: RT0 = pos_special, the other three colour slots null,
// no depth. Reads the G-buffer Position, the pre-HUD snapshot in rt_Accumulator and the motion
// vectors' material id. Restores the staged render targets, scissor and viewport override it
// found. Call from the R5P_ssfx_data block, on frames that took the pre-HUD snapshot.
void r5_ssfx_special_pos_draw();

// The target, null when the module is gated off.
CRT* r5_ssfx_pos_special();

// True when the target and its shader exist, i.e. when CRenderTarget should do the pre-HUD copy.
bool r5_ssfx_special_pos_active();
