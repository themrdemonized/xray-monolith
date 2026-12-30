#include "stdafx.h"
#include "../../xrEngine/igame_persistent.h"
#include "../xrRender/FBasicVisual.h"
#include "../../xrEngine/customhud.h"
#include "../../xrEngine/xr_object.h"
#include "../xrRender/SkeletonCustom.h"
#include "../../xrParticles/ParticlesAsyncManager.h"

#include "../xrRender/QueryHelper.h"

#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRenderDX10/dx10GpuTimeline.h"
#include "r4_scene.h"

namespace
{
    bool ui_3d_icon_atlas_active = false;
    Fmatrix ui_3d_icon_project_saved;
    Fmatrix ui_3d_icon_full_transform_saved;
}

#if XRCORE_PROFILER == PROFILER_OPTICK
// Tag each lighting scope separately. A shadowed point light can contribute
// six entries, and a pending query can still use its previous visible result.
static void tag_light_pass(const CRender::_stats& before, const CRender::_stats& after)
{
    PROF_TAG("light pass queries polled", after.light_queries_polled - before.light_queries_polled);
    PROF_TAG("light pass queries not ready", after.light_queries_not_ready - before.light_queries_not_ready);
    PROF_TAG("light pass shadowed in", after.ls_shadowed_in - before.ls_shadowed_in);
    PROF_TAG("light pass shadowed visible", after.ls_shadowed_after_vis - before.ls_shadowed_after_vis);
    PROF_TAG("light pass shadowed rendered", after.ls_shadowed_rendered - before.ls_shadowed_rendered);
    PROF_TAG("light pass shadow atlases", after.s_used - before.s_used);
    PROF_TAG("light pass shadow maps", after.s_merged - before.s_merged);
    PROF_TAG("light pass unshadowed points in", after.ls_unshadowed_point_in - before.ls_unshadowed_point_in);
    PROF_TAG("light pass unshadowed points rendered", after.ls_unshadowed_point_rendered - before.ls_unshadowed_point_rendered);
    PROF_TAG("light pass unshadowed spots in", after.ls_unshadowed_spot_in - before.ls_unshadowed_spot_in);
    PROF_TAG("light pass unshadowed spots rendered", after.ls_unshadowed_spot_rendered - before.ls_unshadowed_spot_rendered);
}
#endif

