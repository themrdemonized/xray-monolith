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
	u32 cascade_count = light::DirectionalDataCount;
	m_sun_cascades.resize(cascade_count);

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

void CRender::calculate_sun_cascades()
{
    PROF_EVENT("calculate_sun_cascades")
	VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

	for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
	{
		CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
		context_id = static_cast<CDSGraphManagerPool::GraphContextID>(
			u32(CDSGraphManagerPool::ContextSunCascade0) + cascade_ind);
		VERIFY(context_id >= CDSGraphManagerPool::ContextSunCascade0 && context_id <= CDSGraphManagerPool::ContextSunCascade2);
#if RENDER == R_R4
		const bool alloc_cmd_list = true;
#else
		const bool alloc_cmd_list = false;
#endif
		DSGraphPool.allocate_context(context_id, u32(0),
			u32(STYPE_RENDERABLE + STYPE_RENDERABLESHADOW),
			{ true, false, false, false, true, false, false }, PHASE_SMAP, alloc_cmd_list);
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

	for (u32 i = 0; i < m_sun_cascades.size(); ++i)
		calculate_sun_cascade(i, frame);

	if (b_need_to_render_sunshafts)
		m_sun_cascades[m_sun_cascades.size() - 1].reset_chain = last_cascade_chain_mode;

	const auto gather_cascade = [this](u32 cascade_ind)
	{
		PROF_EVENT("Gather Cascade");
		VERIFY(cascade_ind < light::DirectionalDataCount);

		CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
		sun::cascade& cascade = m_sun_cascades[cascade_ind];

		dsgraph.traverse(pOutdoorSector, cascade.cull_frustum, cascade.cull_COP, cascade.cull_xform);
		dsgraph.r_dsgraph_capture(false, true);
	};

	if (o.mt_calculate)
		xr_parallel_for<u32>(0, u32(m_sun_cascades.size()), gather_cascade);
	else
	{
		for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
			gather_cascade(cascade_ind);
	}
}

void CRender::render_sun_cascades()
{
	VERIFY(m_sun_pending);
	VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

	for (u32 i = 0; i < m_sun_cascades.size(); ++i)
		render_sun_cascade(i);

#if RENDER != R_R4
	for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
	{
		CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
		VERIFY(context_id != CDSGraphManagerPool::ContextInvalid);
		DSGraphPool.release_context(context_id);
		context_id = CDSGraphManagerPool::ContextInvalid;
	}
#endif
}

#if RENDER == R_R4
void CRender::start_sun_render_task()
{
	// PR #1331 phase 13 safety boundary:
	// sun now records into deferred contexts, but still records inline until the
	// worker-enable sub-phase proves cross-thread recording separately.
	return;

	if (!o.mt_render || !m_sun_pending)
		return;

	VERIFY(!m_sun_render_task_started);
	m_sun_render_task_started = true;

	static DWORD this_thread_id = 0;
	this_thread_id = GetCurrentThreadId();
	sun_render_task.run([this]
	{
		if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
		render_sun_cascades();
	});
}
#endif

void CRender::sync_sun_cascades()
{
	wait_sun_calculation();

	if (!m_sun_pending)
		return;

#if RENDER == R_R4
	// start_sun_render_task() is intentionally gated at this PR stage, so
	// r2_mt_render only validates inline deferred recording here.
	VERIFY(!m_sun_render_task_started);
	if (m_sun_render_task_started)
		wait_sun_render_task();
	else
#endif
	{
		render_sun_cascades();
	}

	flush_sun_cascades();
	m_sun_pending = false;
}

void CRender::flush_sun_cascades()
{
	CBackend& cmd_list = GMBase.cmd_list;

#if RENDER == R_R4
	VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

	if (Target->use_minmax_sm_this_frame())
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(SE_SUN_NEAR_MINMAX_GENERATE);
#endif
		Target->create_minmax_SM(cmd_list);
	}

	for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
	{
		CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
		VERIFY(context_id != CDSGraphManagerPool::ContextInvalid);
		CDSGraphManager& dsgraph = DSGraphPool.get_context(context_id);

#ifdef USE_DX11
		if (dsgraph.cmd_list.context_id != CHW::IMM_CTX_ID)
			dsgraph.cmd_list.submit();
#endif

		// Cascade contexts are still usually immediate-backed in this local
		// stage. Invalidate the immediate backend after either recording path:
		// deferred submit changes the immediate device state, and immediate
		// cascade recording bypasses this backend's cached bindings directly.
		cmd_list.Invalidate();

		DSGraphPool.release_context(context_id);
		context_id = CDSGraphManagerPool::ContextInvalid;

		Target->rt_smap_depth->set_slice_read(cascade_ind);

		if (cascade_ind == 0)
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(SE_SUN_NEAR);
#endif
			Target->accum_direct_cascade(cmd_list, SE_SUN_NEAR, m_sun_cascades[cascade_ind].xform,
			                             m_sun_cascades[cascade_ind].xform, m_sun_cascades[cascade_ind].bias);
		}
		else if (cascade_ind < m_sun_cascades.size() - 1)
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(SE_SUN_MIDDLE);
#endif
			Target->accum_direct_cascade(cmd_list, SE_SUN_MIDDLE, m_sun_cascades[cascade_ind].xform,
			                             m_sun_cascades[cascade_ind - 1].xform, m_sun_cascades[cascade_ind].bias);
		}
		else
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(SE_SUN_FAR);
#endif
			Target->accum_direct_cascade(cmd_list, SE_SUN_FAR, m_sun_cascades[cascade_ind].xform,
			                             m_sun_cascades[cascade_ind - 1].xform, m_sun_cascades[cascade_ind].bias);
		}
	}

	end_smap_pass();
