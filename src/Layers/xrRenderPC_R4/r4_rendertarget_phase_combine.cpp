#include "stdafx.h"
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"

#include "../xrRender/dxEnvironmentRender.h"
extern Fvector4 ps_dev_param_8;
void bus_readback_capture(u32 source, ID3D11Resource* res);

#include "NGXWrapper.h"

#define STENCIL_CULL 0

void CRenderTarget::DoAsyncScreenshot()
{
    //	Igor: screenshot will not have postprocess applied.
    //	TODO: fox that later
    if (RImplementation.m_bMakeAsyncSS)
    {
        PIX_EVENT(async_screenshot);
        HRESULT hr;

        //	HACK: unbind RT. CopyResourcess needs src and targetr to be unbound.
        //u_setrt				( Device.dwWidth,Device.dwHeight,HW.pBaseRT,NULL,NULL,HW.pBaseZB);

        //ID3DTexture2D *pTex = 0;
        //if (RImplementation.o.dx10_msaa)
        //	pTex = rt_Generic->pSurface;
        //else
        //	pTex = rt_Color->pSurface;

        //HW.pDevice->CopyResource( t_ss_async, pTex );
        ID3DTexture2D* pBuffer;
        hr = HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D10Texture2D), (LPVOID*)&pBuffer);
        // TODO: this won't work in DX11 with HDR due to texture format incompat
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(t_ss_async, pBuffer);
        _RELEASE(pBuffer);

        RImplementation.m_bMakeAsyncSS = false;
    }
}

float hclip(float v, float dim)
{
    return 2.f * v / dim - 1.f;
}

