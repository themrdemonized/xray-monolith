// SSS24 / 3DSS scope inputs on R5: the `$user$scene_final`, `$user$upscaled_pos` and
// `$user$upscaled_heat` targets the 3DSS reticle shaders sample (models_scope_reticle*.s:
// s_prev_frame, s_position, s_heat), and the temporal upscaled_pos history pair. The
// upscaled_pos/upscaled_heat pair is also what R4 binds as s_position/s_heat in the night
// vision, heat vision and fake scope stages under o.ssfx_core.
//
// Every function is a cheap no-op when the module is gated off (not ssfx_core, or neither the 3DSS
// scope shaders nor the ssfx_upscale_pos shader pair are installed): nothing is created, no VRAM,
// no per-frame work.
#pragma once

class CRT;

// From CRenderTarget::Create (outside BeginFrame: no clears are recorded here, see prime()).
// scene_fmt is rt_scene's format so the scene copy matches it. False when gated off or a
// target failed to create (everything stays a no-op then).
bool r5_ssfx_scope_create(u32 w, u32 h, D3DFORMAT scene_fmt);

// True when this install's 3DSS reticle shaders bind `$user$scene_final` (the SSS24 signature;
// SSS23 packs share o.ssfx_core but still sample `$user$generic2` / `$user$generic_temp`).
// Cached content probe, cheap per call. False without o.ssfx_core.
bool r5_ssfx_scope_has_scene_final();

// From CRenderTarget::Destroy, after the textures that bind these targets are released.
void r5_ssfx_scope_destroy();

// Once per frame from CRenderTarget::phase_frame_begin() after BeginFrame, before any draw:
// zero-fills the targets the first time (and again after create/destroy) so no shader ever
// samples them in UNDEFINED layout. Cheap when already primed or gated off.
void r5_ssfx_scope_prime();

// Only while a 3DSS reticle is queued, before the reticle draw (between steps 2 and 3 of
// phase_3DSSReticle): refreshes scene_final (copy of rt_scene), upscaled_pos and
// upscaled_heat (copies of rt_Position / rt_Heat, or the temporal blend of them with last
// frame's when the install ships ssfx_upscale_pos and its pack shader; skipped when
// r5_ssfx_upscale_frame already refreshed them this frame). Closes the open
// render scope and invalidates the staged RT bindings, so the caller must set its render
// targets afterwards. hudfull_valid: the full-resolution HUD pass wrote rt_ssfx_taa this
// frame, which the temporal pass samples as s_fullres_hud; without it only copies run.
void r5_ssfx_scope_prepare(bool hudfull_valid);

// R4's phase_ssfx_upscale_pos slot (o.ssfx_core only), once per rendered frame whether or not a
// reticle is queued: the temporal upscaled_pos/upscaled_heat blend on a main-camera frame, plain
// copies of rt_Position/rt_Heat on an SVP frame. A no-op unless the install ships the
// ssfx_upscale_pos shader pair and the module came up with it. Closes the open render scope and
// invalidates the staged RT bindings. hudfull_valid as for r5_ssfx_scope_prepare.
void r5_ssfx_upscale_frame(bool hudfull_valid);

// The targets the night vision, heat vision and fake scope stages bind as s_position / s_heat
// under o.ssfx_core. Null when r5_ssfx_upscale_frame is not the per-frame producer (the caller
// then binds rt_Position / rt_Heat, as R4 does without the module). Valid until
// r5_ssfx_scope_destroy.
CRT* r5_ssfx_upscaled_pos();
CRT* r5_ssfx_upscaled_heat();
