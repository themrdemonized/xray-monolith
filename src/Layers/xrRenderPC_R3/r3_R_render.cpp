#include "stdafx.h"
#include "../../xrEngine/igame_persistent.h"
#include "../xrRender/FBasicVisual.h"
#include "../../xrEngine/customhud.h"
#include "../../xrEngine/xr_object.h"
#include "../xrRender/SkeletonCustom.h"
#include "../../xrParticles/ParticlesAsyncManager.h"

#include "../xrRender/QueryHelper.h"

void CRender::RenderMenu()
{
    PIX_EVENT(render_menu);
    //	Globals
    RCache.set_CullMode(CULL_CCW);
    RCache.set_Stencil(FALSE);
    RCache.set_ColorWriteEnable();

    // Main Render
    {
        Target->u_setrt(RCache, Target->rt_Generic_0, 0, 0, HW.pBaseZB); // LDR RT
        g_pGamePersistent->OnRenderPPUI_main();                          // PP-UI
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

void CRender::Render()
{
    PIX_EVENT(CRender_Render);

    rmNormal(RCache);

    IMainMenu* pMainMenu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : 0;
    bool bMenu = pMainMenu ? pMainMenu->CanSkipSceneRendering() : false;

    if (!(g_pGameLevel && g_hud) || bMenu)
    {
        discard_calculations();
        Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, HW.pBaseRT, NULL, NULL, HW.pBaseZB);
        return;
    }

    if (m_bFirstFrameAfterReset)
    {
        discard_calculations();
        for (light* L : v_all_lights) //critical!!!
            L->m_moving_frames = 0;

        m_bFirstFrameAfterReset = false;
        return;
    }

    //.	VERIFY					(g_pGameLevel && g_pGameLevel->pHUD);

    wait_main_calculation();
    CBackend& cmd_list = RCache;
    Target->phase_bus(ShaderBus::stage_frame);

    Target->phase_scene_prepare();

    //******* Main calc - DEFERRER RENDERER
    if (ps_r2_ls_flags.test(R2FLAG_TERRAIN_PREPASS))
    {
        Target->u_setrt(RCache, Device.dwWidth, Device.dwHeight, NULL, NULL, NULL, !RImplementation.o.dx10_msaa ? HW.pBaseZB : Target->rt_MSAADepth->pZRT);
    }

    //******* Main render :: PART-0	-- first
    {
        PIX_EVENT(DEFER_PART0_SPLIT);
        // level, SPLIT
        Target->phase_scene_begin();
        GMBase.r_dsgraph_render_static(0);
        if (GMBase.bus_mask_runs())
            GMBase.r_dsgraph_bus_keep_xforms();
        GMBase.r_dsgraph_render_dynamic(0, !GMBase.bus_mask_runs());
        Target->disable_aniso();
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
        PIX_EVENT(DEFER_PART1_SPLIT);
        // level
        Target->phase_scene_begin();
        GMBase.r_dsgraph_render_hud();
        GMBase.r_dsgraph_render_lods(true, true);
        if (Details)
            Details->Render(cmd_list, GMBase.get_phase());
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

    //	TODO: DX10: Implement DX10 rain.
    if (m_rain_pending)
    {
        PIX_EVENT(DEFER_RAIN);
        sync_rain();
    }

    Target->phase_bus(ShaderBus::stage_gbuffer);

    // Directional light - fucking sun
    if (m_sun_pending)
    {
        PIX_EVENT(DEFER_SUN);
        RImplementation.stats.l_visible++;
        sync_sun_cascades();
        Target->increment_light_marker(cmd_list);
        Target->accum_direct_blend(cmd_list);
    }

    {
        PIX_EVENT(DEFER_SELF_ILLUM);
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
        GMBase.r_dsgraph_render_emissive();
    }

    // Lighting, non dependant on OCCQ
    {
        PIX_EVENT(DEFER_LIGHT_NO_OCCQ);
        Target->phase_accumulator(cmd_list);
        render_lights(cmd_list, LP_normal);
    }

    // Lighting, dependant on OCCQ
    {
        PIX_EVENT(DEFER_LIGHT_OCCQ);
        render_lights(cmd_list, LP_pending);
    }

    // Postprocess
    {
        Target->phase_bus(ShaderBus::stage_lighting);

        PIX_EVENT(DEFER_LIGHT_COMBINE);
        Target->phase_combine();
    }

    if (Details)
        Details->details_clear();

    if (g_hud)
    {
        if (g_hud->RenderActiveItemUIQuery())
            GMBase.r_dsgraph_render_hud_ui();
        if (g_hud->RenderCamAttachedUIQuery())
            GMBase.r_dsgraph_render_cam_ui();
    }
}
#include "../xrRender/CHudInitializer.h"

void CRender::RenderUI3DDirect()
{
    // Keep scene depth intact even when icons are drawn before the world finishes rendering.
    auto* saved_depth = RCache.get_ZB();
    auto* color_target = RCache.get_RT();
    ID3D10DepthStencilView* queried_depth = nullptr;
    const bool queried_color_target = !color_target;
    if (queried_color_target)
    {
        // A cache invalidation does not necessarily unbind the device's backbuffer.
        HW.pDevice->OMGetRenderTargets(1, &color_target, &queried_depth);
        if (!saved_depth)
            saved_depth = queried_depth;
        R_ASSERT(color_target);
        RCache.set_RT(color_target, 0);
    }

    ID3D10Resource* color_resource = nullptr;
    ID3D10Texture2D* color_texture = nullptr;
    color_target->GetResource(&color_resource);
    R_CHK(color_resource->QueryInterface(__uuidof(ID3D10Texture2D), (void**)&color_texture));
    _RELEASE(color_resource);
    D3D10_TEXTURE2D_DESC color_desc;
    color_texture->GetDesc(&color_desc);
    _RELEASE(color_texture);

    if (Target->ui_icons_depth_texture)
    {
        D3D10_TEXTURE2D_DESC desc;
        Target->ui_icons_depth_texture->GetDesc(&desc);
        if (desc.Width != color_desc.Width || desc.Height != color_desc.Height ||
            desc.SampleDesc.Count != color_desc.SampleDesc.Count ||
            desc.SampleDesc.Quality != color_desc.SampleDesc.Quality)
        {
            _RELEASE(Target->ui_icons_depth);
            _RELEASE(Target->ui_icons_depth_texture);
        }
    }
    if (!Target->ui_icons_depth_texture)
    {
        D3D10_TEXTURE2D_DESC desc = {};
        desc.Width = color_desc.Width;
        desc.Height = color_desc.Height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        desc.SampleDesc = color_desc.SampleDesc;
        desc.Usage = D3D10_USAGE_DEFAULT;
        desc.BindFlags = D3D10_BIND_DEPTH_STENCIL;
        R_CHK(HW.pDevice->CreateTexture2D(&desc, nullptr, &Target->ui_icons_depth_texture));
        R_CHK(HW.pDevice->CreateDepthStencilView(Target->ui_icons_depth_texture, nullptr, &Target->ui_icons_depth));
    }

    // Flush pending state before taking the snapshot; restore through the state manager.
    RCache.StateManager.Apply();
    ID3D10DepthStencilState* saved_state = nullptr;
    UINT saved_stencil_ref;
    HW.pDevice->OMGetDepthStencilState(&saved_state, &saved_stencil_ref);
    RCache.set_ZB(Target->ui_icons_depth);
    HW.pDevice->ClearDepthStencilView(Target->ui_icons_depth,
                                      D3D10_CLEAR_DEPTH | D3D10_CLEAR_STENCIL, 1.f, 0);
    RCache.set_Z(TRUE);
    GMUI3D.r_dsgraph_render_ui_3d();
    RCache.set_ZB(saved_depth);
    RCache.StateManager.SetDepthStencilState(saved_state);
    RCache.StateManager.SetStencilRef(saved_stencil_ref);
    RCache.StateManager.Apply();
    _RELEASE(saved_state);
    _RELEASE(queried_depth);
    if (queried_color_target)
        color_target->Release();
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
        g_pGamePersistent->Environment().RenderLast(); // rain/thunder-bolts
        GMBase.r_dsgraph_render_sorted_hud();
    }
}

void CRender::RenderToTarget(RRT target)
{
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

    ID3D10Texture2D* pBuffer = nullptr;
    HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D10Texture2D), (LPVOID*)&pBuffer);
    HW.pDevice->CopyResource((*RT)->pSurface, pBuffer);
    pBuffer->Release();
}
