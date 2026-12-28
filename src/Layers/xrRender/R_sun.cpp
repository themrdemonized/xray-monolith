#include "stdafx.h"
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/irenderable.h"
#include "FBasicVisual.h"

#include "R_sun_support.h"

static_assert(SE_SUN_NEAR == 0);
static_assert(SE_SUN_MIDDLE == 1);
static_assert(SE_SUN_FAR == 2);
static_assert(light::DirectionalDataCount == SE_SUN_FAR + 1);

float OLES_SUN_LIMIT_27_01_07 = 100.f;

void CRender::init_cacades()
{
	float fBias = -0.0000025f;
	//	float size = MAP_SIZE_START;
	m_sun_cascades[0].reset_chain = true;
	m_sun_cascades[0].size = ps_ssfx_shadow_cascades.x; //20
	m_sun_cascades[0].bias = m_sun_cascades[0].size * fBias;

	m_sun_cascades[1].size = ps_ssfx_shadow_cascades.y; //40
	m_sun_cascades[1].bias = m_sun_cascades[1].size * fBias;

	m_sun_cascades[2].size = ps_ssfx_shadow_cascades.z; //160
	m_sun_cascades[2].bias = m_sun_cascades[2].size * fBias;

	// 	for( u32 i = 0; i < cascade_count; ++i )
	// 	{
	// 		m_sun_cascades[i].size = size;
	// 		size *= MAP_GROW_FACTOR;
	// 	}
	/// 	m_sun_cascades[m_sun_cascades.size()-1].size = 80;
}

#if RENDER == R_R4
static bool needs_sun_shadow_update(const CRender& renderer, u32 i)
{
	return !renderer.o.ssfx_core || renderer.m_sun_frame[i] == 0 || Device.dwFrame > renderer.m_sun_frame[i];
}
#endif

void CRender::calculate_sun_cascades()
{
    PROF_EVENT("calculate_sun_cascades", PROF_CAT(Rendering))
	VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

	const float grass_cascades = Details && Details->dtSlots && psDeviceFlags2.test(rsGrassShadow)
		? ps_ssfx_grass_shadows.x : 0.f;
	const float grass_shadow_fade = dm_fade * dm_fade * ps_ssfx_grass_shadows.y;
	for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
	{
		m_sun_cascades[cascade_ind].draw_grass = cascade_ind < grass_cascades;
		m_sun_cascades[cascade_ind].grass_shadow_fade = grass_shadow_fade;

		CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
		context_id = static_cast<CDSGraphManagerPool::GraphContextID>(
			u32(CDSGraphManagerPool::ContextSunCascade0) + cascade_ind);
		VERIFY(context_id >= CDSGraphManagerPool::ContextSunCascade0 && context_id <= CDSGraphManagerPool::ContextSunCascade2);
		DSGraphPool.allocate_shadow_context(context_id, u32(0),
			u32(STYPE_RENDERABLE + STYPE_RENDERABLESHADOW),
			{ true, false, false, false, true, false, false }, PHASE_SMAP);
	}

	bool b_need_to_render_sunshafts = Target->need_to_render_sunshafts();
	bool last_cascade_chain_mode = m_sun_cascades.back().reset_chain;
	if (b_need_to_render_sunshafts)
		m_sun_cascades[m_sun_cascades.size() - 1].reset_chain = true;

	light* fuckingsun = (light*)Lights.sun_adapted._get();

	sun::cascade_frame frame;
	frame.fullxform_inv = Device.mInvFullTransform;
	frame.L_pos.set(fuckingsun->position);
	frame.L_dir.set(fuckingsun->direction).normalize();

	Fvector L_right;
	L_right.set(1, 0, 0);
	if (_abs(L_right.dotproduct(frame.L_dir)) > .99f)
		L_right.set(0, 0, 1);
	frame.L_up.crossproduct(frame.L_dir, L_right).normalize();
	L_right.crossproduct(frame.L_up, frame.L_dir).normalize();
	frame.mdir_View.build_camera_dir(frame.L_pos, frame.L_dir, frame.L_up);

	Fplane light_top_plane;
	light_top_plane.build_unit_normal(frame.L_pos, frame.L_dir);
	frame.light_distance = light_top_plane.classify(Device.vCameraPosition);

	const float view_dim = float(o.smapsize);
	frame.m_viewport = {
		view_dim / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -view_dim / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		view_dim / 2.f, view_dim / 2.f, 0.0f, 1.0f
	};
	D3DXMatrixInverse((D3DXMATRIX*)&frame.m_viewport_inv, 0, (D3DXMATRIX*)&frame.m_viewport);

	// Keep the full cascade chain for accumulation, but gather only maps we will redraw.
	u32 gather_indices[light::DirectionalDataCount];
	u32 gather_count = 0;
	for (u32 i = 0; i < m_sun_cascades.size(); ++i)
	{
		calculate_sun_cascade(i, frame);
#if RENDER == R_R4
		if (!needs_sun_shadow_update(*this, i))
			continue;
#endif
		gather_indices[gather_count++] = i;
	}
	PROF_TAG("Sun cascades gathered", gather_count);

	if (b_need_to_render_sunshafts)
		m_sun_cascades[m_sun_cascades.size() - 1].reset_chain = last_cascade_chain_mode;

	const auto gather_cascade = [this, &gather_indices](u32 index)
	{
		PROF_EVENT("Gather Cascade", PROF_CAT(Rendering));
		const u32 cascade_ind = gather_indices[index];
		PROF_TAG("Sun cascade index", cascade_ind);
		VERIFY(cascade_ind < light::DirectionalDataCount);

		CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
		sun::cascade& cascade = m_sun_cascades[cascade_ind];

#if RENDER == R_R4
		// Each gather owns its graph until the parallel capture joins.
		dsgraph.shadow_textures_ready = o.mt_render && o.support_rt_arrays;
#endif
		dsgraph.traverse(pOutdoorSector, cascade.cull_frustum, cascade.cull_COP, cascade.cull_xform);
		dsgraph.r_dsgraph_capture(false, true);
	};

	if (o.mt_calculate && gather_count > 1)
		xr_parallel_for<u32>(0, gather_count, gather_cascade);
	else
	{
		for (u32 i = 0; i < gather_count; ++i)
			gather_cascade(i);
	}
}

