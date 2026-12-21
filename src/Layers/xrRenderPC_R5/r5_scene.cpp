//	r5_scene.cpp - CRender for the Vulkan renderer: the frame entry (CRender::Render), the scene walks that stand in
//	for R4's dsgraph, the dynamic-object queue and the UI3D icon passes. Declarations live in r5.h; shadow maps are
//	in r5_smap.cpp, the rest of CRender in r5.cpp, shared pieces in r5_internal.h.
//	1. The phase order in CRender::Render is R4's and is load-bearing: game code called from these passes has
//	ORDER-DEPENDENT SIDE EFFECTS (renderable_Render decides what an object contributes from the phase it is called
//	in; CActor's shadow arm un-hides head bones that the first-person body draw then re-hides). Moving a call can
//	change the picture in a way no draw-state census sees.
//	2. Every `continue` in render_scene_static owns a counter, and the throttled report checks that the dispositions
//	sum to the visual count. An uncounted exit is geometry dropped without a name.
//	The walks draw immediately rather than building a graph, so work a later scope must own (distortion, emissive,
//	forward-blended, wallmarks, LOD impostors) is stashed in a member list and drained by the pass holding the right
//	render scope. Under PHASE_SMAP those stashes are suppressed (see add_Dynamic).

#include "stdafx.h"
#include "r5.h"
#include "r5_vk_demand.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRender/DetailManager.h"
#include "../xrRender/DetailModel.h"
#include "r5_rendertarget.h"
#include "r5_console.h"
#include "r5_upscaler.h"
#include "r5_ui3d_atlas.h"
#include "r5_fluid.h" // r5_fluid_update/r5_fluid_volumes
#include "r5_bus_passes.h" // r5_bus_phase - the shader bus pass slots
#include "r5_hdr10.h" // r5_hdr10_phase_bloom/_lens_flare
#include "r5_bus_mask.h" // r5_bus_mask_* - the shader bus object masks: tag stamp, draw capture and replay
#include "r5_bus_readback.h" // r5_bus_readback_capture - the shader bus readback taps
#include "r5_ssfx_special_pos.h"
#include "r5_ssfx_terrain.h"
#include "r5_ssfx_water_data.h"
#include "../xrRenderPC_R4/r2_types.h"
#include "../../xrEngine/environment.h"
#include "r5_create_shader.h"
#include "../xrRender/FHierrarhyVisual.h"
#include "../xrRender/FVisual.h" // Fvisual::rm_geom (static run census)
#include "../xrRender/SkeletonCustom.h"
#include "../xrRender/flod.h"
#include "../xrRender/ParticleGroup.h"
#include "../xrRender/ParticleEffect.h"
#include "../xrRender/CHudInitializer.h"
#include "r5_custom_fov.h"
#include "../../xrEngine/renderdoc_integration.h" // renderdoc_api_live / renderdoc_annotate_frame
#include "../../xrEngine/renderdoc_app.h" // RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE
//	g_hud, and CCustomHUD::Render_Last for the first-person weapon
#include "../../xrEngine/CustomHUD.h"
//	CParticlesAsync::Wait, the join for worker-built particle geometry (r4_R_render.cpp includes it for the
//	same reason).
#include "../../xrParticles/ParticlesAsyncManager.h"
// The spatial query for dynamic renderables needs both ISpatial.h (for the type bitmask and q_frustum) and
// IRenderable.h (for renderable_Render).
#include "../../xrCDB/ISpatial.h"
#include "../../xrEngine/IRenderable.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "../xrRenderVK/vkShaderCache.h"
//	r5_report_once: the shared budget table the add_Dynamic diagnostic and the level-transition re-arm go
//	through.
#include "../xrRenderVK/vkDraw.h"
#include "../xrRenderVK/vkState.h" // vkState::z_enable/z_write/z_func (pass legality)
#include "../xrRenderVK/vkLog.h"
#include "../xrRender/dxRenderDeviceRender.h"
//	CROS_impl, the per-object light tracer, shared with R1/R2/R4 (r4.cpp includes it for ros_create and
//	apply_object). xr_object.h for CObject, which render_scene_dynamic's view-entity pump dereferences.
#include "../xrRender/LightTrack.h"
#include "../../xrEngine/xr_object.h"
#include "r5_internal.h"

//	Shader debug parameters, defined in the shared xrRender_console.cpp.
extern Fvector4 ps_dev_param_1;
extern Fvector4 ps_dev_param_2;
extern Fvector4 ps_dev_param_3;
extern Fvector4 ps_dev_param_4;
extern Fvector4 ps_dev_param_5;
extern Fvector4 ps_dev_param_6;
extern Fvector4 ps_dev_param_7;
extern Fvector4 ps_dev_param_8;

namespace
{
	//	Keeps a CStatTimer Begin/End pair balanced on every exit of the scope it guards.
	struct R5StatScope
	{
		CStatTimer& timer;
		explicit R5StatScope(CStatTimer& t) : timer(t) { timer.Begin(); }
		~R5StatScope() { timer.End(); }
		R5StatScope(const R5StatScope&) = delete;
		R5StatScope& operator=(const R5StatScope&) = delete;
	};

	//	Names the frame's shader debug parameters in the live RenderDoc capture, as dx10_annotate_frame does for D3D11.
	void r5_annotate_frame()
	{
		if (!FrameLoopVK.m_frame_valid || !renderdoc_api_live())
			return;
		const Fvector4 shader_params[] = {ps_dev_param_1, ps_dev_param_2, ps_dev_param_3, ps_dev_param_4,
			ps_dev_param_5, ps_dev_param_6, ps_dev_param_7, ps_dev_param_8};
		renderdoc_annotate_frame(shader_params, u32(std::size(shader_params)),
			RENDERDOC_DEVICEPOINTER_FROM_VKINSTANCE(HWVK.instance), FrameLoopVK.current().cmd);
	}

	//	Splits the frame's command stream at a phase boundary when r__vk_split_submit has `bit` set. The scope the
	//	split closed is gone, so the staged render targets must be rebound by the next pass.
	void r5_submit_part(u32 bit, LPCSTR why)
	{
		if (!(u32(r__vk_split_submit) & bit))
			return;
		if (FrameLoopVK.SubmitPart(why))
			RCache.invalidate_RT();
	}

	//	R4's full-detail range cull (R4FullDetailRejectStatic / R4FullDetailRejectSpatial, r__dsgraph_build.cpp
	//	and r__dsgraph_render.cpp), same math, normal phase only (the callers here are the camera walks). The
	//	shared helpers are file-local to R4's translation units and compiled out of R5 (`RENDER == R_R4`), so
	//	this is the R5 copy. Latched once per walk: r4_full_detail_distance_scale >= 1 or no current
	//	environment disables the cull outright.
	struct R5FullDetail
	{
		bool on = false;
		float range = 0.f;     // fullDetailDistance
		float far_plane = 0.f;
	};

	R5FullDetail r5_full_detail_latch()
	{
		R5FullDetail fd;
		if (ps_r4_full_detail_distance_scale >= 1.f || !g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
			return fd;
		fd.far_plane = g_pGamePersistent->Environment().CurrentEnv->far_plane;
		fd.range = std::max(100.f, fd.far_plane * ps_r4_full_detail_distance_scale);
		fd.on = true;
		return fd;
	}

	//	A visual beyond the full-detail range whose screen area is under the (range-scaled) SSA discard.
	//	MT_LOD parents are exempt so the engine's billboard/children selection stays alive past the range;
	//	eIgnoreOptimization visuals are exempt as everywhere else.
	bool r5_full_detail_reject_static(const R5FullDetail& fd, dxRender_Visual* V)
	{
		if (!fd.on || V->flags.test(IRenderVisualFlags::eIgnoreOptimization) || V->Type == MT_LOD)
			return false;
		const float distSQ = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P) + EPS;
		const float R = V->vis.sphere.R;
		const float nearest = _sqrt(distSQ) - R;
		if (nearest <= fd.range)
			return false;
		const float ssa = R * R / distSQ;
		const float transition = clampr((nearest - fd.range) / std::max(1.f, fd.far_plane - fd.range), 0.f, 1.f);
		return ssa <= r_ssaDISCARD * (1.f + transition * 11.f);
	}

	//	A spatial wholly beyond the full-detail range. A light in HUD mode follows the camera, so it never rejects.
	bool r5_full_detail_reject_spatial(const R5FullDetail& fd, ISpatial* spatial)
	{
		if (!fd.on || !spatial)
			return false;
		if (Device.vCameraPosition.distance_to_sqr(spatial->spatial.sphere.P) <=
		    _sqr(fd.range + spatial->spatial.sphere.R))
			return false;
		if (spatial->spatial.type & STYPE_LIGHTSOURCE)
		{
			IRender_Light* L = spatial->dcast_Light();
			if (L && L->get_hud_mode())
				return false;
		}
		return true;
	}
}

//	Port of R__dsgraph_render_lods.cpp for m_lods: the _setup_zb = true arm only (ascending ssa sort,
//	LMODELS elements); R1's blended arm has no R5 analogue. Entries carry their element resolved at walk
//	time, so redundancy grouping compares those pointers rather than re-indexing shader->E per impostor
//	(same grouping, one less indirection).
void CRender::render_scene_lods()
{
	if (m_lods.empty())
		return;

	std::sort(m_lods.begin(), m_lods.end(),
	          [](const LODEntry& a, const LODEntry& b) { return a.ssa < b.ssa; });

	FLOD* firstV = (FLOD*)m_lods[0].v;
	if (!firstV->geom)
		return;
	ShaderElement* cur_S = m_lods[0].e;
	float ssaRange = r_ssaLOD_A - r_ssaLOD_B;
	if (ssaRange < EPS_S)
		ssaRange = EPS_S;

	const u32 uiVertexPerImposter = 4;
	const u32 uiImpostersFit = RCache.Vertex.GetSize() / (firstV->geom->vb_stride * uiVertexPerImposter);
	if (!uiImpostersFit)
		return;

	static xr_vector<int> lod_groups;

	for (u32 i = 0; i < m_lods.size();)
	{
		const u32 iBatchSize = _min((u32)m_lods.size() - i, uiImpostersFit);
		const u32 batch_first = i;
		int cur_count = 0;
		u32 vOffset;
		FLOD::_hw* V = (FLOD::_hw*)RCache.Vertex.Lock(iBatchSize * uiVertexPerImposter,
		                                              firstV->geom->vb_stride, vOffset);

		for (u32 j = 0; j < iBatchSize; ++j, ++i)
		{
			LODEntry& P = m_lods[i];

			if (P.e == cur_S)
				cur_count++;
			else
			{
				lod_groups.push_back(cur_count);
				cur_S = P.e;
				cur_count = 1;
			}

			//	SSA-band crossfade alpha, as in R4.
			const float ssaDiff = P.ssa - r_ssaLOD_B;
			const float scale = ssaDiff / ssaRange;
			const int iA = iFloor((1 - scale) * 255.f);
			const u32 uA = u32(clampr(iA, 0, 255));

			FLOD* lodV = (FLOD*)P.v;
			Fvector Ldir, shift;
			Ldir.sub(lodV->vis.sphere.P, Device.vCameraPosition).normalize();
			shift.mul(Ldir, -.5f * lodV->vis.sphere.R);

			//	Two best-facing of the eight prebuilt facets.
			FLOD::_face* facets = lodV->facets;
			svector<std::pair<float, u32>, 8> selector;
			for (u32 s = 0; s < 8; s++)
				selector.push_back(mk_pair(Ldir.dotproduct(facets[s].N), s));
			static auto sort_pred = [](const std::pair<float, u32>& _1,
			                           const std::pair<float, u32>& _2) { return _1.first < _2.first; };
			std::sort(selector.begin(), selector.end(), sort_pred);

			const float fA = selector[7].first;
			const float fB = selector[6].first;
			const float fC = selector[5].first;
			const u32 id_best = selector[7].second;
			const u32 id_next = selector[6].second;

			const float alpha = 0.5f + 0.5f * (1 - (fB - fC) / (fA - fC));
			const int iF = iFloor(alpha * 255.5f);
			const u32 uF = u32(clampr(iF, 0, 255));

			FLOD::_face& FA = facets[id_best];
			FLOD::_face& FB = facets[id_next];
			static const int vid[4] = {3, 0, 2, 1};
			for (u32 vit = 0; vit < 4; vit++)
			{
				const int id = vid[vit];
				V->p0.add(FB.v[id].v, shift);
				V->p1.add(FA.v[id].v, shift);
				V->n0 = FB.N;
				V->n1 = FA.N;
				V->sun_af = color_rgba(FB.v[id].c_sun, FA.v[id].c_sun, uA, uF);
				V->t0 = FB.v[id].t;
				V->t1 = FA.v[id].t;
				V->rgbh0 = FB.v[id].c_rgb_hemi;
				V->rgbh1 = FA.v[id].c_rgb_hemi;
				V++;
			}
		}
		lod_groups.push_back(cur_count);
		RCache.Vertex.Unlock(iBatchSize * uiVertexPerImposter, firstV->geom->vb_stride);

		RCache.set_xform_world(Fidentity);
		//	No apply_lmaterial here ON PURPOSE: R4's render_lods draws its impostors the same way, so LOD
		//	pixels inherit the last-applied L_material on both renderers. Parity means the same picture.
		for (u32 uiPass = 0; uiPass < SHADER_PASSES_MAX; ++uiPass)
		{
			u32 current = batch_first;
			u32 vCurOffset = vOffset;
			for (const int p_count : lod_groups)
			{
				ShaderElement* E = m_lods[current].e;
				if (uiPass < E->passes.size())
				{
					RCache.set_Element(E, uiPass);
					RCache.set_Geometry(firstV->geom);
					//	This path draws through a raw batch rather than a per-visual render call, so the demand
					//	helper (which only instruments per-visual call sites) needs an explicit touch. m_lods is
					//	sorted ascending by ssa and `lod_groups` groups are contiguous runs within that order,
					//	so the LAST entry in this run carries the group's max ssa. Impostor billboards, not
					//	walls/floors, but real textures with a real mip chain.
					r5_vk_demand_touch_pass(E->passes[uiPass]._get(), m_lods[current + p_count - 1].ssa,
					    0, EVkDemandPath::Lods);
					RCache.Render(D3DPT_TRIANGLELIST, vCurOffset, 0, 4 * p_count, 0, 2 * p_count);
				}
				RCache.stat.r.s_flora_lods.add(4 * p_count);
				current += p_count;
				vCurOffset += 4 * p_count;
			}
		}
		lod_groups.clear();
	}
}

//	Forward declarations: the scope/shader output-layout guard and its staged-RT argument builder are
//	defined below (render_scene_static's neighbourhood), but render_scene_emissive, ahead of them in file
//	order, needs the same check.
static void r5_report_scope_mismatch(const SPS* ps, u32 scope_attachments, bool forward_class = false);
static u32 r5_staged_color_count();

void CRender::render_scene_distort()
{
	//	Nothing distortive in view: no draws below, but rt_Distort must still hold the neutral rather than
	//	the last frame that drew something. c_final_ctl.y's scale also goes to zero (m_distort_active), so
	//	the composite is safe either way; the neutral is for mode 12's unscaled raw-rt_Distort debug decode,
	//	which has no scale gate.
	m_distort_active = !m_distort.empty();
	if (!m_distort_active)
	{
		//	The 127/127/0/127 neutral lands once, on the first empty frame after a write (or after the target
		//	was created: -nodistort holds m_distort empty for the WHOLE session, and mode 12 would otherwise
		//	decode undefined memory). Every later empty frame finds it already neutral and skips the scope
		//	open. phase_distort_begin() forces its scope open (RCache.set_RT_apply()) and takes no depth:
		//	nothing draws here.
		if (!Target->m_distort_dirty)
			return;
		Target->phase_distort_begin(FALSE);
		Target->m_distort_dirty = FALSE;
		return;
	}
	Target->m_distort_dirty = TRUE;
	Target->phase_distort_begin(TRUE);
	//	R4's three-phase drain (r_dsgraph_render_distort): static, then non-HUD dynamic, then HUD (one CHudInitializer swap
	//	for the third). Static and dynamic sort DESCENDING by distSQ (their Distort field's Reverse=true flips
	//	DSGraphItem::operator<, so ascending by it is descending by distSQ); mapHUDSorted's Reverse is FALSE, so HUD sorts
	//	ASCENDING: nearest drawn LAST. The distortion write overwrites rather than blends, so drawing nearest last makes
	//	the near element win an overlap; sorting HUD descending would make the FAR one win.
	static xr_vector<const DistortEntry*> s_distort_phase;
	const auto by_distSQ_desc = [](const DistortEntry* a, const DistortEntry* b)
	{ return a->distSQ > b->distSQ; };
	const auto by_distSQ_asc = [](const DistortEntry* a, const DistortEntry* b)
	{ return a->distSQ < b->distSQ; };
	for (int phase = 0; phase < 3; ++phase)
	{
		s_distort_phase.clear();
		for (const DistortEntry& d : m_distort)
		{
			const bool match = phase == 0 ? (!d.hud && !d.dynamic) :
			                    phase == 1 ? (!d.hud && d.dynamic) : BOOL(d.hud);
			if (match)
				s_distort_phase.push_back(&d);
		}
		if (s_distort_phase.empty())
			continue;
		//	Phase 2 (HUD) drains mapHUDSorted.Distort, ascending; phases 0/1 (static/dynamic) drain
		//	mapStaticSorted/mapDynamicSorted.Distort, descending (see the R4 note above the loop).
		if (phase == 2)
			std::sort(s_distort_phase.begin(), s_distort_phase.end(), by_distSQ_asc);
		else
			std::sort(s_distort_phase.begin(), s_distort_phase.end(), by_distSQ_desc);

		const bool hud_phase = phase == 2;
		CHudInitializer hud_xform(hud_phase);
		if (hud_phase)
			rmNear();
		for (const DistortEntry* d : s_distort_phase)
		{
			//	World before element: the table binders (m_texgen and the xform family) capture the CURRENT
			//	transform when set_Element applies the constant table, so an element set before its own world
			//	projects its projective lookups through the previous draw's world. R4 survives the reverse
			//	order only because its buckets pin Fidentity first. Do not re-swap these two lines.
			//	The entry's own field of view (R4's render_graph_sorted draws each item under
			//	CCustomFOVInitializer(item.fov)) is set before the element so its table captures the custom
			//	projection. No depth change, as in R4's sorted drain.
			CCustomFOVInitializer fov_projection(d->fov);
			RCache.set_xform_world(d->xform);
			RCache.set_Element(d->e);
			apply_object(d->robj);
			apply_lmaterial();
			//	DistortEntry carries distSQ (every push site sets it from the same ssa-discard distance the
			//	collecting walk already computed), converted to ssa here like every other call site.
			r5_vk_demand_touch_element0(d->e, d->v->vis.sphere.R * d->v->vis.sphere.R / (d->distSQ + EPS),
			    r5_vk_demand_flags_for(d->v, d->e) | (hud_phase ? vkDemandHUD : 0), EVkDemandPath::Distort);
			d->v->Render(1.f);
		}
		if (hud_phase)
			rmNormal();
	}
	//	Periodic, wall-clock-throttled: the distort element count changes with the view, and a value
	//	printed at startup says nothing about the frame. Matches R4's line in
	//	r4_rendertarget_phase_combine.cpp so one grep compares the two renderers.
	{
		static u32 distort_last = 0;
		if (RenderDebug::Enabled() && RenderDebug::Throttled(distort_last, 1000))
		{
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK distort: %u elements | %u forward blended | def_distort 0.0500 | neutral 0.4980 | guard on",
			    (u32)m_distort.size(), m_forward_count);
		}
	}
	m_distort_count = (u32)m_distort.size();
	m_distort.clear();
}

//	Water surfaces drawn forward into the post-composite image, depth test on and write off, occluded by the scene
//	geometry the base pass wrote. The caller opens that scope with phase_forward_begin (rt_scene while the bloom set is
//	alive, the swapchain otherwise; rt_MotionVectors at slot 2, rt_Depth attached); this pass binds no target, and no
//	rt_Distort is in the set, so distortion the element writes has nowhere to land.
//
//	With o.ssfx_water set, ONE global shader draws every node instead of each visual's own element (R4's mapWater drain:
//	`if (o.ssfx_water) RCache.set_Shader(Target->s_ssfx_water)`). set_Shader is E[0] at pass 0, so set_Element(E[0]) is
//	the identical binding. Both shader scripts declare their own textures, samplers and state; the ssfx one samples the
//	water-SSR reflection, wave height map and perlin/caustics set, which is why the producer passes' output reaches the
//	screen only through it.
bool CRender::ssfx_ice_on() const
{
	return o.ssfx_ice && Target && Target->s_ssfx_ice._get();
}

void CRender::render_scene_water(bool ice)
{
	PROF_EVENT("render_scene_water");
	RCache.set_xform_world(Fidentity);
	const float WindDir = g_pGamePersistent->Environment().CurrentEnv->wind_direction;
	const float WindVel = g_pGamePersistent->Environment().CurrentEnv->wind_velocity;
	//	Resolved on first use, once per render-target generation, and only under R4's own activation
	//	condition (see s_ssfx_water in r5_rendertarget.h for why the constructor cannot do it and why a
	//	failed resolve must latch instead of retrying). m_water is only populated while o.ssfx_water is set
	//	(the collecting walk's own gate), so an install without the module never reaches the loop.
	ShaderElement* ssfx_e = nullptr;
	if (ice)
	{
		//	R4's r_dsgraph_render_water: `if (!o.ssfx_ice) s_ssfx_water else s_ssfx_ice`. The caller only
		//	asks for the ice drain when ssfx_ice_on(), so the element resolves.
		if (Target->s_ssfx_ice._get())
			ssfx_e = &*Target->s_ssfx_ice->E[0];
	}
	else if (o.ssfx_water && !m_water.empty())
	{
		if (!Target->m_ssfxwater_final_tried)
		{
			Target->m_ssfxwater_final_tried = TRUE;
			Target->ssfxwater_final_init();
		}
		if (Target->s_ssfx_water._get())
			ssfx_e = &*Target->s_ssfx_water->E[0];
	}
	//	R4 sorts mapWater ascending by its distSQ key before the drain; the ice draw here is that drain (and
	//	clears the list). The ordinary water path stays unsorted.
	if (ice)
		std::sort(m_water.begin(), m_water.end(),
		    [](const WaterEntry& a, const WaterEntry& b) { return a.distSQ < b.distSQ; });
	for (const WaterEntry& w : m_water)
	{
		//	Fallback is the per-visual element: neither renderer fills this list with o.ssfx_water clear, so the only way here
		//	is the flag set and the override unresolved, and drawing each visual's own water element is R5's choice over
		//	aborting the pass.
		ShaderElement* e = ssfx_e ? ssfx_e : w.e;
		RCache.set_Element(e);
		apply_object(nullptr);
		apply_lmaterial();
		RCache.set_c("wind_setup", WindDir, WindVel, 0, 0);
		//	WaterEntry.distSQ is R4's own mapWater sortKey, captured at push time, converted to ssa here.
		//	Stamped for the element actually BOUND: the demand controller is a "these textures are being
		//	sampled" signal, and the override samples a different set from the per-visual element it
		//	replaces.
		r5_vk_demand_touch_element0(e, w.v->vis.sphere.R * w.v->vis.sphere.R / (w.distSQ + EPS),
		    r5_vk_demand_flags_for(w.v, e), EVkDemandPath::Water);
		w.v->Render(1.f);
	}
	//	R4's drain ends with mapWater.clear(): after the Part-0 ice draw nothing is left for the water SSR,
	//	the water blur/waves passes or the forward water slot.
	if (ice)
		m_water.clear();
	RCache.set_xform_world(Fidentity);
}