void CRender::RenderMenu()
{
    Device.dwWidth = Device.Target_Width;
    Device.dwHeight = Device.Target_Height;
    PIX_EVENT(render_menu);
    //	Globals
    RCache.set_CullMode(CULL_CCW);
    RCache.set_Stencil(FALSE);
    RCache.set_ColorWriteEnable();

    // Main Render
    {
        Target->u_setrt(RCache, RImplementation.o.ssfx_core ? Target->rt_sceneAA : Target->rt_Generic_0, 0, 0, HW.pBaseZB); // LDR RT
        g_pGamePersistent->OnRenderPPUI_main();                                                                             // PP-UI
    }

    // Distort
    {
        FLOAT ColorRGBA[4] = {127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f};
        Target->u_setrt(RCache, Target->rt_Generic_1, 0, 0, HW.pBaseZB); // Now RT is a distortion mask
        RCache.ClearRT(Target->rt_Generic_1->pRT, ColorRGBA);
        g_pGamePersistent->OnRenderPPUI_PP(); // PP-UI
    }

    // Actual Display
    Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, HW.pBaseRT, NULL, NULL, HW.pBaseZB);
    RCache.set_Shader(Target->s_menu);
    RCache.set_Geometry(Target->g_menu);

    Fvector2 p0, p1;
    u32 Offset;
    auto C = color_rgba(255, 255, 255, 255);
    float _w = float(Device.dwWidth);
    float _h = float(Device.dwHeight);
    float d_Z = EPS_S;
    float d_W = 1.f;
    p0.set(.5f / _w, .5f / _h);
    p1.set((_w + .5f) / _w, (_h + .5f) / _h);

    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, Target->g_menu->vb_stride, Offset);
    pv->set(EPS, float(_h + EPS), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(EPS, EPS, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(_w + EPS), float(_h + EPS), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(_w + EPS), EPS, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, Target->g_menu->vb_stride);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

extern u32 g_r;
extern int ps_r2_mt_render_details;

// Recording lives entirely inside Render(), after all skipped-frame exits.
// Both paths draw after light queries. Only MT rendering records a command list.
namespace
{
    struct MainDetailPass
    {
        CBackend* commands = nullptr;
        u32 submitted = 0;
        bool async = false;
        bool immediate_pending = false;

        void record(CRender& renderer)
        {
            PROF_EVENT("Details: record", PROF_CAT(Rendering));
            // Both recordings only read the prepared frame and upload to their own buffers.
            const bool visible = renderer.Details->PrepareFrame();
            renderer.m_detail_frame_ready.set();
            if (!visible)
                return;

            PIX_EVENT_CTX(*commands, DEFER_DETAILS);
            renderer.Target->bind_scene_targets(*commands);
            renderer.rmNormal(*commands);
            submitted = renderer.Details->Render(*commands, CRender::PHASE_NORMAL);
        }

        void start(CRender& renderer)
        {
            if (!renderer.Details || !renderer.Details->BeginFrame())
            {
                // No recording task will run to release a waiting cascade.
                renderer.m_detail_frame_ready.set();
                return;
            }

            if (!renderer.o.mt_render)
            {
                immediate_pending = true;
                PROF_TAG("Details async", 0u);
                PROF_TAG("Details context", CHW::IMM_CTX_ID);
                return;
            }

            // submit/discard invalidate the backend and reset its context ID.
            commands = &renderer.detail_cmd_list;
            commands->context_id = RenderContext::DetailContext;
            commands->stat = {};
            const auto& camera = renderer.get_imm_command_list().xforms;
            commands->set_xform_view(camera.m_v);
            commands->set_xform_project(camera.m_p);
            commands->set_xform_world_prev(Fidentity);
            commands->set_xform_view_prev(camera.m_v_prev);
            commands->set_xform_project_prev(camera.m_p_prev);

            async = ps_r2_mt_render_details && renderer.Details->CanRecordAsync();
            PROF_TAG("Details async", static_cast<u32>(async));
            PROF_TAG("Details context", commands->context_id);
            if (async)
            {
                renderer.detail_render_task.run([this, &renderer, caller = GetCurrentThreadId()]
                                                {
                                                    if (caller != GetCurrentThreadId())
                                                    {
                                                        PROF_THREAD("X-Ray PPL Thread")
                                                    }
                                                    record(renderer);
                                                });
            }
        }

        void finish_recording(CRender& renderer)
        {
            if (async)
            {
                PROF_EVENT("Details: join task", PROF_CAT(Rendering));
                renderer.detail_render_task.wait();
            }
            else if (commands)
                record(renderer);
        }

        void draw_immediate(CRender& renderer, CBackend& immediate)
        {
            // The second scene pass has restored the G-buffer and anisotropy.
            Device.Statistic->RenderDUMP_DT_Count = 0;
            if (!renderer.Details->PrepareFrame())
                return;

            PIX_EVENT_CTX(immediate, DEFER_DETAILS);
            renderer.rmNormal(immediate);
            immediate.set_xform_world_prev(Fidentity);
            Device.Statistic->RenderDUMP_DT_Count = renderer.Details->Render(immediate, CRender::PHASE_NORMAL);
            renderer.Target->bind_scene_targets(immediate);
        }

        void submit(CRender& renderer, CBackend& immediate)
        {
            if (!commands)
                return;

            PROF_EVENT("Details: submit", PROF_CAT(Rendering));
            Device.Statistic->RenderDUMP_DT_Count = submitted;
            if (submitted)
            {
                commands->submit();

                // ExecuteCommandList(FALSE) reset the immediate pipeline. The next
                // phase_scene_begin restores G-buffer targets and stencil state.
                immediate.Invalidate();
                immediate.set_xform_world(Fidentity);
                immediate.set_xform_view(Device.mView);
                immediate.set_xform_project(Device.mProject);
                renderer.rmNormal(immediate);
            }
            else
                commands->discard();
            commands = nullptr;
        }
    };
} // namespace

void CRender::record_early_static()
{
    // Parallel recording is scoped to the producer, including on cancellation.
    MainScenePass scene(*this);
    scene.record_early();
}

void CRender::discard_early_static()
{
    for (u32 i = 0; i < scene_plan.workers; ++i)
        if (scene_plan.ranges[i].early)
            scene_static_cmd_lists[i].discard();
    scene_plan = {};
}

void CRender::Render()
{
    PIX_EVENT_C(CRender_Render, dx10_marker_frame);
    dx10_annotate_frame();

    rmNormal(RCache);

    IMainMenu* pMainMenu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : 0;
    bool bMenu = pMainMenu ? pMainMenu->CanSkipSceneRendering() : false;

    if (!(g_pGameLevel && g_hud) || bMenu)
    {
        discard_calculations();
        Device.dwWidth = Device.Target_Width;
        Device.dwHeight = Device.Target_Height;
        Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, HW.pBaseRT, NULL, NULL, HW.pBaseZB);
        return;
    }

    if (m_bFirstFrameAfterReset)
    {
        discard_calculations();
        Device.dwWidth = Device.Target_Width;
        Device.dwHeight = Device.Target_Height;
        UpdateSSFXTerrain_Textures = true;

        for (light* L : v_all_lights) //critical!!!
            L->m_moving_frames = 0;

        m_bFirstFrameAfterReset = false;
        return;
    }

    //.	VERIFY					(g_pGameLevel && g_pGameLevel->pHUD);

    // With early visibility the static queue has its own producer. The dynamic
    // task can finish while the static lists are being recorded.
    if (early.active)
    {
        PROF_EVENT("Early visibility: join static", PROF_CAT(Visibility));
        if (early.record)
            early.prepared.wait();
        else
            early.statics.wait();
    }
    else
        wait_main_calculation();
    PROF_TAG("DX11 MT rendering", u32(o.mt_render));
    CBackend& cmd_list = RCache;
    Target->phase_bus(ShaderBus::stage_frame);

    Target->phase_scene_prepare();

    //******* Main calc - DEFERRER RENDERER
    /*if (RImplementation.o.ssfx_core) // SSS23: DEPRECATED
    {
        // HUD Masking rendering
        FLOAT ColorRGBA[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        RCache.ClearRT(Target->rt_ssfx_hud->pRT, ColorRGBA);

        Target->u_setrt(RCache, Target->rt_ssfx_hud, NULL, NULL, HW.pBaseZB);
        r_dsgraph_render_hud(true);

        // Reset Depth
        RCache.ClearZB(HW.pBaseZB, 1.0f);
    }*/

    if (RImplementation.o.ssfx_motionvectors)
    {
        PIX_EVENT(DEFER_SKY_MVECTORS);
        Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, 0, 0, Target->rt_ssfx_motion_vectors->pRT, 0);

        FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        RCache.ClearRT(Target->rt_ssfx_motion_vectors->pRT, ColorRGBA);

        RCache.set_Stencil(FALSE);
        g_pGamePersistent->Environment().RenderSky(true);

        dxRenderDeviceRender::Instance().Index.Flush();
        dxRenderDeviceRender::Instance().Vertex.Flush();

        RCache.set_xform_world(Fidentity);
    }

    if (ps_r2_ls_flags.test(R2FLAG_TERRAIN_PREPASS))
    {
        Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, NULL, NULL, NULL, !RImplementation.o.dx10_msaa ? HW.pBaseZB : Target->rt_MSAADepth->pZRT);
    }

    MainDetailPass details;
    //******* Main render :: PART-0	-- first
    {
        PIX_EVENT_C(DEFER_PART0_SPLIT, dx10_marker_gbuffer);
        // level, SPLIT
        Target->phase_scene_begin();
        details.start(*this);
        MainScenePass scene(*this);
        const bool split = scene.start(early.active && early.sorted);
        if (early.active)
            wait_main_calculation();
        scene.render(split);

        if (RImplementation.o.ssfx_ice)
        {
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(RImplementation.Target->rt_ssfx_temp->pSurface, RImplementation.Target->rt_Color->pSurface);
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(RImplementation.Target->rt_ssfx_accum->pSurface, RImplementation.Target->rt_Position->pSurface);
            RImplementation.GMBase.r_dsgraph_render_water();
        }

        details.finish_recording(*this);
        if (early.active)
        {
            if (early.grass)
                early.details.wait();
            early.active = false;
        }
        Target->disable_aniso();
    }

    //  Redotix99: for 3D Shader Based Scopes
    if (scope_3D_fake_enabled)
    {
        PIX_EVENT(DEFER_SCOPE_ZB_COPY);
        ID3D11Resource* zbuffer_res;
        HW.pBaseZB->GetResource(&zbuffer_res);
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(RImplementation.Target->rt_tempzb->pSurface, zbuffer_res);
        _RELEASE(zbuffer_res);
    }

    if (RImplementation.o.dx10_msaa)
        RCache.set_ZB(RImplementation.Target->rt_MSAADepth->pZRT);

    {
        PIX_EVENT(DEFER_TEST_LIGHT_VIS);
        //******* Occlusion testing of volume-limited light-sources
        Target->phase_occq();
        LP_normal.clear();
        LP_pending.clear();
        GMBase.r_dsgraph_capture_lights();
    }

    //******* Main render :: PART-1 (second)
    {
        PIX_EVENT_C(DEFER_PART1_SPLIT, dx10_marker_gbuffer);
        // level
        details.submit(*this, cmd_list);
        Target->phase_scene_begin();
        if (details.immediate_pending)
            details.draw_immediate(*this, cmd_list);
        if (o.ssfx_core)
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(Target->rt_Accumulator->pSurface, Target->rt_Position->pSurface);
        GMBase.r_dsgraph_render_hud();
        GMBase.r_dsgraph_render_lods(true, true);
        Target->phase_scene_end();
        if (GMBase.bus_mask_runs())
            GMBase.r_dsgraph_render_bus_mask();
    }

    // Wall marks
    if (Wallmarks)
    {
        PIX_EVENT(DEFER_WALLMARKS);
        Target->phase_wallmarks();

        Wallmarks->Render(); // wallmarks has priority as normal geometry
    }

    // full screen pass to mark msaa-edge pixels in highest stencil bit
    if (RImplementation.o.dx10_msaa)
    {
        PIX_EVENT(MARK_MSAA_EDGES);
        Target->mark_msaa_edges();
    }

    if (RImplementation.o.ssfx_core)
    {
        Target->phase_ssfx_special_pos();

        if (RImplementation.o.ssfx_terrain && UpdateSSFXTerrain_Textures)
        {
            UpdateSSFXTerrain_Textures = false;
            Target->phase_ssfx_build_terrain();
        }
    }

    //	TODO: DX10: Implement DX10 rain.
    if (m_rain_pending)
    {
        PIX_EVENT(DEFER_RAIN);
        sync_rain();
    }

    Target->phase_bus(ShaderBus::stage_gbuffer);

    {
        // Save previus and current matrices
        {
            static Fmatrix mm_saved_viewproj, mm_prev_to_cur;

            if (!Device.m_SecondViewport.IsSVPFrame())
            {
                Target->Matrix_previous.mul(mm_saved_viewproj, Device.mInvView);
                Target->Matrix_current.set(Device.mProject);
                mm_saved_viewproj.set(Device.mFullTransform);

                Fmatrix inv_prev;
                inv_prev.invert(mm_prev_to_cur);
                mm_prev_to_cur.mul_43(Device.mView, inv_prev);
                Target->Matrix_Prev_to_Cur.set(mm_prev_to_cur);

                mm_prev_to_cur.set(Device.mView);
            }
        }

        if (RImplementation.o.ssfx_sss && !Device.m_SecondViewport.IsSVPFrame())
        {
            static bool sss_rendered, sss_extended_rendered;

            // SSS Shadows
            if (ps_ssfx_sss_quality.z > 0)
            {
                PIX_EVENT(phase_ssfx_sss);
                Target->phase_ssfx_sss();
                sss_rendered = true;
            }
            else
            {
                if (sss_rendered) // Clear buffer
                {
                    sss_rendered = false;
                    FLOAT ColorRGBA[4] = {1, 1, 1, 1};
                    RCache.ClearRT(Target->rt_ssfx_sss->pRT, ColorRGBA);
                }
            }

            if (ps_ssfx_sss_quality.w > 0)
            {
                // Extra lights
                PIX_EVENT(phase_ssfx_sss_ext);
                Target->phase_ssfx_sss_ext(RImplementation.LP_normal);
                sss_extended_rendered = true;
            }
            else
            {
                if (sss_extended_rendered) // Clear buffer
                {
                    sss_extended_rendered = false;
                    FLOAT ColorRGBA[4] = {1, 1, 1, 1};
                    RCache.ClearRT(Target->rt_ssfx_sss_tmp->pRT, ColorRGBA);
                }
            }
        }
    }

    // Directional light - fucking sun
    if (m_sun_pending) //bSUN && Device.dwFrame & 1 --Delayed sun update. Worth to check it in future
    {
        PIX_EVENT_C(DEFER_SUN, dx10_marker_lights);
        RImplementation.stats.l_visible++;
        sync_sun_cascades();
        Target->increment_light_marker(cmd_list);
        Target->accum_direct_blend(cmd_list);
    }

    {
        PIX_EVENT_C(DEFER_SELF_ILLUM, dx10_marker_lights);
        Target->phase_accumulator(cmd_list);
        // Render emissive geometry, stencil - write 0x0 at pixel pos
        cmd_list.set_xform_project(Device.mProject);
        cmd_list.set_xform_view(Device.mView);
        // Stencil - write 0x1 at pixel pos -
        if (!RImplementation.o.dx10_msaa)
            cmd_list.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x01, 0xff, 0xff, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE,
                                 D3DSTENCILOP_KEEP);
        else
            cmd_list.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x01, 0xff, 0x7f, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE,
                                 D3DSTENCILOP_KEEP);
        //RCache.set_Stencil				(TRUE,D3DCMP_ALWAYS,0x00,0xff,0xff,D3DSTENCILOP_KEEP,D3DSTENCILOP_REPLACE,D3DSTENCILOP_KEEP);
        cmd_list.set_CullMode(CULL_CCW);
        cmd_list.set_ColorWriteEnable();
        GMBase.r_dsgraph_render_emissive(RImplementation.o.ssfx_bloom ? false : true);
    }

    if (RImplementation.o.ssfx_bloom)
    {
        PIX_EVENT(DEFER_EMISSIVE_BLOOM);
        // Render Emissive on `rt_ssfx_bloom_emissive`
        FLOAT ColorRGBA[4] = {0, 0, 0, 0};
        RCache.ClearRT(Target->rt_ssfx_bloom_emissive->pRT, ColorRGBA);
        Target->u_setrt(RCache, Target->rt_ssfx_bloom_emissive, NULL, NULL, !RImplementation.o.dx10_msaa ? HW.pBaseZB : Target->rt_MSAADepth->pZRT);
        // Keep regular HUD geometry out of the emissive target. It is already
        // present in the scene texture sampled by the bloom build pass; drawing it
        // here again treats every strict-sorted HUD surface as an emissive source.
        GMBase.r_dsgraph_render_emissive(true, false);
    }

