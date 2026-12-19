#include "stdafx.h"
#include "../../xrEngine/customhud.h"
#include "../../xrEngine/igame_persistent.h"

float g_fSCREEN;

extern float r_dtex_range;
extern float r_ssaDISCARD;
extern float r_ssaDONTSORT;
extern float r_ssaLOD_A;
extern float r_ssaLOD_B;
extern float r_ssaHZBvsTEX;
extern float r_ssaGLOD_start, r_ssaGLOD_end;

extern int ps_r2_mt_calculate;
extern int ps_r2_mt_render;

void CRender::calculate_main()
{
	PROF_EVENT("calculate_main");
	Device.Statistic->RenderCALC.Begin();

	GMBase.set_phase(PHASE_NORMAL);
	GMBase.traverse(pLastSector, ViewBase, Device.vCameraPosition, Device.mFullTransform);
	GMBase.r_dsgraph_capture_main();

	Device.Statistic->RenderCALC.End();
}

void CRender::wait_main_calculation()
{
	main_calculate_task.wait();
}

void CRender::wait_sun_calculation()
{
	sun_calculate_task.wait();
}

#if RENDER == R_R4
void CRender::reset_main_detail_pass_sync()
{
	m_cancel_sun_detail_pass.store(false, std::memory_order_release);
	m_main_detail_pass_completed.reset();
}

void CRender::signal_main_detail_pass_complete()
{
	m_main_detail_pass_completed.set();
}

void CRender::cancel_main_detail_pass_wait()
{
	m_cancel_sun_detail_pass.store(true, std::memory_order_release);
	m_main_detail_pass_completed.set();
}

bool CRender::wait_main_detail_pass()
{
	m_main_detail_pass_completed.wait();
	return !m_cancel_sun_detail_pass.load(std::memory_order_acquire);
}

void CRender::wait_sun_render_task()
{
	if (!m_sun_render_task_started)
		return;

	sun_render_task.wait();
	m_sun_render_task_started = false;
}

void CRender::wait_rain_render_task()
{
	if (!m_rain_render_task_started)
		return;

	rain_render_task.wait();
	m_rain_render_task_started = false;
}
#endif

#if RENDER == R_R3 || RENDER == R_R4
void CRender::wait_rain_calculation()
{
	rain_calculate_task.wait();
}
#endif

void CRender::wait_calculation_tasks()
{
	wait_main_calculation();
	wait_sun_calculation();
#if RENDER == R_R4
	wait_sun_render_task();
#endif
#if RENDER == R_R3 || RENDER == R_R4
	wait_rain_calculation();
#endif
#if RENDER == R_R4
	wait_rain_render_task();
#endif
}

void CRender::discard_calculations()
{
#if RENDER == R_R4
	// A sun task may be waiting to append its detail draw. Scene teardown skips
	// the main detail pass, so release the waiters and make them omit that draw.
	cancel_main_detail_pass_wait();
#endif
	wait_calculation_tasks();

#if RENDER == R_R3 || RENDER == R_R4
	if (m_rain_pending)
	{
		if (m_rain_context != CDSGraphManagerPool::ContextInvalid)
		{
			DSGraphPool.release_context(m_rain_context);
			m_rain_context = CDSGraphManagerPool::ContextInvalid;
		}
		m_rain_pending = false;
	}
#endif

	if (m_sun_pending)
	{
#if RENDER == R_R4
		wait_sun_render_task();
#endif
		for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
		{
			CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
			if (context_id != CDSGraphManagerPool::ContextInvalid)
			{
				DSGraphPool.release_context(context_id);
				context_id = CDSGraphManagerPool::ContextInvalid;
			}
		}
		m_sun_pending = false;
	}

	GMBase.clear();
}