//	Self-illuminated elements drawn into the light accumulator, mirroring R4's DEFER_SELF_ILLUM block (r4_R_render.cpp):
//	the E[4] elements add their colour on top of the dynamic lights phase_accumulate just wrote, and the composite reads
//	the sum in the same frame. The elements carry their own blend state (additive), so set_Element is all the pass needs.
//	R4 also calls set_Stencil(ALWAYS/REPLACE, ref 0x01) at this site, but the REPLACE never executes: set_Stencil only
//	mutates dx10StateManager's pending depth-stencil DESC, and SetDepthStencilState clears m_bDSSChanged before its
//	pointer compare, so the first emissive element's set_Element drops it; only the stencil REFERENCE survives. R5
//	omits the write. The one post-emissive stencil consumer, the scene-combine element phase_composite draws, tests
//	LESSEQUAL with the REFERENCE as left operand (0x01 <= stencil), which admits every G-buffer pixel (bit 0 set) and
//	rejects the sky at 0, so an un-retired marker of 7 or 9 passes exactly as a retired 1 would.
//	The accumulator scope keeps the scene depth-stencil for the whole phase; this pass re-attaches rt_Depth for its
//	own depth test so an occluded lamp does not glow through a wall. HUD entries re-apply the HUD projection as in
//	render_scene_distort.
void CRender::render_scene_emissive()
{
	m_emissive_drawn = 0;
	m_emissive_collected = (u32)m_emissive.size();
	//	R4's second r_dsgraph_render_emissive call (into rt_ssfx_bloom_emissive) runs under `if (o.ssfx_bloom)` alone and
	//	its ClearRenderTargetView does not depend on the emissive list, so this block sits ahead of the m_emissive.empty()
	//	early return: an emissive-free frame must still clear, or rt_ssfx_bloom_emissive keeps the last emissive frame's
	//	image (bound as s_emissive on the build/combine/flares passes). renderHUD is FALSE on both R4 call sites.
	//	set_RT_apply forces the scope open with no draw. Required because em.cam entries are excluded from both hud_pass
	//	loops: a list that is entirely camera-attached draws nothing, and without this call the ClearNextOpen armed below
	//	would stay latched for the next scope to inherit as an unwanted clear. A frame with nothing to draw clears once and
	//	later such frames skip the scope.
	const bool bloom_emissive = o.ssfx_bloom && Target->rt_ssfx_bloom_emissive;
	bool any_drawn = false;
	if (bloom_emissive)
		for (const EmissiveEntry& em : m_emissive)
			if (!em.cam) { any_drawn = true; break; }
	if (bloom_emissive && (any_drawn || Target->m_emissive_bloom_dirty))
	{
		RenderScopeVK.ClearNextOpen("emissive ssfx_bloom producer", 0.f);
		RCache.set_RT(Target->rt_ssfx_bloom_emissive->pRT, 0);
		RCache.set_RT(nullptr, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
		if (any_drawn)
			RCache.set_ZB_Read(Target->rt_Depth->pZRT);
		else
			RCache.set_ZB(nullptr);
		RCache.set_RT_apply();
		Target->m_emissive_bloom_dirty = any_drawn;
		for (int hud_pass = 0; hud_pass < 2; ++hud_pass)
		{
			bool any = false;
			for (const EmissiveEntry& em : m_emissive)
				if (BOOL(hud_pass) == em.hud && !em.cam) { any = true; break; }
			if (!any)
				continue;

			CHudInitializer hud_xform(hud_pass != 0);
			if (hud_pass)
				rmNear();
			for (const EmissiveEntry& em : m_emissive)
			{
				if (BOOL(hud_pass) != em.hud || em.cam)
					continue;
				//	Own field of view, as R4's sorted-graph drain (see render_scene_distort).
				CCustomFOVInitializer fov_projection(em.fov);
				RCache.set_xform_world(em.xform);
				RCache.set_Element(em.e);
				apply_object(em.robj);
				apply_lmaterial();
				//	Bloom-emissive stash drain. em.ssa is the admission ssa the collecting walk already
				//	computed (see EmissiveEntry).
				r5_vk_demand_touch_element0(em.e, em.ssa,
				    r5_vk_demand_flags_for(em.v, em.e) | vkDemandEmissive | (hud_pass ? vkDemandHUD : 0), EVkDemandPath::Emissive);
				em.v->Render(1.f);
			}
			if (hud_pass)
				rmNormal();
		}
		RCache.set_xform_world(Fidentity);
	}
	if (m_emissive.empty() || !Target->rt_Accumulator)
		return;
	PROF_EVENT("render_scene_emissive");
	//	Phase_accumulate opens the accumulator scope when it runs; if it early-returned (accumulator init
	//	failed) the scope is still the distortion one, so open the accumulator here rather than painting the
	//	emissive colour into rt_Distort.
	if (RCache.get_RT(0) != Target->rt_Accumulator->pRT)
	{
		//	Reopening is normal here (the ssfx_bloom emissive producer binds rt_ssfx_bloom_emissive on every frame it draws or
		//	clears, and phase_accumulate may have early-returned). Clearing on reopen is NOT: R4's accumulator clear is once per
		//	frame under dwAccumulatorClearMark (the first opener clears, later openers LOAD), and clearing after
		//	phase_accumulate ran would discard the frame's dynamic lighting. Only the init-failure path (mark still FALSE)
		//	clears, so the composite never samples last frame's stale light.
		if (!Target->m_accum_cleared_frame)
		{
			if (RenderDebug::Enabled())
				r5_report_gap("emissive first-cleared rt_Accumulator - phase_accumulate never ran this frame");
			RenderScopeVK.ClearNextOpen("emissive first-clear", 0.f);
			Target->m_accum_cleared_frame = TRUE;
		}
		RCache.set_RT(Target->rt_Accumulator->pRT, 0);
		RCache.set_RT(nullptr, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
	}
	RCache.set_ZB_Read(Target->rt_Depth->pZRT);
	RCache.set_xform_world(Fidentity);
	//	World entries first under the world projection, then HUD entries under theirs, as in render_scene_distort. R4's
	//	r_dsgraph_render_emissive drains three independently sorted lists (static, dynamic, mapHUDSorted.Emissive) rather
	//	than this single insertion-order pass. Deliberate non-port: every element writes through the SAME additive blend
	//	state into rt_Accumulator, and additive blending is commutative, so no draw order changes a pixel (unlike Distort,
	//	where overlapping non-blended writes overwrite, and Wmark, which has its own phase).
	//	em.cam entries are EXCLUDED from both passes below: R4's cam-attached emissive bucket (mapCamAttachedSorted.
	//	Emissive) is filled but has no consumer. The entries still land in m_emissive and count toward
	//	m_emissive_collected, so the collected/drawn gap shows in the scene report, but neither hud_pass draws them.
	for (int hud_pass = 0; hud_pass < 2; ++hud_pass)
	{
		bool any = false;
		for (const EmissiveEntry& em : m_emissive)
			if (BOOL(hud_pass) == em.hud && !em.cam) { any = true; break; }
		if (!any)
			continue;

		CHudInitializer hud_xform(hud_pass != 0);
		if (hud_pass)
			rmNear();
		for (const EmissiveEntry& em : m_emissive)
		{
			if (BOOL(hud_pass) != em.hud || em.cam)
				continue;
			//	The accumulator scope binds exactly one colour attachment, and an E[4] self-illumination
			//	element compiled against the shared deffer PS (SV_Target1+) writes outputs this scope has no
			//	room for. Same lazy-argument gate as the sibling site.
			if (RenderDebug::Enabled() && em.e->passes[0] != nullptr)
				r5_report_scope_mismatch(em.e->passes[0]->ps._get(), r5_staged_color_count());
			//	World before element (see render_scene_distort for why that order is load-bearing). Do not
			//	re-swap these two lines. Own field of view, as R4's sorted-graph drain.
			CCustomFOVInitializer fov_projection(em.fov);
			RCache.set_xform_world(em.xform);
			RCache.set_Element(em.e);
			apply_object(em.robj);
			apply_lmaterial();
			//	Accumulator emissive stash drain. em.ssa is the admission ssa the collecting walk already
			//	computed.
			r5_vk_demand_touch_element0(em.e, em.ssa,
			    r5_vk_demand_flags_for(em.v, em.e) | vkDemandEmissive | (hud_pass ? vkDemandHUD : 0), EVkDemandPath::Emissive);
			em.v->Render(1.f);
			++m_emissive_drawn;
		}
		if (hud_pass)
			rmNormal();
	}
	RCache.set_xform_world(Fidentity);

	m_emissive.clear();
}

//	The HUD item / cam-attached 3D UI (detector and dosimeter screens, eSA_HUD and eSA_CamAttached script UIs), drawn
//	from render_scene_forward at R4's slot: into the LDR scene before phase_pp and combine_2 (so hud3d.ps's unencoded
//	extended-gamma output is PQ-encoded with the scene under HDR10), AFTER the world sorted/fade_render draws and BEFORE
//	the sorted HUD pass, so nearer HUD glass covers the screens. It runs at the head of the hud_pass==1 iteration (and on
//	the m_forward.empty() early return), once per frame; after the whole of render_scene_forward it would put the
//	screens over the glass. CHudInitializer/rmNear/rmNormal are the whole of R4's r_dsgraph_render_hud_ui/
//	r_dsgraph_render_cam_ui wrappers (r__dsgraph_render.cpp is not built into R5).
static void r5_render_hud_ui3d()
{
	if (!g_hud)
		return;
	R5_PHASE(R5P_ui3d);
	if (g_hud->RenderActiveItemUIQuery())
	{
		CHudInitializer hud_xform(true);
		RImplementation.rmNear();
		g_hud->RenderActiveItemUI();
		RImplementation.rmNormal();
	}

	//	The int overload, not the bool one: its switch maps 1 to SetHudMode and 2 to SetCamMode
	//	(CHudInitializer::CHudInitializer(int)), and cam-attached UI needs mViewCam/mProjectCam. `2` is an
	//	exact match for int, so the bool ctor does not steal the call.
	if (g_hud->RenderCamAttachedUIQuery())
	{
		CHudInitializer cam_xform(2);
		RImplementation.rmNear();
		g_hud->RenderCamAttachedUI();
		RImplementation.rmNormal();
	}
}

//	Forward-blended geometry held back from the G-buffer. These write alpha-blended colour into the LDR
//	image AFTER the composite has tonemapped it (the swapchain on R5, rt_Generic_0 on R4), so they never
//	pass through the tonemap curve, exposure or fog. The caller binds that image at slot 0 with rt_Depth
//	attached (phase_forward_begin). Depth test on (the scene already wrote depth), write off (blended
//	surfaces do not occlude). Each element carries its own blend state from its blender. HUD entries
//	re-apply the HUD projection, the same convention render_scene_distort uses.
void CRender::render_scene_forward()
{
	PROF_EVENT("render_scene_forward");
	//	R4's render_forward draws the world in this order: priority-1 static and dynamic queues (forward particles ride the
	//	dynamic queue), fade_render, then r_dsgraph_render_sorted (renderable UI drain, then strict-sorted geometry), then
	//	the HUD UI, sorted HUD and cam-attached buckets. This is the span between the queue-1 draws and the strict-sorted
	//	draws, and it must run exactly once per frame even with no geometry: a frame with only particles, a faded portal or
	//	a renderable UI still needs it.
	const auto between_queue1_and_sorted = [this]()
	{
		render_scene_particles();
		fade_portals_render();
		render_renderable_ui();
	};
	if (m_forward.empty())
	{
		between_queue1_and_sorted();
		//	No forward geometry, so no hud_pass==1 walk to hang the HUD UI on: draw it here, its only call on
		//	this path.
		r5_render_hud_ui3d();
		//	hidden objects redraw into the coverage targets whatever else is forward
		r5_bus_mask_replay_forward();
		return;
	}
	//	Only the strict-B2F half is depth-ordered, as in R4: R4 sorts non-strict forward elements by a pointer-built sortKey
	//	(r__dsgraph_types.h), not distance, and only the strict list (mapDynamicSorted.Sorted) is back to front. Sorting
	//	the whole list would reorder the iPriority/2 half (water, the R1-era `vert` fences) against DX11. stable_partition
	//	keeps the non-strict elements first in insertion order, an approximation (R4's order depends on allocator placement
	//	and is not stable there either) that differs only where two non-strict blended elements overlap. Non-strict then
	//	strict is R4's order. Back to front for the strict tail is what bStrictB2F means: these elements test depth but do
	//	not write it, so draw order alone resolves two blended layers (unsorted, a weapon lens and its reticle can land in
	//	either order). Distance is to the visual's bounding-sphere centre in world space.
	const auto strict_begin =
		std::stable_partition(m_forward.begin(), m_forward.end(),
		                      [](const ForwardEntry& f) { return !f.e->flags.bStrictB2F; });
	std::sort(strict_begin, m_forward.end(),
	          [](const ForwardEntry& a, const ForwardEntry& b)
	          {
		          Fvector ca, cb;
		          a.xform.transform_tiny(ca, a.v->vis.sphere.P);
		          b.xform.transform_tiny(cb, b.v->vis.sphere.P);
		          return ca.distance_to_sqr(Device.vCameraPosition) >
		                 cb.distance_to_sqr(Device.vCameraPosition);
	          });

	//	Census: fade_portals_render() below clears m_faded_portals the moment it drains it, so the count is
	//	snapshotted before the hud_pass loop reaches it (the '* VK forward:' line below carries it).
	const u32 fade_portals_drained = u32(m_faded_portals.size());
	for (int hud_pass = 0; hud_pass < 2; ++hud_pass)
	{
		//	HUD item / cam-attached 3D UI at its R4 slot: after the world pass (hud_pass==0, including
		//	fade_portals_render and the strict-sorted half) and before the sorted HUD glass below. Ahead of the
		//	`any` check so a frame with no HUD forward entries still draws it, once.
		if (hud_pass == 1)
			r5_render_hud_ui3d();
		bool any = false;
		for (const ForwardEntry& f : m_forward)
			if (BOOL(hud_pass) == f.hud && !f.cam) { any = true; break; }
		if (!any)
		{
			//	Still run the queue-1 to sorted span at its R4 slot even when this hud_pass has nothing else
			//	to draw (see the m_forward.empty() early return above).
			if (hud_pass == 0)
				between_queue1_and_sorted();
			continue;
		}
		CHudInitializer hud_xform(hud_pass != 0);
		if (hud_pass)
			rmNear();
		//	R4's render_forward slot: r_dsgraph_render_dynamic(1) (non-strict sub-loop), then fade_render(), then
		//	r_dsgraph_render_sorted(false) (strict-sorted sub-loop). The m_forward partition above lays out [non-strict]
		//	[strict-B2F, back-to-front] regardless of hud/cam flags, so splitting this hud_pass's filtered walk at strict_begin
		//	and firing between_queue1_and_sorted() once between the halves reproduces R4's relative order. That span runs only
		//	on the world pass (hud_pass==0): fade_render never touches HUD geometry, and r_dsgraph_render_sorted_hud is a
		//	separate, later R4 call.
		auto draw_entry = [&](const ForwardEntry& f)
		{
			//	World before element (see render_scene_distort). Do not re-swap these two lines.
			//	Own field of view: R4's queue-1 packet draw takes the near depth range with it, its
			//	strict-sorted drain does not, and a HUD entry already sits inside the HUD pass's near range.
			CCustomFOVInitializer fov_projection(f.fov, !f.hud && !f.e->flags.bStrictB2F);
			RCache.set_xform_world(f.xform);
			RCache.set_Element(f.e);
			apply_object(f.robj);
			apply_lmaterial();
			//	Forward stash drain. f.ssa is the admission ssa the collecting walk already computed.
			r5_vk_demand_touch_element0(f.e, f.ssa, r5_vk_demand_flags_for(f.v, f.e) | (f.hud ? vkDemandHUD : 0), EVkDemandPath::Forward);
			f.v->Render(1.f);
		};
		for (auto it = m_forward.begin(); it != strict_begin; ++it)
		{
			const ForwardEntry& f = *it;
			if (BOOL(hud_pass) != f.hud || f.cam)
				continue;
			draw_entry(f);
		}
		if (hud_pass == 0)
			between_queue1_and_sorted();
		for (auto it = strict_begin; it != m_forward.end(); ++it)
		{
			const ForwardEntry& f = *it;
			if (BOOL(hud_pass) != f.hud || f.cam)
				continue;
			draw_entry(f);
		}
		if (hud_pass)
			rmNormal();
	}

	//	Third bucket: non-strict-B2F eSA_CamAttached visuals whose element is forward class (iPriority/2 != 0). R4 draws
	//	every non-strict cam-attached visual in the G-buffer HUD pass, but a forward-class pixel shader writes one output
	//	and cannot draw into the four-attachment G-buffer scope, so these draw in this LDR pass under the CAM projection
	//	(add_Dynamic runs under HUD's). Deferred ones (iPriority/2 == 0) take r5_render_cam_deferred. A nested
	//	CHudInitializer(2) equals R4's SetCamMode flip: set() snapshots the caller's matrices at construction and
	//	SetDefaultMode() restores them.
	//	R4's mapCamAttached drain sorts ascending on sortKey = distSQ, so front-to-back, the opposite of the fourth bucket;
	//	sorted over a scratch pointer list so the strict-B2F partition above stays untouched. Single pass: R4 calls
	//	set_Element with its default pass 0 too, so a multi-pass cam-attached shader shows only its first pass there as well.
	{
		static xr_vector<const ForwardEntry*> s_cam_plain;
		s_cam_plain.clear();
		for (const ForwardEntry& f : m_forward)
			if (f.cam && !f.e->flags.bStrictB2F)
				s_cam_plain.push_back(&f);
		if (!s_cam_plain.empty())
		{
			std::sort(s_cam_plain.begin(), s_cam_plain.end(),
			          [](const ForwardEntry* a, const ForwardEntry* b)
			          {
				          Fvector ca, cb;
				          a->xform.transform_tiny(ca, a->v->vis.sphere.P);
				          b->xform.transform_tiny(cb, b->v->vis.sphere.P);
				          return ca.distance_to_sqr(Device.vCameraPosition) <
				                 cb.distance_to_sqr(Device.vCameraPosition);
			          });
			CHudInitializer cam_plain_xform(2);
			rmNear();
			for (const ForwardEntry* f : s_cam_plain)
			{
				//	Own field of view; the cam bracket already holds the near range.
				CCustomFOVInitializer fov_projection(f->fov);
				RCache.set_xform_world(f->xform);
				RCache.set_Element(f->e);
				apply_object(f->robj);
				apply_lmaterial();
				//	Cam-attached forward bucket. f->ssa is the admission ssa the collecting walk already
				//	computed. Flagged HUD like the plain forward drain's f.hud entries: CHudInitializer(2) is the
				//	CAM projection, HUD-adjacent (weapon-attached script effects).
				r5_vk_demand_touch_element0(f->e, f->ssa, r5_vk_demand_flags_for(f->v, f->e) | vkDemandHUD, EVkDemandPath::Forward);
				f->v->Render(1.f);
			}
			rmNormal();
		}
	}

	//	Fourth bucket: eSA_CamAttached attachments whose element IS strict-B2F (R4's mapCamAttachedSorted.Sorted slot, the
	//	tail of r_dsgraph_render_sorted after the sorted HUD). They carry hud==TRUE too (RenderCamAttached holds
	//	set_HUD(TRUE)) but need the CAM projection, so they are excluded from the hud pass above and drawn under
	//	CHudInitializer(2) (the int overload, which alone reaches SetCamMode). bStrictB2F is checked alongside cam because
	//	the bucket above shares the cam flag for its non-strict entries; without it every plain cam entry would draw twice.
	{
		bool any_cam = false;
		for (const ForwardEntry& f : m_forward)
			if (f.cam && f.e->flags.bStrictB2F) { any_cam = true; break; }
		if (any_cam)
		{
			CHudInitializer cam_xform(2);
			rmNear();
			for (const ForwardEntry& f : m_forward)
			{
				if (!f.cam || !f.e->flags.bStrictB2F)
					continue;
				//	Own field of view; the cam bracket already holds the near range.
				CCustomFOVInitializer fov_projection(f.fov);
				RCache.set_xform_world(f.xform);
				RCache.set_Element(f.e);
				apply_object(f.robj);
				apply_lmaterial();
				//	Cam-attached strict-B2F forward bucket. f.ssa, HUD-flagged as in the plain cam bucket
				//	above.
				r5_vk_demand_touch_element0(f.e, f.ssa, r5_vk_demand_flags_for(f.v, f.e) | vkDemandHUD, EVkDemandPath::Forward);
				f.v->Render(1.f);
			}
			rmNormal();
		}
	}

	//	Which pass each blended element drew in, and the two constants the reticle shader reads. The reticle is a pure
	//	screen-space fetch (s_base.Load(pos2d.xyz) sized from screen_res and m_hud_params), so a wrong factor walks the Load
	//	off the 512px texture and returns zero, which looks like depth occlusion. hud 0 means the element never got the HUD
	//	depth range (depth is live); hud non-zero exonerates depth, leaving the constants.
	static u32 s_fwd_last = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_fwd_last, 10000))
	{
		u32 world = 0, hud = 0, cam_imm = 0, cam_sorted = 0, water_drawn = 0;
		//	Count unique water visuals (entries with distinct v pointers). Small fixed-size table because
		//	this runs inside a wall-clock gate and the list is bounded per frame. Unique ~ total means
		//	distinct tiles; unique << total means repeated draws.
		const dxRender_Visual* wv_seen[256] = {};
		u32 water_unique = 0;
		for (const ForwardEntry& f : m_forward)
		{
			//	Cam is checked first: cam entries carry hud==TRUE too (see ForwardEntry), so this must stay an if/else-if chain or a
			//	cam entry counts in both buckets. Immediate (non-strict-B2F) and sorted (strict-B2F tail) draw at different frame
			//	positions, hence separate counts.
			if (f.cam)
				f.e->flags.bStrictB2F ? ++cam_sorted : ++cam_imm;
			else if (f.hud)
				++hud;
			else
				++world;
			if (f.e->flags.isWater)
			{
				++water_drawn;
				u32 j = 0;
				for (; j < water_unique; ++j)
					if (wv_seen[j] == f.v) break;
				if (j == water_unique && water_unique < 256)
					wv_seen[water_unique++] = f.v;
			}
		}
		const Fvector4& hp = g_pGamePersistent->m_pGShaderConstants->hud_params;
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK forward: %u world, %u hud, %u cam (%u imm, %u sorted) | water %u drawn (%u unique visuals) | "
		    "screen_res %ux%u | hud_params %.4f %.4f %.4f %.4f | "
		    "heap-pressure mip skip %u | fade portals %u",
		    world, hud, cam_imm + cam_sorted, cam_imm, cam_sorted, water_drawn, water_unique,
		    Device.dwWidth, Device.dwHeight, hp.x, hp.y, hp.z, hp.w,
		    HWVK.HeapPressureSkip(), fade_portals_drained);

		//	Every texture the HUD forward elements sample, with its ACTUAL extent. The reticle shader sizes its lookup from a
		//	hardcoded 512.0 and reads with s_base.Load, so a texture that arrived smaller (r5_load_dds does that under heap
		//	pressure, also on UI textures) sends the Load off the image and returns zero, which looks like depth occlusion.
		for (const ForwardEntry& f : m_forward)
		{
			if (!f.hud || !f.e || f.e->passes.empty())
				continue;
			SPass& P = *f.e->passes[0];
			if (!P.T._get() || P.T->empty())
				continue;
			for (u32 i = 0; i < P.T->size(); ++i)
			{
				CTexture* t = (*P.T)[i].second._get();
				if (!t)
					continue;
				//	IScopeLense is the field to read. On DX11 it is dispatched first in r__dsgraph_build and every non-zero case returns
				//	immediately (type 1 pins the element to mapHUD keyed on EPS, so a lens is forced to the front; 2 and 3 get their own
				//	passes). R5 implements none of that DX11-only block, so a lens falls through to the ordinary blended path and the
				//	distance sort orders it against the glass in front of it. Non-zero here means the sort is the defect, not the depth
				//	range.
				RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK hud tex: '%s' slot %u  %ux%u | scope lens %u%s",
				    t->cName.c_str(), (*P.T)[i].first, t->get_Width(), t->get_Height(),
				    u32(f.e->flags.iScopeLense),
				    (512 == t->get_Width() || 0 == t->get_Width()) ? "" : "  <-- not 512, Load will miss");
			}
		}
	}
	//	Shader bus object masks, forward and sorted world meshes into the coverage targets, then forward HUD
	//	meshes under the HUD projection (R4's r_dsgraph_render_bus_forward; the HUD part extends it to the
	//	HUD entries R5 keeps in this list). Cam-attached entries redrew above.
	if (g_r5_bus_forward)
	{
		bool hud_any = false;
		for (const ForwardEntry& f : m_forward)
			if (!f.cam && r5_bus_mask_wants_forward(f.bus_tag))
			{
				hud_any = hud_any || f.hud;
				r5_bus_mask_capture(f.hud ? R5_BUSMASK_FORWARD_HUD : R5_BUSMASK_FORWARD, f.v, f.e, f.xform, f.robj, 1.f,
				                    f.fov, f.bus_tag);
			}
		if (hud_any)
		{
			CHudInitializer hud_xform(true);
			rmNear();
			r5_bus_mask_replay_forward_hud();
			rmNormal();
		}
	}
	r5_bus_mask_replay_forward();
	m_forward_count = (u32)m_forward.size();
	m_forward.clear();
}

//	Deferred eSA_CamAttached visuals, R4's mapCamAttached drain in r_dsgraph_render_hud: after the ordinary HUD list,
//	under the CAM projection and the near range, in the G-buffer scope. add_Dynamic runs under the HUD projection inside
//	g_hud->Render_Last, so it only files the entries here and this draws them once Render_Last has returned. Sorted
//	ascending on distSQ (nearest first), first pass only, as R4. The list lives in this file because no state outside it
//	touches it: add_Dynamic fills it, the HUD block of Render drains it, render_static_reset clears it.
static xr_vector<CRender::ForwardEntry> s_cam_deferred;

static void r5_render_cam_deferred()
{
	if (s_cam_deferred.empty())
		return;
	std::sort(s_cam_deferred.begin(), s_cam_deferred.end(),
	          [](const CRender::ForwardEntry& a, const CRender::ForwardEntry& b)
	          {
		          Fvector ca, cb;
		          a.xform.transform_tiny(ca, a.v->vis.sphere.P);
		          b.xform.transform_tiny(cb, b.v->vis.sphere.P);
		          return ca.distance_to_sqr(Device.vCameraPosition) < cb.distance_to_sqr(Device.vCameraPosition);
	          });
	CHudInitializer cam_xform(2);
	RImplementation.rmNear();
	for (const CRender::ForwardEntry& f : s_cam_deferred)
	{
		if (RenderDebug::Enabled() && !f.e->passes.empty() && f.e->passes[0])
			r5_report_scope_mismatch(f.e->passes[0]->ps._get(), r5_staged_color_count());
		//	Own field of view; the cam bracket already holds the near range.
		CCustomFOVInitializer fov_projection(f.fov);
		RCache.set_xform_world(f.xform);
		RCache.set_Element(f.e);
		RImplementation.apply_object(f.robj);
		RImplementation.apply_lmaterial();
		r5_vk_demand_touch_element0(f.e, f.ssa, r5_vk_demand_flags_for(f.v, f.e) | vkDemandHUD, EVkDemandPath::Dynamic);
		f.v->Render(1.f);
	}
	//	Shader bus object mask: the same draws into the mask target under this projection, first pass only
	//	like the colour draw above (R4's r_dsgraph_render_hud_mask over mapCamAttached).
	if (g_r5_bus_hud || g_r5_bus_mask_on)
	{
		for (const CRender::ForwardEntry& f : s_cam_deferred)
			if (f.bus_tag)
				r5_bus_mask_capture(R5_BUSMASK_CAM, f.v, f.e, f.xform, f.robj, 1.f, f.fov, f.bus_tag);
		r5_bus_mask_replay_cam();
	}
	RImplementation.rmNormal();
	RCache.set_xform_world(Fidentity);
	s_cam_deferred.clear();
}

//	3DSS types 1/2 (back/zwrite lens), R4's r_dsgraph_render_hud. Called from the R5P_hud block right after
//	g_hud->Render_Last() returns, while its CHudInitializer(true) bracket is still live (R4 holds it for the whole of
//	r_dsgraph_render_hud). Type 1 (m_scope_back) drains under that block's rmNear(), ahead of its rmNormal(), matching
//	R4's mapHUD drain under the first rmNear()/rmNormal() pair. m_scope_back is R4's mapHUD itself: add_Dynamic's plain
//	HUD arm collects into the SAME list, keyed on distSQ, so it sorts and drains here alongside type 1 in one pass (R4's
//	single r_dsgraph_render_graph_sorted(mapHUD); see ScopeLenseEntry in r5.h). Type 2 (m_scope_zwrite) drains AFTER
//	this function's rmNormal(): R4's mapScopeHUD block runs after the first rmNormal(), under the NORMAL depth range
//	while the same CHudInitializer(true) keeps the HUD projection. Gated on scope_3D_fake_enabled as in R4; slot 3 is
//	redirected to rt_ssfx_temp for the duration of the drain, then restored to null or rt_MotionVectors depending on
//	o.ssfx_motionvectors (R4's restore branch).
void CRender::render_scope_hud()
{
	if (!scope_3D_fake_enabled)
		return;

	//	R4's r_dsgraph_render_graph_sorted reads back item.ssa (threaded in unchanged from
	//	r__dsgraph_build.cpp's CalcSSA at routing time, see ScopeLenseEntry) as
	//	`V->Render(calcLOD(item.ssa, V->vis.sphere.R))`. A forced Render(1.f) would discard that per-item
	//	SSA, always draw full detail and break the GLOD transition.
	auto draw_scope = [this](const ScopeLenseEntry& s)
	{
		//	Own field of view, as R4's sorted-graph drain draws mapHUD/mapScopeHUD items; the caller's
		//	bracket holds the near range.
		CCustomFOVInitializer fov_projection(s.fov);
		RCache.set_xform_world(s.xform);
		RCache.set_Element(s.e);
		apply_object(s.robj);
		apply_lmaterial();
		//	3DSS lens/zwrite drain (single pass, s.e->passes[0], matching set_Element(s.e)'s implicit pass
		//	0). s.ssa is the same value calcLOD below consumes.
		r5_vk_demand_touch_element0(s.e, s.ssa, r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::ScopeHud);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	};

	if (!m_scope_back.empty())
	{
		//	This list mixes type-1 lens entries (key=EPS, is_lens=true) with ordinary HUD geometry deferred
		//	from add_Dynamic's plain `else` arm (key=distSQ, is_lens=false); R4's mapHUD shares both.
		//	DSGraphItem<float,false>::operator< (R4's mapHUD is Reverse=false) is plain ascending sortKey,
		//	matching R4's single std::sort(mapHUD) call. EPS is many orders of magnitude below any real
		//	distSQ, so every lens entry sorts ahead of every ordinary entry, as in R4.
		std::sort(m_scope_back.begin(), m_scope_back.end(),
		          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key < b.key; });
		rmNear();
		for (const ScopeLenseEntry& s : m_scope_back)
		{
			if (s.is_lens)
			{
				draw_scope(s);
				continue;
			}
			//	Ordinary HUD entry: the same per-pass immediate-mode loop as R4's mapDynamicPasses, replayed
			//	here so it shares this drain's sort order with the lens entries.
			for (u32 iPass = 0; iPass < s.e->passes.size(); ++iPass)
			{
				if (s.e->passes[iPass] == nullptr)
					continue;
				if (RenderDebug::Enabled())
					r5_report_scope_mismatch(s.e->passes[iPass]->ps._get(), r5_staged_color_count());
				//	World before element (see render_scene_distort). Do not re-swap these two lines.
				CCustomFOVInitializer fov_projection(s.fov);
				RCache.set_xform_world(s.xform);
				RCache.set_Element(s.e, iPass);
				apply_object(s.robj);
				apply_lmaterial();
				const float LOD = calcLOD(s.ssa, s.v->vis.sphere.R);
				set_LOD(LOD);
				//	Ordinary HUD entry replay of add_Dynamic's own per-pass draw arm: real ssa (s.ssa),
				//	touched per pass like the dynamic immediate site.
				r5_vk_demand_touch_pass(s.e->passes[iPass]._get(), s.ssa,
				    r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::ScopeHud);
				s.v->Render(LOD);
			}
		}
		rmNormal();
	}

	if (!m_scope_zwrite.empty() && Target && Target->rt_ssfx_temp)
	{
		//	DSGraphItem<float,false>::operator< (R4's mapScopeHUD is Reverse=false): plain ascending distSQ,
		//	nearest first.
		std::sort(m_scope_zwrite.begin(), m_scope_zwrite.end(),
		          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key < b.key; });
		RCache.set_RT(Target->rt_ssfx_temp->pRT, 3);
		for (const ScopeLenseEntry& s : m_scope_zwrite)
			draw_scope(s);
		if (!o.ssfx_motionvectors)
			RCache.set_RT(nullptr, 3);
		else if (Target->rt_MotionVectors)
			RCache.set_RT(Target->rt_MotionVectors->pRT, 3);
	}
	RCache.set_xform_world(Fidentity);
}

//	--------------------------------------------------------------------------
//	3DSS type 3 (reticle), R4's render_Reticle()/r_dsgraph_render_ScopeSorted(): strict back-to-front under
//	HUD projection. Called from CRenderTarget::phase_3DSSReticle() (r5_rendertarget_ssfx.cpp), R4's own
//	call shape (RImplementation.render_Reticle() -> GMBase.r_dsgraph_render_ScopeSorted()).
void CRender::render_ScopeSorted()
{
	if (m_scope_reticle.empty())
		return;

	//	DSGraphItem<float,true>::operator<: `other.sortKey < sortKey`, so std::sort leaves the FARTHEST
	//	entry first: descending distSQ, R4's strict back-to-front (the direction render_scene_forward's
	//	strict-B2F tail sorts in).
	std::sort(m_scope_reticle.begin(), m_scope_reticle.end(),
	          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key > b.key; });

	CHudInitializer initializer(true);
	rmNear();
	for (const ScopeLenseEntry& s : m_scope_reticle)
	{
		//	Own field of view, as R4's mapScopeHUDSorted drain.
		CCustomFOVInitializer fov_projection(s.fov);
		RCache.set_xform_world(s.xform);
		RCache.set_Element(s.e);
		apply_object(s.robj);
		apply_lmaterial();
		//	Same shape as render_scope_hud's draw_scope: reticle drain, single pass (set_Element(s.e)
		//	defaults to pass 0), real ssa.
		r5_vk_demand_touch_element0(s.e, s.ssa, r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::ScopeHud);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	}
	rmNormal();
	RCache.set_xform_world(Fidentity);
}

//	--------------------------------------------------------------------------
//	R4's r_dsgraph_render_hudfull (o.ssfx_core): the ordinary HUD geometry the G-buffer HUD draw already
//	drew, redrawn without jitter so the upscaled position pass has a jitter-free HUD depth. Same element,
//	same transform, element 0 only as R4 (the queue holds one entry per visual, not per pass). R4 does not
//	call apply_object/apply_lmaterial here; they are kept because every R5 element draw stages them, and
//	the constants they set are the same ones the original HUD draw used.
void CRender::render_hudfull(bool scope_fix)
{
	if (!m_hud_mask.empty())
	{
		std::sort(m_hud_mask.begin(), m_hud_mask.end(),
		          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key < b.key; });
		CHudInitializer hud_xform(true);
		rmNear();
		for (const ScopeLenseEntry& s : m_hud_mask)
		{
			RCache.set_xform_world(s.xform);
			RCache.set_Element(s.e);
			apply_object(s.robj);
			apply_lmaterial();
			//	No jitter here: R4's own override.
			RCache.set_c("ssfx_jitter", 0.f, 0.f, 0.f, 0.f);
			s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
		}
		rmNormal();
		RCache.set_xform_world(Fidentity);
	}
	m_hud_mask.clear();

	if (scope_fix)
		render_scope_fix(0);
}

//	R4's r_dsgraph_render_ScopeSorted_fix: the reticle entries redrawn with the SSFX 3DSS mask shader
//	(phase 0: depth-tested silhouette of the scope mesh) or border shader (phase 1: the same mesh scaled
//	1.1x about its box centre, drawing only the ring around the silhouette). The element is the shader's
//	E[0], bound the way the other global material overrides are (render_scene_water). R4 queues these
//	entries without a field of view, so none is applied; the caller has staged the target and depth.
void CRender::render_scope_fix(int phase)
{
	if (m_scope_reticle.empty() || !Target)
		return;
	ref_shader& shader = (0 == phase) ? Target->s_ssfx_3dss_mask : Target->s_ssfx_3dss_edge;
	if (!shader._get() || !shader->E[0]._get())
		return;
	ShaderElement* e = &*shader->E[0];

	CHudInitializer hud_xform(true);
	rmNear();
	for (const ScopeLenseEntry& s : m_scope_reticle)
	{
		Fvector center;
		center.set(0.f, 0.f, 0.f);
		float scale = 1.f;
		if (0 != phase)
		{
			s.v->vis.box.getcenter(center);
			scale = 1.1f;
		}
		RCache.set_xform_world(s.xform);
		RCache.set_Element(e);
		apply_object(s.robj);
		apply_lmaterial();
		RCache.set_c("m_center", center.x, center.y, center.z, scale);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	}
	rmNormal();
	RCache.set_xform_world(Fidentity);
}

//	R4's r_dsgraph_render_afterupscaling (o.ssfx_core): the afterupscaling(true) entries under HUD
//	projection, without jitter, after TAA, so they land on the resolved scene instead of being smeared by
//	the temporal blend. Element 0 only, as R4.
void CRender::render_afterupscaling()
{
	if (m_after_upscaling.empty())
		return;
	CHudInitializer hud_xform(true);
	rmNear();
	for (const ScopeLenseEntry& s : m_after_upscaling)
	{
		RCache.set_xform_world(s.xform);
		RCache.set_Element(s.e);
		apply_object(s.robj);
		apply_lmaterial();
		RCache.set_c("ssfx_jitter", 0.f, 0.f, 0.f, 0.f);
		r5_vk_demand_touch_element0(s.e, s.ssa, r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::Forward);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	}
	rmNormal();
	RCache.set_xform_world(Fidentity);
	m_after_upscaling.clear();
}

//	Scope/shader output-layout guard. An element whose pixel shader declares more SV_Target outputs than the open render
//	scope has attachments silently drops the extras (deffer_particle in a 1-attachment scope lost the colour target).
//	N > M is the actionable direction; N < M is legal unless the caller proved the element is forward-class
//	(non-particle, iPriority/2 != 0) and its pass declares exactly one output, which can only mean a forward shader
//	inside the deferred scope. Callers that have not proven the class pass forward_class=false.
//	Wall-clock throttled, deduped per shader name per window; the dedup set resets on the tick a line prints, or a cap
//	filled during the loading screen would go permanently silent.
static u32 s_scope_report_next = 0;
static LPCSTR s_scope_seen[16];

