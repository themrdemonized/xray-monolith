#include "stdafx.h"

IC bool SortLights(light* i, light* j)
{
    if (i->sss_priority != j->sss_priority)
        return i->sss_priority < j->sss_priority;
    return i->distance < j->distance;
}

void CRenderTarget::phase_blur(bool only_half_res)
{
    //Get common data
    u32 Offset = 0;
    float d_Z = EPS_S;
    float d_W = 1.0f;
    u32 C = color_rgba(0, 0, 0, 255);

    //Full resolution
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    Fvector2 p0, p1;
#if defined(USE_DX10) || defined(USE_DX11)
    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);
#else
    p0.set(0.5f / w, 0.5f / h);
    p1.set((w + 0.5f) / w, (h + 0.5f) / h);
#endif

    ///////////////////////////////////////////////////////////////////////////////////
    ////Horizontal blur
    ///////////////////////////////////////////////////////////////////////////////////
    w = float(Device.dwWidth) * 0.5f;
    h = float(Device.dwHeight) * 0.5f;

#if defined(USE_DX10) || defined(USE_DX11)
    u_setrt(RCache, rt_blur_h_2, 0, 0, 0);
#else
    u_setrt(RCache, rt_blur_h_2, 0, 0, rt_blur_2_zb);
#endif
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_blur->E[0]);
    RCache.set_c("blur_params", 1.0, 0.0, w, h);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    ///////////////////////////////////////////////////////////////////////////////////
    ////Final blur
    ///////////////////////////////////////////////////////////////////////////////////
#if defined(USE_DX10) || defined(USE_DX11)
    u_setrt(RCache, rt_blur_2, 0, 0, 0);
#else
    u_setrt(RCache, rt_blur_2, 0, 0, rt_blur_2_zb);
#endif
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_blur->E[1]);
    RCache.set_c("blur_params", 0.0, 1.0, w, h);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    if (only_half_res)
        return;
    ///////////////////////////////////////////////////////////////////////////////////
    ////Horizontal blur / Half res
    ///////////////////////////////////////////////////////////////////////////////////
    w = float(Device.dwWidth) * 0.25f;
    h = float(Device.dwHeight) * 0.25f;

#if defined(USE_DX10) || defined(USE_DX11)
    u_setrt(RCache, rt_blur_h_4, 0, 0, 0);
#else
    u_setrt(RCache, rt_blur_h_4, 0, 0, rt_blur_4_zb);
#endif
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_blur->E[2]);
    RCache.set_c("blur_params", 1.0, 0.0, w, h);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    ///////////////////////////////////////////////////////////////////////////////////
    ////Final blur
    ///////////////////////////////////////////////////////////////////////////////////
#if defined(USE_DX10) || defined(USE_DX11)
    u_setrt(RCache, rt_blur_4, 0, 0, 0);
#else
    u_setrt(RCache, rt_blur_4, 0, 0, rt_blur_4_zb);
#endif
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_blur->E[3]);
    RCache.set_c("blur_params", 0.0, 1.0, w, h);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    ///////////////////////////////////////////////////////////////////////////////////
    ////Horizontal blur
    ///////////////////////////////////////////////////////////////////////////////////
    w = float(Device.dwWidth) * 0.125f;
    h = float(Device.dwHeight) * 0.125f;

#if defined(USE_DX10) || defined(USE_DX11)
    u_setrt(RCache, rt_blur_h_8, 0, 0, 0);
#else
    u_setrt(RCache, rt_blur_h_8, 0, 0, rt_blur_8_zb);
#endif
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_blur->E[4]);
    RCache.set_c("blur_params", 1.0, 0.0, w, h);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    ///////////////////////////////////////////////////////////////////////////////////
    ////Final blur
    ///////////////////////////////////////////////////////////////////////////////////
#if defined(USE_DX10) || defined(USE_DX11)
    u_setrt(RCache, rt_blur_8, 0, 0, 0);
#else
    u_setrt(RCache, rt_blur_8, 0, 0, rt_blur_8_zb);
#endif
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_blur->E[5]);
    RCache.set_c("blur_params", 0.0, 1.0, w, h);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    ///////////////////////////////////////////////////////////////////////////////////
};

#if defined(USE_DX11)

