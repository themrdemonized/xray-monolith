#include "stdafx.h"
#include "../../xrEngine/xr_object.h"
#include "FBasicVisual.h"
#include "SkeletonCustom.h"
#if RENDER == R_R4
#include "../../xrEngine/Fmesh.h"
#include "../xrRenderPC_R4/r4_light_shadows.h"
#endif

extern int ps_r2_shadow_omnipart_vischeck;

static constexpr u32 StaticCacheWarmupFrames = 32;

namespace
{
void swap_static_graph(CDSGraphManager& first, CDSGraphManager& second)
{
	std::swap(first.RGraph.mapStaticPasses, second.RGraph.mapStaticPasses);
	std::swap(first.RGraph.mapStaticSorted, second.RGraph.mapStaticSorted);
}

class ScopedStaticGraphTransfer
{
public:
	ScopedStaticGraphTransfer(CDSGraphManager& cache, CDSGraphManager& context, bool enabled)
		: m_cache(cache), m_context(context), m_enabled(enabled)
	{
		if (m_enabled)
			swap_static_graph(m_cache, m_context);
	}

	~ScopedStaticGraphTransfer()
	{
		if (m_enabled)
			swap_static_graph(m_cache, m_context);
	}

	ScopedStaticGraphTransfer(const ScopedStaticGraphTransfer&) = delete;
	ScopedStaticGraphTransfer& operator=(const ScopedStaticGraphTransfer&) = delete;

private:
	CDSGraphManager& m_cache;
	CDSGraphManager& m_context;
	bool m_enabled;
};

struct ShadowLightBatchEntry
{
	light* source;
	CDSGraphManagerPool::GraphContextID context_id;
	bool decorative;
	bool static_recorded = false;
};
}

bool check_grass_shadow(light* L, CFrustum VB)
{
	// A zero cascade count also disables local-light grass shadows.
	if (ps_ssfx_grass_shadows.x < 1)
		return false;
	if (!psDeviceFlags2.test(rsGrassShadow) ||
		!ps_r2_ls_flags.test(R2FLAG_LIGHTS_DETAILS))
		return false;

	// Inside the range?
	if (L->vis.distance > ps_ssfx_grass_shadows.z)
		return false;

	// Is in view? L->vis.visible?
	u32 mask = 0xff;
	if (!VB.testSphere(L->position, L->range * 0.6f, mask))
		return false;

	return true;
}

void CRender::render_lights(CBackend& cmd_list, light_Package& LP)
{
	stats.ls_shadowed_in += (u32)LP.v_shadowed.size();
	stats.ls_unshadowed_point_in += (u32)LP.v_point.size();
	stats.ls_unshadowed_spot_in += (u32)LP.v_spot.size();
	stats.ls_shadowed_peak_in = _max(stats.ls_shadowed_peak_in, (u32)LP.v_shadowed.size());
	//////////////////////////////////////////////////////////////////////////

	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(SHADOWED_LIGHTS);
#endif
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(PHASE_VIS_UPDATE);
#endif
			xr_vector<light*>& source = LP.v_shadowed;
			source.erase(std::remove_if(source.begin(), source.end(), [](light* L)
			{
				if(L->m_parent)
				{
					if (ps_r2_shadow_omnipart_vischeck)
					{
						L->vis_update();
					}
					else if(L->m_parent->omnipart[0] == L)
					{
						L->m_parent->vis_update();
						for (int f = 0; f < 6; f++)
						{
							L->m_parent->omnipart[f]->vis.pending = L->m_parent->vis.pending;
							L->m_parent->omnipart[f]->vis.visible = L->m_parent->vis.visible;
						}
					}
				}
				else
					L->vis_update();
				if (!L->vis.visible)
				{
					RImplementation.stats.ls_shadowed_invisible_skipped++;
					return true;
				}

				L->optimize_smap_size();

				return false;
			}), source.end());
			stats.ls_shadowed_after_vis += (u32)source.size();
			stats.ls_shadowed_peak_after_vis = _max(stats.ls_shadowed_peak_after_vis, (u32)source.size());
		}

		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(PHASE_CALC_POOLS);