static void r5_report_scope_mismatch(const SPS* ps, u32 scope_attachments, bool forward_class)
{
	if (!ps)
		return;
	const bool over = ps->ps_outputs > scope_attachments;
	const bool under = forward_class && ps->ps_outputs == 1 && scope_attachments > 1;
	if (!over && !under)
		return;   // outputs all land in an attachment, or an unproven short-fall: not this class

	const u32 now = Device.dwTimeGlobal;
	if (now >= s_scope_report_next)
	{
		s_scope_report_next = now + 10000;   // 10 s window
		for (LPCSTR& e : s_scope_seen)
			e = nullptr;   // re-arm the dedup set on the same tick a line may print
	}
	LPCSTR name = ps->cName.c_str();
	for (LPCSTR& e : s_scope_seen)
	{
		if (e == name)
			return;   // already reported this window
		if (!e)
		{
			e = name;
			break;
		}
	}
	if (over)
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK scope: '%s' PS declares %u outputs, scope has %u attachments",
		    name, ps->ps_outputs, scope_attachments);
	else
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK scope: '%s' forward-class PS declares 1 output, deferred scope has %u attachments",
		    name, scope_attachments);
}

//	The STAGED render-target bindings are the scope the next draw will open (the draw commits them on its first Render,
//	after this check). The committed scope (RenderScopeVK) is the wrong comparison: phase_scene_begin stages the G-buffer
//	bindings without opening the scope, so the first draw of every frame would be measured against the previous
//	(one-attachment sky) scope and report a mismatch that never happens at rasterization.
static u32 r5_staged_color_count()
{
	u32 count = 0;
	for (u32 i = 0; i < 4; ++i)
		if (RCache.get_RT(i))
			++count;
	return count;
}

//	Sort keys for FlatDraw (see its declaration). Free functions so the collect loop stays readable; both
//	are called once per appended entry.
static u64 r5_flat_pipe_key(const SPass* P)
{
	const auto mix = [](u64 x)
	{
		x ^= x >> 33;
		x *= 0xff51afd7ed558ccdULL;
		x ^= x >> 33;
		return x;
	};
	const u64 vs = reinterpret_cast<uintptr_t>(P->vs._get());
	const u64 ps = reinterpret_cast<uintptr_t>(P->ps._get());
	const u64 st = reinterpret_cast<uintptr_t>(P->state._get());
	const u64 shader = mix(vs ^ (mix(ps) + 0x9E3779B97F4A7C15ULL));
	return (shader & 0xFFFFFFFF00000000ULL) | (mix(st) >> 32);
}

static u16 r5_flat_depth_q(float dist_sq)
{
	float d = _sqrt(dist_sq);
	//	Written so NaN (every comparison false) and +inf both take the clamp.
	if (!(d < 32767.f))
		d = 32767.f;
	if (!(d > 0.f))
		d = 0.f;
	return u16(d * 2.f);
}

//	Flat draw sort (see the draw phase of render_scene_static for the key order and why it is legal). pass, pipe_key,
//	ctable_key and tex_key are pure functions of (pass, p) filled from the SPass at collect time. A frame has only
//	~250-330 distinct (pass, p) pairs against thousands of entries, so the pairs are ranked once with the full comparator
//	and entries bucketed by rank; only (depth_q, v) is left to a per-bucket std::sort. The result equals std::sort over
//	(pass, pipe_key, ctable_key, tex_key, p, depth_q, v), a total order on distinct entries ((pass, v) is unique). Scratch
//	is file-static and kept, so a steady-state frame allocates nothing.
namespace
{
	struct FlatGroup
	{
		SPass* p;
		u64 pipe_key;
		const void* ctable_key;
		const void* tex_key;
		u32 count;
		u32 start; // first slot of this group's bucket in the sorted array
		u32 cursor; // next free slot while scattering
		u16 pass;
	};

	struct FlatSortStats
	{
		u32 groups;
		u32 max_bucket;
	};
} // namespace

static xr_vector<FlatGroup> s_flat_groups;
static xr_vector<u32> s_flat_group_order; // group indices in rank order
static xr_vector<u32> s_flat_group_of; // per entry: its group index
static xr_vector<u32> s_flat_group_table; // open addressing over (pass, p): group index + 1, 0 = empty
static xr_vector<CRender::FlatDraw> s_flat_sorted; // swapped with m_flat_draws, both keep their capacity

static FlatSortStats r5_flat_sort(xr_vector<CRender::FlatDraw>& draws)
{
	typedef CRender::FlatDraw FlatDraw;
	const u32 n = u32(draws.size());
	if (n < 2)
		return {n, n};
	FlatSortStats stats = {0, 0};

	const auto hash = [](const SPass* p, u16 pass) -> u64
	{
		const u64 k = u64(reinterpret_cast<uintptr_t>(p)) ^ (u64(pass) * 0x9E3779B97F4A7C15ULL);
		return k * 0xff51afd7ed558ccdULL;
	};

	xr_vector<FlatGroup>& groups = s_flat_groups;
	groups.clear();
	if (s_flat_group_of.size() < n)
		s_flat_group_of.resize(n);

	//	Table size is a power of two kept across frames (never shrunk), starting at 1024 slots, doubled
	//	whenever the groups pass half of it so probes stay short on a frame with unusually many distinct
	//	passes.
	u32 bits = 10;
	while ((size_t(1) << bits) < s_flat_group_table.size())
		++bits;
	s_flat_group_table.assign(size_t(1) << bits, 0);

	for (u32 i = 0; i < n; ++i)
	{
		const FlatDraw& d = draws[i];
		const u32 mask = u32((size_t(1) << bits) - 1);
		u32 slot = u32(hash(d.p, d.pass) >> (64 - bits));
		for (;; slot = (slot + 1) & mask)
		{
			const u32 e = s_flat_group_table[slot];
			if (e == 0)
			{
				s_flat_group_table[slot] = u32(groups.size()) + 1;
				s_flat_group_of[i] = u32(groups.size());
				groups.push_back({d.p, d.pipe_key, d.ctable_key, d.tex_key, 1, 0, 0, d.pass});
				break;
			}
			FlatGroup& g = groups[e - 1];
			if (g.p == d.p && g.pass == d.pass)
			{
				++g.count;
				s_flat_group_of[i] = e - 1;
				break;
			}
		}
		if (groups.size() * 2 > (size_t(1) << bits))
		{
			++bits;
			s_flat_group_table.assign(size_t(1) << bits, 0);
			const u32 grown_mask = u32((size_t(1) << bits) - 1);
			for (u32 g = 0; g < groups.size(); ++g)
			{
				u32 s = u32(hash(groups[g].p, groups[g].pass) >> (64 - bits));
				while (s_flat_group_table[s])
					s = (s + 1) & grown_mask;
				s_flat_group_table[s] = g + 1;
			}
		}
	}

	//	Rank the groups with the entry comparator's own first five keys, in its order. Two distinct groups
	//	never tie: the last key is p and (pass, p) is the group identity.
	xr_vector<u32>& order = s_flat_group_order;
	const u32 group_count = u32(groups.size());
	order.resize(group_count);
	for (u32 g = 0; g < group_count; ++g)
		order[g] = g;
	std::sort(order.begin(), order.end(),
	          [&groups](u32 ia, u32 ib)
	          {
		          const FlatGroup& a = groups[ia];
		          const FlatGroup& b = groups[ib];
		          if (a.pass != b.pass)
			          return a.pass < b.pass;
		          if (a.pipe_key != b.pipe_key)
			          return a.pipe_key < b.pipe_key;
		          if (a.ctable_key != b.ctable_key)
			          return std::less<const void*>()(a.ctable_key, b.ctable_key);
		          if (a.tex_key != b.tex_key)
			          return std::less<const void*>()(a.tex_key, b.tex_key);
		          return std::less<SPass*>()(a.p, b.p);
	          });
	u32 running = 0;
	for (u32 r = 0; r < group_count; ++r)
	{
		FlatGroup& g = groups[order[r]];
		g.start = g.cursor = running;
		running += g.count;
		if (g.count > stats.max_bucket)
			stats.max_bucket = g.count;
	}
	stats.groups = group_count;

	xr_vector<FlatDraw>& out = s_flat_sorted;
	if (out.size() < n)
		out.resize(n);
	for (u32 i = 0; i < n; ++i)
		out[groups[s_flat_group_of[i]].cursor++] = draws[i];
	for (u32 r = 0; r < group_count; ++r)
	{
		const FlatGroup& g = groups[order[r]];
		if (g.count > 1)
			std::sort(out.begin() + g.start, out.begin() + (g.start + g.count),
			          [](const FlatDraw& a, const FlatDraw& b)
			          {
				          if (a.depth_q != b.depth_q)
					          return a.depth_q < b.depth_q;
				          return std::less<dxRender_Visual*>()(a.v, b.v);
			          });
	}
	//	`out` may be longer than n from a bigger earlier frame; the stale tail is dropped, not read.
	draws.swap(out);
	draws.resize(n);
	return stats;
}

//	State render_scene_static's phases share: the walk and draw counters, the nearest-rejection census, the walk
//	timers and the camera sector walk's result. Built once per call, in render_scene_static.
struct R5StaticFrame
{
	R5StaticFrame(xr_set<u64>& tiny_set, xr_set<u64>& lod_set) : seen_tiny(tiny_set), seen_lod(lod_set) {}

	u32 sectors_reached = 0;
	SectorTraverseStats camera_walk_stats{};

	u32 drawn = 0, skipped = 0, culled = 0, tiny = 0, occluded = 0,
	    skip_hier = 0, skip_lod = 0, skip_lod_child = 0, nulls = 0, b2f_forward = 0, water_ssfx = 0,
	    wmarks = 0, lods = 0, pass_draws = 0, no_sector = 0, sector_unreached = 0,
	    hom_tests = 0, hom_rasters = 0, admitted = 0;
	u32 by_type[16] = {};
	//	Static population census: local, not `static`, matching by_type's per-frame-then-print convention;
	//	printed in this function's -dxdebug report block.
	u32 static_ssa_hist[8] = {};
	u32 static_lod_hist[4] = {};
	//	Flora-specific census: partitions flora_considered exactly into flora_admitted (>=1 real pass queued) + flora_routed
	//	(queued into the water/forward/wmark/3DSS-scope lists instead of m_flat_draws; diverted, not rejected) plus the
	//	rejection buckets below, scoped to MT_TREE_ST/MT_TREE_PM so a paired VK/DX capture can name the gate behind a flora
	//	gap. flora_drawn counts only THIS walk's sorted draw loop and cannot see flora_routed entries drawn by other passes,
	//	so flora_drawn == flora_admitted holds exactly when flora_routed is 0 (every shipped tree blender,
	//	Blender_tree.cpp); otherwise it undercounts by that amount, and the log line says so.
	u32 flora_considered = 0, flora_admitted = 0, flora_routed = 0, flora_drawn = 0,
	    flora_rej_lod_child = 0, flora_rej_no_sector = 0,
	    flora_rej_unreached = 0, flora_rej_frustum = 0, flora_rej_occluded = 0,
	    flora_rej_no_shader = 0, flora_rej_ssa = 0, flora_rej_no_element = 0;
	//	The dedup sets are function-scope statics of render_scene_static.
	xr_set<u64>& seen_tiny;
	xr_set<u64>& seen_lod;
	//	Nearest thing each rejection disposition discarded this frame, so a close rejection stands out
	//	against the distant clutter that is meant to be dropped. Reset per frame, not per report window: the
	//	point is where the player is standing right now.
	float near_cull = 1e30f, near_occ = 1e30f, near_hier = 1e30f, near_lod = 1e30f;
	float near_nosector = 1e30f, near_unreached = 1e30f;
	dxRender_Visual* near_cull_v = nullptr;
	dxRender_Visual* near_occ_v = nullptr;
	dxRender_Visual* near_hier_v = nullptr;
	dxRender_Visual* near_lod_v = nullptr;
	dxRender_Visual* near_nosector_v = nullptr;
	dxRender_Visual* near_unreached_v = nullptr;
	CTimer walk, prof;
	float t_element = 0.f, t_render = 0.f;
};

//	render_scene_static: drops last frame's stashes and rebinds the world/view/projection transforms.
void CRender::render_static_reset()
{
	//	Dropped rather than drained: if a frame collects water, distortion, wallmarks, LOD billboards or
	//	emissive elements and never reaches the pass that draws them, these pointers must not survive into
	//	the next one (a level unload frees the visuals behind them).
	m_emissive.clear();
	m_water.clear();
	m_distort.clear();
	m_forward.clear();
	m_renderable_ui.clear();
	m_wmarks.clear();
	m_lods.clear();
	m_particles_forward.clear();
	m_flat_draws.clear();
	//	3DSS: dropped for the identical reason, even when scope_3D_fake_enabled is off (a
	//	level-unload/vid_restart edge could otherwise strand a pointer from a frame where the cvar was on).
	m_scope_back.clear();
	s_cam_deferred.clear();
	m_scope_zwrite.clear();
	m_scope_reticle.clear();
	m_hud_mask.clear();
	m_after_upscaling.clear();
	//	Explicit rebind, where R4's scene pass has none (its dsgraph relies on RCache's SetCacheXform cache). Same VALUE:
	//	nothing writes Device.mView between device.cpp's Matrices block and this frame's Render(). Required here because
	//	R5's Vulkan constant upload has no implicit per-draw cache flush: the value must be pushed before the ring is
	//	consumed.
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
}

//	render_scene_static: rebuilds the per-level walk tables when the level changed.
void CRender::render_static_level_tables()
{
	//	Per-level walk tables, rebuilt when the level changes. g_pGameLevel is a fresh IGame_Level every load (including a
	//	same-level quickload), so comparing it catches tables pointing at visuals level_Unload already freed. The size check
	//	is not redundant: xr_delete followed by NEW_INSTANCE can return the SAME address, and the pointer compare alone would
	//	keep a table built against the previous level's Visuals[]. level_Unload clears the pair for the same reason it
	//	clears m_distort.
	if ((void*)g_pGameLevel != m_walk_level || m_walk_child_begin.size() != Visuals.size() + 1)
	{
		m_walk_level = (void*)g_pGameLevel;
		xr_unordered_map<dxRender_Visual*, u32> index_of;
		index_of.reserve(Visuals.size());
		for (u32 i = 0; i < Visuals.size(); ++i)
			index_of[Visuals[i]] = i;

		//	Same rebuild, same gate (see m_sun_castable in r5.h): a forward pass over the just-(re)built
		//	Visuals[], pre-evaluating render_scene_smap's sun-loop static gate once per level instead of once
		//	per cascade per frame (3x/frame). Any entry excluded here would have hit that loop's own first
		//	`continue` every time regardless of cascade, sector or frustum, so dropping it from the index is
		//	behaviour-preserving by construction.
		m_sun_castable.clear();
		m_sun_castable.reserve(Visuals.size());
		for (u32 i = 0; i < Visuals.size(); ++i)
		{
			dxRender_Visual* Vi = Visuals[i];
			if (!Vi || MT_HIERRARHY == Vi->Type || MT_LOD == Vi->Type || !Vi->shader ||
			    Vi->flags.test(IRenderVisualFlags::eNoShadow))
				continue;
			m_sun_castable.push_back(i);
		}

		//	Dense walk tables (see m_walk_* in r5.h), same rebuild, same index_of. CSR child lists from
		//	get_children() (null and out-of-Visuals[] children dropped) and each sector's root as a Visuals[]
		//	index. Read-only until the next level, so the shadow-cull workers share them lock-free.
		m_walk_child_begin.assign(Visuals.size() + 1, 0);
		m_walk_children.clear();
		for (u32 i = 0; i < Visuals.size(); ++i)
		{
			m_walk_child_begin[i] = u32(m_walk_children.size());
			dxRender_Visual* Vi = Visuals[i];
			xr_vector<IRenderVisual*>* kids = Vi ? Vi->get_children() : nullptr;
			if (!kids)
				continue;
			for (IRenderVisual* c : *kids)
			{
				if (!c)
					continue;
				auto it = index_of.find(static_cast<dxRender_Visual*>(c));
				if (it != index_of.end())
					m_walk_children.push_back(it->second);
			}
		}
		m_walk_child_begin[Visuals.size()] = u32(m_walk_children.size());
		m_walk_sector_root.assign(m_sectors.size(), R5_NO_VISUAL);
		for (CSector_R5& sec : m_sectors)
		{
			if (!sec.root)
				continue;
			auto it = index_of.find(sec.root);
			if (it != index_of.end())
				m_walk_sector_root[sec.id] = it->second;
		}
	}
}

//	render_scene_static: the frame's one portal-clipped traverse from the camera's sector.
void CRender::render_static_camera_sectors(R5StaticFrame& ctx)
{
	//	ONE portal-clipped traverse per frame, seeded at the camera's current sector with the camera frustum: R4's
	//	GMBase.traverse(pLastSector, ViewBase, ...), options TQ_HOM|TQ_SSA|TQ_FADE matching VQ_HOM+VQ_SSA+VQ_FADE. The map
	//	feeds BOTH this walk's admission and render_scene_dynamic/particles' (R4's single traverse feeds both captures);
	//	neither re-traverses. `out_faded` -> &m_faded_portals receives every portal r__sector.cpp's fade_portal would stash;
	//	fade_portals_render() (r5_sectors.cpp, R4's fade_render() slot) drains it from render_scene_forward().
	m_camera_sector_frustums.reset(m_sectors.size());
	struct StaticSectorCollector
	{
		u32* count;
		void on_sector(CSector_R5*) { ++*count; }
	} sector_collector{&ctx.sectors_reached};
	TraverseSectors(pLastSector, ViewBase, Device.vCameraPosition, Device.mFullTransform,
	                 xr_make_delegate(&sector_collector, &StaticSectorCollector::on_sector),
	                 &ctx.camera_walk_stats, TQ_HOM | TQ_SSA | TQ_FADE, &m_faded_portals, &m_camera_sector_frustums);
	R5_TraverseReport(pLastSector, Device.vCameraPosition, TQ_HOM | TQ_SSA | TQ_FADE, ctx.camera_walk_stats);
}

//	render_scene_static: the hierarchical camera walk that yields the Visuals[] indices to admit.
void CRender::render_static_camera_walk(R5StaticFrame& ctx)
{
	if (RenderDebug::Enabled())
		ctx.walk.Start();

	//	Hierarchical camera walk: R4's add_Static recursion from each reached sector's root (per-node
	//	frustum with mask propagation, HOM pruning whole occluded subtrees, MT_LOD child gate) yields the
	//	Visuals[] indices the admission loop processes, in ascending order. The per-level tables are rebuilt
	//	above, so they are unready only for a level with no visuals.
	m_camera_walk_vis.clear();
	if (walk_tables_ready())
	{
		m_camera_walk_scratch.begin(Visuals.size());
		R5StaticWalk cam_walk{Visuals, m_walk_child_begin, m_walk_children, m_camera_walk_scratch,
		                      m_camera_walk_vis, false, &HOM, Device.vCameraPosition};
		cam_walk.run(m_camera_sector_frustums, m_walk_sector_root);
		std::sort(m_camera_walk_vis.begin(), m_camera_walk_vis.end());
		//	HOM tests/rasters feed the census; the nodes HOM culled are NOT added to `occluded` (they are
		//	already inside the pruned count below, and the residual check sums each visual exactly once).
		ctx.hom_tests += cam_walk.hom_tests;
		ctx.hom_rasters += cam_walk.hom_rasters;
		//	Every visual the recursion pruned (sector unreached, frustum, HOM, LOD gate) is a named
		//	disposition for the residual check: the loop only accounts for what it is handed.
		ctx.culled += u32(Visuals.size()) - u32(m_camera_walk_vis.size());
	}
}

//	render_scene_static: the admission loop - routes each walked visual to a stash, a reject counter or m_flat_draws.
void CRender::render_static_admit(R5StaticFrame& ctx)
{
	const u32 loop_n = u32(m_camera_walk_vis.size());
	const R5FullDetail full_detail = r5_full_detail_latch();
	for (u32 loop_i = 0; loop_i < loop_n; ++loop_i)
	{
		const u32 vi = m_camera_walk_vis[loop_i];
		dxRender_Visual* V = Visuals[vi];
		//	An MT_HIERRARHY parent stands in for children that are separate top-level entries in this list (OGF_CHILDREN_L links
		//	resolved through Render->getVisual), so drawing the parent would draw the same geometry twice; the skip is free. The
		//	MT_LOD parent's billboard-vs-children choice is made below, after the frustum and HOM tests; its CHILD half is the
		//	block just below, ahead of those tests, so a gated-out child never pays for them.
		if (!V)
		{
			++ctx.nulls;
			continue;
		}
		//	Flora-specific census (the report is RenderDebug::Enabled()-gated): considered is every non-null
		//	MT_TREE_ST/MT_TREE_PM entry reaching this point; the rejection buckets below partition it
		//	exactly, so a capture can name which gate drops flora instead of inferring it from the generic
		//	(type-blind) counters. Cheap unconditional increments like near_cull/near_occ below; only the
		//	PRINT is gated and throttled.
		const bool is_flora = (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type);
		if (is_flora)
			++ctx.flora_considered;
		//	Nearest-rejected tracking. A distant object being dropped is expected; a CLOSE one being dropped
		//	is the bug, and a bare count cannot tell the two apart (a barbed-wire fence six metres away missing
		//	on R5 and present on R4 appears in no rejection list). So record, per disposition, the closest
		//	thing that disposition threw away.
		const float dsq = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P);
		if (MT_HIERRARHY == V->Type)
		{
			++ctx.skip_hier;
			if (dsq < ctx.near_hier) { ctx.near_hier = dsq; ctx.near_hier_v = V; }
			continue;
		}

		//	R4 tests this before its HOM probe; here HOM already ran inside the walk, so only the draw-side
		//	cost is saved. Counted with the SSA discard it is an extension of.
		if (r5_full_detail_reject_static(full_detail, V))
		{
			++ctx.tiny;
			if (is_flora)
				++ctx.flora_rej_ssa;
			continue;
		}

		//	MT_LOD substitution, R4's case (r__dsgraph_build.cpp): the parent's screen-space area is weighted by lod_factor (the
		//	fraction of the bounding sphere the billboard's box covers, FLOD::Load). Below r_ssaLOD_A the object is replaced by a
		//	camera-facing billboard (mapLOD), unless below the SSA discard outright; above r_ssaLOD_B the children are added at
		//	full detail; between the two BOTH draw (the crossfade band; do not collapse it to an either/or). R5StaticWalk::lod
		//	makes the children half (it recurses into an MT_LOD's children only when `ssa > r_ssaLOD_B`); this arm does the
		//	billboard half and never draws the parent itself.
		if (MT_LOD == V->Type)
		{
			FLOD* pV = static_cast<FLOD*>(V);
			const float ssa = (pV->vis.sphere.R * pV->vis.sphere.R / (dsq + EPS)) * pV->lod_factor;

			if (ssa < r_ssaLOD_A)
			{
				//	R4 returns here outright: below the discard the billboard is not worth a draw. Counted as
				//	`too small` because it IS the same threshold the main arm counts, applied to the LOD-scaled
				//	value: one disposition, one counter.
				if (ssa < r_ssaDISCARD)
				{
					++ctx.tiny;
					continue;
				}
				//	The billboard element is E[SE_R1_LMODELS]: R4's deferred impostor pass is
				//	r_dsgraph_render_lods(true, true), and _setup_zb = true selects SE_R1_LMODELS, the G-buffer
				//	element (SE_R1_NORMAL_LQ is the R1 blended arm, not this one). A shader without the element
				//	cannot billboard: counted as the same fault as a missing selected element, and named once per
				//	shader.
				if (!pV->shader)
				{
					++ctx.skipped;
					++m_skip_no_shader;
					continue;
				}
				ShaderElement* E = pV->shader->E[SE_R1_LMODELS]._get();
				if (!E)
				{
					++ctx.skipped;
					++m_skip_no_element;
					//	A Shader carries no name at draw time; the level loader holds those strings (n_sh /
					//	n_tlist) and already reports shaders missing an element by name at load. Deduped on the
					//	shader pointer so a whole level of the same impostor reports once; cross-reference the
					//	loader's line for which.
					const u64 key = u64(size_t(pV->shader._get()));
					if (RenderDebug::Enabled() && ctx.seen_lod.size() < 24 && ctx.seen_lod.insert(key).second)
						RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly, "VK lod: a shader has no LMODELS element at %.0fm - its "
						    "billboard cannot draw (see the level-load shader report "
						    "for the name)", _sqrt(dsq));
					continue;
				}
				++ctx.lods;
				m_lods.push_back({pV, E, ssa});
				continue;
			}
			//	Close: R4 recurses into the children, which in this walk are their own top-level entries and
			//	carry the draw themselves. The parent only has to stay out of the base pass.
			++ctx.skip_lod;
			if (dsq < ctx.near_lod) { ctx.near_lod = dsq; ctx.near_lod_v = V; }
			continue;
		}

		if (!V->shader)
		{
			++ctx.skipped;
			++m_skip_no_shader;
			if (is_flora)
				++ctx.flora_rej_no_shader;
			continue;
		}

		//	Distance decides which element this visual owns; the walk asked for the high-detail one
		//	unconditionally and dropped everything else.
		const float distSQ = dsq + EPS;
		//	Screen-space area, R4's CalcSSA (r__dsgraph_build.cpp): same distSQ, same R*R/distSQ. Reused below
		//	for the SSA-discard fade test and, on every FlatDraw this visual produces, as the calcLOD input the
		//	draw phase feeds to CRender::set_LOD + Visual::Render (item.ssa in r__dsgraph_render.cpp).
		const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;

		//	Screen-area discard, the test R4 applies to everything it inserts (r__dsgraph_build.cpp). Frustum rejection keeps
		//	whatever is in front of the camera, however small: on an open view that is thousands of visuals each paying a full
		//	element switch, descriptor push and draw for a handful of pixels. r_ssaDISCARD is computed every frame in
		//	Calculate().
		//	Emissive visuals are exempt as in R4 (a distant lamp or anomaly glow must stay visible at range); R4 reads the
		//	flag off the dynamic element, E[4].
		//	Between r_ssaDISCARD and fade_k times it, a visual survives on a coin weighted by how far above the threshold it
		//	sits, so geometry thins out with distance instead of a ring of it appearing at one step. The coin is a hash of the
		//	visual's world position, stable frame to frame (a per-frame random would make the object flicker).
		const ShaderElement* sh_d = V->shader->E[4]._get();
		const bool exempt = V->flags.test(IRenderVisualFlags::eIgnoreOptimization) ||
			(sh_d && sh_d->flags.bEmissive);
		if (!exempt)
		{
			//	Ssa computed above, shared with the calcLOD use below.
			const float fade_start = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;
			bool reject = ssa < r_ssaDISCARD;
			if (!reject && ssa < fade_start)
			{
				const float survival = (ssa - r_ssaDISCARD) / (fade_start - r_ssaDISCARD);
				const float val = GetFvectorHash(V->vis.sphere.P) * (1.f / 4294967296.f);
				reject = val > _powf(survival, ps_r__ssaDISCARD_exp);
			}
			if (reject)
			{
				++ctx.tiny;
				if (is_flora)
					++ctx.flora_rej_ssa;
				//	Names what the screen-area discard removed: a count alone cannot answer "is my missing
				//	fence in here". Texture names identify content where visual names are empty; deduped and
				//	capped so a dense frame cannot flood the log.
				if (V->shader)
				{
					const ShaderElement* se = V->shader->E[0]._get();
					SPass* P = (se && !se->passes.empty()) ? se->passes[0]._get() : nullptr;
					CTexture* t0 = (P && P->T._get() && !P->T->empty()) ? (*P->T)[0].second._get() : nullptr;
					const u64 key = u64(size_t(t0)) ^ (u64(V->Type) << 56);
					if (RenderDebug::Enabled() && ctx.seen_tiny.size() < 24 && ctx.seen_tiny.insert(key).second)
						RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK ssa-drop: type %u dist %.0f ssa %.5f (limit %.5f) tex '%s'",
						    u32(V->Type), _sqrt(distSQ), ssa, r_ssaDISCARD,
						    t0 ? t0->cName.c_str() : "?");
				}
				continue;
			}
		}
		ShaderElement* E = rimp_select_sh_static(V, distSQ);
		if (!E)
		{
			++ctx.skipped;
			++m_skip_no_element;
			if (is_flora)
				++ctx.flora_rej_no_element;
			continue;
		}
		//	3DSS (3D Shader Scopes) routing, the static-walk counterpart of add_Dynamic's switch (see there for the R4 citation
		//	and why routing is gated on scope_3D_fake_enabled). R4's r_dsgraph_insert_static has no iScopeLense handling, and
		//	every deployed 3DSS lens shader lives on a weapon scope mesh reached only through add_Dynamic, so this arm is inert
		//	on real content; it costs one flag test per static visual and covers a scope-lens material authored onto static
		//	geometry by mistake. No `m_in_hud`/cam gate: every static entry is world geometry (xform Fidentity, robj nullptr).
		if (scope_3D_fake_enabled && E->flags.iScopeLense)
		{
			switch (E->flags.iScopeLense)
			{
			case 1:
				m_scope_back.push_back({V, E, Fidentity, nullptr, EPS, ssa, true});
				if (is_flora)
					++ctx.flora_routed;
				continue;
			case 2:
				m_scope_zwrite.push_back({V, E, Fidentity, nullptr, distSQ, ssa});
				if (is_flora)
					++ctx.flora_routed;
				continue;
			case 3:
				m_scope_reticle.push_back({V, E, Fidentity, nullptr, distSQ, ssa});
				if (is_flora)
					++ctx.flora_routed;
				continue;
			default:
				break;
			}
		}

		//	Distortion is a separate shader element, not a mode of the visible one: Shader.h assigns E[4] to distortion or
		//	self-illumination, and it writes a screen-space offset biased around the neutral value. The element this walk
		//	selected writes COLOUR, so pushing it into the distort scope would make the composite read its red channel as a
		//	horizontal offset (red-dot sights would warp the scene behind them). distSQ is threaded explicitly, not the struct's
		//	0.f default (as the water and wallmark pushes do): defaulted, render_scene_distort's phase-0 std::sort would be a
		//	no-op over the whole static bucket, the majority of distort elements.
		if (V->shader && o.distortion_enabled)
		{
			ShaderElement* Ed = V->shader->E[4]._get();
			if (Ed && Ed->flags.bDistort)
				m_distort.push_back({V, Ed, Fidentity, FALSE, nullptr, FALSE, distSQ});
		}

		//	Gated exactly as r__dsgraph_build gates it, and the gate is the point: R4's water branch returns only when
		//	ssfx_water is on; with the module off, water falls through to the ordinary path and the sorted back-to-front list.
		//	Taking this branch unconditionally would forward-render every water surface through water.ps while DX11 draws them
		//	the normal way (VK water would read pale and transparent against a correct DX11 frame).
		if (E->flags.isWater && (o.ssfx_water || ssfx_ice_on()))
		{
			++ctx.water_ssfx;
			if (is_flora)
				++ctx.flora_routed;
			m_water.push_back({V, E, distSQ});
			continue;
		}
		//	Water that declines the gate above goes to the FORWARD list, as on R4: effects_water.s compiles the visible element
		//	with sorting(2, false), so iPriority / 2 = 1 (R4's secondary bucket, drawn by render_forward() into the LDR buffer
		//	after the combine). It does not carry bStrictB2F, but the priority half of the gate below catches it; the forward
		//	pass draws it alpha-blended into the swapchain with the scene depth attached. Water never reaches the deferred base
		//	pass.

		//	Priority decides deferred vs forward, as in R4 (render_forward() draws the SECONDARY priority bucket,
		//	`iPriority / 2` in r__dsgraph_build): priority 0 goes to the G-buffer, priority 1 goes forward after the tonemap.
		//	Water and the metal fences are single-output alpha-blended forward shaders; drawn into the 4-target base pass,
		//	their one SV_Target write would land in slot 0 (rt_Position) as packed position data and nothing would reach
		//	rt_Color. bStrictB2F is NOT the gate; it is a finer back-to-front sort within the forward set.
		if (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F)
		{
			++ctx.b2f_forward;
			if (is_flora)
				++ctx.flora_routed;
			//	Cam is always FALSE here: cam-attached buckets exist only for eSA_CamAttached script
			//	attachments (CActor::RenderCamAttached), which are dynamic-only; the static walk never reaches
			//	them.
			m_forward.push_back({V, E, Fidentity, FALSE, FALSE, nullptr, ssa, 0, 0.f});
			continue;
		}

		//	Self-illumination. R4 files the visual into the Emissive lists when the SELECTED element is flagged and renders the
		//	E[4] element into the light accumulator (DEFER_SELF_ILLUM); the selected element keeps drawing normally, so this arm
		//	only collects. Same placement as R4: after the water and strict-B2F returns, before the wmark one, so a B2F emissive
		//	goes to the forward list only.
		if (E->flags.bEmissive)
		{
			ShaderElement* Ee = V->shader->E[4]._get();
			if (Ee)
				m_emissive.push_back({V, Ee, Fidentity, FALSE, FALSE, nullptr, ssa});
		}

		//	Wallmarks. R4 files the visual into mapStaticSorted.Wmark and returns before the per-pass
		//	insertion (r__dsgraph_build.cpp), then draws them in a dedicated phase after the scene. This arm
		//	only collects; CRenderTarget::phase_wallmarks drains m_wmarks at R4's slot. The flag comes off the
		//	selected element, as in R4, and as in R4 the strict-B2F test above outranks this one, so a
		//	wallmark element with bStrictB2F still goes to the forward list.
		if (E->flags.bWmark)
		{
			++ctx.wmarks;
			if (is_flora)
				++ctx.flora_routed;
			m_wmarks.push_back({V, E, Fidentity, FALSE, distSQ});
			continue;
		}
		//	R4 files each visual once per pass and renders every pass bucket, so an element with more than one pass (detail
		//	maps, second UV layers) draws once per pass. Null passes are skipped as R4 skips them at build time (set_Element
		//	early-returns on a null pass, and the Render after it would go out with the previous pass's state).
		//	COLLECT ONLY: the draw happens after the walk, in state order, the same split as R4 (build files, render sorts and
		//	draws). See the draw phase below.
		++ctx.admitted;
		u32 pass_issues = 0;
		//	Bucket indices computed once (ssa/R do not vary per pass) and applied per push_back below (see r5_ssa_bucket). The
		//	increment lives here, not at `++admitted`, because the census counts one push_back per real Render() call, matching
		//	RCache.stat.r.s_static.add. Only the -dxdebug census reads them, so the computations are skipped otherwise; flora is
		//	not part of it.
		const bool hist_on = !is_flora && RenderDebug::Enabled();
		u32 hist_ssa_b = 0, hist_lod_b = 0;
		if (hist_on)
		{
			hist_ssa_b = r5_ssa_bucket(ssa, r_ssaDISCARD);
			hist_lod_b = u32(clampr(calcLOD(ssa, V->vis.sphere.R), 0.f, 0.9999f) * 4.f);
		}
		const u16 depth_q = r5_flat_depth_q(distSQ);
		for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
		{
			SPass* P = E->passes[iPass]._get();
			if (P == nullptr)
				continue;
			m_flat_draws.push_back({E, V, P, u16(iPass), pass_issues == 0, ssa,
			                        r5_flat_pipe_key(P), depth_q,
			                        static_cast<const void*>(P->constants._get()),
			                        static_cast<const void*>(P->T._get())});
			if (hist_on)
			{
				++ctx.static_ssa_hist[hist_ssa_b];
				++ctx.static_lod_hist[hist_lod_b];
			}
			++pass_issues;
		}
		if (pass_issues)
		{
			if (is_flora)
				++ctx.flora_admitted;
			//	Pass-count mix for the throttled report: the per-pass loop only changes a frame when an element
			//	declares 2+ passes.
			if (E->passes.size() > 1)
			{
				++m_pass2_visuals;
				if (E->passes.size() > m_pass_max)
					m_pass_max = u32(E->passes.size());
			}
			else
				++m_pass1_visuals;
		}
		else
		{
			if (is_flora)
				++ctx.flora_rej_no_element;
			//	An element whose passes are ALL null: nothing to collect, so no entry carries this visual's
			//	accounting and the residual check below would open up by one. Counted as a missing element,
			//	because that is what it is.
			++ctx.skipped;
			++m_skip_no_element;
		}
	}
}

