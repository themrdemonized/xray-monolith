// Shader bus pixel passes on R5 (ShaderBus::register_pass with `ps`): full-screen passes a
// script runs at one of five points of the frame into its own targets. Counterpart of
// R4's rendertarget_phase_bus.cpp (CBlender_bus_pass, bus_passes_update,
// CRenderTarget::phase_bus), restricted to what the Vulkan backend supports.
//
// Supported: pixel passes that write the owner's bus targets (up to 4 outputs, blend
// none/add/alpha, rect, runs, pingpong, svp, pass_time), inputs by texture name,
// `Texture2D bus_<id>` / `bus_<id>_prev` reads, mip chains on outputs, and `s_image` (the
// scene before the pass) at the `scene` and `post` stages.
//
// Also supported: single-output engine-target writers, each only at the stage the registry
// takes it at (shader_bus.cpp bus_pass_refusal):
//   "albedo" at gbuffer   -> rt_Color, alpha (the gloss) kept
//   "light"  at lighting  -> rt_Accumulator, blend add or alpha, alpha (the specular) kept on alpha
//   "heat"   at scene     -> rt_Heat
//   "scene"  at scene     -> rt_scene (the combined scene before the bloom)
//   "scene"  at post      -> rt_pp (the image the actor post-process presents)
// A writer cannot repeat (pingpong) and cannot take the target it writes as an input
// (`$user$albedo`, `$user$accum`, `$user$heat`, `$user$generic0`, `$user$pp`); `s_image` is the
// copy of the scene before the pass and is fine.
//
// Compute passes (`cs`, registered once ShaderBus::enable_gpu_lanes is on, see r5_device_render.cpp):
// the shader declares each output as `RWTexture2D<T> bus_<id>` (a target of the owner, written at
// level 0, any mip chain rebuilt after each run) or, as its only output, a buffer lane of the
// owner as `RWBuffer<float4>` (float lane), `RWBuffer<uint4>` or `RWBuffer<uint>` (uint lane, the
// scalar form needs no annotation: the shader shim gives an unannotated RWBuffer<T> the one
// storage format its type has, here r32ui; an explicit [[vk::image_format]] is kept as written).
// UAVs sit at u0 to u7 of the compute stage (found by
// r5_vk_resource_index_is_uav / _decompose). A UAV a shader declares without an
// [[vk::image_format]] needs the device's unformatted storage image access; a declared one must
// match the target's format. The dispatch covers the first output's size in groups of `group`, a
// buffer lane one thread per row, a `grid` the grid, `indirect = { lane, row }` the group counts
// of that row of a uint buffer lane of the owner (CBackend::ComputeIndirect); `runs` repeats the
// dispatch, each seeing the one before. A pass whose buffer, args row or output target does not
// exist yet skips that run. Compute passes cannot write the scene, albedo, light or heat.
//
// Refused with a status reason, never silently skipped: a compute pass whose shader file or UAVs
// do not fit the contract above, a buffer lane the device cannot write as a storage texel buffer
// with atomics (r5_bus_buffers_gpu_supported), a pass that reads its own output.
//
// Stages, and where R5 runs them (r5_scene.cpp):
//  frame     after Target->phase_frame_begin, before the frame's first draw
//  gbuffer   after the rain, before the SSFX SSS passes
//  lighting  after the volumetric blur, before the SSAO/AO/IL passes and the combine
//  scene     after forward draws and volumetrics, before the bloom
//  post      after the final combine and the lens flares, before the actor post-process
//            (R4's slot). The image is rt_pp: a frame with a post pass that reads s_image or
//            writes "scene" routes the final combine through rt_pp (CRenderTarget::pp_begin).
#pragma once

// Once per frame from CRenderDeviceRenderR5::Begin(), after r5_bus_targets_update: rebuilds
// the per-stage pass lists when the registry moved (compiles the pass shaders) and keeps the
// scene scratch for `s_image` alive while a pass reads it.
void r5_bus_passes_update();

// Drops every pass shader and the scene scratch, so none outlives a reset or the device. The
// next Begin rebuilds them.
void r5_bus_passes_release();

// True when an enabled post-stage pass needs the post image (reads s_image or writes "scene"),
// so the final combine must write rt_pp this frame. Valid after r5_bus_passes_update.
bool r5_bus_post_needs_image();

// Runs the enabled passes of one ShaderBus::pass_stage into their targets, then puts the
// render-target binding back as it found it. A stage with no pass costs one empty-vector test.
void r5_bus_phase(u32 stage);