void CRenderTarget::phase_combine()
{
    PIX_EVENT_C(phase_combine, dx10_marker_combine);

    bool ssfx_PrevPos_Requiered = false;

    //	TODO: DX10: Remove half poxel offset
    bool _menu_pp = g_pGamePersistent ? g_pGamePersistent->OnRenderPPUI_query() : false;
    bus_readback_capture(ShaderBus::readback_light, rt_Accumulator->pSurface);
    phase_bus(ShaderBus::stage_lighting);

    u32 Offset = 0;
    Fvector2 p0, p1;

    //*** exposure-pipeline
    if (Device.m_SecondViewport.IsSVPActive()) //--#SM+#-- +SecondVP+ Fix for screen flickering
    {
        if (t_LUM_src != rt_LUM_pool[0]->pTexture)
            t_LUM_src->surface_set(rt_LUM_pool[0]->pSurface);
        if (t_LUM_dest != rt_LUM_pool[1]->pTexture)
            t_LUM_dest->surface_set(rt_LUM_pool[1]->pSurface);
    }
    else
    {
        if (t_LUM_src != rt_LUM_pool[0]->pTexture)
            t_LUM_src->surface_set(rt_LUM_pool[0]->pSurface);
        if (t_LUM_dest != rt_LUM_pool[1]->pTexture)
            t_LUM_dest->surface_set(rt_LUM_pool[1]->pSurface);
    }

    if (RImplementation.o.ssao_hdao && RImplementation.o.ssao_ultra)
    {
        if (ps_r_ssao > 0)
        {
            PROF_EVENT("PHASE_AMBIENT_OCCLUSION", PROF_CAT(Rendering));
            PIX_EVENT(phase_hdao);
            phase_hdao();
        }
    }
    else
    {
        if (RImplementation.o.ssao_opt_data)
        {
            PIX_EVENT(phase_downsamp);
            phase_downsamp();
            //phase_ssao();
        }
        else if (RImplementation.o.ssao_blur_on)
        {
            PIX_EVENT(phase_ssao);
            phase_ssao();
        }
    }

    // Save previus and current matrices
    Fvector2 m_blur_scale;
    {
        static Fmatrix m_saved_viewproj;

        if (!Device.m_SecondViewport.IsSVPFrame())
        {
            static Fvector3 saved_position;
            Position_previous.set(saved_position);
            saved_position.set(Device.vCameraPosition);

            Matrix_previous.mul(m_saved_viewproj, Device.mInvView);
            Matrix_current.set(Device.mProject);
            m_saved_viewproj.set(Device.mFullTransform);
        }
        float scale = ps_r2_mblur / 2.f;
        m_blur_scale.set(scale, -scale).div(12.f);
    }

    {
        // Disable when rendering SecondViewport
        if (!Device.m_SecondViewport.IsSVPFrame())
        {
            // Always clear both scratch RTs: phase_ssfx_sss and phase_ssfx_ssr write full-res data into them,
            // while phase_ssfx_ao and phase_ssfx_il render into sub-viewports (w / ScaleFactor, h / ScaleFactor)
            // and sample across the sub-viewport boundary (and wrap negative UVs via smp_linear).
            {
                PIX_EVENT(combine_clear_ssfx);
                FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_ssfx_temp->pRT, ColorRGBA);
                HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_ssfx_temp2->pRT, ColorRGBA);
            }

            if (RImplementation.o.ssfx_ao && ps_ssfx_ao.y > 0)
            {
                ssfx_PrevPos_Requiered = true;
                phase_ssfx_ao(); // [SSFX] - New AO Phase
            }

            if (RImplementation.o.ssfx_il && ps_ssfx_il.y > 0)
            {
                PIX_EVENT(phase_ssfx_il);
                ssfx_PrevPos_Requiered = true;
                phase_ssfx_il(); // [SSFX] - New IL Phase
            }
        }
    }

    FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    // low/hi RTs
    if (!RImplementation.o.dx10_msaa)
    {
        PIX_EVENT(combine_clear_generic);
        HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_Generic_0->pRT, ColorRGBA);
        HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_Generic_1->pRT, ColorRGBA);
        u_setrt(RCache, rt_Generic_0, rt_Generic_1, rt_Heat, HW.pBaseZB); //--DSR-- HeatVision
    }
    else
    {
        PIX_EVENT(combine_clear_generic_msaa);
        HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_Generic_0_r->pRT, ColorRGBA);
        HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_Generic_1_r->pRT, ColorRGBA);
        u_setrt(RCache, rt_Generic_0_r, rt_Generic_1_r, rt_Heat, RImplementation.Target->rt_MSAADepth->pZRT); //--DSR-- HeatVision
    }
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    BOOL split_the_scene_to_minimize_wait = FALSE;
    if (ps_r2_ls_flags.test(R2FLAG_EXP_SPLIT_SCENE))
        split_the_scene_to_minimize_wait = TRUE;

    // draw skybox
    if (1)
    {
        PIX_EVENT(combine_sky);
        //	Moved to shader!
        //RCache.set_ColorWriteEnable					();
        //	Moved to shader!
        //RCache.set_Z(FALSE);
        g_pGamePersistent->Environment().RenderSky();

        //	Igor: Render clouds before compine without Z-test
        //	to avoid siluets. HOwever, it's a bit slower process.
        g_pGamePersistent->Environment().RenderClouds();

        //	Moved to shader!
        //RCache.set_Z(TRUE);
    }

    //
    //if (RImplementation.o.bug)	{
    RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00); // stencil should be >= 1
    if (RImplementation.o.nvstencil)
    {
        u_stencil_optimize(RCache, CRenderTarget::SO_Combine);
        RCache.set_ColorWriteEnable();
    }
    //}

    // calc m-blur matrices
    /*Fmatrix m_previous, m_current;
    Fvector2 m_blur_scale;
    {
        static Fmatrix m_saved_viewproj;

        // (new-camera) -> (world) -> (old_viewproj)
        m_previous.mul(m_saved_viewproj, Device.mInvView);
        m_current.set(Device.mProject);
        m_saved_viewproj.set(Device.mFullTransform);
        float scale = ps_r2_mblur / 2.f;
        m_blur_scale.set(scale, -scale).div(12.f);
    }*/

    // Draw full-screen quad textured with our scene image
    if (!_menu_pp)
    {
        PIX_EVENT_C(combine_1, dx10_marker_combine);
        // Compute params
        CEnvDescriptorMixer& envdesc = *g_pGamePersistent->Environment().CurrentEnv;
        const float minamb = 0.001f;
        Fvector4 ambclr = {
            _max(envdesc.ambient.x * 2, minamb), _max(envdesc.ambient.y * 2, minamb),
            _max(envdesc.ambient.z * 2, minamb), 0};
        ambclr.mul(ps_r2_sun_lumscale_amb + g_pGamePersistent->nv_shader_data.lum_factor);

        //.		Fvector4	envclr			= { envdesc.sky_color.x*2+EPS,	envdesc.sky_color.y*2+EPS,	envdesc.sky_color.z*2+EPS,	envdesc.weight					};
        Fvector4 envclr = {
            envdesc.hemi_color.x * 2 + EPS, envdesc.hemi_color.y * 2 + EPS, envdesc.hemi_color.z * 2 + EPS,
            envdesc.weight};

        Fvector4 fogclr = {envdesc.fog_color.x, envdesc.fog_color.y, envdesc.fog_color.z, 0};
        envclr.x *= 2 * ps_r2_sun_lumscale_hemi;
        envclr.y *= 2 * ps_r2_sun_lumscale_hemi;
        envclr.z *= 2 * ps_r2_sun_lumscale_hemi;
        Fvector4 sunclr, sundir;

        float fSSAONoise = 2.0f;
        fSSAONoise *= tan(deg2rad(67.5f / 2.0f));
        fSSAONoise /= tan(deg2rad(Device.fFOV / 2.0f));

        float fSSAOKernelSize = 150.0f;
        fSSAOKernelSize *= tan(deg2rad(67.5f / 2.0f));
        fSSAOKernelSize /= tan(deg2rad(Device.fFOV / 2.0f));

        // sun-params
        {
            light* fuckingsun = (light*)RImplementation.Lights.sun_adapted._get();
            Fvector L_dir, L_clr;
            float L_spec;
            L_clr.set(fuckingsun->color.r, fuckingsun->color.g, fuckingsun->color.b);
            L_spec = u_diffuse2s(L_clr);
            Device.mView.transform_dir(L_dir, fuckingsun->direction);
            L_dir.normalize();

            sunclr.set(L_clr.x, L_clr.y, L_clr.z, L_spec);
            sundir.set(L_dir.x, L_dir.y, L_dir.z, 0);
        }

        /*
        // Fill VB
        //float	_w					= float(Device.dwWidth);
        //float	_h					= float(Device.dwHeight);
        //p0.set						(.5f/_w, .5f/_h);
        //p1.set						((_w+.5f)/_w, (_h+.5f)/_h );
        //p0.set						(.5f/_w, .5f/_h);
        //p1.set						((_w+.5f)/_w, (_h+.5f)/_h );

        // Fill vertex buffer
        Fvector4* pv				= (Fvector4*)	dxRenderDeviceRender::Instance().Vertex.Lock	(4,g_combine_VP->vb_stride,Offset);
        //pv->set						(hclip(EPS,		_w),	hclip(_h+EPS,	_h),	p0.x, p1.y);	pv++;
        //pv->set						(hclip(EPS,		_w),	hclip(EPS,		_h),	p0.x, p0.y);	pv++;
        //pv->set						(hclip(_w+EPS,	_w),	hclip(_h+EPS,	_h),	p1.x, p1.y);	pv++;
        //pv->set						(hclip(_w+EPS,	_w),	hclip(EPS,		_h),	p1.x, p0.y);	pv++;
        pv->set						(-1,	1,	0, 1);	pv++;
        pv->set						(-1,	-1,	0, 0);	pv++;
        pv->set						(1,		1,	1, 1);	pv++;
        pv->set						(1,		-1,	1, 0);	pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock		(4,g_combine_VP->vb_stride);
        */

        // Fill VB
        float scale_X = float(Device.dwWidth) / float(TEX_jitter);
        float scale_Y = float(Device.dwHeight) / float(TEX_jitter);

        // Fill vertex buffer
        FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(-1, 1, 0, 1, 0, 0, scale_Y);
        pv++;
        pv->set(-1, -1, 0, 0, 0, 0, 0);
        pv++;
        pv->set(1, 1, 1, 1, 0, scale_X, scale_Y);
        pv++;
        pv->set(1, -1, 1, 0, 0, scale_X, 0);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        dxEnvDescriptorMixerRender& envdescren = *(dxEnvDescriptorMixerRender*)(&*envdesc.m_pDescriptorMixer);

        // A new editor preview may still be loading its #small reflection.
        // Keep the last pair until both are available.
        if (_menu_pp || envdescren.ReflectionsReady())
        {
            ID3DBaseTexture* e0 = _menu_pp ? nullptr : envdescren.sky_r_textures_env[0].second->surface_get();
            ID3DBaseTexture* e1 = _menu_pp ? nullptr : envdescren.sky_r_textures_env[1].second->surface_get();
            t_envmap_0->surface_set(e0);
            _RELEASE(e0);
            t_envmap_1->surface_set(e1);
            _RELEASE(e1);
        }

        // Draw
        RCache.set_Element(s_combine->E[0]);
        //RCache.set_Geometry			(g_combine_VP		);
        RCache.set_Geometry(g_combine);

        RCache.set_c("m_v2w", Device.mInvView);
        RCache.set_c("L_ambient", ambclr);

        RCache.set_c("Ldynamic_color", sunclr);
        RCache.set_c("Ldynamic_dir", sundir);

        RCache.set_c("env_color", envclr);
        RCache.set_c("fog_color", fogclr);

        RCache.set_c("ssao_noise_tile_factor", fSSAONoise);
        RCache.set_c("ssao_kernel_size", fSSAOKernelSize);

        if (!RImplementation.o.dx10_msaa)
            RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
        else
        {
            RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x01, 0x81, 0);
            RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
            if (RImplementation.o.dx10_msaa_opt)
            {
                RCache.set_Element(s_combine_msaa[0]->E[0]);
                RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x81, 0x81, 0);
                RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
            }
            else
            {
                for (u32 i = 0; i < RImplementation.o.dx10_msaa_samples; ++i)
                {
                    RCache.set_Element(s_combine_msaa[i]->E[0]);
                    RCache.StateManager.SetSampleMask(u32(1) << i);
                    RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x81, 0x81, 0);
                    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
                }
                RCache.StateManager.SetSampleMask(0xffffffff);
            }
            RCache.set_Stencil(FALSE, D3DCMP_EQUAL, 0x01, 0xff, 0);
        }
    }

    //Copy previous rt
    {
        PIX_EVENT(copy_generic_temp);
        if (!RImplementation.o.dx10_msaa)
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_temp->pSurface, rt_Generic_0->pSurface);
        else
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_temp->pSurface, rt_Generic_0_r->pSurface);
    }

    const bool ssr_ran = RImplementation.o.ssfx_ssr && !Device.m_SecondViewport.IsSVPFrame();
    if (ssr_ran)
    {
        PIX_EVENT(phase_ssfx_ssr);
        ssfx_PrevPos_Requiered = true;
        phase_ssfx_ssr(); // [SSFX] - New SSR Phase
    }

    // [SSFX] - Water SSR rendering
    if (RImplementation.o.ssfx_water && !Device.m_SecondViewport.IsSVPFrame())
    {
        static ID3DRenderTargetView* cleared_water_ssr = nullptr;
        const bool has_water = !RImplementation.GMBase.RGraph.mapWater.empty();
        if (!ps_r4_optimize_combine || has_water)
        {
            cleared_water_ssr = nullptr;
            PIX_EVENT(phase_ssfx_water);
            FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 1.0f};
            RCache.ClearRT(rt_ssfx_temp->pRT, ColorRGBA);
            RCache.ClearRT(rt_ssfx_temp2->pRT, ColorRGBA);

            u_setrt(RCache, rt_ssfx_temp, 0, 0, 0);

            float w = float(Device.dwWidth);
            float h = float(Device.dwHeight);

            // Render Scale
            set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w / ps_ssfx_water.x, h / ps_ssfx_water.x);

            // Render Water SSR
            RCache.set_xform_world(Fidentity);
            RImplementation.GMBase.r_dsgraph_render_water_ssr();

            // Restore Viewport
            set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);

            // Save Frame
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_water->pSurface, rt_ssfx_temp->pSurface);

            phase_ssfx_rain_ripples();

            if (!RImplementation.o.ssfx_ice && has_water) // Disable waves phase
            {
                // Water SSR Blur
                {
                    PIX_EVENT(phase_ssfx_water_blur);
                    phase_ssfx_water_blur();
                }

                // Water waves
                {
                    PIX_EVENT(phase_ssfx_water_waves);
                    phase_ssfx_water_waves();
                }
            }
        }
        else
        {
            if (cleared_water_ssr != rt_ssfx_water->pRT)
            {
                FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                RCache.ClearRT(rt_ssfx_water->pRT, ColorRGBA);
                cleared_water_ssr = rt_ssfx_water->pRT;
            }
            phase_ssfx_rain_ripples();
        }
    }

    const u32 draws_before_water_rain = RCache.stat.calls;
    if (!RImplementation.o.dx10_msaa)
        u_setrt(RCache, rt_Generic_0, 0, rt_ssfx_motion_vectors, HW.pBaseZB);
    else
        u_setrt(RCache, rt_Generic_0_r, 0, rt_ssfx_motion_vectors, rt_MSAADepth->pZRT);

    // Final water rendering ( All the code above can be omitted if the Water module isn't installed )
    if (!ps_r4_optimize_combine || !RImplementation.GMBase.RGraph.mapWater.empty())
    {
        PIX_EVENT(render_water);
        RCache.set_xform_world(Fidentity);
        RImplementation.GMBase.r_dsgraph_render_water();
    }

    u32 rain_pass_draws = 0;
    {
        if (RImplementation.o.ssfx_rain)
        {
            const u32 before_ssfx_rain = RCache.stat.calls;
            {
                PIX_EVENT(phase_ssfx_rain);
                phase_ssfx_rain(); // Render a small color buffer to do the refraction and more
            }
            rain_pass_draws = RCache.stat.calls - before_ssfx_rain;

            if (!RImplementation.o.dx10_msaa)
                u_setrt(RCache, rt_Generic_0, 0, rt_ssfx_motion_vectors, HW.pBaseZB);
            else
                u_setrt(RCache, rt_Generic_0_r, 0, rt_ssfx_motion_vectors, rt_MSAADepth->pZRT);
        }

        PIX_EVENT(render_last);
        g_pGamePersistent->Environment().RenderLast(); // rain/thunder-bolts
    }

    /*if (ssfx_PrevPos_Requiered)
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_prevPos->pTexture->surface_get(), rt_Position->pTexture->surface_get());*/

    // Update rt_Generic_temp ( SSR, rain and water ) for sorted forward shaders (glass / transparent HUD)
    const auto& rgraph = RImplementation.GMBase.RGraph;
    const bool has_sorted_forward = !rgraph.mapStaticSorted.Sorted.empty() || !rgraph.mapDynamicSorted.Sorted.empty() ||
                                    !rgraph.mapCustomFOVSorted.Sorted.empty() || !rgraph.mapHUDSorted.Sorted.empty();
    const bool generic_0_dirty = ssr_ran || (RCache.stat.calls - draws_before_water_rain) > rain_pass_draws;
    if (RImplementation.o.ssfx_glass && (!ps_r4_optimize_combine || (has_sorted_forward && generic_0_dirty)))
    {
        PIX_EVENT(copy_glass);
        if (!RImplementation.o.dx10_msaa)
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_temp->pSurface, rt_Generic_0->pSurface);
        else
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_temp->pSurface, rt_Generic_0_r->pSurface);
    }

    // Forward rendering
    {
        PIX_EVENT(Forward_rendering);

        //--DSR-- HeatVision_start
        if (!RImplementation.o.dx10_msaa)
            u_setrt(RCache, rt_Generic_0, rt_Heat, rt_ssfx_motion_vectors, HW.pBaseZB); // LDR RT
        else
            u_setrt(RCache, rt_Generic_0_r, rt_Heat, rt_ssfx_motion_vectors, RImplementation.Target->rt_MSAADepth->pZRT); // LDR RT
        //--DSR-- HeatVision_end

        RCache.set_CullMode(CULL_CCW);
        RCache.set_Stencil(FALSE);
        RCache.set_ColorWriteEnable();
        //	TODO: DX10: CHeck this!
        //g_pGamePersistent->Environment().RenderClouds	();
        RImplementation.render_forward();
        if (g_pGamePersistent)
            g_pGamePersistent->OnRenderPPUI_main(); // PP-UI
    }

    //	Igor: for volumetric lights
    //	combine light volume here
    if (RImplementation.o.ssfx_volumetric)
    {
        if (m_bHasActiveVolumetric || m_bHasActiveVolumetric_spot)
            phase_combine_volumetric();
    }
    else
    {
        if (m_bHasActiveVolumetric)
            phase_combine_volumetric();
    }

    // Perform blooming filter and distortion if needed
    RCache.set_Stencil(FALSE);

    if (RImplementation.o.dx10_msaa)
    {
        PIX_EVENT(resolve_msaa);
        // we need to resolve rt_Generic_1 into rt_Generic_1_r
        HW.get_context(CHW::IMM_CTX_ID)->ResolveSubresource(rt_Generic_1->pSurface, 0, rt_Generic_1_r->pSurface, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
        HW.get_context(CHW::IMM_CTX_ID)->ResolveSubresource(rt_Generic_0->pSurface, 0, rt_Generic_0_r->pSurface, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    }

    phase_bus(ShaderBus::stage_scene);

    bus_readback_capture(ShaderBus::readback_scene, rt_Generic_0->pSurface);
    // for msaa we need a resolved color buffer - Holger
    phase_bloom(); // HDR RT invalidated here

    //RImplementation.rmNormal();
    //u_setrt(RCache, rt_Generic_1,0,0,HW.pBaseZB);

    // Distortion filter
    BOOL bDistort = RImplementation.o.distortion_enabled; // This can be modified
    {
        if ((
                0 == RImplementation.GMBase.RGraph.mapStaticSorted.Distort.size() &&
                0 == RImplementation.GMBase.RGraph.mapDynamicSorted.Distort.size() &&
                0 == RImplementation.GMBase.RGraph.mapHUDSorted.Distort.size()) &&
            !_menu_pp)
            bDistort = FALSE;
        if (bDistort)
        {
            PIX_EVENT(render_distort_objects);
            FLOAT ColorRGBA[4] = {127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f};
            if (!RImplementation.o.dx10_msaa)
            {
                u_setrt(RCache, rt_Generic_1, 0, 0, HW.pBaseZB); // Now RT is a distortion mask
                RCache.ClearRT(rt_Generic_1->pRT, ColorRGBA);
            }
            else
            {
                u_setrt(RCache, rt_Generic_1_r, 0, 0, RImplementation.Target->rt_MSAADepth->pZRT);
                // Now RT is a distortion mask
                RCache.ClearRT(rt_Generic_1_r->pRT, ColorRGBA);
            }
            RCache.set_CullMode(CULL_CCW);
            RCache.set_Stencil(FALSE);
            RCache.set_ColorWriteEnable();
            //CHK_DX(HW.pDevice->Clear	( 0L, NULL, D3DCLEAR_TARGET, color_rgba(127,127,0,127), 1.0f, 0L));
            RImplementation.GMBase.r_dsgraph_render_distort();
        }
    }

    /*
       if( RImplementation.o.dx10_msaa )
       {
          // we need to resolve rt_Generic_1 into rt_Generic_1_r
          if( bDistort )
             HW.pDevice->ResolveSubresource( rt_Generic_1_r->pTexture->surface_get(), 0, rt_Generic_1->pTexture->surface_get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM );
       }
       */
    RCache.set_Stencil(FALSE);

    if (!_menu_pp)
    {
        if (ps_sunshafts_mode == R2SS_SCREEN_SPACE || ps_sunshafts_mode == R2SS_COMBINE_SUNSHAFTS)
        {
            PIX_EVENT(phase_sunshafts);
            phase_sunshafts();
        }
    }

    if (RImplementation.o.ssfx_fog && ps_ssfx_fog_scattering > 0)
    {
        PIX_EVENT(phase_ssfx_fog_scattering);
        phase_ssfx_fog_scattering();
    }

    if (RImplementation.o.ssfx_motionblur && ps_ssfx_motionblur.y > 0)
    {
        PIX_EVENT(phase_ssfx_motion_blur);
        phase_ssfx_motion_blur();
    }

    // Vanilla Path -------------------------------------------
    if (!RImplementation.o.ssfx_core)
    {
        if (scope_3D_fake_enabled)
        {
            PIX_EVENT(phase_3DSSReticle);
            phase_3DSSReticle(); // Redotix99: for 3D Shader Based Scopes
        }

        //Compute blur textures
        //if (!Device.m_SecondViewport.IsSVPFrame()) // Temp fix for blur buffer and SVP
        {
            PIX_EVENT(phase_blur);
            phase_blur();
        }

        //Compute bloom (new)
        /* if (RImplementation.o.ssfx_bloom)
        {
            if (!Device.m_SecondViewport.IsSVPFrame())
                phase_ssfx_bloom();
            else
                HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_ssfx_bloom1->pRT, ColorRGBA);
        }
        else*/
        {
            PIX_EVENT(phase_pp_bloom);
            phase_pp_bloom();
        }

        if (ps_r2_ls_flags.test(R2FLAG_DOF))
        {
            PIX_EVENT(phase_dof);
            phase_dof();
        }

        {
            PIX_EVENT(phase_lut);
            phase_lut();
        }

        if (ps_r2_mask_control.x > 0)
        {
            {
                PIX_EVENT(phase_gasmask_dudv);
                phase_gasmask_dudv();
            }
            if (ps_r2_drops_control.x > 0)
            {
                PIX_EVENT(phase_gasmask_drops);
                phase_gasmask_drops();
            }
        }

        if (ps_r2_nightvision > 0)
        {
            PIX_EVENT(phase_nightvision);
            phase_nightvision();
        }

        //--DSR-- HeatVision_start
        if (ps_r2_heatvision > 0)
        {
            PIX_EVENT(phase_heatvision);
            phase_heatvision();
        }
        //--DSR-- HeatVision_end

        if (scope_fake_enabled)
        {
            PIX_EVENT(phase_fakescope);
            phase_fakescope(); //crookr
        }

        //SMAA
        if (ps_smaa_quality)
        {
            PIX_EVENT(SMAA);
            phase_smaa();
            RCache.set_Stencil(FALSE);
        }
    }
    else // SSS Path -------------------------------------------
    {
        // Reset to Target Resolution
        Device.dwWidth = Device.Target_Width;
        Device.dwHeight = Device.Target_Height;
        set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), Device.dwWidth, Device.dwHeight);

        if (ps_ssfx_upscaler <= Device.Upscalers::NONE || RImplementation.o.dx10_msaa)
        {
            if (RImplementation.o.ssfx_taa && ps_ssfx_taa.x > 0)
            {
                PIX_EVENT(phase_ssfx_taa);
                phase_ssfx_taa();
            }
            else
            {
                HW.get_context(CHW::IMM_CTX_ID)->CopyResource(RImplementation.Target->rt_sceneAA->pSurface, RImplementation.Target->rt_Generic_0->pSurface);
            }
        }
        else
        {
            // Update rt_tempzb
            {
                PIX_EVENT(SSFX_TEMPZB_COPY);
                ID3D11Resource* zbuffer_res;
                HW.pBaseZB->GetResource(&zbuffer_res);
                HW.get_context(CHW::IMM_CTX_ID)->CopyResource(RImplementation.Target->rt_tempzb->pSurface, zbuffer_res);
                _RELEASE(zbuffer_res);
            }

            //phase_ssfx_upscale_prepare();

            switch (ps_ssfx_upscaler)
            {
            case Device.Upscalers::FSR:
                phase_ssfx_fsr();
                {
                    PIX_EVENT(SSFX_DLSS_SHARP);
                    phase_ssfx_dlss_sharp();
                }
                break;
            case Device.Upscalers::DLSS:
                phase_ssfx_dlss();
                {
                    PIX_EVENT(SSFX_DLSS_SHARP);
                    phase_ssfx_dlss_sharp();
                }
                break;
            }
        }

        // :: SceneAA is the output --->

        const bool nvg_active = ps_r2_nightvision > 0 || ps_dev_param_8.x >= 1.0f;
        const bool need_3dss = scope_3D_fake_enabled && !RImplementation.GMBase.RGraph.mapScopeHUDFix.empty();
        const bool need_upscaled_pos = !ps_r4_skip_unused_upscale_pos || need_3dss ||
                                       nvg_active || ps_r2_heatvision > 0 || scope_fake_enabled;
        const bool need_fullres_zb = need_upscaled_pos || !RImplementation.GMBase.RGraph.afterUpscaling.empty();

        if (need_fullres_zb)
        {
            // Full res HUD stencil & Depth without jitter ( Useful for multiple effects )
            PIX_EVENT(SSFX_FULLRES_STENCIL);
            if (need_upscaled_pos)
            {
                FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_ssfx_taa_data->pRT, ColorRGBA); // Repurpose the 16b TAA data buffer
            }

            HW.get_context(CHW::IMM_CTX_ID)->ClearDepthStencilView(rt_tempzb->pZRT, D3D_CLEAR_DEPTH, 1.0f, 0);
            u_setrt(RCache, need_upscaled_pos ? rt_ssfx_taa_data : ref_rt(), NULL, NULL, NULL, rt_tempzb->pZRT);
            RImplementation.GMBase.r_dsgraph_render_hudfull();

            if (need_3dss)
                RImplementation.GMBase.r_dsgraph_render_ScopeSorted_fix(0); // 3DSS Scope
        }

        // Upscale position buffer & heat buffer ( Compatibility for 3DSS, NV and HV )
        static ID3DRenderTargetView* warm_upscaled_pv = nullptr;
        if (need_upscaled_pos)
        {
            PIX_EVENT(SSFX_POS_UPSCALE);
            if (warm_upscaled_pv != rt_upscaled_pos_pv->pRT)
            {
                const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
                HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_upscaled_pos_pv->pRT, zero);
                HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_upscaled_data_pv->pRT, zero);
                warm_upscaled_pv = rt_upscaled_pos_pv->pRT;
            }
            phase_ssfx_upscale_pos();
        }
        else
        {
            warm_upscaled_pv = nullptr;
        }

        if (need_3dss)
        {
            PIX_EVENT(SCOPE_RENDERING_3DSS);
            // Scope mask
            FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_ssfx_3dssmask->pRT, ColorRGBA);

            u_setrt(RCache, rt_ssfx_3dssmask, 0, 0, rt_tempzb->pZRT);
            RImplementation.GMBase.r_dsgraph_render_ScopeSorted_fix(0); // Mask

            // Dilated mask
            u_setrt(RCache, rt_sceneAA, 0, 0, 0);
            RImplementation.GMBase.r_dsgraph_render_ScopeSorted_fix(1); // Border fix

            phase_3DSSReticle(); // Redotix99: for 3D Shader Based Scopes
        }

        // Always clear
        RImplementation.GMBase.RGraph.HUDMask.clear();        // r_dsgraph_render_hudfull()
        RImplementation.GMBase.RGraph.mapScopeHUDFix.clear(); // r_dsgraph_render_ScopeSorted_fix()

        ///////////////////////////////////////////////////////////////////
        if (ssfx_PrevPos_Requiered)
        {
            PIX_EVENT(copy_prev_pos);
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_prevPos->pSurface, rt_Position->pSurface);
        }

        // Render stuff after upscaling
        if (!RImplementation.GMBase.RGraph.afterUpscaling.empty())
        {
            u_setrt(RCache, rt_sceneAA, 0, 0, rt_tempzb->pZRT);
            RImplementation.GMBase.r_dsgraph_render_afterupscaling();
        }

        const auto is_passthrough = [](const ref_shader& sh)
        {
            return sh && sh->E[0] && !sh->E[0]->passes.empty() && sh->E[0]->passes[0] &&
                   sh->E[0]->passes[0]->ps && sh->E[0]->passes[0]->ps->passthrough_copy;
        };

        if (!Device.m_SecondViewport.IsSVPFrame())
        {
            Device.dwWidth = Device.Real_Width;
            Device.dwHeight = Device.Real_Height;
            set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), Device.Real_Width, Device.Real_Height);

            const bool only_half_blur = ps_r4_optimize_combine &&
                                        (RImplementation.o.ssfx_bloom || is_passthrough(s_pp_bloom)) &&
                                        !nvg_active && ps_r2_heatvision <= 0 && !scope_fake_enabled;
            {
                PIX_EVENT(phase_blur);
                phase_blur(only_half_blur);
            }

            if (RImplementation.o.ssfx_bloom)
            {
                if (!Device.m_SecondViewport.IsSVPFrame())
                {
                    PIX_EVENT(SSFX_BLOOM);
                    phase_ssfx_bloom();
                }
                else
                    HW.get_context(CHW::IMM_CTX_ID)->ClearRenderTargetView(rt_ssfx_bloom1->pRT, ColorRGBA);
            }

            Device.dwWidth = Device.Target_Width;
            Device.dwHeight = Device.Target_Height;
            set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), Device.dwWidth, Device.dwHeight);

            if (!RImplementation.o.ssfx_bloom && (!ps_r4_optimize_combine || !is_passthrough(s_pp_bloom)))
            {
                PIX_EVENT(phase_pp_bloom);
                phase_pp_bloom();
            }
        }

        if (ps_r2_ls_flags.test(R2FLAG_DOF))
        {
            PIX_EVENT(phase_dof);
            phase_dof();
        }

        if (!ps_r4_optimize_combine || !is_passthrough(s_lut))
        {
            PIX_EVENT(phase_lut);
            phase_lut();
        }

        if (ps_r2_mask_control.x > 0)
        {
            phase_gasmask_dudv();

            if (ps_r2_drops_control.x > 0)
                phase_gasmask_drops();
        }

        if (ps_r2_nightvision > 0)
            phase_nightvision();

        if (ps_r2_heatvision > 0)
            phase_heatvision();

        if (scope_fake_enabled)
            phase_fakescope(); //crookr
    }

    // PP enabled ?
    //	Render to RT texture to be able to copy RT even in windowed mode.
    BOOL PP_Complex = u_need_PP() | (BOOL)RImplementation.m_bMakeAsyncSS;
    if (_menu_pp)
        PP_Complex = FALSE;

    // HOLGER - HACK
    PP_Complex = TRUE;

    // Combine everything + perform AA
    if (RImplementation.o.dx10_msaa)
    {
        if (PP_Complex)
            u_setrt(RCache, RImplementation.o.ssfx_core ? rt_sceneFinal : rt_Generic, 0, 0, HW.pBaseZB); // LDR RT
        else
            u_setrt(RCache, Device.dwWidth, Device.dwHeight, HW.pBaseRT, NULL, NULL, HW.pBaseZB);
    }
    else
    {
        if (PP_Complex)
            u_setrt(RCache, RImplementation.o.ssfx_core ? rt_sceneFinal : rt_Color, 0, 0, HW.pBaseZB); // LDR RT
        else
            u_setrt(RCache, Device.dwWidth, Device.dwHeight, HW.pBaseRT, NULL, NULL, HW.pBaseZB);
    }
    //. u_setrt				( Device.dwWidth,Device.dwHeight,HW.pBaseRT,NULL,NULL,HW.pBaseZB);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    if (1)
    {
        PIX_EVENT_C(combine_2, dx10_marker_combine);
        //
        struct v_aa
        {
            Fvector4 p;
            Fvector2 uv0;
            Fvector2 uv1;
            Fvector2 uv2;
            Fvector2 uv3;
            Fvector2 uv4;
            Fvector4 uv5;
            Fvector4 uv6;
        };

        float _w = float(Device.dwWidth);
        float _h = float(Device.dwHeight);
        float ddw = 1.f / _w;
        float ddh = 1.f / _h;
        p0.set(.5f / _w, .5f / _h);
        p1.set((_w + .5f) / _w, (_h + .5f) / _h);

        // Fill vertex buffer
        v_aa* pv = (v_aa*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_aa_AA->vb_stride, Offset);
        pv->p.set(EPS, float(_h + EPS), EPS, 1.f);
        pv->uv0.set(p0.x, p1.y);
        pv->uv1.set(p0.x - ddw, p1.y - ddh);
        pv->uv2.set(p0.x + ddw, p1.y + ddh);
        pv->uv3.set(p0.x + ddw, p1.y - ddh);
        pv->uv4.set(p0.x - ddw, p1.y + ddh);
        pv->uv5.set(p0.x - ddw, p1.y, p1.y, p0.x + ddw);
        pv->uv6.set(p0.x, p1.y - ddh, p1.y + ddh, p0.x);
        pv++;
        pv->p.set(EPS, EPS, EPS, 1.f);
        pv->uv0.set(p0.x, p0.y);
        pv->uv1.set(p0.x - ddw, p0.y - ddh);
        pv->uv2.set(p0.x + ddw, p0.y + ddh);
        pv->uv3.set(p0.x + ddw, p0.y - ddh);
        pv->uv4.set(p0.x - ddw, p0.y + ddh);
        pv->uv5.set(p0.x - ddw, p0.y, p0.y, p0.x + ddw);
        pv->uv6.set(p0.x, p0.y - ddh, p0.y + ddh, p0.x);
        pv++;
        pv->p.set(float(_w + EPS), float(_h + EPS), EPS, 1.f);
        pv->uv0.set(p1.x, p1.y);
        pv->uv1.set(p1.x - ddw, p1.y - ddh);
        pv->uv2.set(p1.x + ddw, p1.y + ddh);
        pv->uv3.set(p1.x + ddw, p1.y - ddh);
        pv->uv4.set(p1.x - ddw, p1.y + ddh);
        pv->uv5.set(p1.x - ddw, p1.y, p1.y, p1.x + ddw);
        pv->uv6.set(p1.x, p1.y - ddh, p1.y + ddh, p1.x);
        pv++;
        pv->p.set(float(_w + EPS), EPS, EPS, 1.f);
        pv->uv0.set(p1.x, p0.y);
        pv->uv1.set(p1.x - ddw, p0.y - ddh);
        pv->uv2.set(p1.x + ddw, p0.y + ddh);
        pv->uv3.set(p1.x + ddw, p0.y - ddh);
        pv->uv4.set(p1.x - ddw, p0.y + ddh);
        pv->uv5.set(p1.x - ddw, p0.y, p0.y, p1.x + ddw);
        pv->uv6.set(p1.x, p0.y - ddh, p0.y + ddh, p1.x);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_aa_AA->vb_stride);

        //	Set up variable

        // Draw COLOR
        if (!RImplementation.o.dx10_msaa)
        {
            if (ps_r2_ls_flags.test(R2FLAG_AA))
                RCache.set_Element(s_combine->E[bDistort ? 3 : 1]);
            // look at blender_combine.cpp
            else
                RCache.set_Element(s_combine->E[bDistort ? 4 : 2]); // look at blender_combine.cpp
        }
        else
        {
            if (ps_r2_ls_flags.test(R2FLAG_AA))
                RCache.set_Element(s_combine_msaa[0]->E[bDistort ? 3 : 1]);
            // look at blender_combine.cpp
            else
                RCache.set_Element(s_combine_msaa[0]->E[bDistort ? 4 : 2]); // look at blender_combine.cpp
        }
        RCache.set_c("e_barrier", ps_r2_aa_barier.x, ps_r2_aa_barier.y, ps_r2_aa_barier.z, 0);
        RCache.set_c("e_weights", ps_r2_aa_weight.x, ps_r2_aa_weight.y, ps_r2_aa_weight.z, 0);
        RCache.set_c("e_kernel", ps_r2_aa_kernel, ps_r2_aa_kernel, ps_r2_aa_kernel, 0);
        RCache.set_c("m_current", Matrix_current);
        RCache.set_c("m_previous", Matrix_previous);
        RCache.set_c("m_blur", m_blur_scale.x, m_blur_scale.y, 0, 0);
        /////lvutner
        RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y, ps_r2_mask_control.z, ps_r2_mask_control.w);

        RCache.set_c("tnmp_a", ps_r2_tnmp_a);
        RCache.set_c("tnmp_b", ps_r2_tnmp_b);
        RCache.set_c("tnmp_c", ps_r2_tnmp_c);
        RCache.set_c("tnmp_d", ps_r2_tnmp_d);
        RCache.set_c("tnmp_e", ps_r2_tnmp_e);
        RCache.set_c("tnmp_f", ps_r2_tnmp_f);
        RCache.set_c("tnmp_w", ps_r2_tnmp_w);

        RCache.set_c("tnmp_exposure", ps_r2_tnmp_exposure);
        RCache.set_c("tnmp_gamma", ps_r2_tnmp_gamma);
        RCache.set_c("tnmp_onoff", ps_r2_tnmp_onoff);

        //////////

        RCache.set_Geometry(g_aa_AA);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }
    RCache.set_Stencil(FALSE);

    if (RImplementation.o.dx11_hdr10)
    {
        // TODO: we should be able to avoid a copy if both are enabled
        if (ps_r4_hdr10_bloom_on)
        {
            PIX_EVENT(phase_hdr10_bloom);
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, rt_Color->pSurface);
            phase_hdr10_bloom(); // samples from rt_Generic_0, writes to rt_Color
        }
        if (ps_r4_hdr10_flare_on)
        {
            PIX_EVENT(phase_hdr10_lens_flare);
            HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, rt_Color->pSurface);
            phase_hdr10_lens_flare(); // samples from rt_Generic_0, writes to rt_Color
        }
    }

    //	if FP16-BLEND !not! supported - draw flares here, overwise they are already in the bloom target
    /* if (!RImplementation.o.fp16_blend)*/
    if (ps_r2_anomaly_flags.test(R2_AN_FLAG_FLARES) && ps_r2_heatvision == 0) //--DSR-- HeatVision
    {
        PIX_EVENT(render_flares);
        g_pGamePersistent->Environment().RenderFlares(); // lens-flares
    }

    phase_bus(ShaderBus::stage_post);

    //	PP-if required
    if (PP_Complex)
    {
        PIX_EVENT_C(phase_pp, dx10_marker_post);
        phase_pp();
    }

    //	Re-adapt luminance
    RCache.set_Stencil(FALSE);

    //*** exposure-pipeline-clear
    {
        std::swap(rt_LUM_pool[0], rt_LUM_pool[1]);
        t_LUM_src->surface_set(NULL);
        t_LUM_dest->surface_set(NULL);
    }