#if XRCORE_PROFILER == PROFILER_OPTICK
    _stats before_lights = stats;
#endif
    // Lighting, non dependant on OCCQ
    {
        PIX_EVENT_C(DEFER_LIGHT_NO_OCCQ, dx10_marker_lights);
        Target->phase_accumulator(cmd_list);
        render_lights(cmd_list, LP_normal);
#if XRCORE_PROFILER == PROFILER_OPTICK
        tag_light_pass(before_lights, stats);
        before_lights = stats;
#endif
    }

    // Lighting, dependant on OCCQ
    {
        PIX_EVENT_C(DEFER_LIGHT_OCCQ, dx10_marker_lights);
        render_lights(cmd_list, LP_pending);
#if XRCORE_PROFILER == PROFILER_OPTICK
        tag_light_pass(before_lights, stats);
#endif
    }

    {
        if (RImplementation.o.ssfx_volumetric && RImplementation.o.advancedpp)
        {
            PIX_EVENT(phase_ssfx_volumetric_blur);
            Target->phase_ssfx_volumetric_blur();
        }
    }

    // Postprocess
    {
        PIX_EVENT_C(DEFER_LIGHT_COMBINE, dx10_marker_lights);
        Target->phase_combine();
    }

#if XRCORE_PROFILER == PROFILER_OPTICK
    // Device Begin resets these counters each frame, independently of rs_stats.
    PROF_TAG("lights visible", stats.l_visible);
    PROF_TAG("lights shadowed", stats.ls_shadowed_rendered);
    PROF_TAG("occlusion queries", stats.o_queries);
    PROF_TAG("occlusion culled", stats.o_culled);
    PROF_TAG("local light queries issued", stats.light_queries_issued);
    PROF_TAG("local light queries polled", stats.light_queries_polled);
    PROF_TAG("local light queries visible", stats.light_queries_visible);
    PROF_TAG("local light queries culled", stats.light_queries_culled);
    PROF_TAG("local light queries not ready", stats.light_queries_not_ready);
    PROF_TAG("local light queries failed", stats.light_queries_failed);