//	render_scene_static: state-sorts m_flat_draws and draws them.
void CRender::render_static_draw(R5StaticFrame& ctx)
{
	//	Draw phase: state-sorted. R4's r_dsgraph_render_graph sorts each pass bucket on a state/shader/constants/textures
	//	key and re-binds only what differs from the previous packet; Visuals[] load order would almost never share an
	//	element between adjacent draws.
	//	The sort key here is the resolved SPass*, because on this renderer that ONE pointer is the state: set_Element(E,
	//	iPass) binds P.state, P.vs, P.ps, P.gs/hs/ds/cs, P.constants and P.T out of E->passes[iPass] and reads nothing else.
	//	Keying on the PASS, not (element, pass), matches R4's grouping (CResourceManager::_CreatePass returns an existing
	//	SPass for any proto that compares `equal`). Equal SPass* is sufficient for identical pipeline, descriptors and
	//	constant table but not necessary, so the grouping is conservative.
	//	Legality: this is the deferred, depth-tested base pass and everything order-dependent has already left the list
	//	(forward and strict-B2F by priority, ssfx water, wallmarks, distortion, emissive, in stashes filled at COLLECT time).
	//	Total order with the visual pointer as tiebreak: the pass alone leaves thousands of ties and an unstable sort would
	//	permute them differently frame to frame, making captures unrepeatable. r5_flat_sort builds the order (a counting sort
	//	over the distinct (pass, p) groups, then std::sort of (depth_q, v) per group) and allocates nothing once its scratch
	//	has grown; stable_sort is avoided for its temporary buffer.
	//
	//	Key order is (pass, pipe_key, ctable_key, tex_key, p, depth_q, v). `pass` leads so every element's pass 0 draws
	//	before its pass 1 (a 2-pass shader such as r2_terrain_z_prepass, depth write then ZFUNC EQUAL, must not have pass 1
	//	land in an earlier pipe_key run). pipe_key (hash of VS/PS, then SState), ctable_key (p->constants) and tex_key
	//	(p->T) are pure functions of p copied in at collect time, so p-runs stay contiguous (the run boundary is
	//	`d.p != cur_P`) while passes sharing shaders/state cluster, then a constant table, then a texture list, which lets
	//	set_Constants/set_Textures early-out across run boundaries and the apply_lmaterial tracker skip runs. depth_q orders
	//	front-to-back only inside one p-run (identical state), so it never adds a state change. Every key is an integer
	//	computed at append time: total order by construction, no NaN, no allocation.
	{
		PROF_EVENT("R5::FlatSort");
		[[maybe_unused]] const u32 sort_entries = u32(m_flat_draws.size());
		[[maybe_unused]] const FlatSortStats sort_stats = r5_flat_sort(m_flat_draws);
		//	groups/entries is the sort's premise (a few hundred distinct passes against thousands of
		//	entries); max bucket is the size of the largest per-group std::sort, the only comparison sort left.
		PROF_TAG("entries", sort_entries);
		PROF_TAG("groups", sort_stats.groups);
		PROF_PLOT("R5/Flat Sort Entries", sort_entries);
		PROF_PLOT("R5/Flat Sort Groups", sort_stats.groups);
		PROF_PLOT("R5/Flat Sort Max Bucket", sort_stats.max_bucket);
	}

	SPass* cur_P = nullptr;
	//	Fresh per loop: the first run always applies (see apply_lmaterial_tracked).
	LmatTrack lmat_track;

	//	Demand stamp, once per p-run instead of once per draw: touch_pass_pixels only raises a texture's max projected size
	//	and ORs flags, so the run's max ssa and OR of flags land the same per-texture state as touching every draw
	//	(r5_vk_demand_flags_for never sets vkDemandForced, so size_proxy stays an ssa). The -vkdebug demand-coverage census
	//	counts touch calls, so its static count reports touched p-runs, not draws.
	float run_max_ssa = 0.f;
	u32 run_flags = 0;
	const auto flush_demand = [&]()
	{
		if (cur_P)
			r5_vk_demand_touch_pass(cur_P, run_max_ssa, run_flags, EVkDemandPath::Static);
		run_max_ssa = 0.f;
		run_flags = 0;
	};

	for (const FlatDraw& d : m_flat_draws)
	{
		//	No constant-ring budget here: a draw that finds the primary slice full takes its constants from
		//	the ring's spill buffer (VK_ConstantRing::Alloc) and the slice grows for the next frame, so no
		//	material is dropped and the passes after this one keep their constants.

		//	Everything below this branch is per-DRAW; only the element bind is per run.
		if (d.p != cur_P)
		{
			flush_demand();
			cur_P = d.p;
			if (RenderDebug::Enabled())
				r5_report_scope_mismatch(d.p->ps._get(), r5_staged_color_count());
			if (RenderDebug::Enabled())
				ctx.prof.Start();
			RCache.set_Element(d.e, d.pass);
			if (RenderDebug::Enabled())
				ctx.t_element += ctx.prof.GetElapsed_ms_f();
			//	R4's dsgraph applies the light-material after every element or texture change (r__dsgraph_render.cpp), a file R5
			//	never runs; without it every static would pack whatever L_material the last dynamic or detail draw left in
			//	RCache.hemi, and materials would change with view angle. Per RUN, not per draw: only set_Element re-running the
			//	constant handlers invalidates it, and Visual::Render only pushes constants and geometry. Elided when the run keeps
			//	the previous run's constant table and resolves to the same (L_material.w, hot, glow), since those bytes are already
			//	in that table's persistent shadow. d.p->constants is the table set_Element just bound.
			apply_lmaterial_tracked(static_cast<const void*>(d.p->constants._get()), lmat_track);
			//	Front-face convention: R5 pairs a negative viewport height with FRONT_FACE_CLOCKWISE. If that
			//	convention were inverted, every world triangle would be back-facing and the scene would be
			//	black with a healthy draw count; nothing else in this loop re-checks it. Per run, like the
			//	element: set_Element is what puts the blender's cull mode back.
		}
		if (RenderDebug::Enabled())
			ctx.prof.Start();
		{
			const float LOD = calcLOD(d.ssa, d.v->vis.sphere.R);
			set_LOD(LOD);
			//	Static-sorted admitted draw, stamped at draw time, not at collect/admission time where this
			//	entry could still be dropped before it draws. d.p is the EXACT resolved pass this draw binds
			//	(see FlatDraw) and d.ssa the screen-space area that feeds calcLOD above; the stamp itself is
			//	flushed per run (flush_demand).
			run_max_ssa = _max(run_max_ssa, d.ssa);
			run_flags |= r5_vk_demand_flags_for(d.v, d.e);
			d.v->Render(LOD);
		}
		if (RenderDebug::Enabled())
			ctx.t_render += ctx.prof.GetElapsed_ms_f();
		++ctx.pass_draws;

		//	Per-VISUAL accounting rides the visual's first non-null pass, so it fires exactly once however
		//	the sort scattered the rest. No set_xform_world / apply_object here on purpose: this list is
		//	static geometry, already in world space, and R4 skips both for it too (r_dsgraph_render_graph
		//	guards them with `if (!static_geometry)`).
		if (d.first)
		{
			++ctx.drawn;
			if (d.v->Type < 16)
				++ctx.by_type[d.v->Type];
			if (d.v->Type == MT_TREE_ST || d.v->Type == MT_TREE_PM)
				++ctx.flora_drawn;
		}
	}
	flush_demand();
}

//	render_scene_static: folds the frame into the m_prof_* window and prints the skip-fault and -dxdebug timing reports.
void CRender::render_static_report_profile(R5StaticFrame& ctx)
{
	//	Where the frame actually goes. walk_total minus (element + render) is everything else in the loop:
	//	the frustum test, the type checks and the iteration over ~29k visuals.
	m_prof_element += ctx.t_element;
	m_prof_render += ctx.t_render;
	if (RenderDebug::Enabled())
		m_prof_walk += ctx.walk.GetElapsed_ms_f();
	//	Pass_draws, not drawn: the per-draw figure must divide by the number of set_Element/Render pairs,
	//	and drawn is one per visual.
	m_prof_draws += ctx.pass_draws;
	for (u32 t = 0; t < 16; ++t)
		m_prof_type[t] += ctx.by_type[t];
	//	Wall-clock window, not frame count: a frame gate ties the window to the framerate, so at 1500 fps on
	//	a menu it reports every quarter second and in a heavy scene once a minute. Ten seconds matches the
	//	scene report's own tick, so the two windows align and a short session still prints.
	++m_prof_frames;

	//	Fault counters, so NOT gated on -dxdebug and not folded into the census block below: a visual whose
	//	selected element (the low-detail arm, terrain's far one, or an MT_LOD parent's billboard element)
	//	did not build is geometry that silently does not draw. Own throttle, and it only speaks when there is
	//	something to say, so in a healthy frame it is one compare.
	{
		static u32 s_skip_last = 0;
		if ((m_skip_no_shader || m_skip_no_element) && RenderDebug::Throttled(s_skip_last, 10000))
		{
			RendererLog(ELogCategory::Gap, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK scene: skipped totals - no shader %u, selected element missing %u "
			    "(both are faults)",
			    m_skip_no_shader, m_skip_no_element);
			m_skip_no_shader = m_skip_no_element = 0;
		}
	}

	static u32 s_prof_last = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_prof_last, 10000))
	{
		const float f = float(m_prof_frames);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene: %u frames avg - walk %.2f ms (set_Element %.2f, Render %.2f, "
		    "other %.2f), %u draws/frame, %.1f us per draw",
		    m_prof_frames, m_prof_walk / f, m_prof_element / f, m_prof_render / f,
		    (m_prof_walk - m_prof_element - m_prof_render) / f,
		    u32(float(m_prof_draws) / f),
		    m_prof_draws ? (m_prof_element + m_prof_render) * 1000.f / float(m_prof_draws) : 0.f);
		//	MT_LOD is omitted here as in the per-frame line above: the LOD arm `continue`s before m_prof_type
		//	is touched, so the slot can only read zero. `lod billboards` carries the real count.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene: %u frames avg by type - static %u, progressive %u, tree_st %u, "
		    "tree_pm %u, skeleton(anim %u rigid %u) (per frame)",
		    m_prof_frames,
		    u32(float(m_prof_type[MT_NORMAL]) / f), u32(float(m_prof_type[MT_PROGRESSIVE]) / f),
		    u32(float(m_prof_type[MT_TREE_ST]) / f), u32(float(m_prof_type[MT_TREE_PM]) / f),
		    u32(float(m_prof_type[MT_SKELETON_ANIM]) / f), u32(float(m_prof_type[MT_SKELETON_RIGID]) / f));
		m_prof_element = m_prof_render = m_prof_walk = 0.f;
		m_prof_frames = m_prof_draws = 0;
		ZeroMemory(m_prof_type, sizeof(m_prof_type));

	}
}

//	render_scene_static: the disposition residual checks and the rs_stats feed.
void CRender::render_static_report_accounting(R5StaticFrame& ctx)
{
	//	Wall-clock throttled, not a first-N-frames gate (frames 1-3 are loading frames). Not gated on -dxdebug: it is a
	//	fault report with its own throttle. The sum must equal `considered`: every `continue` in the walk owns a counter.
	{
		const u32 accounted = ctx.drawn + ctx.culled + ctx.occluded + ctx.tiny + ctx.skip_hier + ctx.skip_lod +
			ctx.skip_lod_child + ctx.nulls + ctx.skipped + ctx.b2f_forward +
			ctx.water_ssfx + ctx.wmarks + ctx.lods + ctx.no_sector + ctx.sector_unreached;
		static u32 s_accounted_last = 0;
		if (accounted != u32(Visuals.size()) && RenderDebug::Throttled(s_accounted_last, 10000))
			RendererLog(ELogCategory::Gap, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK scene: %u visuals unaccounted for - a disposition is missing a "
			    "counter and geometry is being dropped without a name",
			    u32(Visuals.size()) - accounted);
	}
	//	Same fault-report shape as the block above, scoped to flora: proves flora_considered equals
	//	flora_admitted + flora_routed plus every named rejection bucket, so a gate added to the walk without
	//	a matching flora_rej_*/flora_routed counter shows up here instead of silently skewing the census.
	//	NOT gated on -dxdebug: this is a fault report, not a stats sample.
	{
		const u32 flora_accounted = ctx.flora_admitted + ctx.flora_routed + ctx.flora_rej_lod_child +
			ctx.flora_rej_no_sector + ctx.flora_rej_unreached + ctx.flora_rej_frustum + ctx.flora_rej_occluded +
			ctx.flora_rej_no_shader + ctx.flora_rej_ssa + ctx.flora_rej_no_element;
		static u32 s_flora_accounted_last = 0;
		if (flora_accounted != ctx.flora_considered && RenderDebug::Throttled(s_flora_accounted_last, 10000))
			RendererLog(ELogCategory::Gap, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK flora: %u considered vs %u accounted - a flora "
			    "disposition is missing a counter",
			    ctx.flora_considered, flora_accounted);
	}

	//	Feed CRender::Statistics (rs_stats) unconditionally so the overlay works without -vkdebug.
	frame_stats.walk = ctx.camera_walk_stats;
	frame_stats.sectors_reached = ctx.sectors_reached;
	frame_stats.vis_considered = u32(Visuals.size());
	frame_stats.vis_drawn = ctx.drawn;
	frame_stats.vis_culled = ctx.culled;
	frame_stats.vis_occluded = ctx.occluded;
}

//	render_scene_static: the throttled -dxdebug scene, sector, type, pass-mix, flora and static census report.
void CRender::render_static_report_census(R5StaticFrame& ctx)
{
	static u32 s_scene_last = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_scene_last, 10000))
	{
		//	Re-arm the capped diagnostics so the next window lists what is around the player NOW, not what
		//	was on screen at spawn.
		ctx.seen_tiny.clear();
		ctx.seen_lod.clear();
		//	Resolves a visual to its first texture name at report time, which is the only identity these
		//	level visuals reliably carry.
		auto name_of = [](dxRender_Visual* V) -> LPCSTR
		{
			if (!V || !V->shader)
				return "-";
			const ShaderElement* se = V->shader->E[0]._get();
			SPass* P = (se && !se->passes.empty()) ? se->passes[0]._get() : nullptr;
			CTexture* t = (P && P->T._get() && !P->T->empty()) ? (*P->T)[0].second._get() : nullptr;
			return t ? t->cName.c_str() : "?";
		};
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK nearest-dropped: frustum %.1fm '%s' | occluded %.1fm '%s' | "
		    "hier %.1fm '%s' | lod %.1fm '%s' | no-sector %.1fm '%s' | "
		    "sector-unreached %.1fm '%s'",
		    ctx.near_cull < 1e29f ? _sqrt(ctx.near_cull) : -1.f, name_of(ctx.near_cull_v),
		    ctx.near_occ < 1e29f ? _sqrt(ctx.near_occ) : -1.f, name_of(ctx.near_occ_v),
		    ctx.near_hier < 1e29f ? _sqrt(ctx.near_hier) : -1.f, name_of(ctx.near_hier_v),
		    ctx.near_lod < 1e29f ? _sqrt(ctx.near_lod) : -1.f, name_of(ctx.near_lod_v),
		    ctx.near_nosector < 1e29f ? _sqrt(ctx.near_nosector) : -1.f, name_of(ctx.near_nosector_v),
		    ctx.near_unreached < 1e29f ? _sqrt(ctx.near_unreached) : -1.f, name_of(ctx.near_unreached_v));
		//	Census: the camera-seeded portal walk's breakdown for THIS frame (not the throttled aggregate r5_sectors.cpp
		//	prints): sectors reached, portals clipped, SSA-fade/HOM-reject columns, beside the no-sector/sector-unreached counts
		//	they feed. `sectors_reached` is the visitor's own tally. hom-tests/hom-rasters are the static walk's
		//	HOM.visible(V->vis) calls; `rasters` << `tests` shows the frame-delay cache skipping most. Dynamic/particle pairs
		//	are on '* VK scene dynamic'/'* VK scene particles' (m_hom_dyn_cache).
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene sectors: seed %p reached %u (visitor %u), portals clipped %u, "
		    "depth %u | faded %u ssa-faded %u ssa-rej %u band-rej %u hom-rej %u | "
		    "%u visuals no-sector, %u sector-unreached | %u hom-tests, %u hom-rasters",
		    pLastSector, ctx.camera_walk_stats.sectors_visited, ctx.sectors_reached,
		    ctx.camera_walk_stats.portals_clipped, ctx.camera_walk_stats.max_depth,
		    ctx.camera_walk_stats.portals_fade_full, ctx.camera_walk_stats.portals_ssa_faded,
		    ctx.camera_walk_stats.portals_ssa_rejected, ctx.camera_walk_stats.portals_rejected_ssa_band,
		    ctx.camera_walk_stats.portals_rejected_hom, ctx.no_sector, ctx.sector_unreached,
		    ctx.hom_tests, ctx.hom_rasters);
		++m_scene_reports;
		//	Every disposition is printed beside the total, so the line proves its own arithmetic: an unaccounted difference
		//	between `considered` and the sum is a silent drop.
		//	`lod billboards` counts objects substituted by an impostor (render_scene_lods); `lod skipped` the close parents whose
		//	children draw at full detail; `lod child skipped` the children of a FAR parent (ssa <= r_ssaLOD_B) that did not draw,
		//	so the billboard has no ghosted full-detail geometry beside it. The emissive pair is the PREVIOUS frame's
		//	(render_scene_emissive runs after this walk), both from the same earlier frame. The dtex range is this frame's live
		//	HQ/LQ switch distance.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene: frame %u - %u considered, %u drawn, %u frustum-culled, %u "
		    "occluded, %u too small, %u hier skipped, %u lod skipped, %u lod child "
		    "skipped, %u null, %u without a usable shader, "
		    "%u pipelines, ring %u/%u KB | %u blended forward, %u ssfx-water, "
		    "%u wallmarks, %u lod billboards, %u no-sector, %u sector-unreached | "
		    "emissive %u/%u drawn | dtex %.1f m",
		    m_scene_reports, u32(Visuals.size()), ctx.drawn, ctx.culled, ctx.occluded, ctx.tiny,
		    ctx.skip_hier, ctx.skip_lod, ctx.skip_lod_child, ctx.nulls, ctx.skipped,
		    u32(PipelineManagerVK.builds), u32(ConstantRingVK.cursor / 1024),
		    u32(ConstantRingVK.slice_size / 1024), ctx.b2f_forward, ctx.water_ssfx, ctx.wmarks, ctx.lods,
		    ctx.no_sector, ctx.sector_unreached, m_emissive_drawn, m_emissive_collected, r_dtex_range);
		//	Per-type counts: trees and skinned meshes cost far more per draw than a static mesh, so the mix decides whether the
		//	fix is culling, batching or the flora path. MT_LOD is absent: the LOD arm `continue`s before this array is touched
		//	(see `lod billboards` above).
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene: frame %u by type - static %u, progressive %u, tree_st %u, "
		    "tree_pm %u, skeleton(anim %u rigid %u)",
		    m_scene_reports, ctx.by_type[MT_NORMAL], ctx.by_type[MT_PROGRESSIVE],
		    ctx.by_type[MT_TREE_ST], ctx.by_type[MT_TREE_PM], ctx.by_type[MT_SKELETON_ANIM],
		    ctx.by_type[MT_SKELETON_RIGID]);
		//	Pass-count mix: shows whether any drawn element declares more than one pass (if none does, the
		//	per-pass loop is correct but inert).
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene: frame %u pass mix - %u visuals with 1 pass, %u with 2+, "
		    "max %u passes on one visual",
		    m_scene_reports, m_pass1_visuals, m_pass2_visuals, m_pass_max);
		m_pass1_visuals = m_pass2_visuals = m_pass_max = 0;
		//	Flora census (same window): considered/admitted/routed/rejected by reason for MT_TREE_ST/MT_TREE_PM, so a paired
		//	VK/DX capture with fewer VK flora draws can be traced to the gate. flora_drawn excludes flora_routed entries (drawn,
		//	if at all, by a different pass); flora_drawn == flora_admitted holds exactly when flora_routed is 0, which every
		//	shipped tree blender guarantees (Blender_tree.cpp sets none of isWater/bWmark/bEmissive-forward/iScopeLense).
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK flora: frame %u - %u considered, %u admitted, %u routed, %u "
		    "drawn | rejected - %u lod-child, %u no-sector, "
		    "%u unreached, %u frustum, %u occluded, %u no-shader, %u "
		    "ssa-discard, %u no-element",
		    m_scene_reports, ctx.flora_considered, ctx.flora_admitted, ctx.flora_routed,
		    ctx.flora_drawn, ctx.flora_rej_lod_child, ctx.flora_rej_no_sector,
		    ctx.flora_rej_unreached, ctx.flora_rej_frustum, ctx.flora_rej_occluded,
		    ctx.flora_rej_no_shader, ctx.flora_rej_ssa, ctx.flora_rej_no_element);
		//	Static population census (VK-vs-DX vert/dip comparison): one increment per real Render() this walk's draw loop will
		//	issue for an admitted static visual (the r5_ssa_bucket call site at m_flat_draws.push_back, the granularity
		//	RCache.stat.r.s_static.add fires at), not per visual. r_ssaDISCARD and calcLOD's [0,1] output are R4-verbatim. A shift
		//	toward the high-ssa/high-lod end between paired captures, with rs_stats STATIC verts/dip rising to match, is the
		//	population-mix signature this census catches. DX has no per-object admission trace, so compare this histogram's
		//	shape across VK runs, not byte-for-byte.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK static census: frame %u ssa-buckets(doubling from "
		    "r_ssaDISCARD) %u %u %u %u %u %u %u %u | lod-quartiles [0-.25) %u "
		    "[.25-.5) %u [.5-.75) %u [.75-1] %u",
		    m_scene_reports, ctx.static_ssa_hist[0], ctx.static_ssa_hist[1], ctx.static_ssa_hist[2],
		    ctx.static_ssa_hist[3], ctx.static_ssa_hist[4], ctx.static_ssa_hist[5], ctx.static_ssa_hist[6],
		    ctx.static_ssa_hist[7], ctx.static_lod_hist[0], ctx.static_lod_hist[1], ctx.static_lod_hist[2],
		    ctx.static_lod_hist[3]);
	}
}

void CRender::render_scene_static()
{
	render_static_reset();

	render_static_level_tables();

	//	With the per-level tables current, start the sun-cascade culls so they overlap the camera walk
	//	below; render_scene_smap joins them.
	sun_cull_begin();

	//	Dedup sets for the capped diagnostics below. Function-scope statics so a name logged this frame is
	//	not repeated next frame, and CLEARED on the same wall-clock tick as the scene report: otherwise they
	//	fill during the first rendered frames (the spawn view) and go permanently silent, whatever the
	//	player walks past afterwards (the same trap as a first-N-frames gate).
	static xr_set<u64> seen_tiny, seen_lod;
	R5StaticFrame ctx(seen_tiny, seen_lod);

	render_static_camera_sectors(ctx);
	render_static_camera_walk(ctx);
	render_static_admit(ctx);
	render_static_draw(ctx);
	render_static_report_profile(ctx);
	render_static_report_accounting(ctx);
	render_static_report_census(ctx);
}

//	Dynamic objects. The spatial query finds every renderable in the view frustum and each one calls renderable_Render,
//	which calls back through add_Dynamic with the visual and its world-space transform. Drawing immediately is the same
//	spirit as render_scene_static: no dsgraph. Skinned visuals upload their bone matrices through the shared SkeletonX
//	constant-array path (set_ca into the vertex constant buffer), live under USE_VK.
//	rsDrawDynamic: R4 gates its whole dynamic capture on this flag (CDSGraphManager::r_dsgraph_capture_dynamic). R5's
//	sibling dynamic walks (render_scene_particles, render_scene_particles_gbuffer) carry the same test: disabling
//	dynamic drawing removes NPCs/props/viewmodel as well as dynamic shadows/particles.
//
//	hom_dynamic_visible: see m_hom_dyn_cache (r5.h). Always probes, as R4's per-spatial HOM test in its normal-phase
//	dynamic walk does; RFLAG_HOM_DYNAMIC gates only R4's separate world-box probe in r_dsgraph_insert_dynamic, which
//	has no counterpart here. Mirrors CHOM::visible(vis_data&): a never-seen key always tests, a hit that comes back
//	visible schedules the next test 10-25 frames out, and a hit that comes back hidden schedules the next test for next
//	frame (an occluder disappearing must be noticed promptly, as in the static path).
bool CRender::hom_dynamic_visible(ISpatial* key, Fsphere& sphere, u32& tests, u32& rasters)
{
	++tests;
	const u32 now = Device.dwFrame;
	//	Probe window of m_hom_dyn_cache (see r5.h). A null key marks the end of a chain: slots only become
	//	non-null by insertion at the first free-or-expired slot of the window, so a key never sits past a
	//	null slot.
	const u32 home = u32((u64(uintptr_t(key) >> 4) * 0x9E3779B97F4A7C15ull) >> (64 - HOM_DYN_BITS));
	HomDynSlot* slot = nullptr;
	HomDynSlot* reuse = nullptr;
	HomDynSlot* soonest = &m_hom_dyn_cache[home];
	for (u32 i = 0; i < HOM_DYN_PROBES; ++i)
	{
		HomDynSlot& s = m_hom_dyn_cache[(home + i) & (HOM_DYN_SLOTS - 1)];
		if (s.key == key)
		{
			slot = &s;
			break;
		}
		if (!s.key)
		{
			if (!reuse)
				reuse = &s;
			break;
		}
		if (!reuse && now >= s.next_test)
			reuse = &s;
		if (s.next_test < soonest->next_test)
			soonest = &s;
	}
	if (!slot)
	{
		slot = reuse ? reuse : soonest;
		slot->key = key;
		slot->next_test = 0;
	}
	if (now < slot->next_test)
		return true;
	++rasters;
	BOOL result = HOM.visible(sphere);
	u32 delay = result ? ::Random.randI(5 * 2, 5 * 5) : 1;
	slot->next_test = now + delay;
	return result != 0;
}

