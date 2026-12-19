// r5_vk_demand.cpp : draw-demand signal for the residency controller.
//
// The automatic mip-residency controller (vkResidency.cpp's r5_vk_residency_auto_scan, active under r__vk_residency_auto)
// needs to know, for every texture, how big it is actually being drawn on screen THIS FRAME, before it can decide whether a
// smaller resident mip chain would still look correct. That is a render-thread fact only the draw call sites in
// r5_scene.cpp/r5_smap.cpp can supply - vkResidency.cpp's operator-driven vk_residency command and the worker that builds a
// requested skip level never see a texture's on-screen size, only its name and requested skip. This file is the estimator: it
// is called once per admitted draw, right before that draw's Visual::Render(), from every major r5_scene.cpp/r5_smap.cpp draw
// drain, and stamps three plain fields on CTexture (SH_Texture.h) - vk_demand_frame, vk_projected_pixels_max,
// vk_demand_flags.
//
// WHY THIS IS SEPARATE FROM dwLastUsedFrame: CTexture already has dwLastUsedFrame, stamped by vkSH_Texture.cpp's apply_*
// handlers and MarkUsedThisFrame at the BACKEND texture-bind choke point (R_Backend::set_Textures; see that file's header
// comment for why R5 has no single Apply() choke point as DX10 does). That stamp answers "was this texture bound to a draw call
// this frame" for age-based eviction (CResourceManager::EvictStalledTextures) and carries no SIZE: by the time set_Textures
// runs, the SSA that selected this draw's LOD has been discarded by the caller. The fields here carry that size forward, which
// is why the touch calls sit at the r5_scene.cpp/r5_smap.cpp draw call sites (where ssa is still in scope) and not in the
// shared backend.
//
// WHY NO LOCK: unlike SVkResidency (whose worker thread writes it), every writer of vk_demand_* is a render-thread draw call in
// THIS translation unit, and the only reader is the controller's throttled scan, also on the render thread
// (r5_vk_residency_tick at CRender::Begin, before this frame's draws). Same thread, no concurrent writer - see SH_Texture.h's
// field comments for the fuller argument.
//
// THE PIXEL FORMULA: R5's established ssa shape, used verbatim by render_scene_static's FlatDraw.ssa and add_Dynamic's local
// `ssa` (and everything filed from either - ForwardEntry, EmissiveEntry, ScopeLenseEntry thread the SAME value through, per
// their header comments in r5.h), is `sphere.R * sphere.R / distSQ` - proportional to the squared angular radius of the
// visual's bounding sphere as seen from the camera (small-angle: angular radius ~= R/d, so ssa ~= (R/d)^2). r5.cpp's
// CRender::Calculate() already turns this shape into pixel-calibrated cvar thresholds (r_ssaDISCARD, r_ssaGLOD_start/end,
// r_ssaLOD_A/B) via one shared denominator, g_fSCREEN = viewport_area * (90/fFOV)^2 * (EPS_S + ps_r__LOD): each cvar is
// `_sqr(some_pixel_cvar) / g_fSCREEN`, i.e. "an ssa value equivalent to some_pixel_cvar screen pixels". Inverting that gives
// this file's conversion: a projected pixel diameter equivalent to a given ssa is `sqrt(ssa * g_fSCREEN)`. This reuses
// g_fSCREEN as computed once per frame in Calculate() - no new per-frame recomputation, and the one sqrt is the intrinsic
// calcLOD already calls at every one of these call sites, so it adds no new per-draw cost class.
//
// This is an approximation (a bounding sphere's projected diameter is an upper bound on the mesh silhouette's, and the
// small-angle approximation drifts at extreme close range), and deliberately so: the formula's INPUTS are documented above and
// in r5_vk_demand.h; what a controller does with the resulting vk_projected_pixels_max - how large is "large enough" to keep
// full residency - is NOT decided here.

#include "stdafx.h"
#include "r5_vk_demand.h"

#include "r5.h"
#include "../xrRender/Shader.h"
#include "../xrRenderVK/vkLog.h"

// CRender::Calculate() (r5.cpp) owns the storage and recomputes it every
// frame; same extern-per-TU pattern r5_sectors.cpp already uses for
// r_ssaDISCARD/r_ssaLOD_A/B (that file's own comment cites r5.cpp's exact
// line numbers for the precedent).
extern float g_fSCREEN;