#endif
}
#include "../xrRender/CHudInitializer.h"

void CRender::RenderUI3DDirect()
{
    RCache.ClearZB(HW.pBaseZB, 1.0f, 0);

    RCache.set_Z(FALSE);
    RCache.set_RT(HW.pBaseRT, 0);
    GMUI3D.r_dsgraph_render_ui_3d();
}

bool CRender::GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution)
{
    if (!ps_r4_atlas || !Target || !Target->rt_ui_3d_icons)
        return false;
    width = Target->rt_ui_3d_icons->dwWidth;
    height = Target->rt_ui_3d_icons->dwHeight;
    resolution = clampr(ps_r4_atlas_resolution, 0.1f, 1.f);
    return true;
}

bool CRender::BeginUI3DIconAtlas()
{
    if (ui_3d_icon_atlas_active || !ps_r4_atlas || !Target || !Target->rt_ui_3d_icons)
        return false;

    ui_3d_icon_atlas_active = true;
    ui_3d_icon_project_saved = Device.mProject3DIcons;
    ui_3d_icon_full_transform_saved = Device.mFullTransform3DIcons;

    const u32 width = Target->rt_ui_3d_icons->dwWidth;
    const u32 height = Target->rt_ui_3d_icons->dwHeight;
    // Match the allocated atlas aspect ratio to keep model proportions intact.
    Device.mProject3DIcons.build_projection_ortho(UI_3D_ICON_ORTHO_HEIGHT * float(width) / float(height),
                                                  UI_3D_ICON_ORTHO_HEIGHT, UI_3D_ICON_NEAR_PLANE, UI_3D_ICON_FAR_PLANE);
    Device.mFullTransform3DIcons.mul(Device.mProject3DIcons, Device.mView);

    const ref_rt& raw = Target->rt_ui_3d_icons_raw_msaa ? Target->rt_ui_3d_icons_raw_msaa : Target->rt_ui_3d_icons_raw;
    Target->u_setrt(RCache, raw, nullptr, nullptr, Target->rt_ui_3d_icons_depth->pZRT);
    Target->set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), width, height);

    const float clear_color[4] = {0.f, 0.f, 0.f, 0.f};
    RCache.ClearRT(raw->pRT, clear_color);
    RCache.ClearZB(Target->rt_ui_3d_icons_depth->pZRT,
                   1.f, 0);
    return true;
}

