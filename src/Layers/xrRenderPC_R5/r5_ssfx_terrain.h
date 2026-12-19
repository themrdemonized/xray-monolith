// SSFX terrain height map on R5: `$user$ssfx_terrain_h`, the 2048x2048 A8R8G8B8 mip-chained
// target Blender_BmmD binds as `s_terrain_h` (terrain parallax / POM). Counterpart of dev-mt's
// CBlender_ssfx_terrain element 0 + CRenderTarget::phase_ssfx_build_terrain.
//
// The map is one fullscreen draw of `ssfx_terrain_build` over the four detail textures (and their
// `_height` companions) of the last terrain blender compiled (RImplementation.MapTextures), then a
// mip chain. R5 loads textures asynchronously, so the build waits until every bound input that has
// a file is resident and rebuilds if one of them later gets a new surface (mip promotion).
//
// Everything is a cheap no-op when the module is gated off: it needs `o.ssfx_terrain` and the
// `r3\ssfx_terrain_build.ps` shader file (SSS23 packs have the terrain shaders but not the
// build pass). When gated off nothing is created, no VRAM, no per-frame work.
//
// Wiring (CRenderTarget / CRender):
//   create / destroy   CRenderTarget::Create / Destroy (destroy after the STextureList refs that
//                      bind the target, e.g. Blender_BmmD's, are released)
//   prime              once per frame from CRenderTarget::phase_frame_begin after BeginFrame:
//                      clears every level so the target is never sampled UNDEFINED
//                      (CRT::create runs outside a frame, a create-time clear would no-op)
//   level_loaded       level_Load after Details->Load(), once the terrain blenders have compiled
//   level_unloaded     level_Unload
//   update             once per frame inside the frame, after the G-buffer is filled (the draw
//                      closes the open render scope and restores the staged targets)
#pragma once

class CRT;

// Creates the target (and, when a level's names are already known, its build shader). FALSE and
// nothing created when gated off or the target could not be created. Safe to call repeatedly.
bool r5_ssfx_terrain_create();

// Releases the target, the build shader and its texture references. The level's texture names
// are kept so a following create (device reset) rebuilds the map.
void r5_ssfx_terrain_destroy();

// One-time ClearColor of every level; needs a recording frame (FrameLoopVK.m_frame_valid), does
// nothing and retries next call otherwise. Re-armed by create.
void r5_ssfx_terrain_prime();

// Copies RImplementation.MapTextures[0..3] into owned strings (the pointers alias a blender's
// buffers), compiles the build shader over them and marks the map dirty. No names, no work.
void r5_ssfx_terrain_level_loaded();

// Forgets the level's names and shader and zeroes RImplementation.MapTextures[0..3] (the
// pointers dangle once the blenders go).
void r5_ssfx_terrain_level_unloaded();

// Per frame: cheap early-out when the map is built and its inputs unchanged. Otherwise waits for
// the inputs, builds the map and its mips, logs `VK ssfx terrain: built after N frames`.
void r5_ssfx_terrain_update();
