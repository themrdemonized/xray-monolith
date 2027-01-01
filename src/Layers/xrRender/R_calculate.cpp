#include "stdafx.h"
#include "../../xrEngine/customhud.h"
#if RENDER == R_R4
#include "FTreeVisual.h"
#include "../xrRenderPC_R4/TextureBudget.h"
#endif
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
extern int ps_r2_mt_visibility_overlap;
extern int ps_r2_mt_render;
#if RENDER == R_R4
extern int ps_r2_mt_render_sun_task;
extern int ps_r2_mt_render_sun_early;
#endif

static void set_visibility_thresholds()
{
    r_ssaDISCARD = _sqr(ps_r__ssaDISCARD) / g_fSCREEN;
    r_ssaDONTSORT = _sqr(ps_r__ssaDONTSORT / 3) / g_fSCREEN;
    r_ssaLOD_A = _sqr(ps_r2_ssaLOD_A / 3) / g_fSCREEN;
    r_ssaLOD_B = _sqr(ps_r2_ssaLOD_B / 3) / g_fSCREEN;
    r_ssaGLOD_start = _sqr(ps_r__GLOD_ssa_start / 3) / g_fSCREEN;
    r_ssaGLOD_end = _sqr(ps_r__GLOD_ssa_end / 3) / g_fSCREEN;
    r_ssaHZBvsTEX = _sqr(ps_r__ssaHZBvsTEX / 3) / g_fSCREEN;
    r_dtex_range = ps_r2_df_parallax_range * g_fSCREEN / (1024.f * 768.f);
}

#if RENDER == R_R4
extern int ps_r2_mt_visibility_early;
extern int ps_r2_mt_render_static;
extern int ps_r2_mt_render_static_early;
extern float r__dtex_range;
extern int ps_r2_mt_render_static_workers;
extern int ps_r2_mt_render_static_adaptive;

// A fast scan can become due later this frame. Leave all possible eviction
// boundaries to the usual post-eviction path.
static bool early_textures_safe()
{
    return !ps_r__tex_evict_enabled || (Device.dwFrame % 60 && Device.dwFrame % u32(ps_r__tex_evict_interval));
}

static bool can_record_early()
{
    return ps_r2_mt_render && ps_r2_mt_render_static && ps_r2_mt_render_static_early && early_textures_safe();
}

// Publish the normal frame thresholds once. Calculate must not rewrite them
// while early workers are still classifying objects.
void CRender::update_visibility_thresholds()
{
    // Transfer to global space to avoid deep pointer access
    float fov_factor = _sqr(90.f / Device.fFOV);
    g_fSCREEN = float(Device.Real_Width * Device.Real_Height) * fov_factor * (EPS_S + ps_r__LOD);
    GMBase.tree_lod_distance = 0.f;
    const float scale = early.active ? early.tree_lod_scale : ps_r4_tree_lod_distance_scale;
    if (scale > 0.f)
    {
        const auto& camera = early.active ? *early.camera : Device.CurrentCameraFrame();
        // Keep close trees and extend the mesh range when zooming in.
        if (camera.far_plane > 0.f && camera.fov > 0.f)
            GMBase.tree_lod_distance = std::max(50.f, camera.far_plane * scale) * std::max(1.f, 60.f / camera.fov);
    }
    set_visibility_thresholds();
}

