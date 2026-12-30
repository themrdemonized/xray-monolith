#include "stdafx.h"

void CRenderTarget::phase_smaa()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);
    FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};

    float d_Z = EPS_S;
    float d_W = 1.0f;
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

    //////////////////////////////////////////////////////////////////////////
    //Edge detection
    u_setrt(RCache, rt_smaa_edgetex, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x1, 0, 0, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
#if defined(USE_DX10) || defined(USE_DX11)
    RCache.ClearRT(rt_smaa_edgetex->pRT, ColorRGBA);
#else
    CHK_DX(HW.pDevice->Clear(0L, NULL, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0L));
#endif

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
    RCache.set_Element(s_smaa->E[0]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    //////////////////////////////////////////////////////////////////////////
    //Blending
    u_setrt(RCache, rt_smaa_blendtex, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x1, 0, 0, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
#if defined(USE_DX10) || defined(USE_DX11)
    RCache.ClearRT(rt_smaa_blendtex->pRT, ColorRGBA);
#else
    CHK_DX(HW.pDevice->Clear(0L, NULL, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0L));
#endif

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
    RCache.set_Element(s_smaa->E[1]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    //////////////////////////////////////////////////////////////////////////
    //Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
    u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr);
#else
    u_setrt(RCache, rt_Generic_0, nullptr, nullptr, nullptr);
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
    RCache.set_Element(s_smaa->E[2]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

#if defined(USE_DX10) || defined(USE_DX11)
    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, dest_rt->pSurface);
#endif
}

#if defined(USE_DX11)

void CRenderTarget::phase_ssfx_taa()
{
    u32 Offset = 0;
    Fvector2 p0, p1;

    u32 C = color_rgba(255, 255, 255, 255);
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);
    float d_Z = EPS_S;
    float d_W = 1.f;

    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    // Temp motion vectors
    u_setrt(RCache, rt_ssfx_accum, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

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
    RCache.set_Element(s_ssfx_taa->E[0]);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // Update MV len history for next frame
    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_taa_data->pSurface, rt_ssfx_accum->pSurface);

    // TAA
    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;

    u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr); // rt_ssfx_taa
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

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
    RCache.set_Element(s_ssfx_taa->E[1]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // Accumulate
    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_ssfx_taa_pv_frame->pSurface, dest_rt->pSurface);

    // Sharpening phase
    u_setrt(RCache, rt_sceneAA, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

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
    RCache.set_Element(s_ssfx_taa->E[2]);

    RCache.set_c("taa_setup", ps_ssfx_taa);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

static u32 HVFrameLimit;

void CRenderTarget::phase_ssfx_upscale_pos()
{
    extern int heat_vision_hertz;
    //if (Device.dwTimeGlobal > HVFrameLimit)
    {
        //Constants
        u32 Offset = 0;
        u32 C = color_rgba(0, 0, 0, 255);

        float w = float(Device.dwWidth);
        float h = float(Device.dwHeight);

        //  HVFrameLimit = Device.dwTimeGlobal + (heat_vision_hertz > 0 ? (1000 / heat_vision_hertz) : 0);

        // Build --
        u_setrt(RCache, rt_upscaled_pos, rt_upscaled_heat, nullptr, nullptr);

        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        //Fill vertex buffer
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

        //Set pass
        RCache.set_Element(s_ssfx_dlss->E[3]);

        //Set geometry
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

        // Save and Pack temporal data --
        u_setrt(RCache, rt_upscaled_pos_pv, rt_upscaled_data_pv, nullptr, nullptr);

        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        //Fill vertex buffer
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

        //Set pass
        RCache.set_Element(s_ssfx_dlss->E[4]);

        //Set geometry
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }
}
#endif