namespace
{
// Playback executes each shadow map and its lighting together. Keep the
// same order on the immediate context, including cached cascades.
bool defer_sun_accumulation(const CRender& renderer)
{
#if RENDER == R_R4
	return renderer.o.mt_render && renderer.o.support_rt_arrays;
#else
	return renderer.o.support_rt_arrays;
#endif
}

bool has_forward_sun_shadows(const CDSGraphManager& dsgraph)
{
	const auto& graph = dsgraph.RGraph;
	return graph.mapStaticPasses[1][0].size() || graph.mapDynamicPasses[1][0].size() ||
		graph.mapStaticSorted.Sorted.size() || graph.mapDynamicSorted.Sorted.size();
}

#if RENDER == R_R4
bool can_record_sun_cascades(CRender& renderer)
{
	// Check the entire batch before any cascade consumes packets or updates its shadow cache.
	bool draw_grass = false;
	for (u32 i = 0; i < renderer.m_sun_cascades.size(); ++i)
	{
		if (!needs_sun_shadow_update(renderer, i))
			continue;

		const auto& dsgraph = renderer.DSGraphPool.get_context(renderer.m_sun_contexts[i]);
		// The sorted pass also performs an immediate-context copy in render_sorted_hud.
		if (!dsgraph.shadow_textures_ready || has_forward_sun_shadows(dsgraph))
			return false;

		const auto& graph = dsgraph.RGraph;
		if (graph.mapStaticPasses[0][0].empty() && graph.mapDynamicPasses[0][0].empty())
			continue;

		draw_grass |= renderer.m_sun_cascades[i].draw_grass;
	}
	return !draw_grass || renderer.Details->CanBindTexturesAsync();
}
#endif
}