static bool can_start_early()
{
    if (!ps_r2_mt_visibility_early || !ps_r2_mt_calculate || !ps_r2_mt_visibility_overlap ||
        !psDeviceFlags.test(rsDrawStatic) || PortalTraverseDbg_Enabled() ||
        !Device.b_is_Active || Device.dwPrecacheFrame || Device.Paused() ||
        Device.m_SecondViewport.IsSVPActive() ||
        !g_pGameLevel || !g_pGameLevel->bReady || !g_hud || !g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
        return false;
    const auto menu = g_pGamePersistent->m_pMainMenu;
    return !menu || !menu->IsActive();
}

void CRender::StartEarlyVisibility()
{
    if (!Device.seqFrame.in_process || early.active || early.frame == Device.dwFrame ||
        !b_loaded || m_bFirstFrameAfterReset || !can_start_early())
        return;

    PROF_EVENT("Early visibility: launch", PROF_CAT(Visibility));
    const auto& eye = Device.vCameraPosition;
    early.sector = pLastSector;
    if (!vLastCameraPos.similar(eye, EPS_S))
    {
        if (auto sector = static_cast<CSector*>(detectLastSector(eye)))
            early.sector = sector;
    }
    if (!early.sector)
        return;

    early.camera = &Device.StageCameraFrame();
    early.frame = early.camera->frame;
    early.lod = ps_r__LOD;
    early.tree_lod_scale = ps_r4_tree_lod_distance_scale;
    early.active = true;
    early.sorted = false;
    early.grass = Details && ps_r2_ls_flags.test(R2FLAG_EXP_MT_CALC) &&
                  psDeviceFlags.test(rsDetails) && Details->m_frame_rendered.load(std::memory_order_acquire) + 1 == Device.dwFrame;
    update_visibility_thresholds();
    early.record = can_record_early();
    if (early.record)
    {
        early.workers = ps_r2_mt_render_static_workers;
        early.adaptive = ps_r2_mt_render_static_adaptive;
        early.constants.capture(*early.camera);
        early.detail_range = r__dtex_range;
        early.prev_wind = Device.wind_anim_saved;
        scene_plan = {};
        early.prepared.reset();
    }
    GMBase.set_phase(PHASE_NORMAL);
    early.traversed.reset();
    early.statics.run([this, sort = ps_r2_mt_render && ps_r2_mt_render_static]
                      {
                          {
                              PROF_EVENT("Early visibility: static", PROF_CAT(Visibility));
                              const auto& camera = *early.camera;
                              HOM.RenderView(camera.eye, camera.transform);
                              // The traversal APIs take mutable references. Keep the shared snapshot read-only.
                              Fmatrix transform = camera.transform;
                              Fvector origin = camera.eye;
                              CFrustum view;
                              view.CreateFromMatrix(transform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
                              GMBase.staged_view = &camera;
                              GMBase.traverse(early.sector, view, origin, transform);
                              early.traversed.set();
                              GMBase.r_dsgraph_capture_static();
                              GMBase.staged_view = nullptr;
                              auto& queue = GMBase.RGraph.mapStaticPasses[0][0];
                              if (sort && queue.size() >= MinStaticPackets)
                              {
                                  CDSGraphManager::sort_render_queue(queue);
                                  early.sorted = true;
                              }
                          }
                          if (early.record)
                              record_early_static();
                      });
    if (early.grass)
        early.details.run([this]
                          {
                              PROF_EVENT("Early visibility: grass", PROF_CAT(Visibility));
                              Details->PrepareEarlyVisibility();
                          });

    if (ps_r2_mt_render_sun_early && ps_r2_mt_render && early_textures_safe())
        start_early_sun();
}

bool CRender::early_view_matches() const
{
    if (m_bFirstFrameAfterReset || !can_start_early() || early.lod != ps_r__LOD ||
        early.tree_lod_scale != ps_r4_tree_lod_distance_scale || !Device.IsCameraFrameCurrent(*early.camera))
        return false;

    if (!early.record)
        return true;
    if (!can_record_early() || early.workers != ps_r2_mt_render_static_workers ||
        early.adaptive != ps_r2_mt_render_static_adaptive || early.detail_range != r__dtex_range)
        return false;

    StaticFrame current;
    current.capture(*early.camera);
    return !memcmp(&early.constants, &current, sizeof(current)) &&
           !memcmp(&early.prev_wind, &Device.wind_anim_prev, sizeof(Fvector4));
}

void CRender::CancelEarlyVisibility()
{
    if (!early.active)
        return;
    PROF_EVENT("Early visibility: discard", PROF_CAT(Visibility));
    if (early_sun.active && !m_sun_pending)
        discard_early_sun();
    early.statics.wait();
    if (early.record)
        discard_early_static();
    if (early.grass)
    {
        early.details.wait();
        Details->InvalidateVisibility();
    }
    HOM.InvalidateView();
    GMBase.clear_scene();
    early.active = false;
}
#endif

void CRender::calculate_main()
{
    PROF_EVENT("calculate_main");
    Device.Statistic->RenderCALC.Begin();

#if RENDER == R_R4
    if (early.active)
    {
        // The static task owns traversal. Dynamic capture only reads its frustums.
        {
            PROF_EVENT("Early visibility: join traversal", PROF_CAT(Visibility));
            early.traversed.wait();
        }
        GMBase.r_dsgraph_capture_dynamic();
        GMBase.r_dsgraph_capture_hud();
    }
    else
#endif
    {
        GMBase.set_phase(PHASE_NORMAL);
        GMBase.traverse(pLastSector, ViewBase, Device.vCameraPosition, Device.mFullTransform);
        GMBase.r_dsgraph_capture_main(o.mt_calculate && ps_r2_mt_visibility_overlap);
    }

    Device.Statistic->RenderCALC.End();
}

void CRender::wait_main_calculation()
{
    PROF_EVENT("Main visibility: join task", PROF_CAT(Visibility));
    main_calculate_task.wait();
}

void CRender::wait_sun_calculation()
{
    PROF_EVENT("Sun: join task", PROF_CAT(Rendering));
    sun_calculate_task.wait();
#if RENDER == R_R4
    if (m_sun_pending)
        early_sun.active = false;
#endif
}

#if RENDER == R_R3 || RENDER == R_R4
void CRender::wait_rain_calculation()
{
    PROF_EVENT("Rain: join task", PROF_CAT(Rendering));
    rain_calculate_task.wait();
}
#endif

void CRender::wait_calculation_tasks()
{
    wait_main_calculation();
    wait_sun_calculation();
#if RENDER == R_R3 || RENDER == R_R4
    wait_rain_calculation();
#endif
}

void CRender::discard_calculations()
{
#if RENDER == R_R4
    // A skipped scene never prepares grass. Release the cascade
    // workers before joining them and discard their unfinished command lists.
    m_cancel_sun_details.store(true, std::memory_order_release);
    m_detail_frame_ready.set();
#endif
    wait_calculation_tasks();
#if RENDER == R_R4
    CancelEarlyVisibility();
    m_sun_recording = SunRecording::Pending;
#endif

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
        for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
        {
#if RENDER == R_R4
            // A discarded recording never updated the shadow map on the GPU.
            m_sun_frame[cascade_ind] = 0;
#endif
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

void CRender::clear_level_graphs()
{
    discard_calculations();
    GMBase.clear<true>();
    DSGraphPool.reset_all<true>();
    GMUI3D.clear<true>();
    LP_normal.clear();
    LP_pending.clear();

    // Externally owned lights and their point-light faces can outlive the level.
    for (light* L : v_all_lights)
        L->clear_level_cache<true>();

#if RENDER == R_R4
    std::fill(std::begin(m_sun_frame), std::end(m_sun_frame), 0u);
#endif
}

void CRender::Calculate()
{
#if RENDER == R_R4
    // Discard before initializing the bus mask since clear_scene resets it.
    if (early.active && !early_view_matches())
        CancelEarlyVisibility();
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
    VERIFY(m_sun_recording == SunRecording::Pending);
    m_cancel_sun_details.store(false, std::memory_order_release);
    m_detail_frame_ready.reset();
#endif
#if RENDER == R_R3 || RENDER == R_R4
    VERIFY(!m_rain_pending);
    m_rain_pending = false;
#endif

#if RENDER == R_R4
    if (!early.active)
        update_visibility_thresholds();
#else
    float fov_factor = _sqr(90.f / Device.fFOV);
    IRender_Target* T = getTarget();
    CBackend& imm_cmd_list = RCache;
    g_fSCREEN = float(T->get_width(imm_cmd_list) * T->get_height(imm_cmd_list)) * fov_factor * (EPS_S + ps_r__LOD);
    set_visibility_thresholds();
#endif

    o.mt_calculate = ps_r2_mt_calculate > 0;
#if RENDER == R_R4
    o.mt_render = ps_r2_mt_render > 0;
#endif

    // Detect camera-sector
    if (!vLastCameraPos.similar(Device.vCameraPosition, EPS_S))
    {
#if RENDER == R_R4
        CSector* pSector = early.active ? early.sector : static_cast<CSector*>(detectLastSector(Device.vCameraPosition));
#else
        CSector* pSector = (CSector*)detectLastSector(Device.vCameraPosition);
#endif
        if (pSector && (pSector != pLastSector))
            g_pGamePersistent->OnSectorChanged(translateSector(pSector));

        if (0 == pSector)
            pSector = pLastSector;
        pLastSector = pSector;
        vLastCameraPos.set(Device.vCameraPosition);
    }

    Lights.Update();

    const bool menu_pp = g_pGamePersistent ? g_pGamePersistent->OnRenderPPUI_query() : false;
    IMainMenu* main_menu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : nullptr;
    const bool skip_scene = main_menu ? main_menu->CanSkipSceneRendering() : false;
    if (menu_pp || !(g_pGameLevel && g_hud) || skip_scene || m_bFirstFrameAfterReset)
    {
#if RENDER == R_R4
        CancelEarlyVisibility();
#endif
        return;
    }

#if RENDER == R_R4
    // A setting can change after the actor launched the capture. Join before
    // eviction touches textures referenced by early shadow packets.
    if (early_sun.active && !early_textures_safe())
        discard_early_sun();

    // Eviction must finish before shadow workers check and bind this frame's textures.
    if (ps_r__tex_evict_enabled)
    {
        // Check on scan boundaries only. Never write back to the console setting.
        const bool normal = Device.dwFrame % u32(ps_r__tex_evict_interval) == 0;
        const bool extra = !normal && Device.dwFrame % 60 == 0 && ps_r__tex_evict_interval > 60 &&
                           TextureBudget::Enabled() && TextureBudget::FastScan();
        if (normal || extra)
            dxRenderDeviceRender::Instance().Resources->EvictStalledTextures();
    }

    // Publish the wind values before any shadow workers can render the same trees.
    FTreeVisual::update_wind();
#endif
    ViewBase.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
#if RENDER == R_R4
    PROF_TAG("Early visibility accepted", u32(early.active));
    // Shadow consumers must also see a completed raster, even if the early task was delayed.
    if (early.frame == Device.dwFrame)
        HOM.RenderView(Device.vCameraPosition, Device.mFullTransform);
    else
#endif
        HOM.MT_RENDER();

    if (o.mt_calculate)
    {
        static DWORD this_thread_id = 0;
        this_thread_id = GetCurrentThreadId();
        main_calculate_task.run([this]
                                {
                                    if (this_thread_id != GetCurrentThreadId())
                                    {
                                        PROF_THREAD("X-Ray PPL Thread")
                                    }
                                    calculate_main();
                                });
    }
    else
        calculate_main();

    // Submit and join each persistent PPL group on the main thread. Starting
    // a second group from changing worker contexts makes its wait grow over time.
    const auto schedule_shadow = [this](xr_task_group& task, bool record_async, auto calculate, auto record)
    {
        const bool calculate_async = o.mt_calculate;
        if (!calculate_async)
            calculate();

        if (calculate_async || record_async)
        {
            task.run([calculate, record, calculate_async, record_async, caller = GetCurrentThreadId()]
                     {
                         if (caller != GetCurrentThreadId())
                         {
                             PROF_THREAD("X-Ray PPL Thread")
                         }
                         if (calculate_async)
                             calculate();
                         if (record_async)
                             record();
                     });
        }
    };

    Fcolor sun_color = ((light*)Lights.sun_adapted._get())->color;
    bool calculate_sun =
        ps_r2_ls_flags.test(R2FLAG_SUN) &&
        (u_diffuse2s(sun_color.r, sun_color.g, sun_color.b) > EPS) &&
        !o.sunstatic;
#if RENDER == R_R4
    calculate_sun = calculate_sun && !Core.ParamsData.test(ECoreParams::r4_dev);
    if (early_sun.active && (!calculate_sun || !o.mt_render || !ps_r2_mt_render_sun_early || !early_sun_matches()))
        discard_early_sun();
    PROF_TAG("Early sun accepted", u32(early_sun.active));
#endif

    if (calculate_sun)
    {
        m_sun_pending = true;
#if RENDER == R_R4
        // Without arrays, each cascade submits its list during recording.
        const bool record_async = o.mt_render && o.support_rt_arrays && ps_r2_mt_render_sun_task;
        if (record_async)
            m_sun_recording = SunRecording::Async;
#else
        const bool record_async = false;
#endif
        schedule_shadow(sun_calculate_task, record_async, [this]
                        {
                            calculate_sun_cascades();
                        },
                        [this]
                        {
                            render_sun_cascades();
                        });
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
            DSGraphPool.allocate_shadow_context(m_rain_context,
                                                u32(0), u32(STYPE_RENDERABLE),
                                                {true, false, false, false, true, false, false}, PHASE_SMAP);
            m_rain_pending = true;
#if RENDER == R_R4
            const bool record_async = o.mt_render;
            const auto record_rain = [this]
            {
                // Leave the whole queue for sync_rain() if a texture needs the render thread.
                if (DSGraphPool.get_context(m_rain_context).shadow_textures_ready)
                    render_rain();
            };
#else
            const bool record_async = false;
            const auto record_rain = []
            {
            };
#endif
            schedule_shadow(rain_calculate_task, record_async, [this]
                            {
                                calculate_rain();
                            },
                            record_rain);
        }
    }
#endif
}
