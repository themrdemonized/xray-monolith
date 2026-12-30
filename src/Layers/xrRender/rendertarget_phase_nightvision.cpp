#include "stdafx.h"

void CRenderTarget::phase_nightvision()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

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
    //Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
    if (RImplementation.o.ssfx_core)
        u_setrt(RCache, rt_sceneFinal, nullptr, nullptr, nullptr);
    else
        u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr);
#else
    u_setrt(RCache, rt_Generic_0, nullptr, nullptr, nullptr);
#endif

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    //Fill vertex buffer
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

    //Set pass
    RCache.set_Element(s_nightvision->E[ps_r2_nightvision]);

    //Set geometry
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

#if defined(USE_DX10) || defined(USE_DX11)
    if (RImplementation.o.ssfx_core)
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_sceneAA->pSurface, rt_sceneFinal->pSurface);
    else
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, dest_rt->pSurface);
#endif
};

//crookr
void CRenderTarget::phase_fakescope()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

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
    //Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
    if (RImplementation.o.ssfx_core)
        u_setrt(RCache, rt_sceneFinal, nullptr, nullptr, nullptr);
    else
        u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    //Fill vertex buffer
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

    //Set pass
    RCache.set_Element(s_fakescope->E[ps_r2_nightvision]);

    //Set geometry
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    if (RImplementation.o.ssfx_core)
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_sceneAA->pSurface, rt_sceneFinal->pSurface);
    else
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, dest_rt->pSurface);
#else
    //Main pass (we avoid write-read from the same buffer)
    u_setrt(RCache, rt_Generic_PingPong, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    //Fill vertex buffer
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

    //Set pass
    RCache.set_Element(s_fakescope->E[0]);

    //Set geometry
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    //Draw to rt_Generic_0
    u_setrt(RCache, rt_Generic_0, nullptr, nullptr, nullptr);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    //Fill vertex buffer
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

    //Set pass
    RCache.set_Element(s_fakescope->E[1]);

    //Set geometry
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
#endif
};

//--DSR-- HeatVision_start
void CRenderTarget::phase_heatvision()
{
    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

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
    //Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
    ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
    if (RImplementation.o.ssfx_core)
        u_setrt(RCache, rt_sceneFinal, nullptr, nullptr, nullptr);
    else
        u_setrt(RCache, dest_rt, nullptr, nullptr, nullptr);
#else
    u_setrt(RCache, rt_Generic_0, nullptr, nullptr, nullptr);
#endif

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    //Fill vertex buffer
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

    //Set pass
    RCache.set_Element(s_heatvision->E[ps_r2_heatvision]);

    //Set geometry
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

#if defined(USE_DX10) || defined(USE_DX11)
    if (RImplementation.o.ssfx_core)
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_sceneAA->pSurface, rt_sceneFinal->pSurface);
    else
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_0->pSurface, dest_rt->pSurface);
#endif
};
//--DSR-- HeatVision_start

#if defined(USE_DX11) //  Redotix99: for 3D Shader Based Scopes 		(sorry for using the nightvision phase file)
void CRenderTarget::phase_3DSSReticle()
{
    if (!RImplementation.o.ssfx_core)
    {
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_2->pSurface, RImplementation.Target->rt_Position->pSurface);

        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_Generic_temp->pSurface, rt_Generic_0->pSurface);

        u_setrt(RCache, RImplementation.Target->rt_Generic_0, RImplementation.Target->rt_Position, 0, HW.pBaseZB);
    }
    else
    {
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(rt_sceneFinal->pSurface, rt_sceneAA->pSurface);
        u_setrt(RCache, rt_sceneAA, 0, 0, rt_tempzb->pZRT);
    }

    RCache.set_CullMode(CULL_CCW);
    RCache.set_Stencil(FALSE);
    RCache.set_ColorWriteEnable();

    RImplementation.render_Reticle();
};
#endif
