#include "stdafx.h"

// startup
void CRenderTarget::phase_scene_prepare()
{
    PIX_EVENT_C(phase_scene_prepare, dx10_marker_gbuffer);

    //	TODO: DX10: Check if we need to set RT here.
    if (!RImplementation.o.dx10_msaa)
        u_setrt(RCache, Device.dwWidth, Device.dwHeight, rt_Position->pRT, NULL, NULL, HW.pBaseZB);
    else
        u_setrt(RCache, Device.dwWidth, Device.dwHeight, rt_Position->pRT, NULL, NULL, rt_MSAADepth->pZRT);

    FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    RCache.ClearRT(rt_Position->pRT, ColorRGBA);

    //--DSR-- HeatVision_start
    RCache.ClearRT(rt_Heat->pRT, ColorRGBA);
    //--DSR-- HeatVision_end

    if (!RImplementation.o.dx10_msaa)
        RCache.ClearZB(HW.pBaseZB, 1.0f, 0);
    else
    {
        RCache.ClearZB(rt_MSAADepth->pZRT, 1.0f, 0);
        RCache.ClearZB(HW.pBaseZB, 1.0f, 0);
    }

    //	Igor: for volumetric lights
    m_bHasActiveVolumetric = false;
    m_bHasActiveVolumetric_spot = false;
    //	Clear later if try to draw volumetric
}

// begin
void CRenderTarget::phase_scene_begin()
{
    bind_scene_targets(RCache);
}

void CRenderTarget::bind_scene_targets(CBackend& cmd_list)
{
    SSManager.SetAnisotropyEnabled(cmd_list.context_id, true);
    ID3DDepthStencilView* depth = RImplementation.o.dx10_msaa ? rt_MSAADepth->pZRT : HW.pBaseZB;
    const ref_rt& albedo = RImplementation.o.albedo_wo ? rt_Accumulator : rt_Color;
    u_setrt(cmd_list, rt_Position, albedo, rt_Heat, rt_ssfx_motion_vectors, depth);

    // Mark G-buffer geometry in the low stencil bits, preserving the MSAA edge bit.
    cmd_list.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x01, 0xff, 0x7f, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE,
                         D3DSTENCILOP_KEEP);
    cmd_list.set_CullMode(CULL_CCW);
    cmd_list.set_ColorWriteEnable();
}

void CRenderTarget::disable_aniso()
{
    SSManager.SetAnisotropyEnabled(CHW::IMM_CTX_ID, false);
}

// end
void CRenderTarget::phase_scene_end()
{
    disable_aniso();

    RCache.set_RT(NULL, 3); // Always reset the 4th RT ( Motion Vectors )

    if (!RImplementation.o.albedo_wo)
        return;

    // transfer from "rt_Accumulator" into "rt_Color"
    if (!RImplementation.o.dx10_msaa)
        u_setrt(RCache, rt_Color, 0, 0, HW.pBaseZB);
    else
        u_setrt(RCache, rt_Color, 0, 0, rt_MSAADepth->pZRT);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00); // stencil should be >= 1
    if (RImplementation.o.nvstencil)
        u_stencil_optimize(RCache, CRenderTarget::SO_Combine);
    RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00); // stencil should be >= 1
    RCache.set_ColorWriteEnable();

    // common calc for quad-rendering
    u32 Offset;
    u32 C = color_rgba(255, 255, 255, 255);
    float _w = float(Device.dwWidth);
    float _h = float(Device.dwHeight);
    Fvector2 p0, p1;
    p0.set(.5f / _w, .5f / _h);
    p1.set((_w + .5f) / _w, (_h + .5f) / _h);
    float d_Z = EPS_S, d_W = 1.f;

    // Fill vertex buffer
    FVF::TL* pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(EPS, float(_h + EPS), d_Z, d_W, C, p0.x, p1.y);
    pv++;
    pv->set(EPS, EPS, d_Z, d_W, C, p0.x, p0.y);
    pv++;
    pv->set(float(_w + EPS), float(_h + EPS), d_Z, d_W, C, p1.x, p1.y);
    pv++;
    pv->set(float(_w + EPS), EPS, d_Z, d_W, C, p1.x, p0.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine->vb_stride);

    // if (stencil>=1 && aref_pass)	stencil = light_id
    RCache.set_Element(s_accum_mask->E[SE_MASK_ALBEDO]); // masker
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}