#else
	// Non-R4 renderers still perform sun accumulation inside render_sun_cascade().
	// Keep the old immediate cache reset here.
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
	CBackend& cmd_list = dsgraph.cmd_list;

	if (translucent_shadows)
	{
		cmd_list.set_ColorWriteEnable();
		RImplementation.rmNormal(cmd_list);
		FLOAT ColorRGBA[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		cmd_list.ClearRT(cmd_list.get_RT(), ColorRGBA);
	}
	else
	{
		Target->rt_smap_depth->set_slice_write(cascade_ind);
		Target->u_setrt(cmd_list, Target->rt_smap_surf, NULL, NULL, Target->rt_smap_depth->pZRT);
		cmd_list.ClearZB(Target->rt_smap_depth->pZRT, 1.0f);
		RImplementation.rmNormal(cmd_list);
		cmd_list.set_Stencil(FALSE);
	}
}

void CRender::end_smap_pass()
{
	Target->rt_smap_depth->set_slice_read(-1);
	Target->rt_smap_depth->set_slice_write(-1);
}
#endif

// sun::cascade_frame& frame is precomputed once before per sun calculation and should be used as read-only. Not const to make compilation easier, but should not be modified.
void CRender::calculate_sun_cascade(u32 cascade_ind, sun::cascade_frame& frame)
{
	PROF_EVENT("Calculate Cascade");
	VERIFY(cascade_ind < light::DirectionalDataCount);
	light* fuckingsun = (light*)Lights.sun_adapted._get();
	sun::cascade& cascade = m_sun_cascades[cascade_ind];

	CFrustum& cull_frustum = cascade.cull_frustum;
	xr_vector<Fplane> cull_planes;
	Fvector3& cull_COP = cascade.cull_COP;
	Fmatrix& cull_xform = cascade.cull_xform;

	{
		PROF_EVENT("Render Cascade: Prepass");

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
				cam_pixel = wform(frame.m_viewport, cam_pixel);
				Fvector shift_proj = lightXZshift;
				cull_xform.transform_dir(shift_proj);
				frame.m_viewport.transform_dir(shift_proj);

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

				frame.m_viewport_inv.transform_dir(cam_pixel);
				cull_xform_inv.transform_dir(cam_pixel);
				Fvector diff = cam_pixel;
				static float sign_test = -1.f;
				diff.mul(sign_test);
				Fmatrix adjust;
				adjust.translate(diff);
				cull_xform.mulB_44(adjust);
			}

			cascade.xform = cull_xform;

			s32 limit = o.smapsize - 1;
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
	PROF_EVENT("Render Cascade");
	light* fuckingsun = (light*)Lights.sun_adapted._get();
#if RENDER != R_R4
	sun::cascade& cascade = m_sun_cascades[cascade_ind];
#endif
	CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);

    // Finalize & Cleanup
    {
        PROF_EVENT("Render Cascade: SMAP Finalize");

        // Render shadow-map
        //. !!! We should clip based on shrinked frustum (again)
        {
            bool bDeffered_Shadows = dsgraph.RGraph.mapStaticPasses[0][0].size() || dsgraph.RGraph.mapDynamicPasses[0][0].size();
            bool bForward_Shadows = dsgraph.RGraph.mapStaticPasses[1][0].size() || dsgraph.RGraph.mapDynamicPasses[1][0].size() || dsgraph.RGraph.mapStaticSorted.Sorted.size() || dsgraph.RGraph.mapDynamicSorted.Sorted.size();
            if (bDeffered_Shadows || bForward_Shadows)
            {
#if RENDER == R_R4
                begin_smap_pass(cascade_ind, false);
#else
                Target->phase_smap_direct(dsgraph.cmd_list, fuckingsun, SE_SUN_FAR);
#endif
                dsgraph.cmd_list.set_xform_world(Fidentity);
                dsgraph.cmd_list.set_xform_view(Fidentity);
                dsgraph.cmd_list.set_xform_project(fuckingsun->X.D[cascade_ind].combine);
                dsgraph.r_dsgraph_render_graph(0);

                if (psDeviceFlags2.test(rsGrassShadow) && cascade_ind <= ps_ssfx_grass_shadows.x)
                {
                    Details->fade_distance = dm_fade * dm_fade * ps_ssfx_grass_shadows.y;
                    Details->Render(dsgraph.cmd_list, dsgraph.get_phase());
                }

                fuckingsun->X.D[cascade_ind].transluent = FALSE;
                if (bForward_Shadows)
                {
                    fuckingsun->X.D[cascade_ind].transluent = TRUE;
#if RENDER == R_R4
                    begin_smap_pass(cascade_ind, true);
#else
                    Target->phase_smap_direct_tsh(dsgraph.cmd_list, fuckingsun, SE_SUN_FAR);
#endif
                    dsgraph.r_dsgraph_render_graph(1);			// normal level, secondary priority
                    dsgraph.r_dsgraph_render_sorted();			// strict-sorted geoms
                }
            }
        }

        // End SMAP-render
    }	