void CRender::render_sun_cascades()
{
	PROF_EVENT("Sun: record cascades", PROF_CAT(Rendering));
	VERIFY(m_sun_pending);
	VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

	const bool defer_accumulation = defer_sun_accumulation(*this);
	const auto render_cascade = [this, defer_accumulation](u32 cascade_ind)
	{
		render_sun_cascade(cascade_ind);
		if (!defer_accumulation)
			accumulate_cascade(cascade_ind);
	};

#if RENDER == R_R4
	if (defer_accumulation && m_sun_recording != SunRecording::Serial)
	{
		if (can_record_sun_cascades(*this))
		{
			xr_parallel_for<u32>(0, u32(m_sun_cascades.size()), render_cascade);
			return;
		}
		if (m_sun_recording == SunRecording::Async)
		{
			// Leave all graphs intact for the render thread after it joins this task.
			m_sun_recording = SunRecording::Serial;
			return;
		}
	}
#endif
	for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
		render_cascade(cascade_ind);
}

namespace
{
void finish_sun_shadow_map(CRender& renderer, u32 cascade_ind, CDSGraphManager& dsgraph, bool draw_forward)
{
	CBackend& commands = dsgraph.render_backend();
	const sun::cascade& cascade = renderer.m_sun_cascades[cascade_ind];
	if (cascade.draw_grass)
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT_CTX(commands, SE_SUN_SMAP_GRASS);
#endif
		renderer.Details->Render(commands, dsgraph.get_phase(), cascade.grass_shadow_fade);
	}

	light* sun = (light*)renderer.Lights.sun_adapted._get();
	sun->X.D[cascade_ind].transluent = draw_forward;
	if (draw_forward)
	{
#if RENDER == R_R4
		renderer.begin_smap_pass(cascade_ind, true);
#else
		renderer.Target->phase_smap_direct_tsh(commands, sun, cascade_ind);
#endif
		dsgraph.r_dsgraph_render_graph(1);
		dsgraph.r_dsgraph_render_sorted();
	}
}
}

void CRender::sync_sun_cascades()
{
	wait_sun_calculation();

	if (!m_sun_pending)
		return;

#if RENDER == R_R4
	if (m_sun_recording != SunRecording::Async)
#endif
		render_sun_cascades();
#if RENDER == R_R4
	m_sun_recording = SunRecording::Pending;
#endif

	flush_sun_cascades();
	m_sun_pending = false;
}

void CRender::flush_sun_cascades()
{
	CBackend& cmd_list = RCache;

#if RENDER == R_R4
	VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

	if (defer_sun_accumulation(*this))
	{
		for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
			accumulate_cascade(cascade_ind);
	}

	// Only command-list playback resets the immediate pipeline.
	if (o.mt_render)
		cmd_list.Invalidate();

#endif

	cmd_list.set_xform_world(Fidentity);
	cmd_list.set_xform_view(Device.mView);
	cmd_list.set_xform_project(Device.mProject);
}

