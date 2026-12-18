// Render-thread texture demand estimation. Every admitted draw stamps the
// textures it binds, immediately before submitting the draw, with the
// current frame index, the draw's projected pixel size and a set of
// attribute bits.
//
// EVkDemandPath and EVkDemandFlags are separate axes: flags are attributes
// of a draw (landscape/HUD/skeleton/emissive), path is which call site
// fired the touch.
//
// The invariant this exists for: a texture visibly on screen must
// never reach the residency controller without a current demand stamp -
// an unstamped texture falls into the "no demand signal" maximally
// demotable branch.

#pragma once

struct SPass;
struct ShaderElement;

// Which admitted-draw call site fired a touch. Census/diagnostic axis
// only: the residency wanted-skip formula reads the frame stamp,
// projected pixels and flags, never a path.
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
	// Not covered by this axis: wallmark draws (bullet holes/blood
	// decals) are issued from the render-target wallmark phase, which has
	// no admitted-draw call site here to attach a path to, so they carry
	// no demand stamp at all.
	Count
};

// Bit flags for CTexture::vk_demand_flags - facts about the admitted
// draw(s) that touched a texture THIS FRAME, OR'd together across every
// touch (a texture drawn once as ordinary scene geometry and once on a
// HUD weapon this same frame carries both bits). Turning these into
// policy is the residency controller's job; nothing in this file decides
// anything.
enum EVkDemandFlags : u32
{
	vkDemandLandscape = 1u << 0, // ShaderElement::flags.isLandscape was set at the call site (terrain)
	vkDemandHUD       = 1u << 1, // drawn under the HUD/weapon/3DSS projection (m_in_hud, or a scope-lens/reticle entry)
	vkDemandSkeleton  = 1u << 2, // dxRender_Visual::Type is a skeleton child mesh (MT_SKELETON_GEOMDEF_PM/_ST)
	vkDemandEmissive  = 1u << 3, // drawn through the self-illumination (E[4]) element
	// Call site has no ssa/distSQ to convert: `size_proxy` is then a
	// literal pixel estimate the caller already has on hand, not an ssa
	// value.
	vkDemandForced    = 1u << 4,
};

// Touches every texture named in `pass`'s texture list (STextureList,
// SPass::T): bumps vk_demand_frame to Device.dwFrame, raises
// vk_projected_pixels_max to this draw's projected size if larger, and
// ORs `flags` into vk_demand_flags. `pass` may be null (no-op, matching
// every call site's own null-pass skip). Must stay allocation-free,
// lock-free and lookup-free: no desc_enshure()/DescOf, never touches
// vk_residency.
//
// `size_proxy` is EITHER an ssa value - the established
// `sphere.R * sphere.R / distSQ` shape every collecting walk and stash
// entry carries forward - which this function converts to an approximate
// projected pixel diameter through the same g_fSCREEN denominator
// r_ssaDISCARD/r_ssaGLOD_start/r_ssaGLOD_end are calibrated against, so
// the result lands in those cvars' pixel units - OR, when `flags` carries
// vkDemandForced, a literal pixel estimate supplied by the caller.
//
// This function DOES NOT decide wanted_skip. It records a fact about an
// admitted draw's projected size; how large "large enough to demote" is,
// and how role/sampler metadata refines it, are the controller's job.
//
// `path` is census-only: it never reaches CTexture.
void r5_vk_demand_touch_pass(SPass* pass, float size_proxy, u32 flags, EVkDemandPath path);

// Convenience for call sites that only ever bind E->passes[0] (every
// `RCache.set_Element(E)` with no explicit pass index - the distort/
// water/emissive/forward/scope-lens single-pass drains), given a real
// ssa. Equivalent to
// `r5_vk_demand_touch_pass(E->passes[0]._get(), ssa, flags, path)` with
// the null/empty-passes check those call sites already skip.
//
// Stash entries must carry their collecting walk's own ssa/distSQ forward
// rather than letting this function guess: a stash entry's forced
// `Render(1.f)` is a GEOMETRY-detail choice (progressive-mesh slide
// window pinned at max), not evidence that the draw fills the screen.
void r5_vk_demand_touch_element0(ShaderElement* E, float ssa, u32 flags, EVkDemandPath path);
