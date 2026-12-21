// r5_vk_demand.cpp : draw-demand signal for the residency controller.
//
// The residency controller (r5_vk_residency_auto_scan in vkResidency.cpp) needs each texture's on-screen
// size this frame to decide whether a smaller resident mip chain still looks correct. Only the draw call
// sites in r5_scene.cpp / r5_smap.cpp know it, so they call this estimator once per admitted draw, right
// before Visual::Render(). It stamps three plain CTexture fields: vk_demand_frame,
// vk_projected_pixels_max, vk_demand_flags.
//
// These fields are separate from dwLastUsedFrame, which the bind path stamps and which only says "bound
// this frame" (age-based eviction). The SSA that selected a draw's LOD is gone by the time textures are
// bound, so the size is captured at the draw call sites, where ssa is still in scope.
//
// No lock: every writer is a render-thread draw call in this translation unit, and the only reader is the
// controller's throttled scan, also on the render thread (r5_vk_residency_tick in
// CRenderDeviceRenderR5::Begin, before the frame's draws). SH_Texture.h documents the fields.
//
// Pixel formula: the ssa shape used by render_scene_static (FlatDraw.ssa), add_Dynamic and everything
// filed from them is sphere.R * sphere.R / distSQ, the squared angular radius of the visual's bounding
// sphere. CRender::Calculate turns each pixel-valued cvar into an ssa threshold as
// _sqr(pixels) / g_fSCREEN, so the inverse gives a projected pixel diameter of sqrt(ssa * g_fSCREEN),
// reusing the per-frame g_fSCREEN. It is an approximation (a bounding sphere over-estimates the
// silhouette); how large is "large enough" is the controller's decision, not made here.

#include "stdafx.h"
#include "r5_vk_demand.h"

#include "r5.h"
#include "../xrRender/Shader.h"
#include "../xrRenderVK/vkLog.h"

// Owned and recomputed every frame by CRender::Calculate (r5.cpp); same extern-per-TU pattern as
// r_ssaDISCARD in r5_sectors.cpp.
extern float g_fSCREEN;

namespace
{
	// Walks `pass`'s texture list and stamps every non-null CTexture. `pixels` is in final units, computed
	// once by the caller.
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
				// First touch this frame: last frame's max must not carry over, or a texture that stopped
				// being drawn would keep reporting a stale large size.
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

	// Demand coverage census: per path, whether touch calls keep arriving every frame the path is active.
	// It catches a draw path that stops calling r5_vk_demand_touch_pass/_element0 (a call site added
	// without one, or lost in a merge) while its textures stay on screen: the controller would then see no
	// demand signal for a visible texture and treat it as maximally demotable. One counter per
	// EVkDemandPath, bumped once per touch call (not per texture). The current-frame array is snapshotted
	// and reset on a frame boundary and the last closed frame prints at most once a second.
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
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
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

	//	Telemetry only (coverage counters and a DedicatedOnly log line, dropped unless -dxdebug or -vkdebug);
	//	nothing below reads it.
	if (RenderDebug::Enabled())
		census_note(path);

	// vkDemandForced: size_proxy is already a pixel estimate, no ssa conversion.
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
