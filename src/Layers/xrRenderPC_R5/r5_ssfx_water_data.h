// SSS24 water data targets on R5: the rain ripple simulation and the two-pass water waves.
// Counterpart of CRenderTarget::phase_ssfx_rain_ripples and phase_ssfx_water_waves in R4
// (r4_rendertarget_phase_ssfx.cpp, rendertarget_phase_blur.cpp).
//
// Targets (all names are the r2_types.h ones, so shaders bind them by name):
//   $user$ssfx_rain_ripples       512x512 G16R16F, full mip chain   (s_rainsplash)
//   $user$ssfx_rain_ripples_prev  512x512 G16R16F, 1 mip            (simulation state)
//   $user$ssfx_water_waves_tmp    256x256 A8R8G8B8, 1 mip           (height, SSS24 only)
//   $user$ssfx_water_waves        256x256 A8R8G8B8, full mip chain  (normals, SSS24 only)
//
// Every part gates on its own shader files, not on o.ssfx_core alone (SSS23 shares it):
//   ripples  o.ssfx_water && r3\ssfx_rain_ripples.ps && r3\ssfx_rain_ripples_build.ps
//   waves    o.ssfx_water && r3\ssfx_water_waves.ps  && r3\ssfx_water_waves_build.ps
// A part whose probe fails creates nothing and its calls are cheap no-ops. Without the waves build
// shader (SSS23) the module does not own the waves: r5_ssfx_water_waves_owned() is false, the module
// never touches $user$ssfx_water_waves, and CRenderTarget keeps its own single-pass path and 512x512
// target. When the waves are owned CRenderTarget must not create its own `$user$ssfx_water_waves` (the
// resource manager hands back the first CRT registered under a name, whatever its size); it asks
// r5_ssfx_water_waves_owned() right after _create and skips that target, its init requirement and its
// pp-route waves draw.
//
// Lifecycle: _create from CRenderTarget::Create, _destroy from CRenderTarget::Destroy after the texture
// lists that bind the module's targets are freed. The resource manager's reset_begin/reset_end go
// through those two.
//
// Contents: the CRTs come back undefined, so _prime clears every target once; CRenderTarget::
// phase_frame_begin calls it after BeginFrame, before any draw (_create runs outside a frame and cannot
// clear). A target is never sampled in UNDEFINED layout, including dry-weather frames where the ripple
// pass does not run.
#pragma once

// Creates the targets and shaders the probes allow, `w` and `h` being the render size. Returns
// true when at least one part is active. Safe to call again after _destroy.
bool r5_ssfx_water_data_create(u32 w, u32 h);

// Frees the shaders, then the targets. Safe with nothing created.
void r5_ssfx_water_data_destroy();

// One-time clear (all mips) of every target, once the frame is open (FrameLoopVK.m_frame_valid).
// Does nothing and stays unprimed outside a frame, so calling it every frame start is correct.
void r5_ssfx_water_data_prime();

// One simulation step of the rain ripples, then the ripple normals and their mip chain. Runs
// only while the current environment's rain_density >= EPS_L (like R4, the old contents stay
// otherwise). Closes any open rendering scope; leaves the caller's staged render targets
// bound again. Call inside the o.ssfx_water && !SVP block.
void r5_ssfx_rain_ripples();

// The two-pass waves (height into _tmp, normals with their mip chain into the waves target).
// A no-op unless r5_ssfx_water_waves_owned(). Same state contract as r5_ssfx_rain_ripples.
void r5_ssfx_water_waves();

// The `$user$ssfx_rain_ripples` texture when this module owns the ripple target (ripples on),
// else nullptr. For consumers that sample it by name-independent binding (the mounted rain patch's s_water).
class CTexture;
CTexture* r5_ssfx_rain_ripples_texture();

// True when the module's two-pass waves path is active, so CRenderTarget must skip its own
// single-pass path and target. False (nothing created) when the waves build shader is absent.
bool r5_ssfx_water_waves_owned();

// Offers the passes the ripple and wave draws will run (each element into its own target, as the
// draws above set them up) to CRender::PrewarmPipelines, so their pipelines compile at level load
// and not in the first rainy or water frame. Emits nothing for a part that is off.
struct R5PrewarmPassDesc;
using R5PrewarmEmitFn = void (*)(const R5PrewarmPassDesc& desc, void* ctx);
void r5_ssfx_water_data_collect_prewarm(R5PrewarmEmitFn emit, void* ctx);