void CRender::render_scene_dynamic()
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	The view entity's light trace, forced once per frame as in R4's normal-phase dynamic collection. It is not
	//	redundant with apply_object's pump: in first person the actor is never drawn, so nothing would call update_smooth
	//	on its ROS, and two game-side readers depend on it (GamePersistent.cpp's indoor test, actor hemi < 0.05f, and the
	//	HUD lamp indicator in UIMainIngameWnd). R4's round-robin over one more visible renderable per frame is not copied:
	//	smart_update runs a 1-tick cadence until an object's 26 samples are filled, so a newly visible object converges
	//	without it.
	if (g_pGameLevel)
		if (CObject* view = g_pGameLevel->CurrentViewEntity())
			if (!view->getDestroy())
				if (CROS_impl* R = (CROS_impl*)view->ROS())
					R->update(view);

	//	Retained scratch (m_scene_dyn_renderables, r5.h) instead of a fresh local: this function has no
	//	early return once populated and always clears it below before returning, so only capacity, never a
	//	reference, survives across frames.
	g_SpatialSpace->q_frustum(m_scene_dyn_renderables, ISpatial_DB::O_ORDERED,
	                          STYPE_RENDERABLE | STYPE_RENDERABLESHADOW,
	                          ViewBase);

	//	Sector-presence + camera-visible-sector + per-sector-frustum + HOM admission refinement, as R4's per-item loop in
	//	r__dsgraph_render.cpp (after its broad-phase q_frustum). render_scene_dynamic only runs in the normal phase
	//	(shadow casters use render_smap_dynamic), so R4's `i_mask[fl_normal]` HOM gate is always true here. R4 runs HOM
	//	first; here the four gates are reordered cheap-first (sector-null, the O(1) reached-sector hash lookup, the
	//	per-sector frustum loop) with the HOM probe last, since it is the only one that is not a hash lookup or a few
	//	plane tests. Admission is still the AND of the same four conditions, so the admitted set is identical;
	//	hom_dynamic_visible() also caches the survivors' verdicts across frames.
	u32 dyn_no_sector = 0, dyn_unreached = 0, dyn_occluded = 0, dyn_frustum = 0, dyn_drawn = 0, dyn_far = 0;
	u32 dyn_hom_tests = 0, dyn_hom_rasters = 0;
	const R5FullDetail full_detail = r5_full_detail_latch();
	for (ISpatialShared& s : m_scene_dyn_renderables)
	{
		IRenderable* r = s->dcast_Renderable();
		if (!r)
			continue;

		//	R4 runs this first in its per-item loop, ahead of the sector lookup.
		if (r5_full_detail_reject_spatial(full_detail, s.get()))
		{
			++dyn_far;
			continue;
		}

		CSector_R5* sector = static_cast<CSector_R5*>(s->spatial.sector);
		if (!sector)
		{
			++dyn_no_sector;
			continue;
		}
		const xr_vector<CFrustum>* reached = m_camera_sector_frustums.frustums_of(sector);
		if (!reached)
		{
			++dyn_unreached;
			continue;
		}
		bool admitted = false;
		for (const CFrustum& fr : *reached)
		{
			if (fr.testSphere_dirty(s->spatial.sphere.P, s->spatial.sphere.R))
			{
				admitted = true;
				break;
			}
		}
		if (!admitted)
		{
			++dyn_frustum;
			continue;
		}
		//	An object on a mask layer draws into the layer target with no depth test, so occlusion culling
		//	must not drop it (R4's HOM exemption, r_dsgraph_insert_dynamic).
		if (!hom_dynamic_visible(s.get(), s->spatial.sphere, dyn_hom_tests, dyn_hom_rasters) &&
		    !r5_bus_mask_layer_bypass(r))
		{
			++dyn_occluded;
			continue;
		}

		set_Object(r);
		//	Particle objects are not in this query's mask; render_scene_particles draws them in the forward
		//	section.
		r->renderable_Render(this);
		set_Object();
		++dyn_drawn;
	}
	//	Tagged objects the frame drew nowhere join the forward mask redraw (R4: the end of the dynamic
	//	capture).
	if (g_r5_bus_hidden)
		r5_bus_mask_gather_hidden();
	if (RenderDebug::Enabled())
	{
		static u32 s_dyn_sector_last = 0;
		if (RenderDebug::Throttled(s_dyn_sector_last, 10000))
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene dynamic: %u broad-phase, %u drawn, %u no-sector, %u "
			    "sector-unreached, %u HOM-occluded, %u frustum-rejected, %u full-detail-rejected | %u hom-tests, "
			    "%u hom-rasters",
			    u32(m_scene_dyn_renderables.size()), dyn_drawn, dyn_no_sector, dyn_unreached,
			    dyn_occluded, dyn_frustum, dyn_far, dyn_hom_tests, dyn_hom_rasters);
	}
	//	The spatial share-count is the only lock holding the renderable's reference alive across the query;
	//	clearing releases them, as the dsgraph's destructor does when its scope exits.
	m_scene_dyn_renderables.clear();
}

//	Particles, drawn in the scope that matches their element's output layout. The particle blender is shared and
//	byte-identical on both renderers: for the SET blend mode it emits the deffer_particle pass, a full G-buffer shader
//	whose PS declares two SV_Target outputs (position, then color/gloss). R4 files that element into
//	mapDynamicPasses[0], the priority-0 bucket rendered inside phase_scene_begin, so its outputs land in rt_Position
//	and rt_Color. Drawing every particle in the forward section (slot 0 = rt_Color, slots 1-3 null) would put the
//	packed position into the colour target and drop the colour output.
//	The two passes split on the selected element's output count: one output (the particle VS/PS the other blend modes
//	use) is forward-class, collected into m_particles_forward and drawn by render_scene_forward in the rt_Color scope
//	it fits; more than one (deffer_particle) is G-buffer-class, drawn immediately in render_scene_particles_gbuffer
//	inside the scene phase. Both route per item, mirroring add_Dynamic's MT_PARTICLE_GROUP unwrap, because a group owns
//	no shader of its own and can mix SET with forward blend modes; routing it as a unit would put the minority class in
//	the wrong scope.

void CRender::render_scene_particles()
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	Particle geometry is built on a worker; this is the join. R4 waits at the same point, between its
	//	priority-1 static and dynamic queues (r4_R_render.cpp).
	CParticlesAsync::Wait();

	//	The drain runs AFTER render_scene_distort and render_scene_emissive have drained and cleared their
	//	lists, so add_Dynamic's E[4] pushes here would be dead entries carrying raw visual pointers across
	//	the frame boundary (cleared unread next frame: no draw, no dangling deref, but a live trap the
	//	moment either clear moves). The distort element was already collected at classification time by
	//	r5_route_particle_item, so nothing is lost by suppressing the re-push.
	m_particles_draining = TRUE;
	for (const ParticleForwardEntry& e : m_particles_forward)
	{

		IRenderable* r = e.ref->dcast_Renderable();
		if (!r)
			continue;


		set_Object(r);
		//	E.visual is the item add_Dynamic was given when it was classified; drawing it here lands in the
		//	forward scope, matching the class.
		add_Dynamic(e.visual, (Fmatrix*)&e.xform);
		set_Object();
	}
	m_particles_draining = FALSE;

	//	Shader bus object mask: the forward-class particles' tags into the particle target.
	r5_bus_mask_replay_particles();

	m_particles_forward.clear();

}

//	The visual's drawable distortion element (E[4] with bDistort and a built first pass), or null. A shader
//	scripted with only an l_special function (particles\xdistort and every other heat-haze effect) has no
//	colour element at all: this is its entire draw, filed into the distort pass.
static ShaderElement* r5_drawable_distort_element(const dxRender_Visual* V)
{
	ShaderElement* Ed = V->shader->E[4]._get();
	return (Ed && Ed->flags.bDistort && !Ed->passes.empty() && Ed->passes[0]) ? Ed : nullptr;
}

//	Routes one particle visual (or one group item) to the scope its element fits. G-buffer class draws
//	immediately (the caller runs inside the scene phase, so the G-buffer scope is open). Forward class is
//	stashed for render_scene_particles. Mirrors add_Dynamic's group unwrap exactly, so the per-item
//	decision matches the per-item draw.
void CRender::r5_route_particle_item(dxRender_Visual* V, const Fmatrix& xform, const ISpatialShared& ref)
{
	if (!V)
		return;
	if (V->Type == MT_PARTICLE_GROUP)
	{
		PS::CParticleGroup* pG = (PS::CParticleGroup*)V->dcast_ParticleCustom();
		if (!pG)
			return;
		xrCriticalSectionGuard guard(&pG->onframe_lock);
		for (PS::CParticleGroup::SItem& I : pG->items)
		{
			r5_route_particle_item(I._effect, xform, ref);
			for (dxRender_Visual* c : I._children_related)
				r5_route_particle_item(c, xform, ref);
			for (dxRender_Visual* c : I._children_free)
				r5_route_particle_item(c, xform, ref);
		}
		return;
	}
	if (!V->shader)
	{
		m_particles_forward.push_back({ref, V, xform});
		return;
	}

	//	The distortion element, R4's contract: r_dsgraph_insert_dynamic files every visual whose E[4] carries bDistort into
	//	the Distort bucket in addition to its normal insert, independent of which colour element is selected. Campfire and
	//	anomaly heat shimmer are particles whose only visible product is that E[4] draw (the colour pass is a near-invisible
	//	sprite), so the class split below must look at E[4], or every distort-class particle falls through to the forward
	//	list and rt_Distort stays at its neutral clear. Fired only on the forward-stash arms: the add_Dynamic arm collects
	//	E[4] itself, and a second push would draw it twice.
	auto push_distort = [&]()
	{
		if (!o.distortion_enabled)
			return;
		if (ShaderElement* Ed = r5_drawable_distort_element(V))
			m_distort.push_back({V, Ed, xform, m_in_hud, val_pObject, TRUE,
			                      Device.vCameraPosition.distance_to_sqr(xform.c), val_fCustomFOV});
	};

	//	Select the element exactly as add_Dynamic does, so the class decision matches the element the draw
	//	would use.
	const float distSQ = Device.vCameraPosition.distance_to_sqr(xform.c);
	ShaderElement* E = rimp_select_sh_dynamic(V, distSQ);
	if (!E || E->passes.empty() || !E->passes[0])
	{
		push_distort();
		m_particles_forward.push_back({ref, V, xform});
		return;
	}
	const SPS* ps = E->passes[0]->ps._get();
	if (!ps || ps->ps_outputs <= 1)
	{
		push_distort();
		m_particles_forward.push_back({ref, V, xform});
		return;
	}

	//	Multi-output G-buffer shader: draw now, in the G-buffer scope.
	IRenderable* r = ref->dcast_Renderable();
	set_Object(r);
	add_Dynamic(V, (Fmatrix*)&xform);
	set_Object();
}

//	The G-buffer half of the particle split, called inside the scene phase right after the dynamic walk
//	(see render_scene_particles for why the split exists). Classifies each particle's selected element by
//	its pixel shader's reflected output count; multi-output (G-buffer class) particles draw here, where the
//	G-buffer scope is open, and single-output (forward class) particles are stashed for
//	render_scene_particles.
void CRender::render_scene_particles_gbuffer()
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	Same join as the forward walk: particle geometry is built on a worker and the G-buffer-class
	//	particles draw now.
	CParticlesAsync::Wait();

	m_particles_forward.clear();

	//	Retained scratch (m_scene_particles_scratch, r5.h) instead of a fresh local: this function has no
	//	early return once populated and always clears it below before returning, so only capacity, never a
	//	reference, survives across frames.
	g_SpatialSpace->q_frustum(m_scene_particles_scratch, ISpatial_DB::O_ORDERED, STYPE_PARTICLE, ViewBase);

	//	Same admission refinement as render_scene_dynamic, applied once here before routing (r5_route_particle_item) so both
	//	the immediate G-buffer draw and the forward stash only see admitted particles. R4 files STYPE_PARTICLE through the
	//	same r__dsgraph_render.cpp per-item loop as STYPE_RENDERABLE. One spatial entry per particle EFFECT object (this
	//	loop's `s`), never per individual particle. Same cheap-first order (sector-null, reached-sector lookup, frustum
	//	loop, then the cached HOM probe): a rain/water-splash burst can put thousands of STYPE_PARTICLE spatials through
	//	the query in one frame, so most of the HOM-probe saving lands here.
	u32 part_no_sector = 0, part_unreached = 0, part_occluded = 0, part_frustum = 0, part_routed = 0, part_far = 0;
	u32 part_hom_tests = 0, part_hom_rasters = 0;
	const R5FullDetail full_detail = r5_full_detail_latch();
	for (ISpatialShared& s : m_scene_particles_scratch)
	{
		IRenderable* r = s->dcast_Renderable();
		if (!r)
			continue;

		if (r5_full_detail_reject_spatial(full_detail, s.get()))
		{
			++part_far;
			continue;
		}

		dxRender_Visual* V = static_cast<dxRender_Visual*>(r->renderable.visual);
		if (!V)
			continue;

		CSector_R5* sector = static_cast<CSector_R5*>(s->spatial.sector);
		if (!sector)
		{
			++part_no_sector;
			continue;
		}
		const xr_vector<CFrustum>* reached = m_camera_sector_frustums.frustums_of(sector);
		if (!reached)
		{
			++part_unreached;
			continue;
		}
		bool admitted = false;
		for (const CFrustum& fr : *reached)
		{
			if (fr.testSphere_dirty(s->spatial.sphere.P, s->spatial.sphere.R))
			{
				admitted = true;
				break;
			}
		}
		if (!admitted)
		{
			++part_frustum;
			continue;
		}
		if (!hom_dynamic_visible(s.get(), s->spatial.sphere, part_hom_tests, part_hom_rasters))
		{
			++part_occluded;
			continue;
		}

		++part_routed;
		r5_route_particle_item(V, r->renderable.xform, s);
	}
	if (RenderDebug::Enabled())
	{
		static u32 s_part_sector_last = 0;
		if (RenderDebug::Throttled(s_part_sector_last, 10000))
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK scene particles: %u broad-phase, %u routed, %u no-sector, %u "
			    "sector-unreached, %u HOM-occluded, %u frustum-rejected, %u full-detail-rejected | %u hom-tests, "
			    "%u hom-rasters",
			    u32(m_scene_particles_scratch.size()), part_routed, part_no_sector, part_unreached,
			    part_occluded, part_frustum, part_far, part_hom_tests, part_hom_rasters);
	}

	m_scene_particles_scratch.clear();
}

//	R4's ros_create (r4.cpp). Every ROS in the process comes from here, which is what licenses
//	apply_object's unchecked downcast below, the same guarantee R1/R2/R4 rely on. Do not introduce a
//	second ROS class without also making that cast checked.
IRender_ObjectSpecific* CRender::ros_create(IRenderable*) { return xr_new<CROS_impl>(); }

//	Arm for arm, CRender::apply_object of R4 (r4.h). Two of the three reads look like interface calls but
//	are not: get_hemi/get_sun are the SMOOTHED values, and update_smooth(O) is the pump that runs the
//	trace; the IRender_ObjectSpecific accessors reach get_hemi() too, but only ever with a null object
//	(LightTrack.h), so through them the rays never fire. get_sun() is the sun-occlusion term, and it is
//	NOT get_luminocity(): the latter is max(approximate) over ambient+hemi+sun colour, saturating in any
//	daylight, and is what the game reads for NPC vision (visual_memory_manager) and the HUD lamp. Feeding
//	it into o_sun would diverge from R4.
void CRender::apply_object(IRenderable* O)
{
	//	Shader Bus obj_ lanes: first, before every early-out, as R4 does; a null or ROS-less object still
	//	has to restore the lanes' defaults.
	RCache.bus_object.apply(O);
	if (!O || !O->renderable_ROS())
	{
		o_hotness_own = false;
		//	Restore the r5.h defaults rather than early-return: o_hemi, o_sun and o_hemi_cube are STICKY
		//	(the arm below is the only other writer) and every static drawn afterwards reads them through
		//	apply_lmaterial. An early return would light the whole level with the per-object occlusion of
		//	whichever dynamic happened to be drawn last, which is spatial-query iteration order.
		//	set_Object() brackets every dynamic draw with a null apply, so this one arm covers every caller.
		o_hemi = 0.75f * 0.08f;
		o_sun = 0.75f;
		const float sums[6] = {6.75194f, 10.11795f, 6.73050f, 6.75197f, 0.f, 6.73050f};
		for (int i = 0; i < 6; ++i)
			o_hemi_cube[i] = _max(sums[i] * ps_r2_dhemi_sky_scale, 1.f / 255.f);
		return;
	}

	CROS_impl& LT = *((CROS_impl*)O->renderable_ROS());
	LT.update_smooth(O);
	o_hemi = 0.75f * LT.get_hemi();
	o_sun = 0.75f * LT.get_sun();
	CopyMemory(o_hemi_cube, LT.get_hemi_cube(), sizeof(o_hemi_cube));
	//	R4's own two calls, same arm: per-object heat-vision/silencer-overheat terms. NOT sticky like
	//	o_hemi/o_sun/o_hemi_cube above: apply_lmaterial clears both on any material the object's own
	//	texture did not flag hot/glowing, so they need no restore-on-null-O branch. obj_hotness (Shader Bus)
	//	may replace the engine's value; `hotness` is in/out, and the return is true only for the object's
	//	own lane value.
	float hotness = O->GetHotness();
	o_hotness_own = ShaderBus::object_hotness(O->renderable.bus_values, hotness);
	RCache.hemi.set_hotness(hotness, O->GetTransparency(), 0.f, 0.f);
	RCache.hemi.set_glowing(sil_glow_color.x, sil_glow_color.y, sil_glow_color.z, O->GetGlowing());
}

//	The ROS half of apply_object for a shadow caster. Same guarantee as apply_object's downcast:
//	ros_create makes every ROS a CROS_impl.
static inline void r5_ros_pump(IRenderable* O)
{
	if (O)
		if (IRender_ObjectSpecific* r = O->renderable_ROS())
			static_cast<CROS_impl*>(r)->update_smooth(O);
}

//	Screen-area discard for dynamics, R4's gate verbatim (CDSGraphManager::r_dsgraph_insert_dynamic in
//	r__dsgraph_build.cpp: SSA = R*R / (dist_sq + EPS); exempt when eIgnoreOptimization or the dedicated E[4] element is
//	emissive). It applies in every phase (scene pass and sun shadow walk), or R5 would draw dynamics R4 discards as
//	sub-pixel. Hard cutoff, NOT the hash-weighted fade the static walk applies: R4 has the gradient only in
//	r_dsgraph_insert_STATIC, and a coin-flip fade on a moving object would pop it in and out as it travels.
static bool r5_ssa_discard_dynamic(dxRender_Visual* V, float distSQ)
{
	if (V->vis.sphere.R * V->vis.sphere.R / distSQ >= r_ssaDISCARD)
		return false;
	const ShaderElement* sh_d = V->shader ? V->shader->E[4]._get() : nullptr;
	return !(V->flags.test(IRenderVisualFlags::eIgnoreOptimization) ||
		(sh_d && sh_d->flags.bEmissive));
}