void CRender::BeginUI3DIconAtlasItem()
{
    // The MT graph retains every submission, including repeated visuals in different cells.
}

void CRender::EndUI3DIconAtlas()
{
    if (!ui_3d_icon_atlas_active)
        return;

    RCache.set_Z(FALSE);
    GMUI3D.r_dsgraph_render_ui_3d();

    // The postprocess expects an ordinary Texture2D. Resolve the multisampled
    // model atlas after all cells have been rendered, before sampling it.
    Target->u_setrt(RCache, Target->rt_ui_3d_icons->dwWidth, Target->rt_ui_3d_icons->dwHeight,
                    nullptr, nullptr, nullptr, nullptr);
    if (Target->rt_ui_3d_icons_raw_msaa)
        HW.get_context(CHW::IMM_CTX_ID)->ResolveSubresource(Target->rt_ui_3d_icons_raw->pSurface, 0, Target->rt_ui_3d_icons_raw_msaa->pSurface, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    Target->phase_ui_3d_icons_postprocess();

    Device.mProject3DIcons = ui_3d_icon_project_saved;
    Device.mFullTransform3DIcons = ui_3d_icon_full_transform_saved;
    Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, HW.pBaseRT, nullptr, nullptr, HW.pBaseZB);
    Target->set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), float(Device.dwWidth), float(Device.dwHeight));
    RCache.set_Z(FALSE);
    ui_3d_icon_atlas_active = false;
}