#endif
			xr_vector<light*>& source = LP.v_shadowed;
			static xr_vector<light*> refactored;
			refactored.clear();
			u32 total = (u32)source.size();

			for (u16 smap_ID = 0; refactored.size() != total; smap_ID++)
			{
				LP_smap_pool.initialize(o.smapsize);
				std::sort(source.begin(), source.end(), [](light* _1, light* _2) {return _1->X.S.size > _2->X.S.size; });
				source.erase(std::remove_if(source.begin(), source.end(), [smap_ID](light* L)
				{
					SMAP_Rect R;
					if (RImplementation.LP_smap_pool.push(R, L->X.S.size))
					{
						L->X.S.posX = R.min.x;
						L->X.S.posY = R.min.y;
						L->vis.smap_ID = smap_ID;
						refactored.push_back(L);
						return true;
					}
					return false;
				}), source.end());
			}

			std::reverse(refactored.begin(), refactored.end());
			LP.v_shadowed = refactored;
		}

#ifdef USE_DX11
		if (!LP.v_shadowed.empty())
			Target->rt_smap_depth->set_slice_read(0);
#endif

		//////////////////////////////////////////////////////////////////////////
		// sort lights by importance???
		// while (has_any_lights_that_cast_shadows) {
		//		if (has_point_shadowed)		->	generate point shadowmap
		//		if (has_spot_shadowed)		->	generate spot shadowmap
		//		switch-to-accumulator
		//		if (has_point_unshadowed)	-> 	accum point unshadowed
		//		if (has_spot_unshadowed)	-> 	accum spot unshadowed
		//		if (was_point_shadowed)		->	accum point shadowed
		//		if (was_spot_shadowed)		->	accum spot shadowed
		//	}
		//	if (left_some_lights_that_doesn't cast shadows)
		//		accumulate them
		static xr_vector<light*> L_spot_s;
		static constexpr u32 MaxLightBatchSize = CDSGraphManagerPool::WorkerContextCount;
		ShadowLightBatchEntry lights_queue[MaxLightBatchSize]{};
		u32 lights_count = 0;
		static xr_task_group light_calculate_tasks[MaxLightBatchSize];
		const bool parallel_calculation = o.mt_calculate && ps_r2_mt_calculate_lights;

		const auto calculate_light = [this](ShadowLightBatchEntry& entry)
		{
			light* L = entry.source;
			CDSGraphManager& dsgraph = DSGraphPool.get_context(entry.context_id);

			for (CObject* object : L->decor_object)
			{
				if (object && !object->getDestroy())
				{
					object->renderable_Render_safed(&dsgraph);
					entry.decorative = true;
				}
			}

			if (entry.decorative)
				return;

			dsgraph.traverse((CSector*)L->SpatialComponent->spatial.sector,
				L->X.S.frustum, L->position, L->X.S.combine);

			if (!entry.static_recorded && L->m_moving_frames < StaticCacheWarmupFrames)
			{
				L->GMLight.RGraph.clear_static<false>();
				dsgraph.r_dsgraph_capture_static();
				swap_static_graph(L->GMLight, dsgraph);
				L->m_moving_frames++;
			}

			dsgraph.r_dsgraph_capture_dynamic(L->ignore_object);
		};

		const auto flush_lights =
			[this, &lights_queue, &lights_count, parallel_calculation, &calculate_light]()
		{
			if (!lights_count)
				return;

			if (parallel_calculation && lights_count > 1)
			{
				for (u32 batch_index = 0; batch_index < lights_count; ++batch_index)
				{
					ShadowLightBatchEntry* entry = &lights_queue[batch_index];
					light_calculate_tasks[batch_index].run(
						[calculate_light, entry]() { calculate_light(*entry); });
				}
			}
			else
			{
				for (u32 batch_index = 0; batch_index < lights_count; ++batch_index)
					calculate_light(lights_queue[batch_index]);
			}

			for (u32 batch_index = 0; batch_index < lights_count; ++batch_index)
			{
				if (parallel_calculation && lights_count > 1)
					light_calculate_tasks[batch_index].wait();

				ShadowLightBatchEntry& entry = lights_queue[batch_index];
				light* L = entry.source;
				CDSGraphManager& dsgraph = DSGraphPool.get_context(entry.context_id);
				CBackend& shadow_commands = dsgraph.render_backend();

				{
#if defined(USE_DX10) || defined(USE_DX11)
					PIX_EVENT_CTX(shadow_commands, RENDER_SHADOWS);
#endif
					// A worker owns the cached queues until the atlas is joined.
					ScopedStaticGraphTransfer static_graph(L->GMLight, dsgraph, !entry.decorative && !entry.static_recorded);

					const bool bDeferred_Shadows = entry.static_recorded ||
						dsgraph.RGraph.mapStaticPasses[0][0].size() ||
						dsgraph.RGraph.mapDynamicPasses[0][0].size();
					const bool bForward_Shadows =
						dsgraph.RGraph.mapStaticPasses[1][0].size() ||
						dsgraph.RGraph.mapDynamicPasses[1][0].size() ||
						dsgraph.RGraph.mapStaticSorted.Sorted.size() ||
						dsgraph.RGraph.mapDynamicSorted.Sorted.size();

					const bool bGrassShadows = Details && Details->dtSlots && check_grass_shadow(L, ViewBase) &&
						L->flags.bShadow && !entry.decorative;
#if RENDER == R_R2
					if (bDeferred_Shadows || bForward_Shadows || bGrassShadows)
#else
					if (bDeferred_Shadows || bForward_Shadows)
#endif
					{
						stats.s_merged++;
						L_spot_s.push_back(L);
						if (!entry.static_recorded || !dsgraph.RGraph.mapDynamicPasses[0][0].empty() ||
							bGrassShadows || bForward_Shadows)
						{
							Target->phase_smap_spot(shadow_commands, L);
							shadow_commands.set_xform_world(Fidentity);
							shadow_commands.set_xform_view(L->X.S.view);
							shadow_commands.set_xform_project(L->X.S.project);
							if (!entry.static_recorded)
								dsgraph.r_dsgraph_render_static(0, false);
							dsgraph.r_dsgraph_render_dynamic(0, true);

							if (bGrassShadows)
								Details->Render(shadow_commands, dsgraph.get_phase(), -1.f, L, &dsgraph);
						}

						L->X.S.transluent = bForward_Shadows;
						if (bForward_Shadows)
						{
							Target->phase_smap_spot_tsh(shadow_commands, L);
							dsgraph.r_dsgraph_render_static(1, false);
							dsgraph.r_dsgraph_render_dynamic(1, true);
							dsgraph.r_dsgraph_render_sorted();
						}
					}
					else if (L->flags.bVolumetric && ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS))
					{
						L_spot_s.push_back(L);
					}
					else
					{
						stats.s_finalclip++;
					}
				}

#if RENDER == R_R4
				// Preserve the backend and its recording across lights in this atlas.
				dsgraph.clear_scene();
#else
				DSGraphPool.release_context(entry.context_id);
#endif
			}

			lights_count = 0;
		};