#ifdef DEBUG
    RCache.set_CullMode(CULL_CCW);
    static xr_vector<Fplane> saved_dbg_planes;
    if (bDebug)
        saved_dbg_planes = dbg_planes;
    else
        dbg_planes = saved_dbg_planes;
    if (1)
        for (u32 it = 0; it < dbg_planes.size(); it++)
        {
            Fplane& P = dbg_planes[it];
            Fvector zero;
            zero.mul(P.n, P.d);

            Fvector L_dir, L_up = P.n, L_right;
            L_dir.set(0, 0, 1);
            if (_abs(L_up.dotproduct(L_dir)) > .99f)
                L_dir.set(1, 0, 0);
            L_right.crossproduct(L_up, L_dir);
            L_right.normalize();
            L_dir.crossproduct(L_right, L_up);
            L_dir.normalize();

            Fvector p0, p1, p2, p3;
            float sz = 100.f;
            p0.mad(zero, L_right, sz).mad(L_dir, sz);
            p1.mad(zero, L_right, sz).mad(L_dir, -sz);
            p2.mad(zero, L_right, -sz).mad(L_dir, -sz);
            p3.mad(zero, L_right, -sz).mad(L_dir, +sz);
            RCache.dbg_DrawTRI(Fidentity, p0, p1, p2, 0xffffffff);
            RCache.dbg_DrawTRI(Fidentity, p2, p3, p0, 0xffffffff);
        }

    static xr_vector<dbg_line_t> saved_dbg_lines;
    if (bDebug)
        saved_dbg_lines = dbg_lines;
    else
        dbg_lines = saved_dbg_lines;
    if (1)
        for (u32 it = 0; it < dbg_lines.size(); it++)
        {
            RCache.dbg_DrawLINE(Fidentity, dbg_lines[it].P0, dbg_lines[it].P1, dbg_lines[it].color);
        }