void CRender::render_forward()
{
    //******* Main render - second order geometry (the one, that doesn't support deffering)
    //.todo: should be done inside "combine" with estimation of of luminance, tone-mapping, etc.
    {
        // level
        //	Igor: we don't want to render old lods on next frame.
        GMBase.r_dsgraph_render_static(1); // normal level, secondary priority
        CParticlesAsync::Wait();
        if (GMBase.bus_mask_runs())
            GMBase.r_dsgraph_bus_keep_forward();
        GMBase.r_dsgraph_render_dynamic(1);
        GMBase.fade_render();                  // faded-portals
        GMBase.r_dsgraph_render_sorted(false); // strict-sorted geoms
        if (GMBase.bus_mask_runs())
            GMBase.r_dsgraph_render_bus_forward();
        //g_pGamePersistent->Environment().RenderLast(); // rain/thunder-bolts

        // Item and camera attachment UI draws before the sorted HUD so nearer glass and the post chain cover it
        if (g_hud)
        {
            PROF_EVENT("render_hud", PROF_CAT(Rendering));
            if (g_hud->RenderActiveItemUIQuery())
                GMBase.r_dsgraph_render_hud_ui();
            if (g_hud->RenderCamAttachedUIQuery())
                GMBase.r_dsgraph_render_cam_ui();
        }

        GMBase.r_dsgraph_render_sorted_hud();
    }
}