#if RENDER != R_R4
	// Accumulate
	PROF_EVENT("Render Cascade: Accumulate");
	// Temporary bridge until real deferred contexts / command-list submission.
	// RCache is the immediate graph backend in R2+, and cascade graph backends
	// still record into immediate device state. Invalidate it so later immediate
	// passes do not trust stale RT/state/shader bindings after dsgraph.cmd_list
	// changed the device state.
	RCache.Invalidate();

	Target->phase_accumulator(dsgraph.cmd_list);

#if defined(USE_DX10) || defined(USE_DX11)
	if (Target->use_minmax_sm_this_frame())
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(SE_SUN_NEAR_MINMAX_GENERATE);
#endif
		Target->create_minmax_SM(dsgraph.cmd_list);
	}
#endif

#if defined(USE_DX10) || defined(USE_DX11)
	PIX_EVENT(SE_SUN_NEAR);
#endif

	if (cascade_ind == 0)
		Target->accum_direct_cascade(dsgraph.cmd_list, SE_SUN_NEAR, cascade.xform, cascade.xform,
		                             cascade.bias);
	else if (cascade_ind < m_sun_cascades.size() - 1)
		Target->accum_direct_cascade(dsgraph.cmd_list, SE_SUN_MIDDLE, cascade.xform,
		                             m_sun_cascades[cascade_ind - 1].xform, cascade.bias);
	else
		Target->accum_direct_cascade(dsgraph.cmd_list, SE_SUN_FAR, cascade.xform,
		                             m_sun_cascades[cascade_ind - 1].xform, cascade.bias);

	// Restore XForms
	dsgraph.cmd_list.set_xform_world(Fidentity);
	dsgraph.cmd_list.set_xform_view(Device.mView);
	dsgraph.cmd_list.set_xform_project(Device.mProject);
#endif
}
