// Render-thread texture demand estimation. Every admitted draw stamps the textures it binds, immediately
// before submitting the draw, with the current frame index, the draw's projected pixel size and a set of
// attribute bits.
//
// EVkDemandPath and EVkDemandFlags are separate axes: flags are attributes of a draw
// (landscape/HUD/skeleton/emissive), path is which call site fired the touch.
//
// Invariant: a texture visibly on screen must never reach the residency controller without a current
// demand stamp; an unstamped texture falls into the "no demand signal" maximally demotable branch.

#pragma once

#include "../xrRenderVK/vkResidency.h" // EVkDemandFlags

struct SPass;
struct ShaderElement;

// Which admitted-draw call site fired a touch. Census/diagnostic axis only: the residency wanted-skip
// formula reads the frame stamp, projected pixels and flags, never a path.
enum class EVkDemandPath : u32
{
	Static,        // render_scene_static's main sorted static walk - walls/floors/level architecture
	Dynamic,       // add_Dynamic's leaf-draw site for ordinary dynamics/skinned/opaque smap casters
	Particles,     // add_Dynamic's SAME leaf-draw site, V->Type==MT_PARTICLE_EFFECT (group unwrap lands here)
	SmapStatic,    // static shadow-caster walks/replays (fresh gather + frozen cache replay)
	SmapCasterTsh, // translucent/strict-B2F sun-cascade shadow-caster stash drain
	Distort,       // render_scene_distort's DistortEntry stash drain
	Water,         // render_scene_water's WaterEntry stash drain
	Emissive,      // bloom + accumulator self-illumination (E[4]) stash drains
	Forward,       // forward-blend stash drains, incl. cam-attached buckets
	ScopeHud,      // 3DSS scope-lens / ordinary HUD entry replay
	Details,       // CDetailManager grass/detail instances
	Lods,          // flora LOD billboard batches (render_scene_lods)
	// Wallmark draws are issued from the render-target wallmark phase, which has no admitted-draw call
	// site to attach a path to, so they carry no demand stamp.
	Count
};

// Touches every texture in `pass`'s texture list (SPass::T): sets vk_demand_frame to Device.dwFrame,
// raises vk_projected_pixels_max to this draw's projected size if larger, and ORs `flags` into
// vk_demand_flags. A null `pass` is a no-op. Must stay allocation-free, lock-free and lookup-free: no
// desc_enshure()/DescOf, never touches vk_residency.
//
// `size_proxy` is either an ssa value (`sphere.R * sphere.R / distSQ`, as every collecting walk and stash
// entry carries it), converted to a projected pixel diameter through g_fSCREEN so it lands in the pixel
// units of r_ssaDISCARD/r_ssaGLOD_start/r_ssaGLOD_end, or, when `flags` carries vkDemandForced, a literal
// pixel estimate from the caller.
//
// This records a fact about an admitted draw; deciding whether it is large enough to demote is the
// controller's job. `path` is census-only and never reaches CTexture.
void r5_vk_demand_touch_pass(SPass* pass, float size_proxy, u32 flags, EVkDemandPath path);

// For call sites that only bind E->passes[0] (RCache.set_Element(E) with no pass index: the
// distort/water/emissive/forward/scope-lens single-pass drains). Equivalent to
// r5_vk_demand_touch_pass(E->passes[0]._get(), ssa, flags, path) after the null/empty-passes check.
//
// Stash entries must carry their collecting walk's own ssa forward rather than guess: a stash entry's
// forced Render(1.f) pins the progressive-mesh slide window at max (a geometry-detail choice) and is not
// evidence that the draw fills the screen.
void r5_vk_demand_touch_element0(ShaderElement* E, float ssa, u32 flags, EVkDemandPath path);
