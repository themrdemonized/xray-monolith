// Shader bus object masks on R5: which object, HUD part or particle a pixel
// belongs to, as tag * 2^-24 in R32F targets a shader reads as `bus_engine_mask` and its
// siblings (gamedata/shaders/r3/bus_mask.h). Counterpart of dev-mt's r__dsgraph_bus_mask.h and
// the mask walks of r__dsgraph_render.cpp, adapted to a renderer that draws dynamic objects the
// moment add_Dynamic meets them instead of building a graph.
//
// How a tagged draw reaches a mask target:
//  - set_Object stamps val_busTag with the object's live mask bits (r5_bus_mask_tag); the game
//    adds the HUD bits itself with set_BusTag.
//  - add_Dynamic records every tagged opaque dynamic draw it makes (r5_bus_mask_capture): the
//    visual, the element, the world matrix, the object and the tag. The colour draw is untouched.
//  - A replay site redraws the records into the mask targets, once the scene depth they test
//    against is complete: the world records after Details->Render() (r5_bus_mask_replay_world),
//    the HUD records inside the HUD bracket (r5_bus_mask_replay_hud, under the HUD projection and
//    depth range). A replay draws each pass with the pass's own vertex shader, constants and
//    textures, the mask pixel shader, depth test EQUAL with the depth write off and the tag as
//    the blend constant. Nothing a colour draw computes for lighting is repeated: no
//    apply_object (it advances the light tracer) and no apply_lmaterial.
//  - Every live target is cleared once per frame, before the first draw into any of them; a
//    target nothing drew into is cleared at r5_bus_mask_flush.
//
// Runs while the shader bus has masks (ShaderBus::mask_enabled and mask_drawable, which
// OnDeviceCreate turns on when the device can blend into R32_SFLOAT). With no mask bit live and
// the HUD lane undeclared a frame creates nothing: a few shader bus queries at Begin and one
// branch per hook.
#pragma once

class IRenderable;
class dxRender_Visual;
struct ShaderElement;

// Per-frame state the hooks read; written only by r5_bus_mask_update / r5_bus_mask_frame.
extern bool g_r5_bus_mask_on; // the world mask runs this Render: live bits, a mask target, not a second viewport
extern bool g_r5_bus_hud;     // HUD draws redraw into the mask: the HUD lane is declared and the target exists
extern u32 g_r5_bus_live;     // mask bits live this frame, what set_Object stamps
extern u32 g_r5_bus_layer;    // the layer bits among them, 0 while no layer target exists
extern u32 g_r5_bus_forward;  // the bits that also reach forward and sorted meshes, 0 while no coverage target exists
extern u32 g_r5_bus_hidden;   // the bits that also reach objects the game does not draw, 0 while no coverage target exists
extern bool g_r5_bus_particle; // forward particles redraw into the particle target: it exists and the world mask runs

// The record lists a draw is filed in; each replays at its own site and projection.
enum R5BusMaskList : u32
{
	R5_BUSMASK_WORLD,        // opaque world draws, replayed after Details->Render()
	R5_BUSMASK_HUD,          // opaque HUD draws, replayed inside the HUD bracket
	R5_BUSMASK_FORWARD,      // forward and sorted world meshes, replayed at the end of render_scene_forward
	R5_BUSMASK_FORWARD_HUD,  // forward HUD meshes, replayed under the HUD projection
	R5_BUSMASK_CAM,          // opaque cam-attached draws, replayed into the mask target under the cam projection
	R5_BUSMASK_PARTICLE      // forward-class particles, replayed at the end of render_scene_particles
};

// One recorded draw. The matrix is copied: the caller's lives on its stack.
struct R5BusMaskDraw
{
	dxRender_Visual* v;
	ShaderElement* e;
	IRenderable* obj;
	Fmatrix xform;
	float lod;
	// val_fCustomFOV at the draw. The replay draws the record under CCustomFOVInitializer with it,
	// like the colour draw did.
	float fov;
	u32 tag;
};

// True when a draw with this tag is to be recorded: a tagged HUD draw while the HUD lane is declared
// or, for the mod bits it carries, while the world mask runs (an item in the hand holds the live bits
// of its object); a tagged world draw while the world mask runs.
inline bool r5_bus_mask_wants(bool hud, u32 tag)
{
	return tag && (hud ? (g_r5_bus_hud || (g_r5_bus_mask_on && (tag & g_r5_bus_live))) : g_r5_bus_mask_on);
}

// True when a forward or sorted mesh with this tag is to be recorded: it holds a bit that reaches
// forward meshes.
inline bool r5_bus_mask_wants_forward(u32 tag)
{
	return (tag & g_r5_bus_forward) != 0;
}

// True when a forward-class particle with this tag is to be recorded.
inline bool r5_bus_mask_wants_particle(u32 tag)
{
	return tag && g_r5_bus_particle;
}