// Redotix99: for 3D Shader Based Scopes
void CRender::render_Reticle()
{
    VERIFY(0 == GMBase.RGraph.mapHUDSorted.Distort.size() + GMBase.RGraph.mapStaticSorted.Distort.size() + GMBase.RGraph.mapDynamicSorted.Distort.size());

    GMBase.r_dsgraph_render_ScopeSorted();
}

void CRender::RenderToTarget(RRT target)
{
    PIX_EVENT(render_to_target);
    ref_rt* RT = nullptr;

    switch (target)
    {
    case rtPDA:
        RT = &Target->rt_ui_pda;
        break;
    case rtSVP:
        RT = &Target->rt_secondVP;
        break;
    default:
        Debug.fatal(DEBUG_INFO, "None or wrong Target specified: %i", target);
        break;
    }

    ID3DTexture2D* pBuffer = nullptr;
    HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (LPVOID*)&pBuffer);
    HW.get_context(CHW::IMM_CTX_ID)->CopyResource((*RT)->pSurface, pBuffer);
    pBuffer->Release();
}

u32 CRender::ScopeBegin(LPCWSTR name)
{
    return ps_r__gpu_timeline ? gpu_timeline::scope_begin(name) : gpu_timeline::no_scope;
}

void CRender::ScopeEnd(u32 scope)
{
    if (scope != gpu_timeline::no_scope)
        gpu_timeline::scope_end(scope);
}
