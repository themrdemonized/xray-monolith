// UI3D icon atlas on R5 (R4's CRender::*UI3DIconAtlas, r4_R_render.cpp).
//
// xrGame's CUI3dStatic::PrepareAtlas packs every visible 3D icon into one shelf-packed texture
// (`$user$ui_3d_icons`) and then draws that texture as plain 2D UI. The icons themselves go
// through the same queue the direct path uses (CRender::m_ui3d_queue); only where they draw
// differs: into a private colour/depth pair instead of the frame's own target.
//
//   $user$ui_3d_icons_raw    icons drawn here (RGBA8, cleared to transparent black each atlas)
//   $user$ui_3d_icons_depth  their depth/stencil
//   $user$ui_3d_icons        the sharpen + drop-shadow postprocess of `raw` ("ui_icons_pp"),
//                            the texture the UI samples
//
// All three are 1x: R4's r4_atlas_msaa multisampled `raw` and resolved it, which this backend
// does not do. Allocation follows `ps_r4_atlas` / `ps_r4_atlas_width` / `ps_r4_atlas_height`
// as they stand when the render target is created (boot, vid_restart); `ps_r4_atlas_resolution`
// is the live icon scale and is only reported. A stock install (r4_atlas 0) creates nothing.
//
// Lifetime: create/destroy run with CRenderTarget::Create/Destroy, so a device reset or
// vid_restart rebuilds the targets through them. Nothing here records at create/destroy; the
// postprocess shader is resolved on first use because the constant-setup list is registered
// after Target->Create().
//
// Frame use, from the CRender overrides (r5_scene.cpp):
//   BeginUI3DIconAtlas  -> r5_ui3d_atlas_begin   (decide; queue starts to fill)
//   EndUI3DIconAtlas    -> r5_ui3d_atlas_bind, draw the queue, r5_ui3d_atlas_finish
// bind() re-targets the draw at the private pair (and swaps in an atlas-aspect icon projection);
// finish() runs the postprocess and gives the caller's bindings, projection, viewport override
// and scissor back. Without a recording frame begin() declines and the widgets take the direct
// path (RenderUI3DDirect), which this module never touches.
#pragma once

class CRenderTarget;

// From CRenderTarget::Create. False when r4_atlas is off or a target failed (then everything
// below is a no-op and begin() declines).
bool r5_ui3d_atlas_create();

// From CRenderTarget::Destroy, before the targets the UI textures resolve against go away.
void r5_ui3d_atlas_destroy();

// Allocated atlas size and the live icon scale; false when no atlas is in use.
bool r5_ui3d_atlas_info(u32& width, u32& height, float& resolution);

// True when an atlas pass can run now; arms active(). False (nothing armed) sends the widgets
// to the direct path. A second begin() before the pass finished also answers false.
bool r5_ui3d_atlas_begin(CRenderTarget& target);
bool r5_ui3d_atlas_active();

// Opens the private colour/depth pass (cleared) with the atlas-aspect icon projection in
// Device.mProject3DIcons / mFullTransform3DIcons. False when no pass could be opened; the
// caller then drops its queue and still calls finish().
bool r5_ui3d_atlas_bind();

// Postprocess into the final atlas texture, then restore everything bind() changed. Always
// disarms active(), also after a failed bind().
void r5_ui3d_atlas_finish();
