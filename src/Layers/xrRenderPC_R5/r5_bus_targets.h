// Shader bus render targets on R5: the script-registered `$user$bus_<id>` targets and
// their `_prev` history copies (ShaderBus::register_target). Counterpart of
// dxRenderDeviceRender_bus.cpp's bus_targets_update and its target helpers on dev-mt.
//
// A target is a CRT named `$user$bus_<id>`; the CRT's own texture is the alias a shader
// binds (r5_bus_textures.h covers aliases of ordinary textures). History is a second CRT
// named `$user$bus_<id>_prev`. Both live outside the engine's own target set and are owned
// here, so a device reset or teardown releases them (r5_bus_targets_release) and the next
// frame recreates and clears them.
#pragma once

class CRT;

// Once per frame from CRenderDeviceRenderR5::Begin(), after BeginFrame and before any draw:
// reconciles the targets with the live specs (create, keep or drop) and clears what is new,
// changed, resized or from before a level change. Clears are recorded on the frame's command
// buffer with no rendering scope open.
void r5_bus_targets_update();

// Drops every target and forgets the slots, so no CRT outlives a device reset or teardown.
// The next r5_bus_targets_update recreates and clears them.
void r5_bus_targets_release();

// The target of a lane id, its history copy when prev is set, null for none.
CRT* r5_bus_target_rt(const shared_str& id, bool prev);

// Copies the target into its history once per main frame, before its first writer. Skipped on
// a second viewport frame. Closes any open rendering scope (the copy is a transfer).
void r5_bus_target_rotate(const shared_str& id);

// Moves on every clear of the target or create of the buffer lane (r5_bus_buffers.h), 0 for an
// unknown id. A pass compares it to restart its pass_time counters.
u32 r5_bus_target_clears(const shared_str& id);