#if RENDER == R_R4
		LocalShadowAtlas atlas(*this);
#endif
		while (!LP.v_shadowed.empty())
		{
			// if (has_spot_shadowed)
			stats.s_used++;
			{
#if defined(USE_DX10) || defined(USE_DX11)
				PIX_EVENT(GENERATE_SHMAPS);
#endif
				// generate spot shadowmap
				Target->phase_smap_spot_clear(cmd_list);
				xr_vector<light*>& source = LP.v_shadowed;
				const u16 sid = source.back()->vis.smap_ID;
#if RENDER == R_R4
				atlas.begin(source, parallel_calculation, StaticCacheWarmupFrames);
				const u32 batch_size = atlas.batch_size();
#else
				const u32 batch_size = parallel_calculation ? MaxLightBatchSize : 1;
#endif
				while (!source.empty() && source.back()->vis.smap_ID == sid)
				{
					light* L = source.back();

					const u32 batch_index = lights_count;
					VERIFY(batch_index < MaxLightBatchSize);
#if RENDER == R_R4
					const auto context_id = atlas.capture_context(batch_index);
					const bool static_recorded = atlas.take_static(L);
#else
					const bool static_recorded = false;
					const CDSGraphManagerPool::GraphContextID context_id = DSGraphPool.allocate_context(
						u32(0), u32(STYPE_RENDERABLE + STYPE_RENDERABLESHADOW),
						{ true, false, false, false, true, false, false }, PHASE_SMAP);
					if (context_id == CDSGraphManagerPool::ContextInvalid)
					{
						VERIFY(lights_count != 0);
						flush_lights();
						continue;
					}
#endif
					source.pop_back();
					++lights_count;
					lights_queue[batch_index] = { L, context_id, false, static_recorded };

					if (lights_count == batch_size)
						flush_lights();
				}

				flush_lights();
#if RENDER == R_R4
				atlas.finish();
#endif
			}
#if RENDER == R_R4
			if (o.mt_render)
				cmd_list.Invalidate();
			cmd_list.set_xform_world(Fidentity);
			cmd_list.set_xform_view(Device.mView);
			cmd_list.set_xform_project(Device.mProject);
			rmNormal(cmd_list);
#else
			cmd_list.Invalidate();
#endif
			//		if (was_spot_shadowed)		->	accum spot shadowed
			if (!L_spot_s.empty())
			{
				PROF_EVENT("ACCUM_SPOT", PROF_CAT(Rendering));
#if defined(USE_DX10) || defined(USE_DX11)
				PIX_EVENT(SPOT_LIGHTS_ACCUM_SH);
#endif
				stats.ls_shadowed_rendered += (u32)L_spot_s.size();
				for (light* L : L_spot_s)
				{
					Target->accum_spot(cmd_list, L);
					render_indirect(cmd_list, L);
					if (L->flags.bVolumetric && RImplementation.o.advancedpp && ps_r2_ls_flags.is(R2FLAG_VOLUMETRIC_LIGHTS))
					{
#if defined(USE_DX10) || defined(USE_DX11)
						PIX_EVENT(ACCUM_VOLUMETRIC);
#endif
#ifdef USE_DX11
						float w = float(Device.dwWidth);
						float h = float(Device.dwHeight);

						if (RImplementation.o.ssfx_volumetric)
							Target->set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w / RImplementation.o.volsize, h / RImplementation.o.volsize);
#endif

						if (ps_pfx_volumetric_mode == 1)
							Target->accum_volumetric_lv(cmd_list, L);
						else
							Target->accum_volumetric(cmd_list, L);

#ifdef USE_DX11
						// Restore resolution
						if (RImplementation.o.ssfx_volumetric)
							Target->set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);
#endif
					}
				}

				L_spot_s.clear();
			}
		}
	}

	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(UNSHADOWED_LIGHTS);
