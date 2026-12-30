#include "stdafx.h"

void CRenderTarget::phase_smap_spot_clear(CBackend& cmd_list)
{
    cmd_list.set_pass_targets(rt_smap_surf, nullptr, nullptr,
                              RImplementation.o.HW_smap ? rt_smap_depth : ref_rt{});
    IDirect3DSurface9* const depth_target = RImplementation.o.HW_smap ? rt_smap_depth->pRT : rt_smap_ZB;
    if (!RImplementation.o.HW_smap)
        cmd_list.set_ZB(depth_target);
    CHK_DX(HW.pDevice->Clear(0L, nullptr, D3DCLEAR_ZBUFFER, 0xffffffff, 1.0f, 0L));
}

void CRenderTarget::phase_smap_spot(CBackend& cmd_list, light* L)
{
    // Targets + viewport
    cmd_list.set_pass_targets(rt_smap_surf, nullptr, nullptr,
                              RImplementation.o.HW_smap ? rt_smap_depth : ref_rt{});
    IDirect3DSurface9* const depth_target = RImplementation.o.HW_smap ? rt_smap_depth->pRT : rt_smap_ZB;
    if (!RImplementation.o.HW_smap)
        cmd_list.set_ZB(depth_target);
    D3DVIEWPORT9 VP = {L->X.S.posX, L->X.S.posY, L->X.S.size, L->X.S.size, 0, 1};
    cmd_list.SetViewport(VP);

    // Misc		- draw only front-faces //back-faces
    cmd_list.set_CullMode(CULL_CCW);
    cmd_list.set_Stencil(FALSE);
    // no transparency
#pragma todo("can optimize for multi-lights covering more than say 50%...")
    if (RImplementation.o.HW_smap)
        cmd_list.set_ColorWriteEnable(FALSE);
    CHK_DX(HW.pDevice->Clear(0L, nullptr, D3DCLEAR_ZBUFFER, 0xffffffff, 1.0f, 0L));
}

void CRenderTarget::phase_smap_spot_tsh(CBackend& cmd_list, light* L)
{
    VERIFY(RImplementation.o.Tshadows);
    cmd_list.set_ColorWriteEnable();
    if (IRender_Light::OMNIPART == L->flags.type)
    {
        // omni-part
        CHK_DX(HW.pDevice->Clear(0L, NULL, D3DCLEAR_TARGET, 0xffffffff, 1.0f, 0L));
    }
    else
    {
        // real-spot
        // Select color-mask
        ref_shader shader = L->s_spot;
        if (!shader)
            shader = s_accum_spot;
        cmd_list.set_Element(shader->E[SE_L_FILL]);

        // Fill vertex buffer
        Fvector2 p0, p1;
        u32 Offset;
        u32 C = color_rgba(255, 255, 255, 255);
        float _w = float(L->X.S.size);
        float _h = float(L->X.S.size);
        float d_Z = EPS_S;
        float d_W = 1.f;
        p0.set(.5f / _w, .5f / _h);
        p1.set((_w + .5f) / _w, (_h + .5f) / _h);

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
        cmd_list.set_Geometry(g_combine);

        // draw
        cmd_list.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }
}