void CRender::Calculate()
{
#if RENDER == R_R4
	Device.dwWidth = Device.Real_Width;
	Device.dwHeight = Device.Real_Height;
#endif

#if RENDER == R_R3 || RENDER == R_R4
	CDSGraphManager::bus_live_bits = ShaderBus::mask_live_bits(&CDSGraphManager::bus_layer_bits, &CDSGraphManager::bus_hidden_bits, &CDSGraphManager::bus_forward_bits);
	// tagged world items keep their queue 0 packets for the mask pass after the scene
	GMBase.bus_mask_on = CDSGraphManager::bus_live_bits && Target->rt_bus_mask && !Device.m_SecondViewport.IsSVPFrame();
	if (!GMBase.bus_mask_on || !Target->rt_bus_mask_layer)
		CDSGraphManager::bus_layer_bits = 0;
	if (!GMBase.bus_mask_on || !Target->rt_bus_cover_mask)
	{
		CDSGraphManager::bus_hidden_bits = 0;
		CDSGraphManager::bus_forward_bits = 0;
	}
#endif

	VERIFY(!m_sun_pending);
	m_sun_pending = false;
#if RENDER == R_R4
	VERIFY(!m_sun_render_task_started);
	VERIFY(!m_rain_render_task_started);
	reset_main_detail_pass_sync();
#endif
#if RENDER == R_R3 || RENDER == R_R4
	VERIFY(!m_rain_pending);
	m_rain_pending = false;
#endif
	

	// Transfer to global space to avoid deep pointer access
	float fov_factor = _sqr(90.f / Device.fFOV);
#if RENDER == R_R4
	g_fSCREEN = float(Device.Real_Width * Device.Real_Height) * fov_factor * (EPS_S + ps_r__LOD);
#else
	IRender_Target* T = getTarget();
	CBackend& imm_cmd_list = RImplementation.get_imm_command_list();
	g_fSCREEN = float(T->get_width(imm_cmd_list) * T->get_height(imm_cmd_list)) * fov_factor * (EPS_S + ps_r__LOD);
#endif
	r_ssaDISCARD = _sqr(ps_r__ssaDISCARD) / g_fSCREEN;
	r_ssaDONTSORT = _sqr(ps_r__ssaDONTSORT / 3) / g_fSCREEN;
	r_ssaLOD_A = _sqr(ps_r2_ssaLOD_A / 3) / g_fSCREEN;
	r_ssaLOD_B = _sqr(ps_r2_ssaLOD_B / 3) / g_fSCREEN;
	r_ssaGLOD_start = _sqr(ps_r__GLOD_ssa_start / 3) / g_fSCREEN;
	r_ssaGLOD_end = _sqr(ps_r__GLOD_ssa_end / 3) / g_fSCREEN;
	r_ssaHZBvsTEX = _sqr(ps_r__ssaHZBvsTEX / 3) / g_fSCREEN;
	r_dtex_range = ps_r2_df_parallax_range * g_fSCREEN / (1024.f * 768.f);

	o.mt_calculate = ps_r2_mt_calculate > 0;
#if RENDER == R_R4
	o.mt_render = ps_r2_mt_render > 0;
#endif


	// Detect camera-sector
	if (!vLastCameraPos.similar(Device.vCameraPosition, EPS_S))
	{
		CSector* pSector = (CSector*)detectLastSector(Device.vCameraPosition);
		if (pSector && (pSector != pLastSector))
			g_pGamePersistent->OnSectorChanged(translateSector(pSector));

		if (0 == pSector) pSector = pLastSector;
		pLastSector = pSector;
		vLastCameraPos.set(Device.vCameraPosition);
	}

	Lights.Update();

	const bool menu_pp = g_pGamePersistent ? g_pGamePersistent->OnRenderPPUI_query() : false;
	IMainMenu* main_menu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : nullptr;
	const bool skip_scene = main_menu ? main_menu->CanSkipSceneRendering() : false;
	if (menu_pp || !(g_pGameLevel && g_hud) || skip_scene || m_bFirstFrameAfterReset)
		return;

	ViewBase.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
	HOM.MT_RENDER();

    if (o.mt_calculate)
    {
        static DWORD this_thread_id = 0;
        this_thread_id = GetCurrentThreadId();
        main_calculate_task.run([this]
        {
            if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
            calculate_main();
        });
    }	
	else
		calculate_main();

	Fcolor sun_color = ((light*)Lights.sun_adapted._get())->color;
	bool calculate_sun =
		ps_r2_ls_flags.test(R2FLAG_SUN) &&
		(u_diffuse2s(sun_color.r, sun_color.g, sun_color.b) > EPS) &&
		!o.sunstatic;
#if RENDER == R_R4
	calculate_sun = calculate_sun && !Core.ParamsData.test(ECoreParams::r4_dev);
#endif

	if (calculate_sun)
	{
		m_sun_pending = true;
        if (o.mt_calculate)
        {
            static DWORD this_thread_id = 0;
            this_thread_id = GetCurrentThreadId();
            sun_calculate_task.run([this]
            {
                if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
                calculate_sun_cascades();
#if RENDER == R_R4
				start_sun_render_task();
#endif
            });
        }
		else
		{
			calculate_sun_cascades();
#if RENDER == R_R4
			start_sun_render_task();
#endif
		}
	}

#if RENDER == R_R3 || RENDER == R_R4
	if (ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
	{
		float rain_factor = g_pGamePersistent->Environment().CurrentEnv->rain_density;
#if RENDER == R_R4
		if (ps_ssfx_gloss_method != 0)
			rain_factor = g_pGamePersistent->Environment().wetness_factor;
#endif

		if (rain_factor >= EPS_L)
		{
			m_rain_context = CDSGraphManagerPool::ContextAuxiliary;
#if RENDER == R_R4
			const bool alloc_rain_cmd_list = true;
#else
			const bool alloc_rain_cmd_list = false;
#endif
			DSGraphPool.allocate_context(m_rain_context,
				u32(0), u32(STYPE_RENDERABLE),
				{ true, false, false, false, true, false, false }, PHASE_SMAP, alloc_rain_cmd_list);
			m_rain_pending = true;
            if (o.mt_calculate)
            {
                static DWORD this_thread_id = 0;
                this_thread_id = GetCurrentThreadId();
                rain_calculate_task.run([this]
                {
                    if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
                    calculate_rain();
#if RENDER == R_R4
					start_rain_render_task();
#endif
                });
            }
				
			else
			{
				calculate_rain();
#if RENDER == R_R4
				start_rain_render_task();
#endif
			}
		}
	}
#endif
}
