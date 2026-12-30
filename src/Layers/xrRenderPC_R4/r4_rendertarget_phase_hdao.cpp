#include "stdafx.h"

static unsigned int g_uGroupTexelDimension = 56;
static unsigned int g_uGroupTexelOverlap = 12;
static unsigned int g_uGroupTexelDimensionAfterOverlap = g_uGroupTexelDimension - 2 * g_uGroupTexelOverlap;

void CRenderTarget::phase_hdao()
{
    if (ps_r_ssao > 0)
    {
        CBackend& cmd_list = RCache;
        ShaderElement* S;

        if (!RImplementation.o.dx10_msaa)
            S = (&*(s_hdao_cs->E[0]));
        else
            S = (&*(s_hdao_cs_msaa->E[0]));

        SPass& P = *(S->passes[0]);
        cmd_list.set_States(P.state);
        cmd_list.set_Constants(P.constants);
        cmd_list.set_Textures(P.T);
        cmd_list.set_CS(P.cs);

        // set the cs shader output
        UINT UAVInitialCounts = 1;
        ID3D11UnorderedAccessView* uav[1] = {0};
        ID3D11RenderTargetView* oldrtv[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        ID3D11DepthStencilView* olddsv;
        ID3D11RenderTargetView* rtv[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        ID3D11ShaderResourceView* srv[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        //ID3D11ShaderResourceView* new_srv[2]={rt_ssao_temp1->pTexture->m_pSRView,rt_ssao_temp2->pTexture->m_pSRView};
        HW.get_context(CHW::IMM_CTX_ID)->OMGetRenderTargets(8, oldrtv, &olddsv);
        HW.get_context(CHW::IMM_CTX_ID)->OMSetRenderTargets(8, rtv, NULL);
        //HW.get_context(CHW::IMM_CTX_ID)->CSSetShaderResources( 0, 2, new_srv );
        HW.get_context(CHW::IMM_CTX_ID)->CSSetUnorderedAccessViews(0, 1, &rt_ssao_temp->pUAView, &UAVInitialCounts);

        int iGroupsX = (int)ceil((float)get_width(cmd_list) / (float)g_uGroupTexelDimensionAfterOverlap);
        int iGroupsY = (int)ceil((float)get_height(cmd_list) / (float)g_uGroupTexelDimensionAfterOverlap);
        cmd_list.Compute(iGroupsX, iGroupsY, 1);

        HW.get_context(CHW::IMM_CTX_ID)->CSSetUnorderedAccessViews(0, 1, uav, &UAVInitialCounts);
        HW.get_context(CHW::IMM_CTX_ID)->CSSetShaderResources(0, 16, srv);
        HW.get_context(CHW::IMM_CTX_ID)->OMSetRenderTargets(8, oldrtv, olddsv);
        for (u32 i = 0; i < 8; ++i)
            _RELEASE(oldrtv[i]);
        _RELEASE(olddsv);
    }
}
