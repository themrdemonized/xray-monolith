#include "stdafx.h"

void CRenderTarget::phase_smap_direct(CBackend& cmd_list, light* L, u32 sub_phase)
{
    ref_rt shadow_rt = RImplementation.o.ssfx_core && sub_phase < light::DirectionalDataCount
                           ? rt_sun_smap_depth[sub_phase]
                           : rt_smap_depth;
    if (sub_phase == SE_SUN_RAIN_SMAP)
    {
        // Only the write view is private to the recording context.
        rt_smap_depth->set_slice_write(cmd_list.context_id, 0);
    }

    //	TODO: DX10: Check thst we will never need old SMap implementation
    // Targets
    if (RImplementation.o.HW_smap)
        cmd_list.set_pass_targets(rt_smap_surf, nullptr, nullptr, shadow_rt);
    //else								u_setrt	(rt_smap_surf, NULL, NULL, rt_smap_ZB);
    else
        VERIFY(!"Use HW SMap only for DX10!");

    //	Don't have rect clear for DX10
    //	TODO: DX9:	Full clear must be faster for the near phase for SLI
    //	inobody clears this buffer _this_ frame.
    // Clear
    //if (SE_SUN_NEAR==sub_phase)			{
    // optimized clear
    //	D3DRECT		R;
    //	R.x1		= L->X.D[0].minX;
    //	R.x2		= L->X.D[0].maxX;
    //	R.y1		= L->X.D[0].minY;
    //	R.y2		= L->X.D[0].maxY;
    //	CHK_DX							(HW.pDevice->Clear( 1L, &R,	  D3DCLEAR_ZBUFFER,	0xFFFFFFFF, 1.0f, 0L));
    //} else {
    // full-clear
    //	CHK_DX							(HW.pDevice->Clear( 0L, NULL, D3DCLEAR_ZBUFFER,	0xFFFFFFFF, 1.0f, 0L));
    //}

    cmd_list.ClearZB(shadow_rt->get_ZB(cmd_list.context_id), 1.0f);

    //	Prepare viewport for shadow map rendering
    if (sub_phase == SE_SUN_RAIN_SMAP)
    {
        D3D_VIEWPORT VP = {
            (float)L->X.D[0].minX, (float)L->X.D[0].minY,
            (float)(L->X.D[0].maxX - L->X.D[0].minX),
            (float)(L->X.D[0].maxY - L->X.D[0].minY),
            0, 1};
        //CHK_DX								(HW.pDevice->SetViewport(&VP));
        cmd_list.SetViewport(VP);
    }

    // Stencil	- disable
    cmd_list.set_Stencil(FALSE);

    //	TODO: DX10:	Implement culling reverse for DX10
    // Misc		- draw only front/back-faces
    /*
    if (SE_SUN_NEAR==sub_phase)			RCache.set_CullMode			( CULL_CCW	);	// near
    else								{
        if (RImplementation.o.HW_smap)	RCache.set_CullMode			( CULL_CW	);	// far, reversed
        else							RCache.set_CullMode			( CULL_CCW	);	// far, front-faces
    }
    if (RImplementation.o.HW_smap)		RCache.set_ColorWriteEnable	( FALSE		);
    else								RCache.set_ColorWriteEnable	( );
    */
}

void CRenderTarget::phase_smap_direct_tsh(CBackend& cmd_list, light* L, u32 sub_phase)
{
    VERIFY(RImplementation.o.Tshadows);
    //u32		_clr						= 0xffffffff;	//color_rgba(127,127,12,12);
    FLOAT ColorRGBA[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    cmd_list.set_ColorWriteEnable();
    //	Prepare viewport for shadow map rendering
    RImplementation.rmNormal(cmd_list);
    cmd_list.ClearRT(cmd_list.get_RT(0), ColorRGBA);
    //CHK_DX								(HW.pDevice->Clear( 0L, NULL, D3DCLEAR_TARGET,	_clr,	1.0f, 0L));
}