namespace
{
	// Shared by both entry points below: walks `pass`'s texture list and
	// stamps every non-null CTexture. `pixels` is already in final units -
	// callers compute it once, not per texture in the list.
	void touch_pass_pixels(SPass* pass, float pixels, u32 flags)
	{
		if (!pass)
			return;
		STextureList* T = pass->T._get();
		if (!T || T->empty())
			return;

		const u32 frame = Device.dwFrame;
		for (auto& stage_and_tex : *T)
		{
			CTexture* tex = stage_and_tex.second._get();
			if (!tex)
				continue;
			if (tex->vk_demand_frame != frame)
			{
				// First touch this frame: previous frame's max does not
				// carry over - a texture that stopped being drawn must
				// not keep reporting a stale large size.
				tex->vk_demand_frame = frame;
				tex->vk_projected_pixels_max = pixels;
				tex->vk_demand_flags = flags;
			}
			else
			{
				if (pixels > tex->vk_projected_pixels_max)
					tex->vk_projected_pixels_max = pixels;
				tex->vk_demand_flags |= flags;
			}
		}
	}

	// --- DemandCoverage census -----------------------------------------
	//
	// Proves, per path, that a touch call keeps arriving every frame a path is active. The failure this guards against is a draw
	// path that quietly stops calling r5_vk_demand_touch_pass/_element0 (a call site added without one, or one deleted by a merge)
	// while its textures stay on screen: vkResidency.cpp's auto_wanted would age past k_demand_fresh_frames and, once
	// dwLastUsedFrame's recently_used window also lapses, fall into the "no demand signal at all" maximally-demotable branch for a
	// texture that is still visible. One counter per EVkDemandPath, incremented once per touch CALL (not per texture named in the
	// pass) - "did this path fire this frame", not "how many textures".
	//
	// Same two-tier snapshot/throttle shape as r5_detail_manager_vs.cpp's detail census: accumulate into the current-frame array,
	// snapshot+reset on a frame boundary, and print the last fully-closed frame's snapshot at most once a second. Render-thread
	// only, like every other field this file touches - no lock.
	u32 s_path_counts[size_t(EVkDemandPath::Count)] = {};
	u32 s_path_counts_closed[size_t(EVkDemandPath::Count)] = {};
	u32 s_census_frame = 0xffffffffu;

	void census_note(EVkDemandPath path)
	{
		if (Device.dwFrame != s_census_frame)
		{
			memcpy(s_path_counts_closed, s_path_counts, sizeof(s_path_counts));
			memset(s_path_counts, 0, sizeof(s_path_counts));
			s_census_frame = Device.dwFrame;

			static u32 s_census_next = 0;
			if (Device.dwTimeGlobal >= s_census_next)
			{
				s_census_next = Device.dwTimeGlobal + 1000;
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK demand coverage: static %u | dynamic %u | particles %u | smap_static %u | "
				    "smap_tsh %u | distort %u | water %u | emissive %u | forward %u | scope_hud %u | "
				    "details %u | lods %u",
				    s_path_counts_closed[size_t(EVkDemandPath::Static)],
				    s_path_counts_closed[size_t(EVkDemandPath::Dynamic)],
				    s_path_counts_closed[size_t(EVkDemandPath::Particles)],
				    s_path_counts_closed[size_t(EVkDemandPath::SmapStatic)],
				    s_path_counts_closed[size_t(EVkDemandPath::SmapCasterTsh)],
				    s_path_counts_closed[size_t(EVkDemandPath::Distort)],
				    s_path_counts_closed[size_t(EVkDemandPath::Water)],
				    s_path_counts_closed[size_t(EVkDemandPath::Emissive)],
				    s_path_counts_closed[size_t(EVkDemandPath::Forward)],
				    s_path_counts_closed[size_t(EVkDemandPath::ScopeHud)],
				    s_path_counts_closed[size_t(EVkDemandPath::Details)],
				    s_path_counts_closed[size_t(EVkDemandPath::Lods)]);
			}
		}
		++s_path_counts[size_t(path)];
	}
}

void r5_vk_demand_touch_pass(SPass* pass, float size_proxy, u32 flags, EVkDemandPath path)
{
	if (!pass)
		return;

	//	Pure telemetry (coverage counters + a DedicatedOnly log line that is
	//	dropped without -dxdebug anyway); nothing below reads it.
	if (RenderDebug::Enabled())
		census_note(path);

	// vkDemandForced: the caller already handed us a literal pixel
	// estimate (see r5_vk_demand.h's own comment on the flag) - no ssa to
	// convert.
	const float pixels = (flags & vkDemandForced)
		? size_proxy
		: _sqrt((size_proxy > 0.f ? size_proxy : 0.f) * g_fSCREEN);

	touch_pass_pixels(pass, pixels, flags);
}

void r5_vk_demand_touch_element0(ShaderElement* E, float ssa, u32 flags, EVkDemandPath path)
{
	if (!E || E->passes.empty())
		return;
	r5_vk_demand_touch_pass(E->passes[0]._get(), ssa, flags, path);
}