#else
        PROF_EVENT("UNSHADOWED_LIGHTS");
#endif
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(POINT_LIGHTS_ACCUM_UNSH);
#endif
			// Point lighting (unshadowed, if left)
			if (!LP.v_point.empty())
			{
				for (light* L : LP.v_point)
				{
					L->vis_update();
					if (!L->vis.visible)
						continue;

					Target->accum_point(cmd_list, L);
					++stats.ls_unshadowed_point_rendered;
					render_indirect(cmd_list, L);
				}
				LP.v_point.clear();
			}
		}
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(SPOT_LIGHTS_ACCUM_UNSH);
#endif
			// Spot lighting (unshadowed, if left)
			if (!LP.v_spot.empty())
			{
				for (light* L : LP.v_spot)
				{
					L->vis_update();
					if (!L->vis.visible)
						continue;

					Target->accum_spot(cmd_list, L);
					++stats.ls_unshadowed_spot_rendered;
					render_indirect(cmd_list, L);
				}
				LP.v_spot.clear();
			}
		}
	}


}

void CRender::render_indirect(CBackend& cmd_list, light* L)
{
	if (!ps_r2_ls_flags.test(R2FLAG_GI)) return;

	light LIGEN;
	LIGEN.set_type(IRender_Light::REFLECTED);
	LIGEN.set_shadow(false);
	LIGEN.set_cone(PI_DIV_2 * 2.f);

	xr_vector<light_indirect>& Lvec = L->indirect;
	if (Lvec.empty()) return;
	float LE = L->color.intensity();
	for (u32 it = 0; it < Lvec.size(); it++)
	{
		light_indirect& LI = Lvec[it];

		// energy and color
		float LIE = LE * LI.E;
		if (LIE < ps_r2_GI_clip) continue;
		Fvector T;
		T.set(L->color.r, L->color.g, L->color.b).mul(LI.E);
		LIGEN.set_color(T.x, T.y, T.z);

		// geometric
		Fvector L_up, L_right;
		L_up.set(0, 1, 0);
		if (_abs(L_up.dotproduct(LI.D)) > .99f) L_up.set(0, 0, 1);
		L_right.crossproduct(L_up, LI.D).normalize();
		LIGEN.SpatialComponent->spatial.sector = LI.S;
		LIGEN.set_position(LI.P);
		LIGEN.set_rotation(LI.D, L_right);

		// range
		// dist^2 / range^2 = A - has infinity number of solutions
		// approximate energy by linear fallof Emax / (1 + x) = Emin
		float Emax = LIE;
		float Emin = 1.f / 255.f;
		float x = (Emax - Emin) / Emin;
		if (x < 0.1f) continue;
		// Set directly, set_range skips a change under 10%
		LIGEN.range = x;
		LIGEN.spatial_move();

		// Clear the frame guard so xform_calc runs for each reflected light
		LIGEN.m_parent_u_frame = 0;
		LIGEN.xform_calc();

		Target->accum_reflected(cmd_list, &LIGEN);
	}
}