// True while the world mask runs: tagged skeletons need their bones for the mask (R4's
// bus_mask_runs).
inline bool r5_bus_mask_runs()
{
	return g_r5_bus_mask_on;
}

// Once per frame from CRenderDeviceRenderR5::Begin(), after r5_bus_targets_update: latches the live
// mask bits, creates, resizes or drops the mask targets and their shaders, clears new targets and
// fills the engine lanes (engine_hud_mask, engine_mask_ids, engine_mask_particles).
void r5_bus_mask_update();

// Right after r5_bus_passes_update: a pass that was compiled this frame has just changed which
// engine targets a shader samples (ShaderBus::samples_*), and its first run would read a stand-in
// texture until the next Begin created them. Runs r5_bus_mask_update again when that answer moved;
// otherwise one comparison.
void r5_bus_mask_refresh();

// Drops every target, shader, derived state and cached table, so none outlives a device reset or
// teardown. The next r5_bus_mask_update recreates what is live.
void r5_bus_mask_release();

// At the top of CRender::Render(): arms the hooks for this Render call. A second viewport frame
// records nothing.
void r5_bus_mask_frame(bool svp_frame);

// What set_Object stamps for an object: its live mask bits (the first mod bit for every object
// while the cvar is 2).
u32 r5_bus_mask_tag(const IRenderable* object);

// Whether the layer bits keep an object that HOM occlusion would cull: it carries a layer bit or
// is a layer root (R4's HOM exemption in r_dsgraph_insert_dynamic).
bool r5_bus_mask_layer_bypass_slow(const IRenderable* object);
inline bool r5_bus_mask_layer_bypass(const IRenderable* object)
{
	return g_r5_bus_layer && r5_bus_mask_layer_bypass_slow(object);
}

// Records one tagged draw in a list; the caller tested r5_bus_mask_wants / _wants_forward (or the
// HUD lane or the world mask for R5_BUSMASK_CAM). A cam-attached draw keeps its first pass alone, as
// R4's does. HUD and cam-attached draws keep only the live mod bits while the HUD lane is undeclared.
void r5_bus_mask_capture(R5BusMaskList list, dxRender_Visual* v, ShaderElement* e, const Fmatrix& xform,
                         IRenderable* obj, float lod, float fov, u32 tag);

// Redraws the world records into the mask targets (tag walk, then the id walk and the layer walk
// when those targets exist) and drops them. Inside the scene's G-buffer scope with the scene depth
// complete. Restores the staged targets afterwards.
void r5_bus_mask_replay_world();

// Redraws the HUD records into the mask target and drops them. Inside the HUD bracket
// (CHudInitializer and rmNear already applied), tag walk only, LOADing what the frame holds: the
// frame's one clear is taken by whichever replay or flush comes first.
void r5_bus_mask_replay_hud();

// Lists the tagged objects of the hidden bits the frame drew nowhere (the 16 nearest in view), and
// draws their leaves through add_Dynamic with m_bus_mask_only, which files them with
// r5_bus_mask_hidden_add. Once per frame at the end of the dynamic walk, while g_r5_bus_hidden is set.
// Stamps each as drawn and makes it a crow, so the game updates it like a seen object at any range.
void r5_bus_mask_gather_hidden();

// One leaf of a hidden object, from add_Dynamic's m_bus_mask_only arm. Particles go to the particle
// records, meshes to the hidden list the forward replay draws.
void r5_bus_mask_hidden_add(dxRender_Visual* v, ShaderElement* e, const Fmatrix& xform, IRenderable* obj, float lod,
                            float fov, u32 tag);

// Redraws the forward and sorted world meshes and the hidden objects into the coverage targets (tag,
// id and layer walks) and drops them. Own depth test against the scene depth, depth write off;
// additive passes draw nothing, cutout and blended passes mask by their base texture's alpha. A
// hidden leaf is drawn over a depth of its own: the scene depth inside its screen rectangle, and
// its own depth where it writes any.
void r5_bus_mask_replay_forward();

// Redraws the forward-class particles into the particle target and drops them, at the end of
// render_scene_particles. Particles keep their own depth test and pick the mask pixel shader by
// their blend, with RCache.bus_object.redraw set so they keep the smoothing the colour draw left.
void r5_bus_mask_replay_particles();

// The same for forward HUD meshes. Inside the HUD projection (CHudInitializer and rmNear applied).
void r5_bus_mask_replay_forward_hud();

// Redraws the opaque cam-attached records into the mask target, LOADing what the frame holds.
// Inside the cam projection (CHudInitializer(2) and rmNear applied).
void r5_bus_mask_replay_cam();

// Clears the live targets nothing drew into this frame, before the first stage that can read them.
void r5_bus_mask_flush();
