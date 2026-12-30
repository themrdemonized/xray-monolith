#include "stdafx.h"
#pragma hdrstop

#include "ResourceManager.h"
#ifndef _EDITOR
#include "../../xrEngine/Render.h"
#else
#include "../../Include/xrAPI/xrAPI.h"
#endif

#if !defined(USE_DX10) && !defined(USE_DX11)
bool g_dx9_reset_in_progress = false;
extern xr_task_group textures_load_tasks;
#endif

void CResourceManager::reset_begin()
{
#if !defined(USE_DX10) && !defined(USE_DX11)
    g_dx9_reset_in_progress = true;
    // Finish background texture creation before the device enters its lost/reset state.
    textures_load_tasks.wait();
    // Drop device-owned references before checking which resources survive teardown.
    // A lost device only permits Reset, TestCooperativeLevel and Release calls.
    if (HW.pDevice->TestCooperativeLevel() == D3D_OK)
    {
        for (u32 stage = 0; stage < CBackend::mtMaxPixelShaderTextures; ++stage)
            HW.pDevice->SetTexture(stage, nullptr);
        if (HW.Caps.geometry_major >= 3)
            for (u32 stage = 0; stage < CBackend::mtMaxVertexShaderTextures; ++stage)
                HW.pDevice->SetTexture(D3DVERTEXTEXTURESAMPLER0 + stage, nullptr);
        D3DCAPS9 caps = {};
        if (SUCCEEDED(HW.pDevice->GetDeviceCaps(&caps)))
        {
            for (u32 stream = 0; stream < caps.MaxStreams; ++stream)
                HW.pDevice->SetStreamSource(stream, nullptr, 0, 0);
            for (u32 target = 1; target < caps.NumSimultaneousRTs; ++target)
                HW.pDevice->SetRenderTarget(target, nullptr);
        }
        HW.pDevice->SetIndices(nullptr);
        HW.pDevice->SetDepthStencilSurface(nullptr);
        HW.pDevice->SetRenderTarget(0, HW.pBaseRT);
        RCache.OnFrameEnd();
    }
#endif

    // destroy state-blocks
    for (u32 _it = 0; _it < v_states.size(); _it++)
        _RELEASE(v_states[_it]->state);

    // destroy RTs
    for (map_RTIt rt_it = m_rtargets.begin(); rt_it != m_rtargets.end(); rt_it++)
        rt_it->second->reset_begin();
    //	DX10 cut 	for (map_RTCIt rtc_it=m_rtargets_c.begin(); rtc_it!=m_rtargets_c.end(); rtc_it++)
    //	DX10 cut 		rtc_it->second->reset_begin();

    // destroy DStreams
    dxRenderDeviceRender::Instance().old_QuadIB = dxRenderDeviceRender::Instance().QuadIB;
    HW.stats_manager.decrement_stats_ib(dxRenderDeviceRender::Instance().QuadIB);
#if !defined(USE_DX10) && !defined(USE_DX11)
    dx9_release_reset_resource(dxRenderDeviceRender::Instance().QuadIB, "quad index buffer");
#else
    _RELEASE(dxRenderDeviceRender::Instance().QuadIB);
#endif

    dxRenderDeviceRender::Instance().Index.reset_begin();
    dxRenderDeviceRender::Instance().Vertex.reset_begin();

#if !defined(USE_DX10) && !defined(USE_DX11)
    // Aliases can keep a default-pool texture alive after its CRT owner was destroyed.
    for (const auto& entry : m_textures)
    {
        ID3DBaseTexture* surface = entry.second->surface_get();
        if (!surface)
            continue;
        D3DPOOL pool = D3DPOOL_MANAGED;
        HRESULT result = E_FAIL;
        switch (surface->GetType())
        {
        case D3DRTYPE_TEXTURE: {
            D3DSURFACE_DESC desc = {};
            result = static_cast<IDirect3DTexture9*>(surface)->GetLevelDesc(0, &desc);
            pool = desc.Pool;
            break;
        }
        case D3DRTYPE_CUBETEXTURE: {
            D3DSURFACE_DESC desc = {};
            result = static_cast<IDirect3DCubeTexture9*>(surface)->GetLevelDesc(0, &desc);
            pool = desc.Pool;
            break;
        }
        case D3DRTYPE_VOLUMETEXTURE: {
            D3DVOLUME_DESC desc = {};
            result = static_cast<IDirect3DVolumeTexture9*>(surface)->GetLevelDesc(0, &desc);
            pool = desc.Pool;
            break;
        }
        }
        if (SUCCEEDED(result) && pool == D3DPOOL_DEFAULT)
            Msg("! DX9 reset: default-pool texture remains: %s (%p)", entry.first, surface);
        surface->Release();
    }
#endif
}

