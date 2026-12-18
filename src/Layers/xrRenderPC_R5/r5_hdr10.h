// HDR10 half-resolution bloom and lens flare on R5: port of R4's phase_hdr10_bloom /
// phase_hdr10_lens_flare (r4_rendertarget_phase_hdr10_bloom.cpp, ..._lens_flare.cpp) and of the
// blenders behind them (blender_hdr10_bloom.cpp, blender_hdr10_lens_flare.cpp).
//
// Where R5 differs from R4:
//  - R4 copies rt_Color into rt_Generic_0, samples that, and writes back to rt_Color. R5's
//    combine_2 draws the swapchain or, when CRenderTarget::pp_begin claims the frame, rt_pp, and
//    phase_pp reads rt_pp. So both phases work on rt_pp: rt_pp is copied into a scene-sized
//    scratch this module owns (`$user$hdr10_scene`, the format of rt_pp), the shaders sample
//    that scratch as `s_hdr10_game`, and the result is drawn back into rt_pp. The scratch is NOT
//    rt_scene: rt_scene is `$user$generic0`, the source of the post-process chain and of
//    CaptureFrameHistory, so overwriting it with the post-combine image would feed those a
//    different image.
//  - Both phases only run on a frame whose image is in rt_pp (CRenderTarget::PostImageInPP()).
//    The wiring must therefore make pp_begin claim the frame while o.dx11_hdr10 is set; a frame
//    that is not claimed is skipped (one log line per session).
//
// Shaders (r3\, compiled through CBlender_Compile over stub_screen_space, element rule of R4):
//   bloom:  hdr10_bloom_downsample, hdr10_bloom_blur, hdr10_bloom_upsample
//   flare:  hdr10_lens_flare_downsample, hdr10_lens_flare_fgen, hdr10_lens_flare_blur,
//           hdr10_lens_flare_upsample
// Each family compiles on first use of its phase; a compile failure disables that effect for the
// session (logged once) and the frame keeps the unprocessed image.
//
// All state is module-global; nothing is added to CRenderTarget.
#pragma once

class CRenderTarget;

// Creates rt_HDR10_HalfRes[2] (`$user$hdr10_halfres0/1`, width/2 x height/2, A16B16G16R16F) and
// the full-size scratch copy of rt_pp. Call from the HDR10-on branch of target init, AFTER
// rt_pp is created. Records nothing (runs outside BeginFrame). Safe to call again: it destroys
// what it made before.
void r5_hdr10_create_targets(CRenderTarget& t);

// Releases the shaders, the quad geometry and the targets, in that order. The shaders hold the
// targets' textures by name, so call it before the CRenderTarget's own targets go.
void r5_hdr10_destroy_targets(CRenderTarget& t);

// R4's phase_hdr10_bloom: Karis-average downsample into the half-res pair, ps_r4_hdr10_bloom_
// blur_passes alternating blur pairs, lerp-upsample into rt_pp. Needs a frame recording, the
// image in rt_pp and HWVK.hdr10_active(); a no-op otherwise, and when ps_r4_hdr10_bloom_on is 0.
// Closes the open rendering scope and puts the caller's staged targets back.
void r5_hdr10_phase_bloom(CRenderTarget& t);

// R4's phase_hdr10_lens_flare: threshold downsample, ghost/halo feature generation,
// ps_r4_hdr10_flare_blur_passes blur pairs, additive upsample into rt_pp. Same gates as the
// bloom, with ps_r4_hdr10_flare_on.
void r5_hdr10_phase_lens_flare(CRenderTarget& t);