#endif

    // ********************* Debug
    /*
    if (0)		{
        u32		C					= color_rgba	(255,255,255,255);
        float	_w					= float(Device.dwWidth)/3;
        float	_h					= float(Device.dwHeight)/3;

        // draw light-spheres
#ifdef DEBUG
        if (0) for (u32 it=0; it<dbg_spheres.size(); it++)
        {
            Fsphere				S	= dbg_spheres[it].first;
            Fmatrix				M;
            u32				ccc		= dbg_spheres[it].second.get();
            M.scale					(S.R,S.R,S.R);
            M.translate_over		(S.P);
            RCache.dbg_DrawEllipse	(M,ccc);
            RCache.dbg_DrawAABB		(S.P,.05f,.05f,.05f,ccc);
        }
#endif
        // Draw quater-screen quad textured with our direct-shadow-map-image
        if (1)
        {
            u32							IX=0,IY=1;
            p0.set						(.5f/_w, .5f/_h);
            p1.set						((_w+.5f)/_w, (_h+.5f)/_h );

            // Fill vertex buffer
            FVF::TL* pv					= (FVF::TL*) dxRenderDeviceRender::Instance().Vertex.Lock	(4,g_combine->vb_stride,Offset);
            pv->set						((IX+0)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p0.x, p1.y);	pv++;
            pv->set						((IX+0)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p0.x, p0.y);	pv++;
            pv->set						((IX+1)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p1.x, p1.y);	pv++;
            pv->set						((IX+1)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p1.x, p0.y);	pv++;
            dxRenderDeviceRender::Instance().Vertex.Unlock		(4,g_combine->vb_stride);

            // Draw COLOR
            RCache.set_Shader			(s_combine_dbg_0);
            RCache.set_Geometry			(g_combine);
            RCache.Render				(D3DPT_TRIANGLELIST,Offset,0,4,0,2);
        }

        // Draw quater-screen quad textured with our accumulator
        if (0)
        {
            u32							IX=1,IY=1;
            p0.set						(.5f/_w, .5f/_h);
            p1.set						((_w+.5f)/_w, (_h+.5f)/_h );

            // Fill vertex buffer
            FVF::TL* pv					= (FVF::TL*) dxRenderDeviceRender::Instance().Vertex.Lock	(4,g_combine->vb_stride,Offset);
            pv->set						((IX+0)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p0.x, p1.y);	pv++;
            pv->set						((IX+0)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p0.x, p0.y);	pv++;
            pv->set						((IX+1)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p1.x, p1.y);	pv++;
            pv->set						((IX+1)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p1.x, p0.y);	pv++;
            dxRenderDeviceRender::Instance().Vertex.Unlock		(4,g_combine->vb_stride);

            // Draw COLOR
            RCache.set_Shader			(s_combine_dbg_1);
            RCache.set_Geometry			(g_combine);
            RCache.Render				(D3DPT_TRIANGLELIST,Offset,0,4,0,2);
        }
    }
    */