void CRender::add_Dynamic(IRenderVisual* piVisual, Fmatrix* xform)
{
	if (!piVisual || !xform)
		return;

	dxRender_Visual* V = static_cast<dxRender_Visual*>(piVisual);
	if (!V)
		return;

	//	Sun-shadow walk. R4 gives each cascade its own dsgraph (GMCascade in r_sun_cascades.h), so a shadow capture can
	//	never file into the scene's lists; R5 draws immediately into one shared set of side lists, and the phase separates
	//	them. Everything the scene pass defers (distortion, self-illumination, the blended forward bucket) is scene-only:
	//	those lists drain in passes that run long after this scope closes, so an entry filed now would draw a second time
	//	with the wrong matrices, or be dropped and leaked. The scope-mismatch instrument is muted for the same reason: the
	//	smap scope has ZERO colour attachments (phase_smap_begin), so every shadow element with a pixel shader would trip
	//	it every window.
	const bool smap = (PHASE_SMAP == phase);

	//	$no_shadows content: R4 rejects it at every non-normal insertion path (r__dsgraph_build.cpp):
	//	`!i_mask[fl_normal] && eNoShadow`, i.e. any capture that is not the main scene pass. `smap` is that
	//	same condition for this walk: add_Dynamic only runs in PHASE_NORMAL (the scene) or PHASE_SMAP (a
	//	shadow cascade/spot/point capture), so `smap` alone reproduces R4's test. FBasicVisual.cpp sets the
	//	flag for $no_shadows materials. Applies to every type this dispatch reaches (container or leaf),
	//	like R4's single check ahead of its switch.
	if (smap && V->flags.test(IRenderVisualFlags::eNoShadow))
		return;

	//	ESA_CamAttached script attachments push TRUE here while CActor::RenderCamAttached (Actor.cpp) walks
	//	them: set_CamAttached brackets exactly that loop, nested inside its own set_HUD(TRUE)/(FALSE) pair,
	//	so fl_cam reads TRUE for the whole subtree this call and its MT_HIERRARHY children draw. R4 stashes
	//	the same bit on the dsgraph item itself (i_mask[fl_cam], r__dsgraph_build.cpp) for the same reason:
	//	cam-attached is a THIRD projection, not a flavour of HUD.
	const BOOL is_cam = i_mask[fl_cam];

	//	A particle group owns no geometry and no shader of its own (the drawable effects hang off its item
	//	list), so it has to be unwrapped before the shader test below or it returns having drawn nothing.
	//	r__dsgraph_build.cpp walks it identically, under the same lock: the particle worker rebuilds items
	//	while the frame reads them.
	if (V->Type == MT_PARTICLE_GROUP)
	{
		PS::CParticleGroup* pG = (PS::CParticleGroup*)V->dcast_ParticleCustom();
		if (!pG)
			return;

		xrCriticalSectionGuard guard(&pG->onframe_lock);
		for (PS::CParticleGroup::SItem& I : pG->items)
		{
			add_Dynamic(I._effect, xform);
			for (dxRender_Visual* c : I._children_related)
				add_Dynamic(c, xform);
			for (dxRender_Visual* c : I._children_free)
				add_Dynamic(c, xform);
		}
		return;
	}

	//	Recurse into every child through add_Dynamic itself, as R4's CDSGraphManager::add_Dynamic does for MT_HIERRARHY,
	//	never a flattened loop that reimplements the leaf draw inline. Re-entering add_Dynamic per child reaches every depth
	//	(a nested hierarchy/skeleton gets the same dispatch its parent got) and preserves R4's leaf-only shader invariant:
	//	a container visual never reaches rimp_select_sh_dynamic, which dereferences pVisual->shader unconditionally. A
	//	single-level loop would crash on a shaderless nested hierarchy/skeleton/LOD child.
	if (V->Type == MT_HIERRARHY)
	{
		FHierrarhyVisual* H = static_cast<FHierrarhyVisual*>(V);
		for (IRenderVisual* rv : H->children)
			add_Dynamic(rv, xform);
		return;
	}

	//	Skeleton root: same recursive contract as MT_HIERRARHY.
	//	CalculateWallmarks mirrors R4's own gate: i_mask[fl_normal], i.e. NOT this shadow-capture phase.
	if (V->Type == MT_SKELETON_ANIM || V->Type == MT_SKELETON_RIGID)
	{
		CKinematics* pV = static_cast<CKinematics*>(V);
		//	m_lod proxy substitution, as R4: a distant skinned model swaps its full skeleton for a cheaper
		//	static proxy visual below r_ssaLOD_A, measured against HALF the root sphere radius (R4's own
		//	comment: "assume dynamics never consume full sphere"). Without it every skeleton would be drawn
		//	at full skeletal detail (and bone-matrix upload cost) at every distance.
		//	UI3D icons never substitute: R4 gates this on !get_UI3D() too.
		const bool ui3d = get_UI3D();
		BOOL use_lod = FALSE;
		if (pV->m_lod && !ui3d)
		{
			Fvector Tpos;
			xform->transform_tiny(Tpos, pV->vis.sphere.P);
			const float half_r = pV->vis.sphere.R * 0.5f;
			const float lod_ssa = half_r * half_r /
				(Device.vCameraPosition.distance_to_sqr(Tpos) + EPS);
			if (lod_ssa < r_ssaLOD_A)
				use_lod = TRUE;
		}
		if (use_lod)
		{
			add_Dynamic(pV->m_lod, xform);
		}
		else
		{
			//	CalculateWallmarks mirrors R4's own gate: i_mask[fl_normal], i.e. NOT this shadow-capture
			//	phase; a UI3D icon is no world surface to mark. An icon's pose is computed here, exactly (R4's
			//	CalculateBones(TRUE)): nothing else ticks the skeleton of a CUI3dStatic model. A tagged
			//	object's pose is computed here too while the object mask runs (HUD-only tags excluded), and an
			//	object only the mask draws takes no wallmarks (R4's pair of gates, r__dsgraph_build.cpp).
			const bool bus_pose = !smap && (val_busTag & ~ShaderBus::hud_mask_bits) && r5_bus_mask_runs();
			if (ui3d || bus_pose)
				pV->CalculateBones(TRUE);
			if (!ui3d && !smap && !m_bus_mask_only)
				pV->CalculateWallmarks();
			for (IRenderVisual* rv : pV->children)
				add_Dynamic(rv, xform);
		}
		return;
	}

	//	Leaf. Everything that is not a particle group, a hierarchy or a skeleton root falls through to here, MT_LOD
	//	included (R4's switch has no MT_LOD case in add_Dynamic either). SSA-gated here, not at the top, because this is
	//	where R4 reaches its gate (r_dsgraph_insert_dynamic, a leaf visual that owns geometry): R4 never tests a group,
	//	hierarchy or skeleton ROOT against SSA, and testing a root here would make a model whose root sphere is stale or
	//	empty vanish whole.
	//	R4's CalcSSA: ONE transformed sphere centre (xform->transform_tiny of vis.sphere.P) feeds both the selector and the
	//	ssa/LOD term, with the same distSQ threaded through rimp_select_sh_dynamic and the queue record. Using the raw
	//	translation column `xform->c` (and no `+ EPS`) for the selector would pick an off-centre or rotated mesh's detail
	//	element off the wrong distance while its LOD curve read the right one. r5_ssa_discard_dynamic takes this distSQ as
	//	a parameter, so this stays the only transform in the leaf.
	Fvector center;
	xform->transform_tiny(center, V->vis.sphere.P);
	const float distSQ = Device.vCameraPosition.distance_to_sqr(center) + EPS;
	//	First: an icon must never fall through to the immediate draw below, which would put it into the
	//	bound target under the world camera.
	if (get_UI3D())
	{
		queue_ui3d_icon(V, *xform, distSQ);
		return;
	}
	if (V->shader && !r5_ssa_discard_dynamic(V, distSQ))
	{
		ShaderElement* E = rimp_select_sh_dynamic(V, distSQ);
		const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;
		//	An object the game does not draw goes to the shader bus object mask alone (R4's bus_mask_only
		//	insert, after its SSA discard): listed for the coverage redraw, never drawn.
		if (m_bus_mask_only)
		{
			if (E)
				r5_bus_mask_hidden_add(V, E, *xform, val_pObject, calcLOD(ssa, V->vis.sphere.R), val_fCustomFOV,
				                       val_busTag);
			return;
		}
		//	3DSS (3D Shader Scopes) routing: R4's switch on SH->flags.iScopeLense, reached right after R4 selects `sh` and
		//	BEFORE distortion/emissive/wallmark/priority/strict-B2F routing; a nonzero case returns immediately in R4 and must
		//	never reach m_forward here. R5-local queues (ScopeLenseEntry in r5.h) stand in for R4's mapHUD/mapScopeHUD/
		//	mapScopeHUDSorted, drained by render_scope_hud() (types 1/2) and render_ScopeSorted() (type 3). Routed only while
		//	scope_3D_fake_enabled is on; with it OFF types 2 and 3 are swallowed (they must not surface as stray HUD geometry)
		//	and type 1 falls through to the ordinary HUD draw, as R4's mapHUD does. Restricted to `m_in_hud`: every deployed
		//	3DSS lens shader lives on a HUD weapon scope mesh, and the smap walk never sets m_in_hud.
		if (m_in_hud && E && E->flags.iScopeLense)
		{
			if (!scope_3D_fake_enabled)
			{
				if (E->flags.iScopeLense != 1)
					return;
			}
			else
			{
				switch (E->flags.iScopeLense)
				{
				case 1: // back lens - R4's mapHUD.emplace_back(EPS, SSA, ...): front-pinned
					m_scope_back.push_back({V, E, *xform, val_pObject, EPS, ssa, true, val_fCustomFOV});
					return;
				case 2: // zwrite lens - R4's mapScopeHUD.emplace_back(distSQ, SSA, ...): ascending
					m_scope_zwrite.push_back({V, E, *xform, val_pObject, distSQ, ssa, false, val_fCustomFOV});
					return;
				case 3: // reticle - R4's mapScopeHUDSorted.emplace_back(distSQ, SSA, ...): strict B2F
					m_scope_reticle.push_back({V, E, *xform, val_pObject, distSQ, ssa, false, val_fCustomFOV});
					return;
				default:
					break;
				}
			}
		}
		//	E[4] is the dedicated distortion element (Shader.h), not the selected element, which writes
		//	colour: pushing the selected element would make a red-dot lens warp, since the combine reads its
		//	red channel as a horizontal offset instead of E[4]'s encoded depth. The guard matches the static
		//	walk. m_particles_draining: see render_scene_particles; the stash lists are already drained, so a
		//	push here is a dead entry.
		if (!smap && !m_particles_draining && o.distortion_enabled)
		{
			ShaderElement* Ed = V->shader->E[4]._get();
			if (Ed && Ed->flags.bDistort)
				m_distort.push_back({V, Ed, *xform, m_in_hud, val_pObject, TRUE, distSQ, val_fCustomFOV});
		}
		//	afterupscaling(true) shaders (SSS24 reflex reticles, PDA overlay), R4's r__dsgraph_build.cpp arm:
		//	past the lens switch and the distortion push, before the emissive/HUD/priority routing, and it
		//	returns. Under o.ssfx_core the entry is drawn once, after TAA, by
		//	CRenderTarget::phase_ssfx_afterupscaling; without it R4 never drains the queue, so the ordinary
		//	routing below keeps drawing the element.
		if (!smap && !m_particles_draining && o.ssfx_core && E && E->flags.afterUpscaling)
		{
			m_after_upscaling.push_back({V, E, *xform, val_pObject, EPS, ssa, false});
			return;
		}
		//	Self-illumination, same contract as the static walk (selected element's flag selects, E[4] renders, the visual
		//	keeps drawing). The gate is R4's, arm for arm: on the HUD path both the strict-B2F and the plain branch file
		//	emissive into mapHUDSorted.Emissive; off the HUD the strict-B2F return fires first. Hence `m_in_hud ||` rather than
		//	a flat !bStrictB2F. HUD emissive is not bloom-only on R4: r_dsgraph_render_emissive draws mapHUDSorted.Emissive
		//	unconditionally into the light accumulator, and the o.ssfx_bloom call into rt_ssfx_bloom_emissive is an extra
		//	pass. Dropping it would cost illuminated reticles and sight inserts their glow in first person.
		if (!smap && !m_particles_draining && E && E->flags.bEmissive && (m_in_hud || !E->flags.bStrictB2F))
		{
			ShaderElement* Ee = V->shader->E[4]._get();
			if (Ee)
			{
				//	R4's cam-attached emissive bucket, mapCamAttachedSorted.Emissive, is filled
				//	(r__dsgraph_build.cpp) but never drawn: r_dsgraph_render_emissive drains only static,
				//	dynamic and mapHUDSorted.Emissive. Parity is "R5 also does not draw them": the entry still
				//	lands in the single m_emissive vector (no separate bucket) and counts toward
				//	m_emissive_collected, but render_scene_emissive excludes em.cam from both hud_pass draws
				//	(see the exclusion comment there).
				m_emissive.push_back({V, Ee, *xform, m_in_hud, is_cam, val_pObject, ssa, val_fCustomFOV});
			}
		}
		//	Blended geometry is held for the forward pass, which draws after the composite into the LDR image
		//	(phase_forward_begin), where slot 0 is the colour buffer rather than rt_Position. Particles are EXEMPT, as in R4
		//	(its insert gate reads `bStrictB2F && !dcast_ParticleCustom()`): a strict-sorted particle falls through to the
		//	per-priority bucket render_forward draws. Without the exemption the draw is lost outright: the only caller reaching
		//	here with a particle is render_scene_particles, which runs inside render_scene_forward while it walks m_forward, so
		//	the pushed entry would never be drawn and would invalidate that walk's iterators (shell casings use the
		//	`particles\blend` blender, one of two particle blenders with Strict sorting set; the other is `particles\xblend`).
		//	Under a shadow capture this bucket is R4's bForward_Shadows set, which every light class sends through a second
		//	translucent pass (sun: phase_smap_direct_tsh + r_dsgraph_render_sorted; local light: transluent=TRUE +
		//	phase_smap_spot_tsh + the same drain). m_smap_tsh is the counterpart: the sun drains it inline per cascade, spot
		//	and point through drain_smap_tsh. Never m_forward under smap: that list drains post-composite under the SCENE's
		//	matrices, so an entry parked there would draw in the wrong place or too late.
		//	Computed once: reused by the strict and priority routing below and by the immediate draw's scope-mismatch
		//	classification.
		const bool is_particle = (V->dcast_ParticleCustom() != nullptr);
		if (E && E->flags.bStrictB2F && !is_particle)
		{
			if (!smap)
			{
				m_forward.push_back({V, E, *xform, m_in_hud, is_cam, val_pObject, ssa, val_busTag, val_fCustomFOV});
			}
			else
			{
				//	Two independent halves of R4's bForward_Shadows, both unconditional under a capture: the
				//	flag records that this walk SAW a translucent caster (render_spot_smap/render_point_smap
				//	read it for the accumulation-time SE_L_TRANSLUENT pick), and the collect arm is what gives
				//	the depth map the caster itself. Observation stays independent of arming so the element pick
				//	cannot change with it.
				m_smap_dyn_forward_seen = true;
				if (m_smap_tsh_collect)
					m_smap_tsh.push_back({V, E, *xform, distSQ, val_pObject});
			}
		}
		else if (E && !is_particle && (E->flags.iPriority / 2 != 0))
		{
			//	Non-strict forward-priority element (e.g. water, compiled sorting(2, false)): R4's insert gate
			//	keys the deferred-vs-forward split on iPriority/2 before it looks at bStrictB2F, so this class
			//	defers to the post-composite forward pass like a strict one. Both R4 tsh phases drain graph(1)
			//	(this priority bucket) and the strict-sorted bucket TOGETHER under the same translucent draw
			//	state, so under a shadow capture this class shares the strict branch's m_smap_tsh stand-in
			//	(same payload, same sort) rather than a separate bucket.
			if (!smap)
			{
				m_forward.push_back({V, E, *xform, m_in_hud, is_cam, val_pObject, ssa, val_busTag, val_fCustomFOV});
			}
			//	Same two halves as the strict-B2F branch above, for this non-strict forward-priority class.
			else
			{
				m_smap_dyn_forward_seen = true;
				if (m_smap_tsh_collect)
					m_smap_tsh.push_back({V, E, *xform, distSQ, val_pObject});
			}
		}
		else if (E)
		{
			//	R4's wallmark gate, reached only past the strict-B2F return above (a shader with both goes to the forward list,
			//	never m_wmarks). Never under HUD: R4's HUD branch returns before this gate, so wallmark-flagged HUD geometry draws
			//	as ordinary HUD. `is_cam` implies `m_in_hud` (CActor::RenderCamAttached brackets it inside set_HUD(TRUE)), so
			//	`!m_in_hud` alone excludes both. A match files into m_wmarks and skips the ordinary draw, like the static walk's
			//	wmark arm.
			if (!smap && !m_in_hud && E->flags.bWmark)
			{
				m_wmarks.push_back({V, E, *xform, TRUE, distSQ});
			}
			//	A deferred (iPriority/2 == 0) non-strict-B2F cam-attached visual is filed for r5_render_cam_deferred and drawn
			//	there, in the G-buffer HUD pass, not here: drawing it here would run under the HUD projection (inside
			//	g_hud->Render_Last's CHudInitializer(true) bracket) while R4 draws it from mapCamAttached under the CAM
			//	projection, and its G-buffer shader would not fit the LDR forward pass. Forward-class ones never reach this arm
			//	(the priority branch above sends them to m_forward). `!smap`: cam-attached is a HUD-time-only draw.
			else if (!smap && is_cam)
			{
				s_cam_deferred.push_back({V, E, *xform, m_in_hud, is_cam, val_pObject, ssa, val_busTag, val_fCustomFOV});
			}
			else
			{
				//	R4's HUDMask (r__dsgraph_build.cpp, `#if RENDER==R_R4`, filed with mapHUD for
				//	non-cam-attached HUD geometry; custom-FOV attachments leave through mapCustomFOV before this
				//	arm): the same entry is redrawn without jitter by the full-resolution HUD pass. R4 never
				//	files the back lens (iScopeLense 1) there: its switch returns first, and the drain skips it
				//	too. With the 3DSS cvar on the switch above already took it, so this only matters with the
				//	cvar off.
				if (o.ssfx_core && m_in_hud && val_fCustomFOV == 0.f && E->flags.iScopeLense != 1)
					m_hud_mask.push_back({V, E, *xform, val_pObject, distSQ, ssa, false});
				//	R4's plain mapHUD.emplace_back(distSQ,...) arm: the SAME container the type-1 back-lens arm above shares as
				//	mapHUD's EPS-keyed entry. Collected into m_scope_back instead of drawn immediately so this entry and any type-1
				//	lens entry sort into ONE ascending sortKey order and drain together in render_scope_hud() (R4's single
				//	r_dsgraph_render_graph_sorted(mapHUD)). EPS is far below any real distSQ, so the lens back plate still sorts ahead
				//	of ordinary HUD geometry, as in R4 (models_scope_back.s's zero/one blend + unconditional stencil replace makes that
				//	order semantic). Only while m_in_hud AND armed: R4's mapHUD only holds HUD-flagged entries, and a type-1 lens is
				//	only reached through the m_in_hud-gated switch above. Otherwise this arm is never taken.
				if (scope_3D_fake_enabled && m_in_hud)
				{
					//	The mask redraw of this plain HUD entry (the lens entries above carry no tag)
					if (r5_bus_mask_wants(true, val_busTag))
						r5_bus_mask_capture(R5_BUSMASK_HUD, V, E, *xform, val_pObject, calcLOD(ssa, V->vis.sphere.R),
						                    val_fCustomFOV, val_busTag);
					m_scope_back.push_back({V, E, *xform, val_pObject, distSQ, ssa, false, val_fCustomFOV});
				}
				else
				{
					//	Reached only by priority-0 content and by particles (exempt above): forward_class stays
					//	false here under correct routing; it is a live regression check on the split above, not
					//	an expected true outcome. See r5_report_scope_mismatch.
					const bool forward_class = !is_particle && (E->flags.iPriority / 2 != 0);
					//	Shader bus object mask: a tagged opaque draw is recorded for the replay into the mask
					//	targets (r5_bus_mask.h); a HUD draw replays inside the HUD bracket. Not under a shadow
					//	capture; a forward-class particle drains after the replay site.
					if (!smap && !m_particles_draining && r5_bus_mask_wants(m_in_hud, val_busTag))
						r5_bus_mask_capture(m_in_hud ? R5_BUSMASK_HUD : R5_BUSMASK_WORLD, V, E, *xform, val_pObject,
						                    calcLOD(ssa, V->vis.sphere.R), val_fCustomFOV, val_busTag);
					//	A forward-class particle (drained by render_scene_particles) redraws into the particle
					//	target; a HUD particle takes no tag.
					if (m_particles_draining && is_particle && r5_bus_mask_wants_particle(val_busTag) &&
					    !V->dcast_ParticleCustom()->GetHudMode())
						r5_bus_mask_capture(R5_BUSMASK_PARTICLE, V, E, *xform, val_pObject,
						                    calcLOD(ssa, V->vis.sphere.R), val_fCustomFOV, val_busTag);
					//	R4 files dynamic visuals into mapDynamicPasses per pass and renders every pass bucket
					//	(r__dsgraph_build.cpp, r__dsgraph_render.cpp); drawing all passes here is the
					//	immediate-mode equivalent. Null passes are skipped the same way, so a draw cannot go out
					//	with stale state.
					for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
					{
						if (E->passes[iPass] == nullptr)
							continue;
						if (!smap && RenderDebug::Enabled())
							r5_report_scope_mismatch(E->passes[iPass]->ps._get(), r5_staged_color_count(), forward_class);
						//	World before element (see render_scene_distort). Do not re-swap these two lines.
						//	The object's own field of view (val_fCustomFOV, set by a script attachment), set
						//	before the element so its table captures the custom projection. R4 draws a HUD entry
						//	from mapCustomFOV inside the HUD bracket (near range already held) and a world entry
						//	through the queue-0 packet draw, which takes the near range itself. Never under a
						//	shadow capture, whose projection is the light's.
						CCustomFOVInitializer fov_projection(smap ? 0.f : val_fCustomFOV, !m_in_hud);
						RCache.set_xform_world(*xform);
						RCache.set_Element(E, iPass);
						//	A shadow caster skips apply_lmaterial (its outputs are dead for shadow element
						//	shaders) but keeps the ROS pump: update_smooth feeds get_luminocity() and rain for
						//	casters outside the camera frustum.
						const bool smap_full = !smap;
						if (smap_full)
						{
							apply_object(val_pObject);
						}
						else
						{
							//	apply_object's first act, kept: the obj_ lanes of this element's table and the
							//	drawn-object pointer (particle tint) must follow the caster, or they carry the
							//	previous draw's values.
							RCache.bus_object.apply(val_pObject);
							r5_ros_pump(val_pObject);
						}
						if (smap_full)
							apply_lmaterial();
						{
							const float LOD = calcLOD(ssa, V->vis.sphere.R);
							set_LOD(LOD);
							//	Dynamic immediate admitted draw, stamped right before Render() below. This loop is
							//	shared with render_smap_dynamic's caster capture (smap==true): a shadow caster is
							//	still admitted work sampling E->passes[iPass]->T (e.g. an alpha-test shadow shader's
							//	diffuse texture), so it is touched like the normal scene draw; no HUD projection is
							//	active during a shadow capture, so the HUD flag stays off there. `ssa` is the value
							//	that just fed calcLOD above.
							r5_vk_demand_touch_pass(E->passes[iPass]._get(), ssa,
							    r5_vk_demand_flags_for(V, E) | (m_in_hud ? vkDemandHUD : 0),
							    V->Type == MT_PARTICLE_EFFECT ? EVkDemandPath::Particles : EVkDemandPath::Dynamic);
							V->Render(LOD);
						}
						if (smap)
							++m_smap_dyn_draws;
					}
				}
			}
		}
	}

	//	A leaf that reached add_Dynamic and drew nothing: no shader at all, or the selected element came back null. An
	//	SSA-discarded leaf is not part of this population (the discard returns before the draw block but still selects an
	//	element here). Containers never reach this point. Particle emitters (MT_PARTICLE_EFFECT) are not gated out: a
	//	one-shot effect is legitimately empty at collect time, while one that never draws is invisible content, and only
	//	the type histogram below separates those populations.
	//
	//	Two bounded lines, one sink: the per-leaf warning is budgeted at 8 through the shared report table (r5_report_once,
	//	keyed by the message), so a level transition re-arms it rather than a private static that fills during the loading
	//	screen and goes silent; the census line carries the whole population (both reasons plus the type histogram,
	//	cumulative since level load), one line per 10 s window and only while the population is still growing. The shared
	//	table never prints the count past its 8-line budget, so these counters keep every occurrence attributable.
	//
	//	A leaf whose only element is a drawable distortion one (E[4], see r5_drawable_distort_element) is not part of this
	//	population: it has no colour element by design and is filed into the distort pass at classification, and R4's insert
	//	drops its null colour element silently too.
	//
	//	`!smap` is a deliberate exclusion. Under a capture rimp_select_sh_dynamic selects E[SE_R2_SHADOW], which a
	//	forward-rendered material does not have (blender_deffer_model.cpp and Blender_Model_EbB.cpp skip it for any
	//	oBlend/oStrictSorting material; CResourceManager::_CreateElement returns 0 for an empty pass list), and R4's leaf
	//	insert drops that null silently in every phase. A leaf with no element in the SCENE pass is invisible content,
	//	which is what this report exists to catch.
	if (!smap && RenderDebug::Enabled())
	{
		const bool no_shader = V->shader == nullptr;
		const bool no_element = !no_shader && rimp_select_sh_dynamic(V, distSQ) == nullptr &&
		    r5_drawable_distort_element(V) == nullptr;
		if (no_shader || no_element)
		{
			if (no_shader)
				++m_dyn_gap_no_shader;
			else
				++m_dyn_gap_no_element;
			//	Bounds-checked rather than assumed: the histogram is sized like m_prof_type, and a visual
			//	type past the enum would otherwise write past it. Such a leaf still counts in the reason
			//	totals and lands in the line's `other` column.
			if (u32(V->Type) < 16)
				++m_dyn_gap_type[V->Type];
			if (r5_report_once("VK add_Dynamic: nothing drawn", 8))
			{
				RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly, "VK add_Dynamic: visual type %u, shader %s - nothing drawn",
				    u32(V->Type), V->shader ? "present" : "null");
			}
			if (RenderDebug::Throttled(m_dyn_gap_last, 10000))
			{
				const u32 total = m_dyn_gap_no_shader + m_dyn_gap_no_element;
				//	`other` closes the histogram against the reason totals: the two must agree, so a type
				//	this line does not name (or one past the histogram) is still counted rather than silently
				//	dropped.
				const u32 listed = m_dyn_gap_type[MT_NORMAL] + m_dyn_gap_type[MT_PROGRESSIVE] +
				    m_dyn_gap_type[MT_SKELETON_GEOMDEF_ST] + m_dyn_gap_type[MT_SKELETON_GEOMDEF_PM] +
				    m_dyn_gap_type[MT_LOD] + m_dyn_gap_type[MT_TREE_ST] + m_dyn_gap_type[MT_TREE_PM] +
				    m_dyn_gap_type[MT_PARTICLE_EFFECT] + m_dyn_gap_type[MT_3DFLUIDVOLUME];
				RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly, "VK add_Dynamic gap: %u nothing-drawn since level load (no shader %u, "
				    "element null %u) | by type - normal %u, progressive %u, skeleton_st %u, "
				    "skeleton_pm %u, lod %u, tree_st %u, tree_pm %u, particle %u, fluid %u, other %u",
				    total, m_dyn_gap_no_shader, m_dyn_gap_no_element,
				    m_dyn_gap_type[MT_NORMAL], m_dyn_gap_type[MT_PROGRESSIVE],
				    m_dyn_gap_type[MT_SKELETON_GEOMDEF_ST], m_dyn_gap_type[MT_SKELETON_GEOMDEF_PM],
				    m_dyn_gap_type[MT_LOD], m_dyn_gap_type[MT_TREE_ST], m_dyn_gap_type[MT_TREE_PM],
				    m_dyn_gap_type[MT_PARTICLE_EFFECT], m_dyn_gap_type[MT_3DFLUIDVOLUME],
				    total - listed);
			}
		}
	}
}

//	R4's icon classification and SSA test (r_dsgraph_insert_dynamic), which sit outside the world's HOM
//	culling.
void CRender::queue_ui3d_icon(dxRender_Visual* visual, const Fmatrix& xform, float distSQ)
{
	if (!visual->shader)
		return;
	if (visual->vis.sphere.R / distSQ <= r_ssaDISCARD)
		return;
	ShaderElement* element = rimp_select_sh_dynamic(visual, distSQ);
	if (!element)
		return;
	//	A strict back-to-front icon draws with this element itself, so it must own a first pass for
	//	set_Element to bind.
	ShaderElement* material = element->flags.bStrictB2F ? element : nullptr;
	if (material && (material->passes.empty() || !material->passes[0]))
		return;
	m_ui3d_queue.push_back({visual, xform, distSQ, material});
}

//	Per-pass state that RenderUI3DDirect borrows from the scene and gives back: the icon camera, and the
//	colour/depth set the icons draw into.
class R5Ui3dPass
{
public:
	//	bind_target false: the caller has already bound the colour/depth set (the icon atlas); only the icon
	//	camera is borrowed.
	explicit R5Ui3dPass(CRenderTarget& target, bool bind_target = true)
	    : m_target(target),
	      m_world(RCache.get_xform_world()),
	      m_view(RCache.get_xform_view()),
	      m_project(RCache.get_xform_project()),
	      m_full(Device.mFullTransform),
	      m_bind_target(bind_target)
	{
		Device.mFullTransform = Device.mFullTransform3DIcons;
		RCache.set_xform_view(Device.mView);
		RCache.set_xform_project(Device.mProject3DIcons);
		if (m_bind_target)
			m_previous_target = m_target.ui3d_begin();
	}
	~R5Ui3dPass()
	{
		if (m_bind_target)
			m_target.ui3d_end(m_previous_target);
		Device.mFullTransform = m_full;
		RCache.set_xform_world(m_world);
		RCache.set_xform_view(m_view);
		RCache.set_xform_project(m_project);
	}
	R5Ui3dPass(const R5Ui3dPass&) = delete;
	R5Ui3dPass& operator=(const R5Ui3dPass&) = delete;

private:
	CRenderTarget& m_target;
	const Fmatrix m_world, m_view, m_project, m_full;
	const bool m_bind_target;
	CRenderTarget::Ui3dBindings m_previous_target;
};

//	Plain icons first, strict back-to-front materials last (R4 draws mapUI3DSorted after mapUI3D); each
//	group far to near.
template <class IconQueue>
static void r5_sort_ui3d_queue(IconQueue& queue)
{
	const auto far_first = [](const auto& a, const auto& b) { return a.distSQ > b.distSQ; };
	const auto materials_begin =
	    std::stable_partition(queue.begin(), queue.end(), [](const auto& icon) { return !icon.material; });
	std::sort(queue.begin(), materials_begin, far_first);
	std::sort(materials_begin, queue.end(), far_first);
}

//	Binds the visual's own textures under the "ui_icons" element of its skinning mode. False when this
//	visual cannot be drawn as an icon.
static bool r5_bind_ui_icons_shader(CRenderTarget& target, dxRender_Visual* visual)
{
	if (visual->skinning < -1 || visual->skinning > 4)
		return false;
	Shader* icons = target.ui_icons_shader(visual->skinning);
	ShaderElement* own = visual->shader->E[0]._get();
	if (!icons || !own || own->passes.empty() || !own->passes[0])
		return false;
	RCache.set_Shader(icons);
	RCache.set_Textures(own->passes[0]->T);
	return true;
}

void CRender::draw_ui3d_icon(const Ui3dIcon& icon)
{
	dxRender_Visual* visual = icon.visual;
	const float ssa = visual->vis.sphere.R * visual->vis.sphere.R / icon.distSQ;
	//	World before element, see render_scene_distort.
	RCache.set_xform_world(icon.xform);
	if (icon.material)
		RCache.set_Element(icon.material);
	else if (!r5_bind_ui_icons_shader(*Target, visual))
		return;
	apply_object(nullptr);
	apply_lmaterial();
	ShaderElement* drawn = icon.material ? icon.material : visual->shader->E[0]._get();
	r5_vk_demand_touch_element0(drawn, ssa, r5_vk_demand_flags_for(visual, drawn), EVkDemandPath::Dynamic);
	visual->Render(icon.material ? calcLOD(ssa, visual->vis.sphere.R) : 0.f);
}

void CRender::RenderUI3DDirect()
{
	if (m_ui3d_queue.empty())
		return;
	//	Without a recording frame (minimized/skipped) the scope switch is a no-op, and ui3d_begin's
	//	depth-clear latch would leak into the next unrelated pass.
	if (Target && Target->Valid() && FrameLoopVK.m_frame_valid)
	{
		r5_sort_ui3d_queue(m_ui3d_queue);
		R5Ui3dPass pass(*Target);
		for (const Ui3dIcon& icon : m_ui3d_queue)
			draw_ui3d_icon(icon);
	}
	m_ui3d_queue.clear();
}

bool CRender::GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution)
{
	return r5_ui3d_atlas_info(width, height, resolution);
}

bool CRender::BeginUI3DIconAtlas()
{
	return Target && r5_ui3d_atlas_begin(*Target);
}

//	The atlas is one pass over every cell's queued icons (far to near, strict back-to-front materials
//	last), like R4's single r_dsgraph_render_ui_3d.
void CRender::EndUI3DIconAtlas()
{
	if (!r5_ui3d_atlas_active())
		return;
	if (r5_ui3d_atlas_bind())
	{
		r5_sort_ui3d_queue(m_ui3d_queue);
		R5Ui3dPass pass(*Target, false);
		for (const Ui3dIcon& icon : m_ui3d_queue)
			draw_ui3d_icon(icon);
	}
	m_ui3d_queue.clear();
	r5_ui3d_atlas_finish();
}

//	Only the main scene pass queues: R4's graphs for shadow captures leave the normal mask off.
void CRender::add_RenderableUI(IRenderable* object)
{
	if (PHASE_NORMAL == phase)
		m_renderable_ui.push_back(object);
}

void CRender::render_renderable_ui()
{
	for (IRenderable* object : m_renderable_ui)
		object->renderable_RenderUI();
	m_renderable_ui.clear();
}

void CRender::drop_ui_queues()
{
	m_ui3d_queue.clear();
	m_renderable_ui.clear();
}

void CRender::set_Object(IRenderable* O)
{
	val_pObject = O;
	//	The object's live shader bus mask bits (R4's set_Object); one load while none is live.
	val_busTag = (O && g_r5_bus_live) ? r5_bus_mask_tag(O) : 0;
}

//	CRender::Render draws the scene at the render size and everything else at the output size
//	(r5_upscaler.h). The output size is in force on entry and again on every way out of the function, the
//	early returns included, because the UI, the console and the scissor rescale read Device.dwWidth after
//	it returns.
struct R5FrameSizeGuard
{
	R5FrameSizeGuard() { r5_frame_size_use_output(); }
	~R5FrameSizeGuard() { r5_frame_size_use_output(); }
};

//	State CRender::Render's phases share: the menu-only decision and the three flags a later phase reads
//	back.
struct R5RenderFrame
{
	bool menu_only = false;
	//	Set by the forward block's OnRenderPPUI_main call, read by the tail. The scene block is conditional
	//	and the menu path skips it whole, so the tail has to know whether the UI already went out.
	BOOL ppui_drawn = FALSE;
	//	Set by the pre-HUD snapshot, read by the special-position draw after the HUD.
	BOOL prehud_pos = FALSE;
	//	Set by AO/IL/SSR, read by the post chain's rt_ssfx_prevPos refresh.
	bool ssfx_prevpos_required = false;
};

//	Render: frame setup (view frustum, SVP latch, bus masks) and R4's early-outs; false when Render must return.
bool CRender::render_frame_gate(R5RenderFrame& ctx)
{
	r5_annotate_frame();

	//	The frustum every visibility test reads, built where R4 builds it (r4_R_render.cpp): top of the render entry, ahead
	//	of the scene phase. It must be written before render_scene_static reads ViewBase: a default-constructed CFrustum
	//	carries zero planes, so testSphere_dirty returns TRUE for every sphere, the walk rejects nothing, offers every
	//	visible-list entry to the backend each frame and starves the constant ring.
	//	This is NOT a camera-frame split between scene and light rendering: Device.mView/mProject/mFullTransform are written
	//	once per frame by CCameraManager::ApplyDevice, before device.cpp's "Matrices" block computes mFullTransform, and
	//	nothing writes them again before or during CRender::Render(), so every read in this frame's render, cached or
	//	direct, observes the same bytes. R4's light passes rebind mView/mProject at their own entry (R5's phase_accumulate
	//	too); the rebind is redundant in both renderers. A cookie one-frame lag or campfire shadow wedge is therefore not
	//	this mechanism: see CascadeAnchor (sun/cascade fit) and torch_inertion (Torch.cpp, intentional direction smoothing,
	//	default on; disable to isolate).
	ViewBase.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
	//	Latched HERE, not read fresh at End() time, because Device.mFullTransform above already carries
	//	CCameraManager::ApplyDevice's SVP projection swap when Device.m_SecondViewport.IsSVPFrame() is true.
	//	IsSVPFrame() is stable for the rest of this frame (it depends only on Device.dwFrame and the
	//	weapon-driven isActive/frameDelay state, neither of which this renderer changes), so one latch here
	//	gives CRenderDeviceRenderR5::End() (r5_device_render.cpp) a single source of truth instead of a
	//	second direct Device read.
	m_svp_frame = Device.m_SecondViewport.IsSVPFrame();

	//	Shader bus object masks: this Render's latch of the live bits (R4's top of Render()).
	r5_bus_mask_frame(m_svp_frame);

	//	R4's _menu_pp branch (r4_R_render.cpp): R4 skips its ENTIRE scene pipeline whenever the PPUI overlay is up (pause
	//	menu in-level, or the main menu) and draws only render_menu(); the tail's menu compositor opaquely overwrites
	//	whatever the scene drew, so running the pipeline on a paused frame is pure cost. Implemented as a fall-through gate
	//	on the scene work, not a second early return: the tail (menu compositor, retain cadence, phase census) is reached
	//	unconditionally once the scene block is skipped (ppui_drawn stays FALSE, so the tail's OnRenderPPUI_PP branch runs).
	//	Duplicating that branch here would give OnRenderPPUI_PP a second call site.
	//	Excludes m_svp_frame, latched just above from Device.m_SecondViewport.IsSVPFrame() (IsSVPActive() is NOT cleared
	//	when the pause menu opens, so an SVP frame can coincide with a paused OnRenderPPUI_query()). xrGame/Level.cpp
	//	re-checks IsSVPFrame() after this function returns and calls RenderToTarget(rtSVP) itself, a call path this file
	//	cannot gate, so the only safe contract is "never skip the scene on an SVP-latched frame". That slice (paused AND
	//	SVP-latched) pays the full pipeline cost, which is narrower than R4's unconditional early-out but the only gate
	//	provable without editing shared xrGame/xrEngine code.
	ctx.menu_only = g_pGamePersistent && g_pGamePersistent->OnRenderPPUI_query() && !m_svp_frame;

	//	R4's second early-out (r4_R_render.cpp): `if (!(g_pGameLevel && g_hud) || bMenu) { u_setrt(...); return; }` with
	//	bMenu = CanSkipSceneRendering() = IsActive() && !flGameSaveScreenshot, a strict subset of OnRenderPPUI_query's
	//	condition (&& b_shniaganeed_pp): true whenever the main menu is up WITHOUT needing a post-processed game background
	//	(the title screen, not an in-level ESC pause, which takes the menu_only path). Exclusive with menu_only as in R4's
	//	chain, so nested under `!menu_only`. When it fires R4 draws NOTHING through Render(): CMainMenu::OnRender draws the
	//	menu's 2D dialogs itself via DoRenderDialogs() after Render() returns, gated on the same !OnRenderPPUI_query() the
	//	tail's ppui_drawn block relies on. R5 returns outright: Begin() (r5_device_render.cpp) has already opened and
	//	cleared the swapchain scope, so there is nothing for this function to bind (R4's u_setrt has no VK equivalent).
	//	Ahead of the sun gate/UpdateStaticLightFeed/HOM below, which R4 does not reach in this branch either.
	if (!ctx.menu_only)
	{
		IMainMenu* pMainMenu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : nullptr;
		const bool bMenu = pMainMenu ? pMainMenu->CanSkipSceneRendering() : false;
		//	No scene is drawn, so nothing is remembered: the first frame back must not reproject against a pre-menu capture.
		if (!(g_pGameLevel && g_hud) || bMenu)
		{
			m_history_valid = false;
			return false;
		}

		//	R4's THIRD early-out (r4_R_render.cpp), reached only once both branches above test false, at the
		//	same relative position (right after its own g_pGameLevel/g_hud/bMenu check, ahead of everything
		//	else). See m_bFirstFrameAfterReset in r5.h for the full mechanism.
		if (m_bFirstFrameAfterReset)
		{
			for (CLight_R5* L : v_all_lights)
				for (u8& f : L->m_static_caster_frames)
					f = 0;
			m_bFirstFrameAfterReset = false;
			m_history_valid = false;
			return false;
		}

		//	R4's fourth gate in this chain (r4_R_render.cpp; menu_only/bMenu/m_bFirstFrameAfterReset all
		//	tested false above, as R4's own three early-outs ahead of its call). EvictStalledTextures
		//	(ResourceManager.cpp, shared) is itself gated on ps_r__tex_evict_enabled (default OFF,
		//	xrRender_console.cpp), so this tick costs nothing beyond the modulo test until an operator turns
		//	it on. DEV resolves to r5_resources() on this build (dxRenderDeviceRender.h), the same
		//	CResourceManager r5_loader.cpp reaches through DEV for UnloadAllTexturesOnLevelUnload.
		if ((Device.dwFrame % (u32)ps_r__tex_evict_interval) == 0)
		{
			DEV->EvictStalledTextures();
		}
	}

	return true;
}

//	Render: the frame's sun decision, static-light feed and HOM raster.
void CRender::render_frame_prepare(const R5RenderFrame& ctx)
{
	//	One sun enable decision for the whole frame, read by both the cascade walk (render_scene_smap) and
	//	the composite's sun term (phase_composite). IsSun() carries R4's full three-term bSUN, -r4_dev
	//	included.
	m_bSUN = IsSun() ? TRUE : FALSE;

	//	Grows/shrinks v_static_feed against r2_allow_r1_lights and this frame's camera distance before
	//	Target->phase_accumulate() (below) walks v_all_lights; same relative position as the sun gate above,
	//	the frame's one other "is this light-ish thing on" decision.
	UpdateStaticLightFeed();

	//	Rasterize the occluders for this frame's camera, ahead of the walk that tests against them. R4 calls
	//	it at the same point (r4_R_render.cpp); it is guarded internally and idempotent per frame, so calling
	//	it here rather than off a worker only costs the time it takes. Skipped on menu_only: a menu-only
	//	frame runs no visibility walk to feed.
	if (!ctx.menu_only)
	{
		R5_PHASE(R5P_hom);
		HOM.MT_RENDER();
	}
}

//	Render: switch to the render size, previous-to-current matrix, upscaler step, frame-begin plumbing, bus 'frame'.
void CRender::render_frame_start()
{
	//	R4's switch to the render size, once the early-outs are behind it (r4_R_render.cpp). The scene, the
	//	lights, the forward pass, fog and motion blur are all drawn at it; the resolve switches back.
	r5_frame_size_use_render();
	//	R4's Matrix_Prev_to_Cur (r4_R_render.cpp, non-SVP frames only), ahead of the SSFX AO/SSS/SSS-ext
	//	passes that upload it: this frame's view composed with the inverse of the last main-camera frame's
	//	view. Identity on the first frame after any history reset, where m_prev_view holds nothing valid to
	//	invert.
	if (!m_svp_frame)
	{
		if (m_history_valid)
		{
			Fmatrix inv_prev;
			inv_prev.invert(m_prev_view);
			m_prev_to_curr.mul_43(Device.mView, inv_prev);
		}
		else
			m_prev_to_curr.identity();
	}
	//	The main-frame sequence the upscaler's history and jitter are indexed by steps before the frame's
	//	first draw.
	Target->upscale_step_frame();
	//	Frame-start plumbing before any phase reads the exposure pool: the one-time primes and the repoint
	//	of the tonemap alias at the completed pool entry. The LIT sky draws immediately before the combine,
	//	into the combine's own destination; the velocity-only sky pass below is a separate draw of the same
	//	dome into the motion-vector buffer.
	Target->phase_frame_begin();
	//	Shader bus stage 'frame': before the frame's first draw (R4: top of Render()).
	r5_bus_phase(ShaderBus::stage_frame);
}