#if RENDER == R_R4
void CRender::begin_smap_pass(u32 cascade_ind, bool translucent_shadows)
{
	VERIFY(cascade_ind < light::DirectionalDataCount);
	CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
	CBackend& cmd_list = dsgraph.render_backend();
	VERIFY(cmd_list.context_id == (o.mt_render ? cascade_ind : CHW::IMM_CTX_ID));

	if (translucent_shadows)
	{
		cmd_list.set_ColorWriteEnable();
		RImplementation.rmNormal(cmd_list);
		FLOAT ColorRGBA[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		cmd_list.ClearRT(cmd_list.get_RT(), ColorRGBA);
	}
	else
	{
		ref_rt shadow_rt = o.ssfx_core ? Target->rt_sun_smap_depth[cascade_ind] : Target->rt_smap_depth;
		shadow_rt->set_slice_write(cmd_list.context_id, o.ssfx_core ? 0 : cascade_ind);
		ID3DDepthStencilView* const zb = shadow_rt->get_ZB(cmd_list.context_id);
		cmd_list.set_pass_targets(Target->rt_smap_surf, nullptr, nullptr, shadow_rt);
		cmd_list.ClearZB(zb, 1.0f);
		cmd_list.set_Stencil(FALSE);
	}
}
#endif

// sun::cascade_frame& frame is precomputed once before per sun calculation and should be used as read-only. Not const to make compilation easier, but should not be modified.
void CRender::calculate_sun_cascade(u32 cascade_ind, sun::cascade_frame& frame)
{
	PROF_EVENT("Calculate Cascade", PROF_CAT(Rendering));
	VERIFY(cascade_ind < light::DirectionalDataCount);
	light* fuckingsun = (light*)Lights.sun_adapted._get();
	sun::cascade& cascade = m_sun_cascades[cascade_ind];

	CFrustum& cull_frustum = cascade.cull_frustum;
	xr_vector<Fplane> cull_planes;
	Fvector3& cull_COP = cascade.cull_COP;
	Fmatrix& cull_xform = cascade.cull_xform;
	float smapsize = float(o.smapsize);
#if RENDER == R_R4
	if (o.ssfx_core)
		smapsize = float(Target->rt_sun_smap_depth[cascade_ind]->dwWidth);
#endif
	const float view_dim = smapsize;
	Fmatrix m_viewport = {
		view_dim / 2.f, 0.f, 0.f, 0.f,
		0.f, -view_dim / 2.f, 0.f, 0.f,
		0.f, 0.f, 1.f, 0.f,
		view_dim / 2.f, view_dim / 2.f, 0.f, 1.f
	};
	Fmatrix m_viewport_inv;
	m_viewport_inv.invert(m_viewport);


	{
		PROF_EVENT("Render Cascade: Prepass", PROF_CAT(Rendering));

		// Compute volume(s) - something like a frustum for infinite directional light
		// Also compute virtual light position and sector it is inside
		{
			FPU::m64r();
			//******************************* Need to be placed after cuboid built **************************

			// COP - 100 km away
			cull_COP.mad(Device.vCameraPosition, fuckingsun->direction, -tweak_COP_initial_offs);			

			// Create approximate ortho-xform
			// view: auto find 'up' and 'right' vectors
			Fmatrix mdir_View, mdir_Project;
			mdir_View = frame.mdir_View;

			//////////////////////////////////////////////////////////////////////////
	#ifdef	_DEBUG
			typedef FixedConvexVolume<true> t_cuboid;
	#else
			typedef FixedConvexVolume<false> t_cuboid;
	#endif

			t_cuboid light_cuboid;
			light_cuboid.view_frustum_rays.clear();
			{
				// Initialize the first cascade rays, then each cascade will initialize rays for next one.
				if (cascade_ind == 0 || cascade.reset_chain)
				{
					Fvector3 near_p, edge_vec;
					for (int p = 0; p < 4; p++)
					{
						// 					Fvector asd = Device.vCameraDirection;
						// 					asd.mul(-2);
						// 					asd.add(Device.vCameraPosition);
						// 					near_p		= Device.vCameraPosition;//wform		(fullxform_inv,asd); //
						near_p = wform(frame.fullxform_inv, sun::corners[sun::facetable[4][p]]);

						edge_vec = wform(frame.fullxform_inv, sun::corners[sun::facetable[5][p]]);
						edge_vec.sub(near_p);
						edge_vec.normalize();

						light_cuboid.view_frustum_rays.push_back(sun::ray(near_p, edge_vec));
					}
				}
				else
					light_cuboid.view_frustum_rays = cascade.rays;

				light_cuboid.view_ray.P = Device.vCameraPosition;
				light_cuboid.view_ray.D = Device.vCameraDirection;
				light_cuboid.light_ray.P = frame.L_pos;
				light_cuboid.light_ray.D = frame.L_dir;
			}

			float map_size = cascade.size;
			D3DXMatrixOrthoOffCenterLH((D3DXMATRIX*)&mdir_Project, -map_size * 0.5f, map_size * 0.5f, -map_size * 0.5f,
																map_size * 0.5f, 0.1, frame.light_distance + map_size);

			// snap view-position to pixel
			cull_xform.mul(mdir_Project, mdir_View);
			Fmatrix cull_xform_inv;
			cull_xform_inv.invert(cull_xform);


			//		light_cuboid.light_cuboid_points.reserve		(9);
			for (int p = 0; p < 8; p++)
				light_cuboid.light_cuboid_points[p] = wform(cull_xform_inv, sun::corners[p]);

			// only side planes
			for (int plane = 0; plane < 4; plane++)
			{
				for (int pt = 0; pt < 4; pt++)
					light_cuboid.light_cuboid_polys[plane].points[pt] = sun::facetable[plane][pt];
			}


			Fvector lightXZshift;
			light_cuboid.compute_caster_model_fixed(cull_planes, lightXZshift, cascade.size, cascade.reset_chain);

			// Initialize rays for the next cascade
			if (cascade_ind < m_sun_cascades.size() - 1)
				m_sun_cascades[cascade_ind + 1].rays = light_cuboid.view_frustum_rays;

#ifdef _DEBUG
			static bool draw_debug = false;
			if (draw_debug && cascade_ind == 0)
				for (u32 it = 0; it < cull_planes.size(); it++)
					RImplementation.Target->dbg_addplane(cull_planes[it], it * 0xFFF);
#endif

			Fvector cam_shifted = frame.L_pos;
			cam_shifted.add(lightXZshift);

			// rebuild the view transform with the shift.
			mdir_View.identity();
			mdir_View.build_camera_dir(cam_shifted, frame.L_dir, frame.L_up);
			cull_xform.identity();
			cull_xform.mul(mdir_Project, mdir_View);
			cull_xform_inv.invert(cull_xform);


			// Create frustum for query
			cull_frustum._clear();
			for (u32 p = 0; p < cull_planes.size(); p++)
				cull_frustum._add(cull_planes[p]);

			{
				Fvector cam_proj = Device.vCameraPosition;
				const float align_aim_step_coef = 4.f;
				cam_proj.set(floorf(cam_proj.x / align_aim_step_coef) + align_aim_step_coef / 2,
										floorf(cam_proj.y / align_aim_step_coef) + align_aim_step_coef / 2,
										floorf(cam_proj.z / align_aim_step_coef) + align_aim_step_coef / 2);
				cam_proj.mul(align_aim_step_coef);
				Fvector cam_pixel = wform(cull_xform, cam_proj);
				cam_pixel = wform(m_viewport, cam_pixel);
				Fvector shift_proj = lightXZshift;
				cull_xform.transform_dir(shift_proj);
				m_viewport.transform_dir(shift_proj);

				const float align_granularity = 4.f;
				shift_proj.x = shift_proj.x > 0 ? align_granularity : -align_granularity;
				shift_proj.y = shift_proj.y > 0 ? align_granularity : -align_granularity;
				shift_proj.z = 0;

				cam_pixel.x = cam_pixel.x / align_granularity - floorf(cam_pixel.x / align_granularity);
				cam_pixel.y = cam_pixel.y / align_granularity - floorf(cam_pixel.y / align_granularity);
				cam_pixel.x *= align_granularity;
				cam_pixel.y *= align_granularity;
				cam_pixel.z = 0;

				cam_pixel.sub(shift_proj);

				m_viewport_inv.transform_dir(cam_pixel);
				cull_xform_inv.transform_dir(cam_pixel);
				Fvector diff = cam_pixel;
				static float sign_test = -1.f;
				diff.mul(sign_test);
				Fmatrix adjust;
				adjust.translate(diff);
				cull_xform.mulB_44(adjust);
			}

			cascade.xform = cull_xform;

			s32 limit = s32(smapsize) - 1;
			fuckingsun->X.D[cascade_ind].minX = 0;
			fuckingsun->X.D[cascade_ind].maxX = limit;
			fuckingsun->X.D[cascade_ind].minY = 0;
			fuckingsun->X.D[cascade_ind].maxY = limit;
			fuckingsun->X.D[cascade_ind].combine = cull_xform;

			// full-xform
			FPU::m24r();
		}
	}

}

void CRender::render_sun_cascade(u32 cascade_ind)
{
	PROF_EVENT("Render Cascade", PROF_CAT(Rendering));
	light* fuckingsun = (light*)Lights.sun_adapted._get();
	CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
#if RENDER == R_R4
	if (o.ssfx_core)
	{
		const bool update_shadow = needs_sun_shadow_update(*this, cascade_ind);
		if (update_shadow)
		{
			m_sun_frame[cascade_ind] = Device.dwFrame + u32(ps_ssfx_sun_delay[cascade_ind]);
			m_sun_savematrix[cascade_ind] = m_sun_cascades[cascade_ind].cull_xform;
		}
		fuckingsun->X.D[cascade_ind].combine = m_sun_savematrix[cascade_ind];
		if (!update_shadow)
			return; // Accumulation still runs and releases this graph context.
	}
#endif


    // Finalize & Cleanup
    {
        PROF_EVENT("Render Cascade: SMAP Finalize", PROF_CAT(Rendering));

        // Render shadow-map
        //. !!! We should clip based on shrinked frustum (again)
        {
            bool bDeffered_Shadows = dsgraph.RGraph.mapStaticPasses[0][0].size() || dsgraph.RGraph.mapDynamicPasses[0][0].size();
            const bool bForward_Shadows = has_forward_sun_shadows(dsgraph);
            // Clear every refreshed map, even if this cascade has no casters.
            CBackend& commands = dsgraph.render_backend();
#if RENDER == R_R4
            begin_smap_pass(cascade_ind, false);
#else
            Target->phase_smap_direct(commands, fuckingsun, cascade_ind);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT_CTX(commands, SE_SUN_SMAP);
#endif
#if RENDER == R_R2
            if (bDeffered_Shadows || bForward_Shadows || m_sun_cascades[cascade_ind].draw_grass)
#else
            if (bDeffered_Shadows || bForward_Shadows)
#endif
            {
                commands.set_xform_world(Fidentity);
                commands.set_xform_view(Fidentity);
                commands.set_xform_project(fuckingsun->X.D[cascade_ind].combine);
                dsgraph.r_dsgraph_render_graph(0);

#if RENDER == R_R4
				// Keep opaque recording early, then resume on this same cascade
				// context before the translucent pass changes the shadow state.
				if (m_sun_cascades[cascade_ind].draw_grass && m_sun_recording == SunRecording::Async)
				{
					PROF_EVENT("Sun grass: wait for detail frame", PROF_CAT(Rendering));
					m_detail_frame_ready.wait();
					if (m_cancel_sun_details.load(std::memory_order_acquire))
						return;
				}
#endif
				finish_sun_shadow_map(*this, cascade_ind, dsgraph, bForward_Shadows);
            }
        }

        // End SMAP-render
    }	

}

void CRender::accumulate_cascade(u32 cascade_ind)
{
	PROF_EVENT("Render Cascade: Accumulate", PROF_CAT(Rendering));
	VERIFY(cascade_ind < m_sun_cascades.size());

	CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
	VERIFY(context_id != CDSGraphManagerPool::ContextInvalid);
	CDSGraphManager& dsgraph = DSGraphPool.get_context(context_id);

#if RENDER == R_R4
	CBackend& cmd_list = dsgraph.render_backend();
#else
	CBackend& cmd_list = RCache;
	cmd_list.Invalidate();
	DSGraphPool.release_context(context_id);
	context_id = CDSGraphManagerPool::ContextInvalid;
#endif

#if RENDER == R_R4
	Target->rt_smap_depth->set_slice_read(cascade_ind);
#endif

#if defined(USE_DX10) || defined(USE_DX11)
	if (Target->use_minmax_sm_this_frame())
	{
		PIX_EVENT_CTX(cmd_list, SE_SUN_NEAR_MINMAX_GENERATE);
#if RENDER == R_R4
		Target->create_minmax_SM(cmd_list, cascade_ind);
#else
		Target->create_minmax_SM(cmd_list);
#endif
	}
#endif

	sun::cascade& cascade = m_sun_cascades[cascade_ind];
	if (cascade_ind == SE_SUN_NEAR)
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT_CTX(cmd_list, SE_SUN_NEAR);
#endif
		Target->accum_direct_cascade(cmd_list, SE_SUN_NEAR, cascade.xform, cascade.xform, cascade.bias);
	}
	else if (cascade_ind < m_sun_cascades.size() - 1)
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT_CTX(cmd_list, SE_SUN_MIDDLE);
#endif
		Target->accum_direct_cascade(cmd_list, SE_SUN_MIDDLE, cascade.xform,
		                             m_sun_cascades[cascade_ind - 1].xform, cascade.bias);
	}
	else
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT_CTX(cmd_list, SE_SUN_FAR);
#endif
		Target->accum_direct_cascade(cmd_list, SE_SUN_FAR, cascade.xform,
		                             m_sun_cascades[cascade_ind - 1].xform, cascade.bias);
	}

#if RENDER == R_R4
	if (o.mt_render)
		cmd_list.submit();

	DSGraphPool.release_context(context_id);
	context_id = CDSGraphManagerPool::ContextInvalid;
#endif
}