void CRenderTarget::phase_ssfx_ssr()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

    float d_Z = EPS_S;
    float d_W = 1.0f;
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    float ScaleFactor = std::min(std::max(ps_ssfx_ssr.x, 1.0f), 2.0f);

    Fvector2 p0, p1;
    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    // GLOSS /////////////////////////////////////////////////////////////////
    u_setrt(RCache, rt_ssfx_temp3, 0, 0, HW.pBaseZB);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_ssr->E[5]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    ///////////////////////////////////////////////////////////////////////////

    p1.set(1.0f / ScaleFactor, 1.0f / ScaleFactor);

    // Fill VB
    float scale_X = w / ScaleFactor;
    float scale_Y = h / ScaleFactor;

    // SSR ///////////////////////////////////////////////////////////
    u_setrt(RCache, rt_ssfx, 0, 0, HW.pBaseZB);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    if (ScaleFactor > 1.0f)
        set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), scale_X, scale_Y);

    //Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    //Set pass
    RCache.set_Element(s_ssfx_ssr->E[0]);
    RCache.set_c("m_current", Matrix_current);
    RCache.set_c("m_previous", Matrix_previous);
    RCache.set_c("cam_pos", ::Random.randF(-1.0, 1.0), ::Random.randF(-1.0, 1.0), 0.0f, 0.0f);

    RCache.set_c("ssr_setup", ps_ssfx_ssr);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // COPY SSR RESULT ( ACC ) ////////////////////////////////////////////
    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_ssr->pSurface, rt_ssfx->pSurface);

    // Disable/Enable Blur if the value is <= 0
    //if (ps_ssfx_ssr.y > 0 || ps_ssfx_ssr.x > 1.0)
    {
        // BLUR PHASE 1 //////////////////////////////////////////////////////////
        u_setrt(RCache, rt_ssfx_temp, 0, 0, HW.pBaseZB);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_ssr->E[1]);
        RCache.set_c("blur_params", 1.0, 0.0, scale_X, scale_Y);
        RCache.set_c("ssr_setup", ps_ssfx_ssr);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

        // BLUR PHASE 2 //////////////////////////////////////////////////////////
        u_setrt(RCache, rt_ssfx_temp2, 0, 0, HW.pBaseZB);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_ssr->E[2]);
        RCache.set_c("blur_params", 0.0, 1.0, w, h);
        RCache.set_c("ssr_setup", ps_ssfx_ssr);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }

    // COMBINE //////////////////////////////////////////////////////////
    // Reset Viewport
    if (ScaleFactor > 1.0f)
        set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);

    p1.set(1.0f, 1.0f);

    if (!RImplementation.o.dx10_msaa)
        u_setrt(RCache, rt_Generic_0, nullptr, nullptr, nullptr);
    else
        u_setrt(RCache, rt_Generic_0_r, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_ssr->E[3]);
    RCache.set_c("ssr_setup", ps_ssfx_ssr);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
};

void CRenderTarget::phase_ssfx_volumetric_blur()
{
    // Be careful and clear the buffer ( rt_Generic_2 contain unspeakable stuff if no volumetric is written )
    if (!m_bHasActiveVolumetric)
    {
        FLOAT ColorRGBA[4] = {0.0, 0.0, 0.0, 0.0};
        RCache.ClearRT(rt_Generic_2->pRT, ColorRGBA);
    }

    if (!m_bHasActiveVolumetric_spot)
    {
        FLOAT ColorRGBA[4] = {0.0, 0.0, 0.0, 0.0};
        RCache.ClearRT(rt_ssfx_volumetric->pRT, ColorRGBA);
        return;
    }

    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

    FVF::TL* pv;
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    Fvector2 p0, p1;
    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    // Volumetric always at volsize res, default 1/8
    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w / RImplementation.o.volsize, h / RImplementation.o.volsize);

    ref_rt* rt_VolBlur[2] = {&rt_ssfx_volumetric_tmp, &rt_ssfx_volumetric};
    int pixelsize[4] = {0, 1, 1, 2}; // half pixel + pixelsize
    float pixelscale[4] = {2.0f, 0.5f, 2.0f, 0.5f};

    // BLUR ///////////////////////////////////////////////////////////////////
    for (int b = 0; b < 4; b++)
    {
        u_setrt(RCache, *rt_VolBlur[b % 2], 0, 0, NULL);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f);
        pv++;
        pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f);
        pv++;
        pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f);
        pv++;
        pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_volumetric_blur->E[b % 2]);
        RCache.set_c("blur_setup", w / RImplementation.o.volsize, h / RImplementation.o.volsize, pixelsize[b], pixelscale[b]);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }

    // Restore Viewport
    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);

    // COMBINE ////////////////////////////////////////////////////////////////
    u_setrt(RCache, rt_ssfx_accum, 0, 0, NULL);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f);
    pv++;
    pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f);
    pv++;
    pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f);
    pv++;
    pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_volumetric_blur->E[5]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_2->pSurface, rt_ssfx_accum->pSurface);
};

