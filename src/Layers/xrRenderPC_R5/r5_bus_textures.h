// Shader bus texture lanes on R5: `$user$bus_<id>` aliases.
//
// A script registers a lane and picks a texture or render target for it with
// shader_bus.set_texture(token, name). A shader that samples `$user$bus_<id>`
// (a .s dx10texture, a blender r_dx10Texture, or a declared `Texture2D bus_<id>`
// that CBlender_Compile::SetMapping binds) sees that surface. This module is the
// renderer half the engine core leaves to each backend (dxRenderDeviceRender.cpp
// bus_textures_update on the D3D renderers).
//
// What is bound where: the alias is an ordinary named CTexture registered in the
// resource manager under `$user$bus_<id>`. Shaders bind it through the normal
// texture lists, so the existing descriptor assembly (vkDraw.cpp) resolves its
// view; this module only keeps the alias's surface equal to the lane texture's.
//
// Not covered here: render-target and history lanes (`bus_<id>_prev`, r5_bus_targets.h), buffer lanes
// (`Buffer<T> bus_<id>`, `$user$busbuf*_`; r5_bus_buffers.h), UAV outputs and compute passes
// (r5_bus_passes.h) and readbacks (r5_bus_readback.h). r5_device_render.cpp enables them at device create;
// the mask lane is enabled only when the device can blend into R32_SFLOAT, so masks() is never advertised
// without an implementation behind it (r5_bus_mask.h).
#pragma once

// Once per frame from CRenderDeviceRenderR5::Begin(), after the frame slot is
// acquired and before any draw: rebuilds the alias set when a lane's texture
// changed (ShaderBus::texture_serial), stamps each lane texture as used so
// residency does not evict it, queues a reload for one that was evicted, and
// re-points an alias whose lane texture moved to a new surface (a recreated
// render target, a finished load).
void r5_bus_textures_update();

// Empties every alias without forgetting the lanes, so no alias holds a surface
// across a render-target rebuild (the full reset bracket). The next update
// re-applies the surfaces.
void r5_bus_textures_release();

// Empties the aliases and drops every reference the module holds. Device
// teardown, while the resource manager is still alive.
void r5_bus_textures_destroy();
