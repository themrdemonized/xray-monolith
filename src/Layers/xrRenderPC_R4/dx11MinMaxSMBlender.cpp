#include "stdafx.h"
#include "dx11MinMaxSMBlender.h"

void CBlender_createminmax::Compile(CBlender_Compile& C)
{
    IBlender::Compile(C);

    // Every sun cascade has its own shadow map with ssfx_core
    LPCSTR smap_name[3] = {r2_RT_sun_smap_depth0, r2_RT_sun_smap_depth1, r2_RT_sun_smap_depth2};

    switch (C.iElement)
    {
    case SE_SUN_NEAR:
    case SE_SUN_MIDDLE:
    case SE_SUN_FAR:
        C.r_Pass("stub_notransform_2uv", "create_minmax_sm", false, FALSE, FALSE, FALSE);
        C.PassSET_ZB(FALSE, FALSE, FALSE);

        C.r_dx10Texture("s_smap", !RImplementation.o.ssfx_core ? r2_RT_smap_depth : smap_name[C.iElement]);

        C.r_dx10Sampler("smp_nofilter");

        C.r_End();

        break;
    }
}