//	Render: the velocity-only sky pass into rt_MotionVectors.
void CRender::render_sky_motion_vectors()
{
	//	R4's sky-velocity producer, same position in the frame (CRender::Render, r4_R_render.cpp): skybox_2t's E[1]
	//	(ssfx_sky_mv, the OnlyMV arm of dxEnvironmentRender::RenderSky) writes the dome's screen-space velocity from m_WVP
	//	against m_wvp_prev; without it the sky reprojects as static and smears against geometry in front of it. R4's
	//	consumer is CBlender_ssfx_taa (binds it as s_mv); R5's TAA resolve binds the same target under the same name.
	//
	//	Slot 2 alone with no depth-stencil, R4's bind: ssfx_sky_mv.ps declares its one output as SV_Target2, and
	//	VK_RenderScope::Set never compacts slot indices, so location 2 lands in this attachment and slots 0/1/3 stay legal
	//	holes. Do not "simplify" this to r5_set_single_RT: that binds slot 0 and the velocity write would be discarded.
	//
	//	Mask-form clear plus a forced apply, not a bare draw: the mask clears only the one bound slot (the null rest stay
	//	LOAD), and the apply makes the buffer zero even on a frame this element draws nothing, so a consumer never samples
	//	undefined content (R4's explicit ClearRenderTargetView as a load op).
	//
	//	R4's RCache.Index/Vertex.Flush() pair is deliberately NOT ported: Flush() parks mPosition at mSize, the frame-begin
	//	sentinel _VertexStream::Lock/_IndexStream::Lock test for (vkDStreams.cpp), so the next Lock takes the wrap branch
	//	and overwrites the sky's own vertices and indices in place, silently (the mid-frame-wrap report only fires when
	//	mPosition != mSize). This backend executes the draw at submit, so those bytes must survive the whole frame; R4's
	//	driver keeps the discarded pages alive for queued draws.
	if (o.ssfx_motionvectors && Target->rt_MotionVectors)
	{
		R5_PHASE(R5P_sky_mv);
		RenderScopeVK.ClearColorSlotsNextOpen("sky motion vectors", 1u << 2);
		RCache.set_RT(nullptr, 0);
		RCache.set_RT(nullptr, 1);
		RCache.set_RT(Target->rt_MotionVectors->pRT, 2);
		RCache.set_RT(nullptr, 3);
		RCache.set_ZB(nullptr);
		RCache.set_RT_apply();

		RCache.set_Stencil(FALSE);
		g_pGamePersistent->Environment().RenderSky(true);

		RCache.set_xform_world(Fidentity);
		//	Read by phase_scene_begin (r5_rendertarget.cpp) to drop slot 3 from its clear mask, so this
		//	velocity survives into the G-buffer pass as on R4.
		Target->m_sky_mv_drawn = TRUE;
	}
}

//	Render: scene begin, static/dynamic/particle G-buffer draws, ice water, light occlusion queries and details.
void CRender::render_gbuffer_geometry()
{
	{
		R5_PHASE(R5P_scene_begin);
		Target->phase_scene_begin();
	}
	//	The Winter ice material decides how the walk routes water, so it is resolved before the walk
	//	(latched; a no-op without o.ssfx_ice).
	if (Target)
		Target->ssfx_ice_ensure();
	{
		R5_PHASE(R5P_flat);
		PROF_EVENT("R5::SceneStatic", PROF_CAT(Rendering));
		const R5StatScope calc_scope(Device.Statistic->RenderCALC);
		render_scene_static();
	}
	//	(fluid-gate parity) R4's dx103DFluidVolume::Render() calls BOTH FluidManager.Update() and RenderFluid(), and that
	//	visual is a plain hierarchy child of its sector's root, so Render() only runs when the static-hierarchy walk reaches
	//	it (only reached sectors/nodes, only leaves passing the per-object frustum test). An off-screen volume's sim state
	//	therefore freezes until the walk reaches it again. r5_fluid_visible() (r5_fluid.h) is the R5-native equivalent
	//	(world-space bounding sphere vs ViewBase AND sector_id reachable via TraverseSectors), the identical gate
	//	r5_fluid_draw() applies later this frame, cached per Device.dwFrame so both agree. Gated like R4's FluidManager
	//	Initialize/Update (o.volumetricfog).
	{
		R5_PHASE(R5P_fluid);
		if (RImplementation.o.volumetricfog)
		{
			const xr_vector<R5FluidVolume>& fluid_volumes = r5_fluid_volumes();
			for (u32 fi = 0, fn = u32(fluid_volumes.size()); fi < fn; ++fi)
			{
				if (r5_fluid_visible(fi))
					r5_fluid_update(fluid_volumes[fi], fi);
			}
		}
	}
	{
		R5_PHASE(R5P_dynamic);
		PROF_EVENT("R5::SceneDynamic", PROF_CAT(Rendering));
		const R5StatScope calc_scope(Device.Statistic->RenderCALC);
		render_scene_dynamic();
	}
	//	Particles whose element is a multi-output G-buffer shader (the SET blend mode's deffer_particle
	//	pass) draw here, inside the G-buffer scope, where R4's priority-0 bucket renders them. The
	//	forward-class particles are stashed and drawn in the forward section below.
	{
		R5_PHASE(R5P_part_gb);
		render_scene_particles_gbuffer();
	}

	//	R4's Part-0 ice block (r4_R_render.cpp: `if (o.ssfx_ice) { CopyResource(rt_ssfx_temp <- rt_Color);
	//	CopyResource(rt_ssfx_accum <- rt_Position); r_dsgraph_render_water(); }`), right after the opaque
	//	dynamics and before the 3DSS depth snapshot: the water is drawn with the ice material into the
	//	G-buffer, against copies of the scene colour and position it sits in front of. Only when the
	//	s_ssfx_ice material resolved (ssfx_ice_on); a stock or GAMMA install has no ssfx_ice.ps and never
	//	gets here. R4 copies every frame; the copies only feed the water draw, so a frame without water
	//	skips them.
	if (ssfx_ice_on() && Target && !m_water.empty())
	{
		Target->ssfx_ice_snapshot();
		render_scene_water(true);
	}

	//	Per-light occlusion queries (they gate shadow and accumulation work, see light_occq_visible) are
	//	issued HERE: after every opaque scene draw that writes the depth the hulls test against (static
	//	walk, dynamics, particle G-buffer draws; the order is render_scene_dynamic ->
	//	render_scene_particles_gbuffer -> THIS -> Details -> gbuffer_prehud_snapshot -> HUD -> lods), still
	//	inside the G-buffer scope, strictly BEFORE the 3DSS depth snapshot and the HUD pass (the weapon
	//	never occludes a light) and well before phase_accumulate. SVP/scope frames never issue: the second
	//	camera's narrow FOV would read zero samples for lights outside it and write false verdicts.
	//	-no_occq costs this one branch.
	if (o.light_occq && !m_svp_frame && Target)
		Target->phase_occq();

	//	R4's slot (r4_R_render.cpp: `if (Details) Details->Render();` right after phase_scene_begin of its
	//	second G-buffer part, ahead of the rt_Position -> rt_Accumulator copy, the HUD and the lods), so the
	//	details land in the G-buffer with the depth already written by the terrain under them AND in the
	//	pre-HUD position snapshot taken just below, without any HUD geometry in it. CDetailManager::Render
	//	runs MT_CALC itself as its synchronization point, so there is no separate calculate call to place;
	//	the parallel hook is installed by Load() and drained by the engine's seqParallelRender.
	if (Details)
	{
		R5_PHASE(R5P_details);
		Details->Render();
	}
}

//	Render: 3DSS/special-position snapshot, the HUD weapon and the impostor pass.
void CRender::render_gbuffer_hud_lods(R5RenderFrame& ctx)
{
	//	3DSS (3D Shader Scopes) producer 1 of 2, R4's own depth snapshot: "after main Part-0 scene draws,
	//	before the HUD/secondary scene pass". R5's equivalent boundary is here, after
	//	render_scene_dynamic()/render_scene_particles_gbuffer() and before the HUD block below; see
	//	CRenderTarget::gbuffer_prehud_snapshot() (r5_rendertarget.cpp) for the Vulkan barrier/copy
	//	mechanics and why the scene's G-buffer scope has to close and reopen around it. Gated on
	//	scope_3D_fake_enabled exactly as R4 gates its own copy.
	//	The same scope break also takes the SSS24 pre-HUD Position snapshot (rt_Position -> rt_Accumulator)
	//	when the special-position module is active. prehud_pos pairs the snapshot with the special-position
	//	draw below: the accumulator holds last frame's lighting until a snapshot overwrites it.
	ctx.prehud_pos = FALSE;
	if ((scope_3D_fake_enabled || r5_ssfx_special_pos_active()) && Target)
	{
		R5_PHASE(R5P_prehud_snap);
		ctx.prehud_pos = Target->gbuffer_prehud_snapshot(scope_3D_fake_enabled);
	}

	//	The weapon in the player's hands. It is not in the spatial database (the HUD manager hands its
	//	visuals straight to the graph manager), so nothing above reaches it. R4 does this inside the scene
	//	phase too (r4_R_render.cpp), which puts the weapon in the same G-buffer and gets it lit.
	//
	//	R4 splits capture from render because its dsgraph enqueues; R5's add_Dynamic draws on the spot, so
	//	the one call covers both. set_HUD is handled by CHUDManager either side of the draw.
	//
	//	CHudInitializer is what makes it visible at all: HUD geometry sits centimetres from the camera and
	//	needs the much nearer HUD near plane, so the ctor swaps in mViewHud/mProjectHud and the dtor puts
	//	the world pair back (r__dsgraph_render.cpp does the same).
	if (g_hud)
	{
		R5_PHASE(R5P_hud);
		const R5StatScope hud_scope(Device.Statistic->RenderDUMP_HUD);
		CHudInitializer hud_xform(true);
		rmNear();
		m_in_hud = TRUE;
		g_hud->Render_Last(this);
		m_in_hud = FALSE;
		//	3DSS types 1/2 (see render_scope_hud()): called here, still inside the CHudInitializer bracket
		//	this block opened above, ahead of the rmNormal() below.
		render_scope_hud();
		//	Deferred cam-attached visuals: R4's mapCamAttached drain, still in the G-buffer scope and after the HUD list.
		r5_render_cam_deferred();
		//	Shader bus HUD mask: redrawn into the mask target under the HUD projection and the
		//	near depth range, which render_scope_hud's own rmNormal() may have left.
		rmNear();
		r5_bus_mask_replay_hud();
		rmNormal();
		set_Object();
	}

	//	The impostor pass, R4's slot (r4_R_render.cpp: Details, then the HUD walk, then the impostors).
	//	Deferred output: the LMODELS element writes the same G-buffer the full-detail children write, so
	//	distant trees pick up the whole lighting chain.
	{
		R5_PHASE(R5P_lods);
		render_scene_lods();
	}
}

//	Render: shader-bus world masks, wallmarks, SSS24 data passes, rain and the 'gbuffer' bus stage.
void CRender::render_gbuffer_finish(const R5RenderFrame& ctx)
{
	//	Shader bus object masks, world records: the scene depth is complete here (dynamics, impostors,
	//	details), still in the G-buffer scope. R4 redraws them right after the scene phase
	//	(r4_R_render.cpp). The HUD's own redraw is inside its bracket above.
	r5_bus_mask_replay_world();

	//	Wall marks: R4's slot (r4_R_render.cpp), after the scene phase, before the rain pass.
	//	phase_wallmarks binds rt_Color with the scene depth and sets R4's stencil/cull/colour-write state;
	//	it draws nothing itself. CWallmarksEngine::Render then draws the bullet and blood marks and, last,
	//	the level wallmarks collected in m_wmarks (R5's substitute for r_dsgraph_render_wmarks) through
	//	CRenderTarget::phase_wallmarks_level, under the shifted view and projection, in R4's order:
	//	wallmarks take priority over normal geometry, as R4's comment says.
	if (m_wallmarks_engine)
	{
		R5_PHASE(R5P_wmarks);
		Target->phase_wallmarks();
		m_wallmarks_engine->Render();
	}

	//	SSS24 data passes, R4's slot (r4_R_render.cpp): after wallmarks and before rain.
	//	$user$ssfx_pos_special (packed normal, no-HUD depth, material id) for SSS/AO, then the terrain
	//	height map (one-shot, waits for its textures). Both close the open scope and restore the staged
	//	targets; phase_rain below binds its own. Each is a cheap no-op when its module is gated off.
	{
		R5_PHASE(R5P_ssfx_data);
		if (ctx.prehud_pos)
			r5_ssfx_special_pos_draw();
		r5_ssfx_terrain_update();
	}

	//	R4's DEFER_RAIN slot: the G-buffer is complete, sky and the accumulator have not run. Wet normals
	//	and gloss land before AO and every lighting consumer.
	{
		R5_PHASE(R5P_rain);
		render_rain_smap();
		Target->phase_rain();
	}
	//	A mask target nothing drew into holds last frame's content: clear it before the first pass that can
	//	read it.
	r5_bus_mask_flush();
	//	Shader bus stage 'gbuffer': after the G-buffer and the rain (R4: after DEFER_RAIN).
	r5_bus_phase(ShaderBus::stage_gbuffer);
}

//	Render: SSFX SSS and extended-SSS producers.
void CRender::render_ssfx_sss()
{
	//	R4's SSFX SSS arm (CRenderTarget::phase_ssfx_sss, rendertarget_phase_blur.cpp), at R4's position and
	//	gate: right after rain, well before the light loop, NOT inside phase_combine's AO/IL/SSAO block.
	//	`static bool sss_rendered` mirrors R4's function-local static of the same name and purpose. The
	//	local-light (point/spot) counterpart, phase_ssfx_sss_ext, is wired into the SAME block right after
	//	it: R4's position (r4_R_render.cpp, CRender::Render, immediately following the sun arm inside the
	//	same `if (o.ssfx_sss...)` guard) and its own quality threshold (ps_ssfx_sss_quality.w rather than
	//	.z). `static bool sss_extended_rendered` mirrors R4's second function-local static.
	{
		R5_PHASE(R5P_ssfx_sss);
		static bool sss_rendered = false;
		static bool sss_extended_rendered = false;
		if (RImplementation.o.ssfx_sss && !Device.m_SecondViewport.IsSVPFrame())
		{
			if (ps_ssfx_sss_quality.z > 0.f)
			{
				Target->phase_ssfx_sss();
				sss_rendered = true;
			}
			else if (sss_rendered)
			{
				sss_rendered = false;
				Target->ssfx_sss_clear();
			}

			//	The extended-SSS producer runs only while quality.w > 0; the consumer side (accum's sss_id
			//	upload) is cut off by the SAME condition in r5_ssfxsssext_slot_of, so no stale mask is ever
			//	applied. The else-arm's clear whites the mask out on the frame quality.w drops to 0.
			if (ps_ssfx_sss_quality.w > 0.f)
			{
				Target->phase_ssfx_sss_ext();
				sss_extended_rendered = true;
			}
			else if (sss_extended_rendered)
			{
				sss_extended_rendered = false;
				Target->ssfx_sss_ext_clear();
			}
		}
	}
}