#ifdef DEBUG
    dbg_spheres.clear();
    dbg_lines.clear();
    dbg_planes.clear();
#endif
    bus_readback_capture(ShaderBus::readback_backbuffer, nullptr);
}

void CRenderTarget::phase_wallmarks()
{
    // Targets
    RCache.set_RT(NULL, 2);
    RCache.set_RT(NULL, 1);
    if (!RImplementation.o.dx10_msaa)
        u_setrt(RCache, rt_Color, NULL, NULL, HW.pBaseZB);
    else
        u_setrt(RCache, rt_Color, NULL, NULL, rt_MSAADepth->pZRT);
    // Stencil	- draw only where stencil >= 0x1
    RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
    RCache.set_CullMode(CULL_CCW);
    RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
}

void CRenderTarget::phase_combine_volumetric()
{
    PIX_EVENT(phase_combine_volumetric);
    u32 Offset = 0;
    //Fvector2	p0,p1;

    //	TODO: DX10: Remove half pixel offset here

    //u_setrt(RCache, rt_Generic_0,0,0,HW.pBaseZB );			// LDR RT
    if (!RImplementation.o.dx10_msaa)
        u_setrt(RCache, rt_Generic_0, rt_Generic_1, 0, HW.pBaseZB);
    else
        u_setrt(RCache, rt_Generic_0_r, rt_Generic_1_r, 0, RImplementation.Target->rt_MSAADepth->pZRT);
    //	Sets limits to both render targets
    RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
    {
        // Fill VB
        //float scale_X = float(Device.dwWidth) / float(TEX_jitter);
        //float scale_Y = float(Device.dwHeight) / float(TEX_jitter);

        // Fill vertex buffer
        FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(-1, 1, 0, 1, 0, 0, 1);
        pv++;
        pv->set(-1, -1, 0, 0, 0, 0, 0);
        pv++;
        pv->set(1, 1, 1, 1, 0, 1, 1);
        pv++;
        pv->set(1, -1, 1, 0, 0, 1, 0);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw
        RCache.set_Element(s_combine_volumetric->E[0]);
        //RCache.set_Geometry			(g_combine_VP		);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }
    RCache.set_ColorWriteEnable();
}