bool cmp_rt(const CRT* A, const CRT* B)
{
    return A->_order < B->_order;
}
//	DX10 cut bool	cmp_rtc	(const CRTC* A,const CRTC* B)	{ return A->_order < B->_order; }

void CResourceManager::reset_end()
{
#if !defined(USE_DX10) && !defined(USE_DX11)
    g_dx9_reset_in_progress = false;
#endif
    // create RDStreams
    dxRenderDeviceRender::Instance().Vertex.reset_end();
    dxRenderDeviceRender::Instance().Index.reset_end();
    Evict();
    dxRenderDeviceRender::Instance().CreateQuadIB();

    // remark geom's which point to dynamic VB/IB
    {
        for (u32 _it = 0; _it < v_geoms.size(); _it++)
        {
            SGeometry* _G = v_geoms[_it];
            if (_G->vb == dxRenderDeviceRender::Instance().Vertex.old_pVB)
                _G->vb = dxRenderDeviceRender::Instance().Vertex.Buffer();

            // Here we may recover the buffer using one of
            // RCache's index buffers.
            // Do not remove else.
            if (_G->ib == dxRenderDeviceRender::Instance().Index.old_pIB)
            {
                _G->ib = dxRenderDeviceRender::Instance().Index.Buffer();
            }
            else if (_G->ib == dxRenderDeviceRender::Instance().old_QuadIB)
            {
                _G->ib = dxRenderDeviceRender::Instance().QuadIB;
            }
        }
    }

    // create RTs in the same order as them was first created
    {
        // RT
#pragma todo("container is created in stack!")
        xr_vector<CRT*> rt;
        for (map_RTIt rt_it = m_rtargets.begin(); rt_it != m_rtargets.end(); rt_it++)
            rt.push_back(rt_it->second);
        std::sort(rt.begin(), rt.end(), cmp_rt);
        for (u32 _it = 0; _it < rt.size(); _it++)
            rt[_it]->reset_end();
    }
    {
        // RTc
#pragma todo("container is created in stack!")
        //	DX10 cut 		xr_vector<CRTC*>	rt;
        //	DX10 cut 		for (map_RTCIt rt_it=m_rtargets_c.begin(); rt_it!=m_rtargets_c.end(); rt_it++)	rt.push_back(rt_it->second);
        //	DX10 cut 		std::sort(rt.begin(),rt.end(),cmp_rtc);
        //	DX10 cut 		for (u32 _it=0; _it<rt.size(); _it++)	rt[_it]->reset_end	();
    }

    // create state-blocks
    {
        for (u32 _it = 0; _it < v_states.size(); _it++)
#if defined(USE_DX10) || defined(USE_DX11)
            v_states[_it]->state = ID3DState::Create(v_states[_it]->state_code);
#else  //	USE_DX10
            v_states[_it]->state = v_states[_it]->state_code.record();
#endif //	USE_DX10
    }

    // create everything, renderer may use
    ::Render->reset_end();
    Dump(true);
}

template <class C>
void mdump(C c)
{
    if (0 == c.size())
        return;
    for (C::iterator I = c.begin(); I != c.end(); I++)
        Msg("*        : %3d: %s", I->second->ref_count.load(std::memory_order_relaxed), I->second->cName.c_str());
}

CResourceManager::~CResourceManager()
{
    DestroyNecessaryTextures();
    m_prefetched.clear();
    Dump(false);
}

void CResourceManager::Dump(bool bBrief)
{
    xrCriticalSectionGuard guard(creationGuard);
    Msg("* RM_Dump: textures  : %d", m_textures.size());
    if (!bBrief)
        mdump(m_textures);
    Msg("* RM_Dump: rtargets  : %d", m_rtargets.size());
    if (!bBrief)
        mdump(m_rtargets);
    //	DX10 cut 	Msg		("* RM_Dump: rtargetsc : %d",		m_rtargets_c.size());	if(!bBrief) mdump(m_rtargets_c);
    Msg("* RM_Dump: vs        : %d", m_vs.size());
    if (!bBrief)
        mdump(m_vs);
    Msg("* RM_Dump: ps        : %d", m_ps.size());
    if (!bBrief)
        mdump(m_ps);
    Msg("* RM_Dump: dcl       : %d", v_declarations.size());
    Msg("* RM_Dump: states    : %d", v_states.size());
    Msg("* RM_Dump: tex_list  : %d", lst_textures.size());
    Msg("* RM_Dump: matrices  : %d", lst_matrices.size());
    Msg("* RM_Dump: lst_constants: %d", lst_constants.size());
    Msg("* RM_Dump: v_passes  : %d", v_passes.size());
    Msg("* RM_Dump: v_elements: %d", v_elements.size());
    Msg("* RM_Dump: v_shaders : %d", v_shaders.size());
}
