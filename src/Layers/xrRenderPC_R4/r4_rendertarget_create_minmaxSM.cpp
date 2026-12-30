#include "stdafx.h"

void CRenderTarget::create_minmax_SM(CBackend& cmd_list, u32 sub_phase)
{
    u32 Offset;
    float d_Z = EPS_S, d_W = 1.f;
    u32 C = color_rgba(255, 255, 255, 255);

    // Fill vertex buffer
    FVF::TL2uv* pv = (FVF::TL2uv*)dxRenderDeviceRender::Instance().Vertex.Lock(4, g_combine_2UV->vb_stride, Offset);
    pv->set(-1, -1, 0, d_W, C, 0, 1, 0, 0);
    pv++;
    pv->set(-1, 1, d_Z, d_W, C, 0, 0, 0, 0);
    pv++;
    pv->set(1, -1, d_Z, d_W, C, 1, 1, 0, 0);
    pv++;
    pv->set(1, 1, d_Z, d_W, C, 1, 0, 0, 0);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, g_combine_2UV->vb_stride);
    //u_setrt	(rt_smap_depth_minmax_temp,NULL,NULL,NULL);
    u_setrt(cmd_list, rt_smap_depth_minmax, NULL, NULL, NULL);
    RImplementation.rmNormal(cmd_list);
    cmd_list.set_Element(s_create_minmax_sm->E[sub_phase]);
    cmd_list.set_Geometry(g_combine_2UV);
    cmd_list.StateManager.SetStencil(FALSE, D3DCMP_ALWAYS, 0x80, 0xFF, 0x80, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE,
                                     D3DSTENCILOP_KEEP);
    cmd_list.StateManager.SetColorWriteEnable(D3D_COLOR_WRITE_ENABLE_ALL);
    cmd_list.StateManager.SetDepthFunc(D3DCMP_ALWAYS);
    cmd_list.StateManager.SetDepthEnable(FALSE);
    cmd_list.StateManager.SetCullMode(D3DCULL_NONE);
    cmd_list.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    cmd_list.StateManager.SetColorWriteEnable(D3D_COLOR_WRITE_ENABLE_ALL);
}
