#include "stdafx.h"

void CRenderTarget::phase_smap_direct(CBackend& cmd_list, light* L, u32 sub_phase)
{
    // Targets
    cmd_list.set_pass_targets(rt_smap_surf, nullptr, nullptr,
                              RImplementation.o.HW_smap ? rt_smap_depth : ref_rt{});
    if (!RImplementation.o.HW_smap)
        cmd_list.set_ZB(rt_smap_ZB);

    // Clear
    if (SE_SUN_NEAR == sub_phase)
    {
        // optimized clear
        D3DRECT R;
        R.x1 = L->X.D[sub_phase].minX;
        R.x2 = L->X.D[sub_phase].maxX;
        R.y1 = L->X.D[sub_phase].minY;
        R.y2 = L->X.D[sub_phase].maxY;
        CHK_DX(HW.pDevice->Clear(1L, &R, D3DCLEAR_ZBUFFER, 0xFFFFFFFF, 1.0f, 0L));
    }
    else
    {
        // full-clear
        CHK_DX(HW.pDevice->Clear(0L, NULL, D3DCLEAR_ZBUFFER, 0xFFFFFFFF, 1.0f, 0L));
    }

    // Stencil	- disable
    cmd_list.set_Stencil(FALSE);

    // Misc		- draw only front/back-faces
    /*
    if (SE_SUN_NEAR==sub_phase)			RCache.set_CullMode			( CULL_CCW	);	// near
    else								{
        if (RImplementation.o.HW_smap)	RCache.set_CullMode			( CULL_CW	);	// far, reversed
        else							RCache.set_CullMode			( CULL_CCW	);	// far, front-faces
    }
    */
    //	Cull always CCW. If you want to revert to previouse solution, please, revert bias setup/
    cmd_list.set_CullMode(CULL_CCW); // near
    if (RImplementation.o.HW_smap)
        cmd_list.set_ColorWriteEnable(FALSE);
    else
        cmd_list.set_ColorWriteEnable();
}

void CRenderTarget::phase_smap_direct_tsh(CBackend& cmd_list, light* L, u32 sub_phase)
{
    VERIFY(RImplementation.o.Tshadows);
    u32 _clr = 0xffffffff; //color_rgba(127,127,12,12);
    cmd_list.set_ColorWriteEnable();
    CHK_DX(HW.pDevice->Clear(0L, NULL, D3DCLEAR_TARGET, _clr, 1.0f, 0L));
}