void CRenderTarget::phase_ssfx_water_blur()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

    float d_Z = EPS_S;
    float d_W = 1.0f;
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    Fvector2 p0, p1;
    p0.set(0.0f, 0.0f);
    p1.set(0.5f, 0.5f);

    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w / 2, h / 2);

    if (ps_ssfx_water.y > 0)
    {
        // BLUR PHASE 1 //////////////////////////////////////////////////////////
        u_setrt(RCache, rt_ssfx_temp2, 0, 0, NULL);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_water_blur->E[0]);
        RCache.set_c("blur_setup", 1, 0, 0, 2.0f / ps_ssfx_water.x);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

        // BLUR PHASE 2 //////////////////////////////////////////////////////////
        u_setrt(RCache, rt_ssfx_temp, 0, 0, NULL);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_water_blur->E[1]);
        RCache.set_c("blur_setup", 0, 1, 0, 1.0f);

        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }
    else
    {
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_temp2->pSurface, rt_ssfx_temp->pSurface);

        u_setrt(RCache, rt_ssfx_temp, 0, 0, NULL);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_water_blur->E[2]);
        RCache.set_c("blur_setup", 0, 0, 0, 2.0f / ps_ssfx_water.x);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }

    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);
    p1.set(1.0f, 1.0f);
};

void CRenderTarget::phase_ssfx_water_waves()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

    float d_Z = EPS_S;
    float d_W = 1.0f;
    u32 w = Device.dwWidth;
    u32 h = Device.dwHeight;

    Fvector2 p0, p1;
    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), 256, 256);

    u_setrt(RCache, rt_ssfx_water_waves_tmp, 0, 0, NULL);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_water_blur->E[5]);
    RCache.set_c("wind_setup", g_pGamePersistent->Environment().wind_anim.w, g_pGamePersistent->Environment().CurrentEnv->wind_velocity, 0, 0);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    //------------------
    u_setrt(RCache, rt_ssfx_water_waves, 0, 0, NULL);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_water_blur->E[4]);
    RCache.set_c("wind_setup", g_pGamePersistent->Environment().wind_anim.w, g_pGamePersistent->Environment().CurrentEnv->wind_velocity, 0, 0);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // Generate mip-maps
    HW.get_context(CHW::IMM_CTX_ID)->GenerateMips(rt_ssfx_water_waves->pTexture->get_SRView());

    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);
};

void CRenderTarget::phase_ssfx_sss()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(255, 255, 255, 255);

    float d_Z = EPS_S;
    float d_W = 1.0f;
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    Fvector2 p0, p1;
    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    u_setrt(RCache, rt_ssfx, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_sss->E[0]);

    RCache.set_c("m_current", Matrix_current);
    RCache.set_c("m_previous", Matrix_previous);
    RCache.set_c("m_prev_to_curr", Matrix_Prev_to_Cur);
    RCache.set_c("ssfx_sss", ps_ssfx_sss);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // BLUR
    u_setrt(RCache, rt_ssfx_temp2, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_sss->E[1]);

    //RCache.set_c("blur_setup", 0, 1, 0, 0);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // BLUR
    u_setrt(RCache, rt_ssfx_sss, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_sss->E[2]);

    RCache.set_c("blur_setup", 1, 0, 2, 0);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    //HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_sss->pTexture->surface_get(), rt_ssfx_temp2->pTexture->surface_get());
};

