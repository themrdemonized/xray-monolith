#include "stdafx.h"

void CRenderTarget::phase_rain(CBackend& cmd_list)
{
    if (!RImplementation.o.dx10_msaa)
        u_setrt(cmd_list, rt_Color, NULL, NULL, HW.pBaseZB);
    else
        u_setrt(cmd_list, rt_Color, NULL, NULL, rt_MSAADepth->pZRT);
    //u_setrt	(rt_Normal,NULL,NULL,HW.pBaseZB);
    RImplementation.rmNormal(cmd_list);
}
