// SSS24 special position buffer on R5: `$user$ssfx_pos_special` (R4's rt_ssfx_pos_special) and
// the full-screen pass that fills it. Counterpart of dev-mt's CRenderTarget::phase_ssfx_special_pos
// (r4_rendertarget_phase_ssfx.cpp) and its `s_ssfx_special_pos.create("ssfx_special_pos")`.
//
// Output per pixel: float4(ssfx_pack_float2_f16(normal), Pdepth_noHUD, P.z, MatID), read by name
// as `s_pos_special` (smp_nofilter Sample/Load) in ssfx_sss, ssfx_sss_ext and ssfx_ao through
// screenspace_shadows.h. Without it those three read the 1x1 stand-in and every depth tap is 0, so
// SSS contact shadows and SSFX AO contribute nothing. The target must be A16B16G16R16F: the packed
// normal is a half-float bit pattern.
//
// The shader is the Lua script r3\ssfx_special_pos.s (begin("stub_screen_space",
// "ssfx_special_pos"), s_position = $user$position, s_position2 = $user$accum,
// s_mat_id = $user$ssfx_motion_vectors), created by name like R4 does. Only SSS24 ships it; an
// SSS23 install (EFP/Zona/ROMEO/older GAMMA) has ssfx_core but no such script.
//
// Gating (all must hold, else the module creates nothing and every function below is a cheap
// no-op): RImplementation.o.ssfx_core, r3\ssfx_special_pos.ps and r3\ssfx_special_pos.s present in
// $game_shaders$, and the script library holding "ssfx_special_pos".
//
// Lifecycle (single owner): create from CRenderTarget::Create(), destroy from
// CRenderTarget::Destroy(). The resource manager's reset_begin/end already destroys and recreates
// the target through Create/Destroy, so there is no release hook. Create runs outside BeginFrame,
// so it records no GPU work: the first clear is prime().
//
// ---------------------------------------------------------------------------------------------
// Wiring: the pre-HUD Position snapshot (CRenderTarget::gbuffer_prehud_snapshot)
// ---------------------------------------------------------------------------------------------
// pos_special's `.y` (Pdepth_noHUD) is read from `s_position2.z`, and `s_position2` is
// `$user$accum`. R4 fills rt_Accumulator with a copy of rt_Position BEFORE the HUD weapon is drawn
// so that depth excludes the weapon (r4_R_render.cpp:242, inside the scene phase):
//
//     Details->Render();
//     if (o.ssfx_core) CopyResource(rt_Accumulator <- rt_Position);   // the snapshot
//     r_dsgraph_capture_hud(); r_dsgraph_render_hud(); r_dsgraph_render_lods(true, true);
//
// What the snapshot is: a whole-image copy rt_Position -> rt_Accumulator (same extent, both
// A16B16G16R16F). Only rt_Accumulator.z is consumed. The accumulator is scratch at this point of
// the frame: phase_accumulate re-clears it before the first light (m_accum_cleared_frame, reset in
// phase_scene_begin), so nothing of the lighting is lost, and the draw below MUST run before that
// clear (it does: R5P_wmarks .. R5P_rain, before the SSS passes and the light loop).
//
// R5 position: CRender::Render (r5_scene.cpp), after render_scene_particles_gbuffer / phase_occq and
// Details->Render(), before the R5P_hud block.
//
// Implementation contract:
//  1. Do it only when RImplementation.o.ssfx_core && r5_ssfx_special_pos_active() (otherwise it is a
//     wasted 29.5 MB read+write at 2560x1440 and a needless scope break), only when
//     FrameLoopVK.m_frame_valid and the command buffer is non-null. Bail out BEFORE closing the
//     scope when it cannot run.
//  2. Close the open G-buffer scope: RenderScopeVK.End(cmd) + RCache.invalidate_RT() (this is what
//     r5_rt_close_scope() does). The depth snapshot for 3DSS (scope_3D_fake_enabled) shares the same
//     break: do both transfers inside one End/reopen pair.
//  3. RenderTargetsVK.CopyColor(cmd, (VkImageView)rt_Position->pRT, (VkImageView)rt_Accumulator->pRT).
//     rt_Position is still an attachment layout-wise and CopyColor uses the tracked layout, which
//     is valid mid-G-buffer. CopyColor may decline (sample count, format mismatch): log once and
//     carry on, the draw then reads stale accum.z (a degraded, not a corrupt, buffer).
//  4. ALWAYS reopen the exact G-buffer set afterwards, even when a copy declined or the depth
//     snapshot was skipped: RCache.invalidate_RT(); set_RT(rt_Position,0); set_RT(rt_Color,1);
//     set_RT(rt_Heat,2); set_RT(rt_MotionVectors,3); set_ZB(rt_Depth->pZRT); set_RT_apply().
//     (copy the block at the end of scope3dss_tempzb_update). invalidate_RT is load-bearing: the
//     raw End bypassed RCache, so without it set_RT_apply early-outs, no scope reopens and every
//     following G-buffer draw (the HUD weapon first) is silently skipped. The reopen is LOAD, so
//     the G-buffer contents so far survive.
//  5. The snapshot and r5_ssfx_special_pos_draw() must be paired on the same frame. The accumulator
//     holds last frame's light accumulation until the snapshot overwrites it, so a draw on a frame
//     without a snapshot writes that garbage into `.y`. Draw only on frames that took the snapshot
//     (the scope/SVP frames included, as R4 has no SVP gate).
// ---------------------------------------------------------------------------------------------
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
// found. Call between the R5P_wmarks block and R5P_rain, on frames that took the pre-HUD snapshot.
void r5_ssfx_special_pos_draw();

// The target, null when the module is gated off.
CRT* r5_ssfx_pos_special();

// True when the target and its shader exist, i.e. when CRenderTarget should do the pre-HUD copy.
bool r5_ssfx_special_pos_active();