//	Render: sun cascades, the near-cascade minmax and the colour/depth rebind for the lighting phases.
void CRender::render_sun_shadows()
{
	//	Sun shadow maps in R4's slot: after the scene walks, after rain and the SSS producers, immediately ahead of the
	//	lighting work (rain and SSS neither write nor read anything the cascades produce, so this is a submission-order
	//	match). Staying BEHIND the scene walks is load-bearing beyond parity: renderable_Render has GAME-SIDE state
	//	effects. CActor's shadow arm calls m_legs_controller.update(this, true), which UN-HIDES the head bones for shadow
	//	correctness (Actor.cpp), and the first-person body render that follows re-hides them; with the smap walk ahead of
	//	the scene the un-hide would land before the g_legs body draw and the player would see their own head. Only the
	//	composite and the exposure meter sample these maps, and both run later. The xform restore epilogue in
	//	render_scene_smap still matters for every later draw, and the explicit set_RT/set_ZB block below keeps the next
	//	scope from inheriting a cascade's shadow map as its depth buffer.
	{
		PROF_EVENT("R5::SceneSmap", PROF_CAT(Rendering));
		render_scene_smap();
	}

	//	The near cascade (rt_smap[0]) render_scene_smap just produced is already this frame's real depth
	//	here, satisfying the reduction's one producer-side requirement. Built ahead of phase_accumulate's
	//	sun_accum (which selects the minmax shader variant per cascade) and ahead of
	//	phase_composite/phase_volumetric_sun, so every same-frame consumer of m_smap_minmax_generated
	//	observes THIS frame's reduction. phase_smap_minmax_build opens its own RT scope (rt_smap_minmax, via
	//	r5_set_single_RT) and does not restore the previous attachments itself, so the explicit
	//	rt_Color/rt_Depth set_RT/set_ZB block below is what replaces that scope with the real destination
	//	for everything that follows.
	Target->phase_smap_minmax_build();

	//	Everything from here to the composite is forward-blended into the visible buffer, so slot 0 has to
	//	be rt_Color rather than the G-buffer's rt_Position. The other three are dropped: none of these
	//	passes writes position, heat or motion, and leaving them attached only makes the pipeline advertise
	//	outputs no shader fills. Depth is bound explicitly below, so the scene still occludes the dome and
	//	the particles. The one blended list NOT here is the forward pass: it draws after the composite so
	//	the tonemap cannot touch it.
	RCache.set_RT(Target->rt_Color->pRT, 0);
	RCache.set_RT(nullptr, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	//	EXPLICIT, never inherited: the sun cascade walk above leaves CASCADE 2'S SHADOW MAP as the bound
	//	ZB, so without this the sky dome depth-tests against the sun's view of the level (a
	//	treeline-silhouette black sky). Every scope-opening block owns ALL its attachments.
	RCache.set_ZB_Read(Target->rt_Depth->pZRT);
}

//	Render: the early distortion mask for the bloom-less path.
void CRender::render_distort_no_bloom()
{
	//	Particles and rain are drawn in the post-composite forward section below, joining the reticles: R4
	//	draws its whole sorted/forward set AFTER phase_combine (r4_R_render.cpp), so those elements never
	//	pass through the tonemap. Drawing them before it would send an additive quad through t(dst + src)
	//	instead of R4's t(dst) + src: against a bright sky the curve's knee swallows the contribution and
	//	against dark geometry it amplifies it, so every billboard's rectangle lights up exactly where the
	//	background luminance changes ("blocky smoke", washed fire glow). Ordinary (non-SSFX) water also
	//	draws at R4's actual slot, after the SSR/blur/waves block below, never before the composite.

	//	Writes rt_Distort only. R4's own mask-production slot is post-forward, post-bloom (see the late
	//	call site after Target->phase_bloom() below, the normal bloom-enabled path). R5_NO_BLOOM has no
	//	equivalent late point: that composite owns the swapchain directly and samples s_distort itself,
	//	pre-forward (the R5_NO_BLOOM shader arm of composite, r5_rendertarget.cpp), so THIS early call is
	//	R5's accepted degraded-path substitute for that one fallback shape, kept only because nothing later
	//	in a bloom-less frame reads rt_Distort again.
	if (!Target->BloomActive())
	{
		R5_PHASE(R5P_distort);
		render_scene_distort();
	}
}

//	Render: light accumulation, emissives, volumetric blur and the 'lighting' bus stage.
void CRender::render_lighting()
{
	//	Dynamic light accumulation. Reads the G-buffer (rt_Position, rt_Color) and writes every visible point and spot light
	//	into rt_Accumulator, additive. Runs before the composite so scene_lit() consumes it in the same frame.
	//
	//	R4's hud_light_apply/hud_light_restore bracket (lights_render.cpp) around its entire per-light walk: a HUD-mode
	//	light's owner authors position/direction in the HUD projection, while the accumulation constants, volume hull,
	//	scissor sphere, volumetric march, shadow LOD and sector seed read them as world space. phase_accumulate IS R5's whole
	//	walk, so it is the whole bracket. Other R5 reads of a light (the static-light fog gate, the fluid light gather,
	//	phase_ssfx_sss_ext) have an R4 call site outside render_lights too, so they stay HUD-space on both renderers.
	//
	//	OPEN divergence: R4 builds a light's shadow view, projection, frustum and world matrix in light::xform_calc while the
	//	light is CAPTURED, before render_lights applies the HUD transform (and xform_calc's once-per-frame guard makes the
	//	later call in R4's spot accumulate a no-op). So on R4 only the accumulation-time position/direction and the
	//	caster-traverse origin see the transformed values; the smap frustum, cookie projection and caster gather use the
	//	untransformed HUD-space basis. R5 has no capture pass: build_spot_xform reads position/direction live inside this
	//	bracket, so all of them use the transformed basis. R5 is self-consistent, R4 is the authority; the difference is
	//	unmeasured, so the pre-bracket basis must not be snapshotted on this reasoning alone (a paired flashlight capture
	//	decides).
	{
		R5_PHASE(R5P_accum);
		PROF_EVENT("R5::PhaseAccumulate", PROF_CAT(Rendering));
		const R5StatScope lights_scope(Device.Statistic->RenderDUMP_Lights);
		for (CLight_R5* L : v_all_lights)
			L->hud_to_world_apply();
		//	Start the unfrozen local lights' static-caster culls on workers, with positions already in the
		//	walk's own (post-hud_to_world) space; render_smap_static_cached claims them as the accumulate
		//	loop reaches each light. Joined right after, so no task outlives the bracket (the restore below
		//	and any level unload see no worker).
		smap_static_prefetch();
		Target->phase_accumulate();
		smap_static_join();
		for (CLight_R5* L : v_all_lights)
			L->hud_to_world_restore();
	}

	//	Self-illuminated elements add on top of the accumulated lights while phase_accumulate's accumulator scope is still
	//	current; the luminance meter and composite below see the sum. Ahead of the volumetric blur, as in R4. R4 draws them
	//	ahead of its render_lights calls, but R4's sun accumulation has already run by then while R5 folds sun accumulation
	//	INTO phase_accumulate, whose colour clear and no-blend sun element would erase anything drawn before it. So only
	//	the emissive-versus-volumetric-blur order is R4-matched.
	{
		R5_PHASE(R5P_emissive);
		render_scene_emissive();
	}

	//	R4's phase_ssfx_volumetric_blur (`if (o.ssfx_volumetric)`), at R4's position: after the per-light loop and the
	//	emissive block, well before phase_volumetric_spot()'s combine-time slot. It reads rt_vol_spot/rt_ssfx_volumetric and
	//	writes rt_ssfx_accum, sharing no target with the emissive pass, so their order is submission parity, not a data
	//	dependency. Shares R5P_vol_spot with that later call (see r5.h).
	{
		R5_PHASE(R5P_vol_spot);
		if (RImplementation.o.ssfx_volumetric)
			Target->phase_ssfx_volumetric_blur();
	}

	//	Shader bus stage 'lighting': R4 runs it first thing in phase_combine, after the lights and
	//	volumetrics and before phase_ssao / the SSFX AO and IL passes, which read the light accumulator.
	//	R5's accumulate and volumetric blur are done here.
	r5_bus_readback_capture(ShaderBus::readback_light, Target->rt_Accumulator._get());
	r5_bus_phase(ShaderBus::stage_lighting);
}

//	Render: downsample, SSAO and the SSFX AO/IL arms.
void CRender::render_ambient_occlusion(R5RenderFrame& ctx)
{
	//	Ambient occlusion into rt_ssao. The G-buffer is complete and untouched by the accumulator, so AO can
	//	read it here; it must run before the composite, whose scene_lit consumes the result. The meter needs
	//	no ordering against it: it reads the composed image, which already carries the occlusion.
	ctx.ssfx_prevpos_required = false;
	{
		R5_PHASE(R5P_ssao);
		//	The downsampled depth first: the AO body in this same slot and the scene combine later in the
		//	frame both read it, so it has to be written before either. Accounted to this slot, as R4 does.
		Target->phase_downsamp();
		Target->phase_ssao();

		//	R4's SSFX AO/IL arms, beside (not instead of) phase_ssao: R4 runs its vanilla/HDAO SSAO regardless of o.ssfx_ao. R4
		//	wraps BOTH arms in a single `if (!Device.m_SecondViewport.IsSVPFrame())` (no `m_bAdvancedPP` guard); R5 applies the
		//	same predicate to SSR below and to water/rain further down. Without it a scope-camera (SVP) frame writes AO/IL's
		//	persistent history targets and the next main-camera frame blends against scope-frame data. o.ssfx_ao/o.ssfx_il are
		//	FALSE on vanilla/stock 1.5.3 (r5_shader_options.cpp, FS.exist on r3\ssfx_ao.ps / ssfx_il.ps), so this block is a
		//	no-op there, as in R4.
		if (!Device.m_SecondViewport.IsSVPFrame())
		{
			BOOL ao_drawn = FALSE, il_drawn = FALSE;
			if (RImplementation.o.ssfx_ao && ps_ssfx_ao.y > 0.f)
			{
				ao_drawn = Target->phase_ssfx_ao();
				ctx.ssfx_prevpos_required = ao_drawn || ctx.ssfx_prevpos_required;
			}
			//	The IL stage's result is consumed by the combine, which binds rt_ssfx_temp2 as ssfx_il.
			if (RImplementation.o.ssfx_il && ps_ssfx_il.y > 0.f)
			{
				il_drawn = Target->phase_ssfx_il();
				ctx.ssfx_prevpos_required = il_drawn || ctx.ssfx_prevpos_required;
			}
			//	R4 clears rt_ssfx_temp/rt_ssfx_temp2 to {0,0,0,1} on every non-SVP frame BEFORE the AO/IL arms
			//	(r4_rendertarget_phase_combine.cpp), so a disabled arm reads black-opaque in the combine. Here
			//	those two targets are scratch for SSR/SSS/water/TAA later in the frame, so a skipped arm would
			//	hand the combine last frame's leftovers; seed exactly the ones no arm wrote. Both targets are
			//	only read by the SSFX AO/IL combine inputs, which exist only when r3\ssfx_ao.ps / ssfx_il.ps do.
			if (RImplementation.o.ssfx_ao || RImplementation.o.ssfx_il)
				Target->ssfx_aoil_seed_black(!ao_drawn, !il_drawn);
		}
		//	The rt_ssfx_prevPos refresh is past the composite/SSR block below: R4's single end-of-
		//	phase_combine flush, not one per consumer. Refreshing here would feed phase_ssfx_ssr's
		//	"s_prev_pos" read THIS frame's position instead of last frame's.
	}
}

//	Render: sky layer, composite, SSR, water SSR/blur/waves, ordinary water and SSFX rain.
void CRender::render_composite(R5RenderFrame& ctx)
{
	//	The sky and the clouds, once, straight into the combine destination the staging below clears (R4's
	//	order). The combine blends the lit scene over them by source alpha, so a fully fogged pixel
	//	converges onto the actual sky pixel rather than onto a fog colour.
	{
		R5_PHASE(R5P_sky_layer);
		Target->phase_scene_combine_begin();
		g_pGamePersistent->Environment().RenderSky();
		g_pGamePersistent->Environment().RenderClouds();
	}

	{
		R5_PHASE(R5P_composite);
		Target->phase_composite();
	}

	//	R4's SSFX SSR arm (CRenderTarget::phase_ssfx_ssr) at R4's position and gate: the composited-scene copy into
	//	rt_Generic_temp right after combine_1, then `if (o.ssfx_ssr && !IsSVPFrame()) { ssfx_PrevPos_Requiered = true;
	//	phase_ssfx_ssr(); }`. The copy is UNCONDITIONAL in R4: the water-SSR/blur/waves arms and the glass shader all read
	//	"$user$generic_temp" with SSR off, so a refresh gated on SSR would leave them a stale scene. Skipped only under the
	//	G-buffer visualiser, where nothing is composited to copy.
	{
		R5_PHASE(R5P_ssfx_ssr);
		if (!r__vkdebug_gbuffer)
			Target->ssfx_generic_temp_update();
		//	SSR's combine writes rt_scene in place, so skipping it leaves the un-reflected composite;
		//	intermediates (rt_ssfx_temp*) have no other consumer this frame.
		if (RImplementation.o.ssfx_ssr && !Device.m_SecondViewport.IsSVPFrame() && !r__vkdebug_gbuffer)
		{
			ctx.ssfx_prevpos_required = true;
			Target->phase_ssfx_ssr();
		}
	}

	//	The water-SSR half: R4's SSFX water-SSR arm, both halves (phase_ssfx_water_ssr builds the reflection, then
	//	phase_ssfx_water_blur/phase_ssfx_water_waves post-process it), in R4's order (build, "Save Frame", blur, waves),
	//	position (after the SSR block, before the final water render) and gate (`o.ssfx_water && !IsSVPFrame()`). Does not
	//	touch ssfx_prevpos_required: R4's water block never sets ssfx_PrevPos_Requiered.
	{
		R5_PHASE(R5P_ssfx_water);
		if (RImplementation.o.ssfx_water && !Device.m_SecondViewport.IsSVPFrame())
		{
			Target->phase_ssfx_water_ssr();
			//	SSS24 rain ripple simulation, R4's slot: right after the water-SSR save, before the blur. A
			//	no-op without rain or when gated off.
			r5_ssfx_rain_ripples();
			//	R4 skips the waves phase under o.ssfx_ice ("Disable waves phase"): the ice water was already
			//	drawn in Part 0 and the queue is empty.
			if (!ssfx_ice_on())
			{
				Target->phase_ssfx_water_blur();
				Target->phase_ssfx_water_waves();
			}
		}
	}

	//	Water ownership: R4's forward-water slot (r4_rendertarget_phase_combine.cpp: `u_setrt(rt_Generic_0, 0, 0,
	//	HW.pBaseZB); ... r_dsgraph_render_water();`), after the water-SSR/blur/waves block and before
	//	phase_ssfx_rain/RenderLast/the forward section; R4 never draws ordinary water before the composite. R4 rebinds
	//	rt_Generic_0+pBaseZB right before the draw and so must this port: render_scene_water binds nothing itself, so without
	//	the rebind it inherits whatever the blocks above left bound (phase_composite's dual-MRT rt_scene+rt_bloom_src with no
	//	depth, or phase_ssfx_water_waves's 512x512 target). phase_forward_begin() is the rt_scene/swapchain + rt_Depth stage
	//	(the R4 u_setrt equivalent, used again before render_scene_forward).
	{
		R5_PHASE(R5P_water);
		Target->phase_forward_begin(FALSE);
		render_scene_water();
	}

	//	R4's SSFX rain arm (CRenderTarget::phase_ssfx_rain, rendertarget_phase_rain.cpp), at R4's position
	//	and gate (r4_rendertarget_phase_combine.cpp: `if (o.ssfx_rain) { phase_ssfx_rain(); u_setrt(...); }
	//	RenderLast();`): right before the Environment().RenderLast() call below, R4's slot for it. No
	//	intensity/vector gate, as R4. See phase_ssfx_rain (r5_rendertarget_ssfx.cpp) for its relation to
	//	the vanilla wet-surface path (phase_rain): orthogonal, not arbitrated; R4 runs both independently.
	{
		R5_PHASE(R5P_ssfx_rain);
		if (RImplementation.o.ssfx_rain)
			Target->phase_ssfx_rain();
	}
}

//	Render: the post-tonemap forward pass, RenderLast and the in-level post-process UI.
void CRender::render_forward_section(R5RenderFrame& ctx)
{
	//	When the G-buffer visualiser is active, the composite writes raw buffer values rather than the lit
	//	frame. The forward pass draws alpha-blended geometry (water, glass, reticles) on top of the
	//	swapchain, contaminating the debug output, so it is suppressed and each mode shows the buffer and
	//	nothing else.
	if (!r__vkdebug_gbuffer)
	{
		R5_PHASE(R5P_forward);
		//	The forward pass draws AFTER the tonemap, as in R4 (its "Forward rendering" block runs inside phase_combine once the
		//	combine has written the LDR buffer, bound at slot 0 with the scene depth attached). R5's LDR buffer is rt_scene when
		//	the bloom set is alive (the swapchain otherwise); phase_forward_begin binds it with rt_Depth attached. Drawing these
		//	elements into rt_Color before the composite would send them through its tonemap curve, exposure and fog, which R4
		//	never applies to them (reticles would come out paler than DX11's), and would hit the s_position layout VUID (the
		//	G-buffer is already shader-read when this scope opens).
		//
		//	R4 draws RenderLast exactly once per frame, from phase_combine right after binding rt_Generic_0 (no heat target),
		//	before its forward set (the call in render_forward is commented out). This call is that single slot;
		//	phase_forward_begin(FALSE) is the same heat-less binding, and the heat-bound forward set opens after it.
		Target->phase_forward_begin(FALSE);
		g_pGamePersistent->Environment().RenderLast();

		//	R4's "Update rt_Generic_temp (rain and water)" refresh (`if (o.ssfx_glass) CopyResource(rt_Generic_temp,
		//	rt_Generic_0)`), right after RenderLast and before its forward block: the glass shader reads the scene INCLUDING the
		//	water, rain streaks, splashes and lightning drawn above, not the pre-water composite copy. Only meaningful while
		//	rt_scene is the image those draws landed on (BloomActive). Skipped when m_forward is empty: its glass and
		//	transparent-HUD elements are the only readers before the next writer, so a frame without them has no consumer.
		if (RImplementation.o.ssfx_glass && Target->BloomActive() && !m_forward.empty())
			Target->ssfx_generic_temp_update();
		Target->phase_forward_begin(TRUE);

		//	The HUD item / cam-attached 3D UI is drawn inside this call, at its R4 slot before the sorted HUD
		//	glass (see r5_render_hud_ui3d).
		render_scene_forward();

		//	The forward-class particles drew inside render_scene_forward, in R4's priority-1 dynamic slot
		//	ahead of the strict-sorted glass and the HUD. LDR on the swapchain, no tonemap, no exposure, no
		//	composite fog: identical treatment to DX11's. RenderLast (rain, lightning) already ran once above,
		//	R4's only slot for it.

		//	The post-process UI belongs HERE, inside the forward block, not in the tail. R4 fires it from the forward section of
		//	r4_rendertarget_phase_combine.cpp the moment CRender::render_forward returns, with rt_Generic_0 still bound and
		//	combine_2's tonemap/AA ahead of it, so the overlay is GRADED with the scene (on the swapchain after
		//	phase_combine_final it would be ungraded over a graded scene). Safe as a plain move: rt_scene and the swapchain carry
		//	the same VkFormat in SDR (r5_d3dfmt_to_vk maps both to B8G8R8A8_UNORM; under HDR10 they differ, which the pipeline
		//	cache absorbs because it keys on the bound colour format), and the extra depth attachment only costs one more
		//	VK_PipelineKey permutation on first use.
		//	OnRenderPPUI_PP is never called from this in-level path; the tail call site is the only place it runs. ppui_drawn,
		//	NOT an unconditional call: this block is inside `if (b_loaded && Target && Target->Valid())`, so in the main menu
		//	(no level) it never runs, and a call placed only here would leave the menu undrawn. R4 has two call sites for this
		//	reason (phase_combine in level, render_menu() for the menu); the tail call is R5's second. NOT while the pause menu
		//	is up: OnRenderPPUI_query() is true then, and drawing the menu here would composite it over a live scene inside
		//	rt_scene so the world bleeds through; R4's render_menu() draws against a FROZEN buffer, R5 has no equivalent, so
		//	the menu stays on the tail call over the finished frame. The in-game PP-UI still passes through combine_final's
		//	grading.
		if (g_pGamePersistent && !g_pGamePersistent->OnRenderPPUI_query())
		{
			R5_PHASE(R5P_ppui);
			g_pGamePersistent->OnRenderPPUI_main();
			ctx.ppui_drawn = true;
		}
	}
}

//	Render: volumetric sun/spot, bloom, distortion mask, sun shafts, fog scattering and motion blur.
void CRender::render_volumetrics_bloom()
{
	//	The volumetric arm goes first, as in R4's phase_combine (phase_combine_volumetric above phase_sunshafts). Both run in
	//	"combined" mode and the screen-space blend is ONE/INVSRCCOLOR: it reads the destination, so what it reads must
	//	already include the march. The sun march PRODUCES into the volumetric accumulator and the spot combine CONSUMES it,
	//	tonemapping the sum once, so the producer must run first. The accumulator is cleared by the lighting phase.
	{
		R5_PHASE(R5P_volsun);
		Target->phase_volumetric_sun();
	}
	{
		//	R4's phase_combine_volumetric, the OTHER volumetric arm (spot lights rather than the sun
		//	cascade). Shares R5P_vol_spot with the per-light march phase_accumulate already timed (see the
		//	enum value in r5.h), so the census line adds this combine draw's cost onto the same bucket the
		//	marches paid into.
		R5_PHASE(R5P_vol_spot);
		Target->phase_volumetric_spot();
	}

	//	Shader bus stage 'scene': the combined scene before the bloom (R4: after the MSAA resolve, before
	//	phase_bloom). rt_scene is that scene here.
	r5_bus_phase(ShaderBus::stage_scene);
	r5_bus_readback_capture(ShaderBus::readback_scene, Target->rt_scene._get());

	//	R4's tail after its forward block: phase_bloom builds the 256x256 chain off the high image the composite wrote
	//	alongside the LDR scene (forward, particles and rain live in the LDR only), and combine_2 puts scene + bloom on the
	//	swapchain with Anomaly's image corrections (combine_2_naa.ps). Both run outside the visualiser gate: phase_bloom
	//	skips itself in debug, and phase_combine_final carries the debug image (and every real frame) to the swapchain.
	//	Without the bloom set both no-op and the composite owns the swapchain directly.
	{
		R5_PHASE(R5P_bloom);
		Target->phase_bloom();
	}

	//	Distortion slot: R4's own mask-production point, post-forward, post-bloom
	//	(r4_rendertarget_phase_combine.cpp: `phase_bloom();` then the distortion-target clear and
	//	`r_dsgraph_render_distort()`), consumed only later by the final combine's E[3/4] element in
	//	phase_combine_final, below. Gated the opposite way from the early call above: this is the normal
	//	path, where the bloom MRT set is alive and phase_combine_final does the actual displacement read.
	if (Target->BloomActive())
	{
		R5_PHASE(R5P_distort);
		render_scene_distort();
	}

	//	R4's slot for the screen-space sun shafts (its phase_combine calls phase_sunshafts right after the
	//	distortion pass): after the shader bus 'scene' stage and the readback have seen the pre-shaft
	//	radiance, before fog scattering. Neither bloom (reads rt_bloom_src) nor the distortion mask (writes
	//	rt_Distort) touches rt_scene, so only the bus view of the scene differs from running it earlier.
	//	Self-gating: no-ops unless the mode and the weather both ask for shafts.
	{
		R5_PHASE(R5P_shafts);
		Target->phase_sunshafts();
	}

	//	R4's SSFX fog scattering arm (CRenderTarget::phase_ssfx_fog_scattering, rendertarget_phase_blur.cpp),
	//	at R4's position and gate (r4_rendertarget_phase_combine.cpp: `if (o.ssfx_fog &&
	//	ps_ssfx_fog_scattering > 0) { phase_ssfx_fog_scattering(); }`): after bloom, before R4's own regular
	//	blur-pyramid rebuild (this file's phase_pp_chain).
	{
		R5_PHASE(R5P_ssfx_fog);
		if (RImplementation.o.ssfx_fog && ps_ssfx_fog_scattering > 0.f)
			Target->phase_ssfx_fog_scattering();
	}
	//	R4's SSFX motion blur arm (CRenderTarget::phase_ssfx_motion_blur, rendertarget_phase_blur.cpp), at
	//	R4's position and gate (r4_rendertarget_phase_combine.cpp: `if (o.ssfx_motionblur &&
	//	ps_ssfx_motionblur.y > 0) { phase_ssfx_motion_blur(); }`): immediately after fog scattering, before
	//	R4's own blur-pyramid rebuild. R4 has no legacy-vs-SSFX motion-blur arbitration (see
	//	phase_ssfx_motion_blur in r5_rendertarget.cpp), and this port does not invent one.
	{
		R5_PHASE(R5P_ssfx_mblur);
		if (RImplementation.o.ssfx_motionblur && ps_ssfx_motionblur.y > 0.f)
			Target->phase_ssfx_motion_blur();
	}
}

//	Render: the post-combine pipeline - upscale/TAA or the vanilla chain, pp chain and SMAA.
void CRender::render_post_chain(const R5RenderFrame& ctx)
{
	//	Everything from here on works on the resolved frame at the output size: R4's "Reset to Target
	//	Resolution", the head of its SSS path (r4_rendertarget_phase_combine.cpp). The two sizes are equal
	//	while no upscaler is active.
	r5_frame_size_use_output();
	//	Two post-combine pipelines, selected as R4 selects them (r4_rendertarget_phase_combine.cpp: `if
	//	(!o.ssfx_core) { vanilla } else { SSS }`); the shared tail is combine_2.
	//
	//	Reset every frame, unconditionally, before TAA gets a chance to set it: CaptureFrameHistory (end of
	//	this function) reads it to decide whether phase_ssfx_taa already refreshed rt_prev_color itself this
	//	frame (see that copy in r5_rendertarget.cpp).
	m_taa_history_fresh = false;
	if (RImplementation.o.ssfx_core)
	{
		PROF_EVENT("R5::PostChain", PROF_CAT(Rendering));
		//	SSS path. R4 runs TAA first, on the scene as the combine and the fog/motion-blur stages left it,
		//	and everything after it (blur pyramid, bloom, DoF, LUT, gas mask, night/heat vision, fake scope)
		//	works on the TAA output. SMAA never runs here, whatever r2_smaa says. Neither ping-pong flag has
		//	moved yet this frame (phase_pp_chain resets m_pp_chain itself later; nothing sets m_smaa_drew on
		//	this path), so TAA reads and sharpens rt_scene in place and the chain starts from there.
		Target->ssfx_core_chain_reset();
		//	An active upscaler owns the resolve: TAA never runs, and the frame leaves it in rt_sceneAA at the
		//	output size. A second-viewport frame must not reach the temporal upscaler, whose history is the
		//	main camera's, so it is only scaled. The G-buffer visualiser shows buffer values, which a vendor
		//	upscaler would filter and reproject, so it takes the plain scaling blit too.
		if (Target->upscaling())
		{
			R5_PHASE(R5P_upscale);
			if (m_svp_frame || r__vkdebug_gbuffer)
				Target->phase_ssfx_upscale_blit();
			else
				Target->phase_ssfx_upscale();
		}
		else
		{
			R5_PHASE(R5P_ssfx_taa);
			//	An SVP frame resolves nothing: m_history_valid stays true across it, so TAA here would blend
			//	the scope image against the main camera's rt_prev_color and overwrite rt_ssfx_taa and
			//	rt_prev_color with it.
			if (!m_svp_frame && RImplementation.o.ssfx_taa && ps_ssfx_taa.x > 0.f)
				Target->phase_ssfx_taa();
		}

		//	R4's ssfx_PrevPos_Requiered copy (`CopyResource(rt_ssfx_prevPos, rt_Position)`): AFTER TAA, which binds
		//	rt_ssfx_prevPos as s_previous_depth for its disocclusion test (refreshing earlier would feed it THIS frame's depth
		//	as "previous" and zero the depth-delta check). Once per frame, after every consumer (AO, IL, SSR, TAA) has read last
		//	frame's value and before the HUD/scope passes, none of which write rt_Position. Not on an SVP frame: the copy would
		//	replace the main camera's previous position with the scope camera's.
		if (ctx.ssfx_prevpos_required && !m_svp_frame)
		{
			R5_PHASE(R5P_prevpos);
			Target->ssfx_prevpos_update();
		}

		//	R4's order for the rest of the SSS block, counted in the 3DSS census slot: the full-resolution HUD
		//	pass (rt_ssfx_taa + rt_tempzb), the upscaled position/heat the pp chain's night/heat vision and
		//	fake scope sample, the 3DSS gap fix + reticle, and the afterupscaling(true) entries drawn on the
		//	resolved scene.
		{
			R5_PHASE(R5P_3dss_reticle);
			Target->phase_ssfx_hudfull();
			Target->phase_ssfx_upscale_pos();
			if (scope_3D_fake_enabled)
				Target->phase_3DSSReticle();
			Target->phase_ssfx_afterupscaling();
		}
		//	R4 runs several separate post phases in this slot; R5 runs them as one phase_pp_chain() call. SVP
		//	handling lives inside it per stage (only the blur octaves are skipped on a secondary viewport
		//	frame, as in R4), so no IsSVPFrame() check belongs here.
		{
			R5_PHASE(R5P_ppchain);
			Target->phase_pp_chain();
		}
	}
	else
	{
		PROF_EVENT("R5::PostChain", PROF_CAT(Rendering));
		//	Vanilla path, R4's order: 3DSS reticle, the pp chain, then SMAA (r4_rendertarget_phase_combine.cpp:
		//	`if (scope_3D_fake_enabled) phase_3DSSReticle();` ... `if (ps_smaa_quality) phase_smaa();`). No
		//	TAA here: R4 only runs it on the SSS path. See CRenderTarget::phase_3DSSReticle()
		//	(r5_rendertarget.cpp) for the copy/bind/state/drain sequence it ports.
		{
			R5_PHASE(R5P_3dss_reticle);
			if (scope_3D_fake_enabled)
				Target->phase_3DSSReticle();
		}
		{
			R5_PHASE(R5P_ppchain);
			Target->phase_pp_chain();
		}
		//	R4's SMAA slot (r4_rendertarget_phase_combine.cpp: `if (ps_smaa_quality) { phase_smaa();... }`),
		//	which sits AFTER the forward/bloom block and BEFORE combine_2, so the antialiasing runs on the
		//	tonemapped LDR frame and the grading runs on the antialiased one (the DX11 order). Self-gating on
		//	r2_smaa; with it off nothing here executes and combine_final keeps its rt_scene binding, so the
		//	frame is the pre-SMAA frame bit for bit.
		{
			R5_PHASE(R5P_smaa);
			Target->phase_smaa();
		}
		//	Not on an SVP frame: the copy would replace the main camera's previous position with the
		//	scope camera's.
		if (ctx.ssfx_prevpos_required && !m_svp_frame)
		{
			R5_PHASE(R5P_prevpos);
			Target->ssfx_prevpos_update();
		}
	}
}

//	Render: combine_2, HDR10 bloom/flare, lens flares, bus 'post' and the actor post-process.
void CRender::render_combine_final()
{
	{
		R5_PHASE(R5P_combine2);
		Target->phase_combine_final();
		//	HDR10 half-res bloom, then lens flare, R4's slot (r4_rendertarget_phase_combine.cpp): straight
		//	after combine_2, before the lens-flare sprites, the bus 'post' stage and phase_pp, so they work on
		//	the unencoded image and phase_pp's HDR10_ToDisplay_World() encodes the result. On R5 the image is
		//	in rt_pp (pp_begin claims every frame under o.dx11_hdr10), not R4's rt_Color. Counted in the
		//	combine2 census slot. Both no-op when ps_r4_hdr10_{bloom,flare}_on is 0 or the frame was not
		//	claimed.
		if (RImplementation.o.dx11_hdr10)
		{
			r5_hdr10_phase_bloom(*Target);
			r5_hdr10_phase_lens_flare(*Target);
		}
	}

	//	The lens flares and the sun's gradient glare, R4's slot (r4_rendertarget_phase_combine.cpp): after
	//	combine_2, so they draw onto the graded frame and never feed the bloom source. The small sun QUAD
	//	is not this call (it draws in the sky phase, dxEnvironmentRender.cpp, shared); this is the
	//	Render(FALSE, TRUE, TRUE) arm: the flare set and the wide gradient that make the sun read as a
	//	blazing disc on DX11. Same gate as R4; suppressed under the visualiser so instruments stay pure.
	if (ps_r2_anomaly_flags.test(R2_AN_FLAG_FLARES) && ps_r2_heatvision == 0 && !r__vkdebug_gbuffer)
	{
		R5_PHASE(R5P_flares);
		g_pGamePersistent->Environment().RenderFlares();
	}

	//	Shader bus stage 'post', R4's slot: after combine_2 and the lens flares, immediately before
	//	phase_pp. The image is rt_pp; the final combine wrote it there because pp_begin() asks
	//	r5_bus_post_needs_image() (see r5_bus_passes.h).
	r5_bus_phase(ShaderBus::stage_post);

	//	The actor/camera post-process, R4's slot (r4_rendertarget_phase_combine.cpp): after combine_2 AND
	//	after the lens flares, so the flares are inside the effect (on the PP_Complex path they drew into
	//	the same offscreen LDR image combine_2 wrote, which is what phase_pp reads). Before the HUD 3D-UI,
	//	which R4 also draws after phase_combine returns.
	//
	//	Self-gating: no-op unless CRenderTarget::pp_begin claimed the frame back in phase_combine_final,
	//	which it only does when an effector is live. With none, combine_2 owns the swapchain and this costs
	//	one branch.
	{
		R5_PHASE(R5P_pp);
		Target->phase_pp();
	}

	//	The HUD item / cam-attached 3D UI is drawn not here but in the forward block above (R5P_ui3d), R4's
	//	slot before phase_pp, so the post chain grades and, under HDR10, PQ-encodes it with the scene.
}

//	Render: details cleanup, the menu path's post-process UI, history capture and the UI-handoff check.
void CRender::render_frame_end(const R5RenderFrame& ctx)
{
	//	r4_R_render.cpp, after the composite. Drops the fade distance and, when grass shadows kept the
	//	visible lists alive across the frame, frees them. Must run after the last pass that reads
	//	m_visibles.
	if (Details)
		Details->details_clear();

	//	The main menu draws through the post-process UI path, not through CMainMenu::OnRender: OnRenderPPUI_query() is true
	//	while the menu is up, which makes OnRender skip DoRenderDialogs and leaves the menu to OnRenderPPUI_main. The
	//	in-level call is in the forward block above (graded with the scene). This call is the menu path and is not redundant
	//	with it: that block sits under `if (b_loaded && Target && Target->Valid())`, FALSE in the main menu, so without
	//	this call the menu would not render (black screen with only the cursor and the stats overlay, drawn by device.cpp
	//	after seqRender). ppui_drawn keeps exactly one of the two firing per frame. Nothing is lost by being ungraded: the
	//	composite never ran.
	//	OnRenderPPUI_PP (the distortion mask pass) is called here. rt_Distort is the wrong channel for it (it carries
	//	heat-shimmer UV offsets for phase_combine_final, and a menu mask would push garbage through the displacement read).
	//	Instead: rt_menu_color ("$user$menu_color") and rt_menu_mask ("$user$menu_mask"), own targets, R4's clear value
	//	(127/127/0/127) on the mask alone, and the corpus `distort` shader composited to the swapchain (R4's render_menu():
	//	colour, mask, composite).
	//	Gated on OnRenderPPUI_query(), R4's _menu_pp condition. When it is false, CMainMenu::OnRenderPPUI_main's own query()
	//	guard draws nothing, because the menu already drew through CMainMenu::OnRender -> DoRenderDialogs earlier this
	//	frame, and compositing rt_menu_color here would overwrite the swapchain with an empty target; the plain call in the
	//	else branch handles that case. Layered degrade: a missing TARGET (menu_color_begin() returns FALSE) costs the whole
	//	compositor and falls back to the direct OnRenderPPUI_main(); a missing SHADER (distort.ps absent or failing to
	//	compile) is menu_distort_composite()'s problem and degrades to a raw copy of rt_menu_color, never to FALSE.
	if (!ctx.ppui_drawn && g_pGamePersistent)
	{
		R5_PHASE(R5P_ppui);
		if (g_pGamePersistent->OnRenderPPUI_query() && Target && Target->menu_color_begin())
		{
			g_pGamePersistent->OnRenderPPUI_main();
			Target->menu_mask_begin();
			g_pGamePersistent->OnRenderPPUI_PP();
			Target->menu_distort_composite();
		}
		else
			g_pGamePersistent->OnRenderPPUI_main();
	}

	//	See m_prev_view (r5.h) for the gating rationale. This runs only when THIS frame drew a real scene from the main
	//	camera (the scene block's three-part gate plus !m_svp_frame, matching R4's !IsSVPFrame() guard on both its capture
	//	sites). It makes m_prev_view/m_prev_project/m_prev_full live, per-frame, correctly-gated values a screen-space
	//	consumer can read; it does NOT by itself resolve the static/camera motion-vector arm (R4's G-buffer PS writes no
	//	per-pixel static velocity into rt_ssfx_motion_vectors; see rt_MotionVectors in r5_rendertarget.h).
	//	The ELSE matters as much as the IF: a menu_only frame or a not-yet-loaded/invalid Target frame is a gap a consumer
	//	must not bridge with a multi-frame-stale reference (TAA-style velocity clamping assumes ~one frame of motion, and a
	//	paused menu's seconds-old reference would explode the computed motion). Invalidating forces the first real frame
	//	after the gap to treat itself as frame one.
	//	An SVP frame is not such a gap: it draws the scope camera, captures nothing and touches no history target the main
	//	camera reads, so clearing the flag there would drop TAA/mblur on every main frame that follows a scope frame.
	if (!ctx.menu_only && b_loaded && Target && Target->Valid())
	{
		if (!m_svp_frame)
			CaptureFrameHistory();
	}
	else
		m_history_valid = false;

	//	The in-game console, the stats block and the dialog path draw after this returns, inheriting whatever scope is left
	//	open here (device.cpp runs them between seqRender and End()). If it is not an open scope on the swapchain image,
	//	their draws are recorded against nothing and the only symptom is missing UI, with no validation message. The menu
	//	is unaffected (OnRenderPPUI_main above runs inside the scope). Wall-clock throttled like the other * VK instruments.
	static u32 s_ui_last = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_ui_last, 10000))
	{
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK UI handoff: scope %s, color[0] %s swapchain format",
		    RenderScopeVK.IsOpen() ? "open" : "CLOSED",
		    RenderScopeVK.ColorFormat(0) == HWVK.swapchain_format ? "==" : "!=");
	}
}

//	Render: the once-a-second -vkdebug phase census (GPU time per phase, smap and light-material counters).
void CRender::render_phase_census()
{
	//	Once-a-second window report (-vkdebug): GPU time per phase plus the smap and light-material
	//	counters. Accumulated every frame, printed on a wall clock, never a frame count.
	{
		static u32 s_census_frames = 0;
		static u32 s_census_last = 0;
		static u32 s_smap_resizes = 0;
		//	Camera-basis motion for the window, using the same vectors and epsilon as CLight_R5::hud_to_world_apply's basis-move
		//	gate (r5.h), so the HUD reset-versus-apply ratio on the 'VK smap:' line can be read against whether the camera was
		//	moving. s_cam_sampled, not s_census_frames, is the denominator: the first sampled frame has no previous basis, and
		//	the sample only runs under RenderDebug::Enabled(). Never derive a rate from s_census_frames here.
		static Fvector s_cam_prev_pos = {0, 0, 0};
		static Fvector s_cam_prev_dir = {0, 0, 0};
		static Fvector s_cam_prev_right = {0, 0, 0};
		static bool s_cam_have_prev = false;
		static u32 s_cam_moved = 0;
		static u32 s_cam_sampled = 0;

		//	RenderDebug::Enabled() is read at the site, never cached.
		if (RenderDebug::Enabled())
		{
			++s_census_frames;
			if (s_cam_have_prev)
			{
				++s_cam_sampled;
				if (!s_cam_prev_pos.similar(Device.vCameraPosition, EPS) ||
				    !s_cam_prev_dir.similar(Device.vCameraDirection, EPS) ||
				    !s_cam_prev_right.similar(Device.vCameraRight, EPS))
					++s_cam_moved;
			}
			s_cam_prev_pos.set(Device.vCameraPosition);
			s_cam_prev_dir.set(Device.vCameraDirection);
			s_cam_prev_right.set(Device.vCameraRight);
			s_cam_have_prev = true;
		}
		//	g_r5_smap_resizes is incremented live by ensure_point_smap_size
		//	(r5_rendertarget_accum.cpp); folded into the window sum and reset here so it never double-counts
		//	across two reports.
		s_smap_resizes += g_r5_smap_resizes;
		g_r5_smap_resizes = 0;

		if (RenderDebug::Enabled() && s_census_frames && RenderDebug::Throttled(s_census_last, 1000))
		{
			//	Names in eR5Phase order, so the line reads as a frame. Unsized on purpose: a slot added to
			//	eR5Phase without a name here would otherwise leave a null in the array and print through a
			//	null %s. The static_assert turns that into a build error.
			static const char* const s_name[] =
			{
				"hom", "skyL", "skyMv", "sceneBg", "flat", "fluid", "dyn",
				"partG", "hud", "lods", "details", "prehudSnap", "wmark", "ssfxData", "smap", "rain",
				"ssfxSSS",
				//	smapS/smapP sit right after accum because they are nested in it: the per-light depth
				//	passes run inside phase_accumulate, and reading them adjacently makes the set
				//	interpretable.
				"skyD", "water", "distort", "accum", "smapS", "smapP", "vspot", "emis", "ssao",
				"ssfxAO", "ssfxAOb", "ssfxIL", "comp",
				"ssfxSSR", "ssfxWat", "ssfxRain",
				"fwd", "volsun", "shafts", "lum", "bloom", "ssfxFog", "ssfxMblur", "3dss", "ppchain", "smaa", "ssfxTaa", "upscale", "prevPos", "comb2",
				"flares", "pp", "ui3d", "ppui"
			};
			static_assert(sizeof(s_name) / sizeof(s_name[0]) == R5P_COUNT,
			              "eR5Phase and the census name list are out of step");

			//	GPU time per phase, from timestamp queries. Its frames are the ones whose stamps came back in
			//	this window, so the line carries its own frame count.
			VK_GpuPhaseTimer::Totals gpu;
			GpuPhaseTimerVK.TakeTotals(gpu);
			if (gpu.frames)
			{
				static_assert(R5P_COUNT <= VK_GpuPhaseTimer::kMaxPhases, "the GPU timer holds too few phases");
				const double gk = 1e-6 / double(gpu.frames);
				string4096 gline;
				gline[0] = 0;
				float gtotal = 0.f, gother = 0.f;
				for (u32 i = 0; i < R5P_COUNT; ++i)
				{
					const float ms = float(double(gpu.phase_ns[i]) * gk);
					gtotal += ms;
					if (ms < 0.05f)
					{
						gother += ms;
						continue;
					}
					string64 entry;
					xr_sprintf(entry, "%s %.2f ", s_name[i], ms);
					xr_strcat(gline, entry);
				}
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK gpu: %sother %.2f | TOTAL %.2f of frame %.2f (unattr %.2f) | parts %.2f gap %.3f ms | %u frames, %u dropped",
				    gline, gother, gtotal, float(double(gpu.frame_ns) * gk),
				    float(double(gpu.unattributed_ns) * gk), 1.0 + double(gpu.parts) / double(gpu.frames),
				    float(double(gpu.part_gap_ns) * gk), gpu.frames, gpu.dropped);
			}
			{
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK lmat elide: lmat applied %u elided %u (%u frames, %u runs/frame, %.1f%% elided)",
				    m_lmat_applied, m_lmat_elided, s_census_frames,
				    u32((m_lmat_applied + m_lmat_elided) / s_census_frames),
				    (m_lmat_applied + m_lmat_elided)
				        ? 100.f * float(m_lmat_elided) / float(m_lmat_applied + m_lmat_elided)
				        : 0.f);
				m_lmat_applied = 0;
				m_lmat_elided = 0;
			}
			//	Must read 0 once every bucket size a scene uses has been touched once (warm-up); see ensure_point_smap_size
			//	(r5_rendertarget_accum.cpp) for what counts as a resize (a GPU allocation, never a bucket-to-bucket repoint). Two
			//	counter groups follow with different denominators: the basis-gate group counts HUD-light apply brackets, the camera
			//	lane counts frames with a previous basis. Never divide one group's numerator by the other's denominator.
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK smap: %u resizes this frame (%.3f avg/frame over %u frames) | buckets 768/1024/1280/1536 | "
			    "hud basis gate per HUD-light apply/frame - applies %.2f resets %.2f | "
			    "camera basis moved %u of %u sampled frames (second denominator, EPS gate, same test as hud basis)",
			    s_smap_resizes, float(s_smap_resizes) / float(s_census_frames), s_census_frames,
			    float(g_r5_hud_basis_applies) / float(s_census_frames),
			    float(g_r5_hud_basis_resets) / float(s_census_frames),
			    s_cam_moved, s_cam_sampled);
			g_r5_hud_basis_applies = 0;
			g_r5_hud_basis_resets = 0;
			//	Event counts, never slot counts: position/rotation/cone/range/point_shadow each zero all 6
			//	m_static_caster_frames slots per event; spot_activate zeroes exactly 1 (slot 0 only). See the
			//	extern declaration in r5.h for the reset site each counts.
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK caster reset causes (events, x6 slots unless noted): "
			    "position %u rotation %u cone %u range %u | spot_activate %u (x1 slot) | point_shadow_reenable %u",
			    g_r5_br_reset_position, g_r5_br_reset_rotation, g_r5_br_reset_cone, g_r5_br_reset_range,
			    g_r5_br_reset_spot_activate, g_r5_br_reset_point_shadow);
			g_r5_br_reset_position = 0;
			g_r5_br_reset_rotation = 0;
			g_r5_br_reset_cone = 0;
			g_r5_br_reset_range = 0;
			g_r5_br_reset_spot_activate = 0;
			g_r5_br_reset_point_shadow = 0;
			//	Window counters only: s_cam_have_prev and the stashed basis deliberately survive, so the first
			//	frame of the next window still has a predecessor to diff against.
			s_cam_moved = 0;
			s_cam_sampled = 0;
			s_census_frames = 0;
			s_smap_resizes = 0;
		}
	}
}

void CRender::Render()
{
	const R5FrameSizeGuard frame_size_guard;

	R5RenderFrame ctx;
	if (!render_frame_gate(ctx))
		return;

	render_frame_prepare(ctx);

	if (!ctx.menu_only && b_loaded && Target && Target->Valid())
	{
		phase = PHASE_NORMAL;
		//	Whole scene block. The traversal, light and HUD timers below are slices of it: this renderer draws
		//	as it walks, so the walk timer cannot be separated from the draw time it contains.

		const R5StatScope dump_scope(Device.Statistic->RenderDUMP);
		render_frame_start();
		render_sky_motion_vectors();
		render_gbuffer_geometry();
		render_gbuffer_hud_lods(ctx);
		render_gbuffer_finish(ctx);
		r5_submit_part(1, "gbuffer");
		render_ssfx_sss();
		render_sun_shadows();
		r5_submit_part(2, "sunshadows");
		render_distort_no_bloom();
		render_lighting();
		render_ambient_occlusion(ctx);
		render_composite(ctx);
		render_forward_section(ctx);
		render_volumetrics_bloom();
		render_post_chain(ctx);
		render_combine_final();
	}

	render_frame_end(ctx);
	render_phase_census();
}