void CRenderTarget::phase_ssfx_sss_ext(light_Package& LP)
{
    static shared_str strLights("lights_data");
    static light* LightSlot[8];
    static u32 sss_currentframe;

    static xr_unordered_flat_set<light*> low_priority;
    low_priority.clear();

    static auto OnLightDestroy = [](light* l)
    {
        for (int i = 0; i < 8; i++)
        {
            if (LightSlot[i] == l)
                LightSlot[i] = nullptr;
        }
    };

    Fvector4 local_lights[8];
    for (u8 slot = 0; slot < 8; slot++)
        local_lights[slot].set(0, 0, 0, 0);

    {
        float FadeOut = 1.0f + ps_ssfx_sss.w;

        static xr_vector<light*> LightsSort;
        LightsSort.clear();
        bool CheckPackage = true;

        extern int ps_r2_shadow_omnipart_vischeck;

        if (Device.dwFrame > sss_currentframe)
        {
            sss_currentframe = Device.dwFrame + 2;

            xr_vector<light*>& source = LP.v_shadowed;

            // demonized: use whatever omni light visible by checking its parent
            // normally it should be omnipart_num 0, but with omnipart_vischeck its not guaranteed, hope its stable
            static xr_unordered_flat_set<light*> omni_parents;
            omni_parents.clear();
            for (u32 it = 0; it < source.size(); it++)
            {
                light* L = source[it];
                light* parent = L->omipart_parent;

                if ((L->omnipart_num == 0 || (parent && omni_parents.find(parent) == omni_parents.end())) && L->range > 1.5f)
                {
                    light* to_insert = L->omnipart_num == 0 ? L : parent;
                    if (to_insert)
                        omni_parents.insert(to_insert);

                    // Discard distant and disabled lights.
                    if (L->distance < 800 && L->flags.bActive && L->vis.visible)
                    {
                        L->distance_lpos = Device.vCameraPosition.distance_to(L->position);

                        if (L->distance_lpos <= (L->range * FadeOut))
                        {
                            light* LtoADD = L;
                            if (parent) // Omni is always parent
                                LtoADD = parent;

                            // If the player is inside the lights range, set as high priority
                            if (L->distance_lpos <= L->range)
                                LtoADD->sss_priority = 0;
                            else
                                LtoADD->sss_priority = 1;

                            LightsSort.push_back(LtoADD);
                        }
                    }
                }

                // Refresh hierarchy
                if (L->sss_refresh)
                {
                    L->sss_refresh = false;
                    if (L->m_parent)
                    {
                        for (u8 f = 0; f < 6; f++)
                            L->m_parent->omnipart[f]->sss_id = L->sss_id;
                    }
                }
            }
            //
            // Sort using distance and priority
            std::sort(LightsSort.begin(), LightsSort.end(), SortLights);

            for (u32 x = 0; x < LightsSort.size(); x++)
            {
                light* L = LightsSort[x];

                bool Add = true;
                s8 FreeSlot = -1;

                for (u8 slot = 0; slot < 8; slot++)
                {
                    if (LightSlot[slot])
                    {
                        if (LightSlot[slot]->sss_priority >= 1) // Low priority slot
                            low_priority.insert(LightSlot[slot]);

                        if (LightSlot[slot] == L)
                        {
                            Add = false;
                            break;
                        }
                    }
                    else
                        FreeSlot = slot;
                }

                if (Add)
                {
                    if (FreeSlot > -1)
                    {
                        LightSlot[FreeSlot] = L;

                        L->sss_id = FreeSlot;
                        //L->sss_remove_latency = 0;
                        L->sss_on_light_destroy.bind(OnLightDestroy);

                        if (L->flags.type == IRender_Light::OMNIPART)
                            L->sss_refresh = true; // Refresh hierarchy
                    }
                    else
                    {
                        // No free slot ( Priority to High priority lights )
                        if (L->sss_priority <= 0 && low_priority.size() > 0)
                        {
                            float light_far = 0;
                            s8 FarSlot = -1;

                            for (light* Far : low_priority)
                            {
                                if (Far->distance_lpos > light_far) // Use the low-priority slot with the light that is furthest away.
                                {
                                    light_far = Far->distance_lpos;
                                    FarSlot = Far->sss_id;
                                }
                            }

                            // Slot available
                            if (FarSlot > -1)
                            {
                                // Insta refresh low priority light
                                if (LightSlot[FarSlot]->m_parent)
                                {
                                    for (u8 f = 0; f < 6; f++)
                                        LightSlot[FarSlot]->m_parent->omnipart[f]->sss_id = -1;
                                }
                                else
                                    LightSlot[FarSlot]->sss_id = -1;

                                // Update slot
                                LightSlot[FarSlot] = L;
                                LightSlot[FarSlot]->sss_id = FarSlot;
                                L->sss_on_light_destroy.bind(OnLightDestroy);
                            }
                        }
                    }
                }
            }
        }
        else
        {
            // Don't check the sorted package when the frame is skipped
            CheckPackage = false;
        }

        for (u8 slot = 0; slot < 8; slot++)
        {
            if (LightSlot[slot])
            {
                // Check if the light still exist on the sorted Light Package
                bool Remove = true;

                if (CheckPackage)
                {
                    for (u32 x = 0; x < LightsSort.size(); x++)
                    {
                        light* L = LightsSort[x];

                        if (L == LightSlot[slot])
                        {
                            Remove = false;
                            break;
                        }
                    }
                }
                else
                {
                    // The distance calc was skipped, check here instead
                    LightSlot[slot]->distance_lpos = Device.vCameraPosition.distance_to(LightSlot[slot]->position);
                    Remove = false;
                }

                float Dist = LightSlot[slot]->distance_lpos;

                if (Dist > (LightSlot[slot]->range * FadeOut))
                    Remove = true;

                // Last check. Visibility and active flag --
                bool NoVis = true;

                // Full omni light check. ( Only if omnipart_vischeck )
                if (ps_r2_shadow_omnipart_vischeck && LightSlot[slot]->omipart_parent)
                {
                    for (u8 f = 0; f < 6; f++)
                    {
                        light* LCheck = LightSlot[slot]->m_parent->omnipart[f];
                        if (LCheck->flags.bActive && LCheck->vis.visible)
                        {
                            NoVis = false;
                            break;
                        }
                    }
                }
                else
                {
                    // Single light ( With omnipart_vischeck off, omni work like single )
                    NoVis = !LightSlot[slot]->flags.bActive || !LightSlot[slot]->vis.visible;
                }

                // Remove Light ( NoVis == Flag & vis | Remove == Out of range or LightsSort package )
                if (NoVis || Remove)
                {
                    // demonized: keep the light pointer for some frames to eliminate flicker, but also check if its actually been disabled
                    //LightSlot[slot]->sss_remove_latency++;
                    //if (LightSlot[slot]->sss_remove_latency > 5)
                    {
                        if (LightSlot[slot]->flags.type == IRender_Light::OMNIPART)
                            LightSlot[slot]->sss_refresh = true; // Refresh hierarchy

                        LightSlot[slot]->sss_id = -1;
                        LightSlot[slot]->sss_on_light_destroy.clear();
                        LightSlot[slot] = NULL;
                    }
                }
                else
                {
                    //LightSlot[slot]->sss_remove_latency = 0;

                    // Update Light
                    Fvector L_pos;

                    Device.mView.transform_tiny(L_pos, LightSlot[slot]->position);

                    // Distance Atte ( Use MaxAtte if the light range is bigger than the max sort range )
                    float MaxAtte = 1.0f - (clampr((LightSlot[slot]->distance - 780) / -100, 0.f, 1.f));
                    float Atte = 1.0f - (clampr((Dist - LightSlot[slot]->range * (FadeOut * 0.95f)) / -(LightSlot[slot]->range / FadeOut), 0.f, 1.f));

                    // ( Reminder ) The value is inverted ( 1.0 = Fadeout ~ 0.0 = Full Visible )
                    local_lights[slot].set(L_pos.x, L_pos.y, L_pos.z, std::max(MaxAtte, Atte));
                }
            }
        }
    }

    bool active_0_3 = false, active_4_7 = false;
    for (u8 slot = 0; slot < 4; ++slot)
        active_0_3 |= LightSlot[slot] != nullptr;
    for (u8 slot = 4; slot < 8; ++slot)
        active_4_7 |= LightSlot[slot] != nullptr;

#if RENDER == R_R4
    static ID3DRenderTargetView* cleared_tmp = nullptr;
    static ID3DRenderTargetView* cleared_ext = nullptr;
    static ID3DRenderTargetView* cleared_ext2 = nullptr;
    if (ps_r4_optimize_sss_ext)
    {
        const FLOAT white[4] = {1.f, 1.f, 1.f, 1.f};
        if (!active_0_3 && cleared_ext != rt_ssfx_sss_ext->pRT)
        {
            RCache.ClearRT(rt_ssfx_sss_ext->pRT, white);
            cleared_ext = rt_ssfx_sss_ext->pRT;
        }
        if (!active_4_7 && cleared_ext2 != rt_ssfx_sss_ext2->pRT)
        {
            RCache.ClearRT(rt_ssfx_sss_ext2->pRT, white);
            cleared_ext2 = rt_ssfx_sss_ext2->pRT;
        }
        if (!active_0_3 && !active_4_7)
        {
            if (cleared_tmp != rt_ssfx_sss_tmp->pRT)
            {
                RCache.ClearRT(rt_ssfx_sss_tmp->pRT, white);
                cleared_tmp = rt_ssfx_sss_tmp->pRT;
            }
            return;
        }
    }
    const bool run_0_3 = !ps_r4_optimize_sss_ext || active_0_3;
    const bool run_4_7 = !ps_r4_optimize_sss_ext || active_4_7;
    cleared_tmp = nullptr;
    if (run_0_3)
        cleared_ext = nullptr;
    if (run_4_7)
        cleared_ext2 = nullptr;
#else
    constexpr bool run_0_3 = true;
    constexpr bool run_4_7 = true;
#endif

    void* LightData = nullptr;
    u32 Offset = 0;
    u32 C = color_rgba(255, 255, 255, 255);
    float d_Z = EPS_S;
    float d_W = 1.0f;
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);
    Fvector2 p0 = {0.0f, 0.0f}, p1 = {1.0f, 1.0f};
    FVF::TL* pv = nullptr;

    if (run_0_3)
    {
        u_setrt(RCache, rt_ssfx_sss_tmp, nullptr, nullptr, nullptr);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        RCache.set_Element(s_ssfx_sss_ext->E[0]);
        RCache.set_c("m_prev_to_curr", Matrix_Prev_to_Cur);
        RCache.set_c("ssfx_sss", ps_ssfx_sss);
        RCache.set_c("id_offset", 0);
        LightData = nullptr;
        RCache.get_ConstantDirect(strLights, sizeof(local_lights), 0, 0, &LightData);
        if (LightData)
            CopyMemory(LightData, local_lights, sizeof(local_lights));

        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_sss_ext->pSurface, rt_ssfx_sss_tmp->pSurface);
    }

    // SSS Ext 2 -------------------------------------------------------
    if (run_4_7)
    {
        u_setrt(RCache, rt_ssfx_sss_tmp, nullptr, nullptr, nullptr);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
        pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
        pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
        pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        RCache.set_Element(s_ssfx_sss_ext->E[1]);
        RCache.set_c("m_prev_to_curr", Matrix_Prev_to_Cur);
        RCache.set_c("ssfx_sss", ps_ssfx_sss);
        RCache.set_c("m_current", Matrix_current);
        RCache.set_c("m_previous", Matrix_previous);
        RCache.set_c("id_offset", 1);
        LightData = nullptr;
        RCache.get_ConstantDirect(strLights, sizeof(local_lights), 0, 0, &LightData);
        if (LightData)
            CopyMemory(LightData, local_lights, sizeof(local_lights));

        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_sss_ext2->pSurface, rt_ssfx_sss_tmp->pSurface);
    }

    // Combine ---------------------------------------------------------

    u_setrt(RCache, rt_ssfx_sss_tmp, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_sss_ext->E[2]);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

