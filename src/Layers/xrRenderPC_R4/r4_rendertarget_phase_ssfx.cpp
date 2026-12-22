#include "stdafx.h"

#include "NGXWrapper.h"
#include "FSR3Wrapper.h"

void CRenderTarget::phase_ssfx_fsr()
{
    PIX_EVENT(UPSCALER_FSR);
    g_FSR3Wrapper.DispatchUpscale();
}


void CRenderTarget::phase_ssfx_dlss() 
{
	PIX_EVENT(UPSCALER_DLSS);
	g_SLWrapper.SL_DLSS_Evaluate();
}


void CRenderTarget::phase_ssfx_dlss_sharp()
{
    if (ps_ssfx_upscaler_sharp <= 0)
        return;
    
	//Constants
	u32 Offset = 0;
	u32 C = color_rgba(0, 0, 0, 0);

	float w = float(Device.dwWidth);
	float h = float(Device.dwHeight);

	u_setrt(rt_sceneFinal, 0, 0, NULL);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	// Fill vertex buffer
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f); pv++;
	pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f); pv++;
	pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f); pv++;
	pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_ssfx_dlss->E[1]);
	RCache.set_c("taa_setup", 0,0,ps_ssfx_upscaler_sharp,0);

	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // Final output `rt_sceneAA`
    HW.pContext->CopyResource(RImplementation.Target->rt_sceneAA->pSurface, RImplementation.Target->rt_sceneFinal->pSurface);

}


// Stretches the scene depth over the whole base depth buffer for draws after the upscaler
void CRenderTarget::phase_ssfx_upscale_depth()
{
	PIX_EVENT(UPSCALE_DEPTH);

	u32 Offset = 0;
	u32 C = color_rgba(0, 0, 0, 0);

	float w = float(Device.dwWidth);
	float h = float(Device.dwHeight);

	// The scene fills only the render size corner of rt_tempzb
	float u = float(Device.Real_Width) / w;
	float v = float(Device.Real_Height) / h;

	u_setrt(Device.dwWidth, Device.dwHeight, NULL, NULL, NULL, HW.pBaseZB);

	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, h, EPS_S, 1.0f, C, 0.0f, v); pv++;
	pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f); pv++;
	pv->set(w, h, EPS_S, 1.0f, C, u, v); pv++;
	pv->set(w, 0, EPS_S, 1.0f, C, u, 0.0f); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	RCache.set_Element(s_ssfx_dlss->E[5]);
	RCache.set_ZFunc(D3DCMP_ALWAYS);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}


void CRenderTarget::phase_ssfx_special_pos()
{
    PIX_EVENT(phase_ssfx_special_pos);
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    u_setrt(rt_ssfx_pos_special, 0, 0, 0);

    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    FVF::TL *pv = (FVF::TL *)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f);
    pv++;
    pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f);
    pv++;
    pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f);
    pv++;
    pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f);
    pv++;
    RCache.Vertex.Unlock(4, g_combine->vb_stride);

    // Draw
    RCache.set_Element(s_ssfx_special_pos->E[0]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}


void CRenderTarget::phase_ssfx_build_terrain()
{
    u32 Offset = 0;
    Fvector2 p0, p1;

    u32 C = color_rgba(255, 255, 255, 255);
    float w = float(Device.dwWidth);
    float h = float(Device.dwHeight);

    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    set_viewport_size(HW.pContext, 2048, 2048);

    // Motion Blur
    u_setrt(rt_ssfx_terrain_height, nullptr, nullptr, nullptr);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    FVF::TL *pv = (FVF::TL *)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f); pv++;
    pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f); pv++;
    pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f); pv++;
    pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f); pv++;
    RCache.Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_terrain->E[0]);

    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    // Generate mip-maps
    HW.pContext->GenerateMips(rt_ssfx_terrain_height->pTexture->get_SRView());

    set_viewport_size(HW.pContext, w, h);
}


void CRenderTarget::phase_ssfx_rain_ripples()
{
    if (g_pGamePersistent->Environment().CurrentEnv->rain_density < EPS_L)
        return;

    //Constants
    u32 Offset = 0;
    u32 C = color_rgba(0, 0, 0, 255);

    float d_Z = EPS_S;
    float d_W = 1.0f;
    u32 w = Device.dwWidth;
    u32 h = Device.dwHeight;

    Fvector2 p0, p1;
    p0.set(0.0f, 0.0f);
    p1.set(1.0f, 1.0f);

    set_viewport_size(HW.pContext, 512, 512);

    FVF::TL *pv;
    ref_rt *rt_Ripples[2] = {&rt_ssfx_rain_ripples, &rt_ssfx_rain_ripples_prev};

    // Render 2 times to speed up simulation. I can't cheat more in the shader
    for (int b = 0; b < 2; b++)
    {
        u_setrt(*rt_Ripples[b], 0, 0, NULL);
        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        // Fill vertex buffer
        pv = (FVF::TL *)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, d_Z, d_W, C, p0.x, p1.y); pv++;
        pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
        pv->set(w, h, d_Z, d_W, C, p1.x, p1.y); pv++;
        pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y); pv++;
        RCache.Vertex.Unlock(4, g_combine->vb_stride);

        // Draw COLOR
        RCache.set_Element(s_ssfx_rain->E[2 + b]);
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
    }

    // Build normal
    u_setrt(rt_ssfx_rain_ripples, 0, 0, NULL);
    RCache.set_CullMode(CULL_NONE);
    RCache.set_Stencil(FALSE);

    // Fill vertex buffer
    pv = (FVF::TL *)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
    pv->set(0, h, d_Z, d_W, C, p0.x, p1.y); pv++;
    pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
    pv->set(w, h, d_Z, d_W, C, p1.x, p1.y); pv++;
    pv->set(w, 0, d_Z, d_W, C, p1.x, p0.y); pv++;
    RCache.Vertex.Unlock(4, g_combine->vb_stride);

    // Draw COLOR
    RCache.set_Element(s_ssfx_rain->E[4]);
    RCache.set_Geometry(g_combine);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    HW.pContext->GenerateMips(rt_ssfx_rain_ripples->pTexture->get_SRView());

    set_viewport_size(HW.pContext, w, h);
}
