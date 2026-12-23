#include "stdafx.h"


void CRenderTarget::phase_smaa()
{
	//Constants
	u32 Offset = 0;
	u32 C = color_rgba(0, 0, 0, 255);
	FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};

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
	//Edge detection
	u_setrt(rt_smaa_edgetex, nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x1, 0, 0, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
#if defined(USE_DX10) || defined(USE_DX11)	
	HW.pContext->ClearRenderTargetView(rt_smaa_edgetex->pRT, ColorRGBA);
#else
	CHK_DX( HW.pDevice->Clear(0L, NULL, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0L) );
#endif

	// Fill vertex buffer
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_smaa->E[0]);
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	//////////////////////////////////////////////////////////////////////////
	//Blending
	u_setrt(rt_smaa_blendtex, nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x1, 0, 0, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
#if defined(USE_DX10) || defined(USE_DX11)	
	HW.pContext->ClearRenderTargetView(rt_smaa_blendtex->pRT, ColorRGBA);
#else
	CHK_DX( HW.pDevice->Clear(0L, NULL, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1.0f, 0L) );	
#endif

	// Fill vertex buffer
	pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_smaa->E[1]);
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	//////////////////////////////////////////////////////////////////////////
	//Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
	ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
	u_setrt(dest_rt, nullptr, nullptr, nullptr);
#else
	u_setrt(rt_Generic_0, nullptr, nullptr, nullptr);
#endif	

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	// Fill vertex buffer
	pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_smaa->E[2]);
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

#if defined(USE_DX10) || defined(USE_DX11)
	HW.pContext->CopyResource(rt_Generic_0->pTexture->surface_get(), dest_rt->pTexture->surface_get());
#endif
}

#if defined(USE_DX11)

void CRenderTarget::phase_ssfx_taa()
{
	u32 Offset = 0;
	Fvector2 p0, p1;

	u32 C = color_rgba(255, 255, 255, 255);
	float w = float(Device.dwWidth);
	float h = float(Device.dwHeight);
	float d_Z = EPS_S;
	float d_W = 1.f;

	p0.set(0.0f, 0.0f);
	p1.set(1.0f, 1.0f);

	// Temp motion vectors
	u_setrt(rt_ssfx_accum, nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_ssfx_taa->E[0]);

	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	// TAA
	ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;

	u_setrt(dest_rt, nullptr, nullptr, nullptr); // rt_ssfx_taa
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_ssfx_taa->E[1]);
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	// Accumulate
	HW.pContext->CopyResource(rt_ssfx_taa_pv_frame->pTexture->surface_get(), dest_rt->pTexture->surface_get());

	// Sharpening phase
	u_setrt(rt_sceneAA, nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	// Draw COLOR
	RCache.set_Element(s_ssfx_taa->E[2]);
	
	RCache.set_c("taa_setup", ps_ssfx_taa);

	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

static u32 HVFrameLimit;

void CRenderTarget::phase_ssfx_upscale_pos()
{
    extern int heat_vision_hertz;

    const auto read_by = [this](const ref_shader& effect, u32 element)
    {
        const ShaderElement* E = effect->E[element]._get();
        return ElementReads(E, rt_upscaled_pos) || ElementReads(E, rt_upscaled_heat);
    };
    const bool lens = scope_3D_fake_enabled && !RImplementation.GMBase.RGraph.mapScopeHUDFix.empty();
    const bool effects = (ps_r2_nightvision > 0 && read_by(s_nightvision, ps_r2_nightvision)) ||
                         (ps_r2_heatvision > 0 && read_by(s_heatvision, ps_r2_heatvision)) ||
                         (scope_fake_enabled && read_by(s_fakescope, ps_r2_nightvision));
    // An upscaler keeps the history alive because the smaller heat target cannot seed it
    const bool keep = ps_ssfx_upscaler > Device.Upscalers::NONE || Device.m_SecondViewport.IsSVPActive();
    const FLOAT black[4] = {0.f, 0.f, 0.f, 0.f};
    if (!keep && !lens && !effects && !RImplementation.outside_reads_upscaled)
    {
        // A lens in an inventory icon still binds both, so it gets empty targets and no old frame
        if (!upscaled_pos_stale)
        {
            HW.pContext->ClearRenderTargetView(rt_upscaled_pos->pRT, black);
            HW.pContext->ClearRenderTargetView(rt_upscaled_heat->pRT, black);
        }
        upscaled_pos_stale = true;
        return;
    }
    if (upscaled_pos_stale)
    {
        upscaled_pos_stale = false;
        // A history alpha of 1 marks the old position as HUD, so the shader takes the new one
        const FLOAT restart[4] = {0.f, 0.f, 0.f, 1.f};
        HW.pContext->ClearRenderTargetView(rt_upscaled_pos_pv->pRT, restart);
        // A multisampled or smaller heat target cannot be copied into the history
        if (!RImplementation.o.dx10_msaa && rt_Heat->dwWidth == rt_upscaled_data_pv->dwWidth &&
            rt_Heat->dwHeight == rt_upscaled_data_pv->dwHeight)
            HW.pContext->CopyResource(rt_upscaled_data_pv->pSurface, rt_Heat->pSurface);
        else
            HW.pContext->ClearRenderTargetView(rt_upscaled_data_pv->pRT, black);
    }

    //if (Device.dwTimeGlobal > HVFrameLimit)
    {
        //Constants
        u32 Offset = 0;
        u32 C = color_rgba(0, 0, 0, 255);

        float w = float(Device.dwWidth);
        float h = float(Device.dwHeight);

      //  HVFrameLimit = Device.dwTimeGlobal + (heat_vision_hertz > 0 ? (1000 / heat_vision_hertz) : 0);

        // Build --
        u_setrt(rt_upscaled_pos, rt_upscaled_heat, nullptr, nullptr);

        RCache.set_CullMode(CULL_NONE);
        RCache.set_Stencil(FALSE);

        //Fill vertex buffer
        FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f); pv++;
        pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f); pv++;
        pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f); pv++;
        pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f); pv++;
        RCache.Vertex.Unlock(4, g_combine->vb_stride);

        //Set pass
        RCache.set_Element(s_ssfx_dlss->E[3]);

        //Set geometry
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);


        // Save and Pack temporal data --
        u_setrt(rt_upscaled_pos_pv, rt_upscaled_data_pv, nullptr, nullptr);

	    RCache.set_CullMode(CULL_NONE);
	    RCache.set_Stencil(FALSE);

        //Fill vertex buffer
        pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
        pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f); pv++;
        pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f); pv++;
        pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f); pv++;
        pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f); pv++;
        RCache.Vertex.Unlock(4, g_combine->vb_stride);

        //Set pass
        RCache.set_Element(s_ssfx_dlss->E[4]);

        //Set geometry
        RCache.set_Geometry(g_combine);
        RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

    }
}
#endif