void CRenderTarget::phase_ssfx_fog_scattering()
{
    u32 Offset = 0;
    Fvector2 p0, p1;

    u32 C = color_rgba(255, 255, 255, 255);
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    FVF::TL* pv;

    ref_rt* rt_Blur[2] = {&rt_blur_4, &rt_blur_2};

    for (int blurp = 0; blurp < 2; blurp++)
    {
        int SampleScale = 1 << (2 - blurp); // 0 = 4 -> 1 = 2

        set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w / SampleScale, h / SampleScale);

        u_setrt(RCache, *rt_Blur[blurp], 0, 0, NULL);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f);
        pv++;
        pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f);
        pv++;
        pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f);
        pv++;
        pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f);
        pv++;
        dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_fog_scattering->E[2 + blurp]);
        RCache.set_c("blur_setup", w / SampleScale, h / SampleScale, 0, 0);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }

    set_viewport_size(HW.get_context(CHW::IMM_CTX_ID), w, h);

    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;

    // Fog Scattering
    u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f);
    pv++;
    pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f);
    pv++;
    pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f);
    pv++;
    pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_fog_scattering->E[0]);
    RCache.set_c("ssfx_scattering_setup", ps_ssfx_fog_scattering, 0, 0, 0);

    RCache.set_Geometry(g_combine);

    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, dest_rt->pSurface);
}

void CRenderTarget::phase_ssfx_motion_blur()
{
    u32 Offset = 0;
    Fvector2 p0, p1;

    u32 C = color_rgba(255, 255, 255, 255);
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;

    // Motion Blur
    u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f);
    pv++;
    pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f);
    pv++;
    pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f);
    pv++;
    pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_motion_blur->E[0]);

    RCache.set_c("m_current", Matrix_current);
    RCache.set_c("m_previous", Matrix_previous);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, dest_rt->pSurface);
}

#endif
