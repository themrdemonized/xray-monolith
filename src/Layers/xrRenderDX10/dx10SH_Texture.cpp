#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/ResourceManager.h"
#include "../xrRender/R_Backend.h"

void fix_texture_name(LPSTR fn);

#ifndef _EDITOR
#include "../../xrEngine/render.h"
#endif

#include "../../xrEngine/tntQAVI.h"
#include "../../xrEngine/xrTheora_Surface.h"
#include "../xrRender/gifPlayer.h"

#include "../xrRender/dxRenderDeviceRender.h"

#include "StateManager/dx10ShaderResourceStateCache.h"

#define PRIORITY_HIGH 12
#define PRIORITY_NORMAL 8
#define PRIORITY_LOW 4

#if XRCORE_PROFILER == PROFILER_OPTICK
// Waits out a running async load inside a zone, so the zone fires only when the thread blocks
#define PROF_WAIT_LOADING()                                   \
    if (flags.bLoading)                                       \
    {                                                         \
        PROF_EVENT("CTexture wait for load", PROF_CAT(Wait)); \
        while (flags.bLoading)                                \
            SwitchToThread();                                 \
    }
#else
#define PROF_WAIT_LOADING()
#endif

// Background PPL task group used to (re)load textures off the calling thread.
// Defined in dx10ResourceManager_Resources.cpp; CResourceManager::_CreateTexture
// dispatches brand-new textures' initial Load() through it whenever the device is
// ready. apply_load() below reuses the same queue for evicted textures instead of
// calling Load() inline.
extern xr_task_group textures_load_tasks;

void resptrcode_texture::create(LPCSTR _name)
{
    PROF_EVENT("resptrcode_texture::create", PROF_CAT(Streaming));
    _set(DEV->_CreateTexture(_name));
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CTexture::CTexture()
{
    pSurface = NULL;
    m_pSRView = NULL;
#ifdef USE_DX11
    srv_all = NULL;
    curr_slice = -1;
#endif
    pAVI = NULL;
    pTheora = NULL;
    gifPlayer = nullptr;
    desc_cache = 0;
    ZeroMemory(&desc, sizeof(desc));
    seqMSPF = 0;
    flags.MemoryUsage = 0;
    flags.bLoaded = false;
    flags.bLoading = false;
    flags.bUser = false;
    flags.seqCycles = FALSE;
    flags.bLoadedAsStaging = FALSE;
    m_material = 1.0f;
    bind = xr_make_delegate(this, &CTexture::apply_load);
}

CTexture::~CTexture()
{
    Unload();

    // release external reference
    DEV->_DeleteTexture(this);
}

void CTexture::surface_set(ID3DBaseTexture* surf)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }

    if (cName.size() && strstr(cName.c_str(), "$user$"))
        flags.bUser = true;
    if (surf)
        surf->AddRef();
    _RELEASE(pSurface);
#ifdef USE_DX11
    if (m_pSRView == srv_all)
        m_pSRView = NULL;
    else
    {
        for (ID3DShaderResourceView* srv : srv_per_slice)
        {
            if (m_pSRView == srv)
            {
                m_pSRView = NULL;
                break;
            }
        }
    }
#endif
    _RELEASE(m_pSRView);
#ifdef USE_DX11
    _RELEASE(srv_all);
    for (ID3DShaderResourceView*& srv : srv_per_slice)
        _RELEASE(srv);
    srv_per_slice.clear();
    curr_slice = -1;
#endif

    pSurface = surf;

    if (pSurface)
    {
        desc_update();

        D3D_RESOURCE_DIMENSION type;
        pSurface->GetType(&type);
        if (D3D_RESOURCE_DIMENSION_TEXTURE2D == type)
        {
            D3D_SHADER_RESOURCE_VIEW_DESC ViewDesc;
            ZeroMemory(&ViewDesc, sizeof(ViewDesc));

            if (desc.MiscFlags & D3D_RESOURCE_MISC_TEXTURECUBE)
            {
                ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURECUBE;
                ViewDesc.TextureCube.MostDetailedMip = 0;
                ViewDesc.TextureCube.MipLevels = desc.MipLevels;
            }
            else
            {
                if (desc.SampleDesc.Count <= 1)
                {
#ifdef USE_DX11
                    const bool isArray = desc.ArraySize > 1;
                    ViewDesc.ViewDimension = isArray ? D3D_SRV_DIMENSION_TEXTURE2DARRAY : D3D_SRV_DIMENSION_TEXTURE2D;
                    if (isArray)
                    {
                        ViewDesc.Texture2DArray.MostDetailedMip = 0;
                        ViewDesc.Texture2DArray.MipLevels = desc.MipLevels;
                    }
                    else
                    {
                        ViewDesc.Texture2D.MostDetailedMip = 0;
                        ViewDesc.Texture2D.MipLevels = desc.MipLevels;
                    }
#else
                    ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURE2D;
                    ViewDesc.Texture2D.MostDetailedMip = 0;
                    ViewDesc.Texture2D.MipLevels = desc.MipLevels;
#endif
                }
                else
                {
#ifdef USE_DX11
                    VERIFY(desc.ArraySize == 1);
#endif
                    ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURE2DMS;
                    ViewDesc.Texture2D.MostDetailedMip = 0;
                    ViewDesc.Texture2D.MipLevels = desc.MipLevels;
                }
            }

            ViewDesc.Format = DXGI_FORMAT_UNKNOWN;

            switch (desc.Format)
            {
            case DXGI_FORMAT_R24G8_TYPELESS:
                ViewDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                break;
            case DXGI_FORMAT_R32_TYPELESS:
                ViewDesc.Format = DXGI_FORMAT_R32_FLOAT;
                break;
            }

            // this would be supported by DX10.1 but is not needed for stalker
            // if( ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS )
#ifdef USE_DX11
            if (desc.ArraySize > 1 && !(desc.MiscFlags & D3D_RESOURCE_MISC_TEXTURECUBE))
                ViewDesc.Texture2DArray.ArraySize = desc.ArraySize;

            if ((desc.SampleDesc.Count <= 1) || (ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS))
                CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, &ViewDesc, &srv_all));
            else
                srv_all = 0;

            if (srv_all && !(desc.MiscFlags & D3D_RESOURCE_MISC_TEXTURECUBE))
            {
                srv_per_slice.resize(desc.ArraySize);
                for (u32 id = 0; id < desc.ArraySize; ++id)
                {
                    if (desc.ArraySize > 1)
                    {
                        ViewDesc.Texture2DArray.ArraySize = 1;
                        ViewDesc.Texture2DArray.FirstArraySlice = id;
                    }
                    CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, &ViewDesc, &srv_per_slice[id]));
                }
            }
            set_slice(-1);
#else
            if ((desc.SampleDesc.Count <= 1) || (ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS))
                CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, &ViewDesc, &m_pSRView));
            else
                m_pSRView = 0;
#endif
        }
        else
            CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, NULL, &m_pSRView));
    }
}

// binds a resource through a view made for it, for buffers the default view cannot describe
void CTexture::view_set(ID3DBaseTexture* surf, ID3DShaderResourceView* view)
{
    surface_set(nullptr);
    if (!surf || !view)
        return;
    surf->AddRef();
    view->AddRef();
    pSurface = surf;
    m_pSRView = view;
    desc_update();
}

ID3DBaseTexture* CTexture::surface_get()
{
#ifdef USE_DX11
    directAccess.store(true, std::memory_order_relaxed);
#endif
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (flags.bLoadedAsStaging)
        ProcessStaging();

    if (pSurface)
        pSurface->AddRef();
    return pSurface;
}

void CTexture::PostLoad()
{
    if (pTheora)
        bind = xr_make_delegate(this, &CTexture::apply_theora);
    else if (pAVI)
        bind = xr_make_delegate(this, &CTexture::apply_avi);
    else if (!seqDATA.empty())
        bind = xr_make_delegate(this, &CTexture::apply_seq);
    else if (gifPlayer)
        bind = xr_make_delegate(this, &CTexture::apply_gif);
    else
        bind = xr_make_delegate(this, &CTexture::apply_normal);
}

void CTexture::apply_load(CBackend& cmd_list, u32 dwStage)
{
    if (!flags.bLoaded)
    {
        // Never loaded, or just dropped by EvictStalledTextures(). Load() ends up in
        // D3DX11CreateTextureFromMemory, which races the resource thread if run inline
        // here (this can run on the render thread mid-gameplay just as easily as on a
        // loading-screen thread during level load - neither is safe in the MT build).
        // Queue the (re)load the same way _CreateTexture() does for new textures instead;
        // bLoading guards against re-queuing every call while that's in flight.
        if (!flags.bLoading)
        {
#ifdef DEBUG
            Msg("* [TexReload] queued: %s", cName.c_str());
#endif // DEBUG
            CTexture* self = this;
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            const DWORD this_thread_id = GetCurrentThreadId();
            textures_load_tasks.run([self, this_thread_id]()
                                    {
                                        if (this_thread_id != GetCurrentThreadId())
                                        {
                                            PROF_THREAD("X-Ray PPL Thread")
                                        }
                                        // Frees the texture when every other holder let go during the load
                                        ref_texture pin(self, false);
                                        pin->Load();
                                    });
        }
        // Bind nothing (or whatever is already there, e.g. mid-flight from an
        // in-flight Load()) for this call. apply_normal() waits out any in-flight
        // load, so this never touches D3D resources that are being created
        // concurrently. Once the queued Load() completes, PostLoad() re-points
        // `bind` at the real apply_* handler and subsequent calls stop landing here.
        apply_normal(cmd_list, dwStage);
        return;
    }

    PostLoad();
#ifdef USE_DX11
    publish_async_binding();
#endif
    if (bind == xr_make_delegate(this, &CTexture::apply_load))
    {
        // This should not happen - if bind is still apply_load, fall back to apply_normal
        // which will just apply the (potentially unloaded) surface
        apply_normal(cmd_list, dwStage);
    }
    else
    {
        bind(cmd_list, dwStage);
    }
};

void CTexture::ProcessStaging()
{
    VERIFY(pSurface);
    VERIFY(flags.bLoadedAsStaging);

    ID3DBaseTexture* pTargetSurface = 0;

    D3D_RESOURCE_DIMENSION type;
    pSurface->GetType(&type);

    switch (type)
    {
    case D3D_RESOURCE_DIMENSION_TEXTURE2D: {
        ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
        D3D_TEXTURE2D_DESC TexDesc;
        T->GetDesc(&TexDesc);
        TexDesc.Usage = D3D_USAGE_DEFAULT;
        TexDesc.BindFlags = D3D_BIND_SHADER_RESOURCE;
        TexDesc.CPUAccessFlags = 0;

        T = 0;

        CHK_DX(HW.pDevice->CreateTexture2D(&TexDesc, // Texture desc
                                           NULL,     // Initial data
                                           &T));     // [out] Texture

        pTargetSurface = T;
    }
    break;
    case D3D_RESOURCE_DIMENSION_TEXTURE3D: {
        ID3DTexture3D* T = (ID3DTexture3D*)pSurface;
        D3D_TEXTURE3D_DESC TexDesc;
        T->GetDesc(&TexDesc);
        TexDesc.Usage = D3D_USAGE_DEFAULT;
        TexDesc.BindFlags = D3D_BIND_SHADER_RESOURCE;
        TexDesc.CPUAccessFlags = 0;

        T = 0;

        CHK_DX(HW.pDevice->CreateTexture3D(&TexDesc, // Texture desc
                                           NULL,     // Initial data
                                           &T));     // [out] Texture

        pTargetSurface = T;
    }
    break;
    default:
        VERIFY(!"CTexture::ProcessStaging unsupported dimensions.");
    }

    HW.get_context(CHW::IMM_CTX_ID)->CopyResource(pTargetSurface, pSurface);
    /*
    for( int i=0; i<iNumSubresources; ++i)
    {
        HW.pDevice->CopySubresourceRegion(
            pTargetSurface,
            i,
            0,
            0,
            0,
            pSurface,
            i,
            0
            );
    }
    */

    //	Check if texture was not copied _before_ it was converted.
    ULONG RefCnt = pSurface->Release();
    pSurface = 0;

    VERIFY(!RefCnt);

    surface_set(pTargetSurface);

    _RELEASE(pTargetSurface);
    flags.bLoadedAsStaging = FALSE;
#ifdef USE_DX11
    publish_async_binding();
#endif
}

void CTexture::Apply(CBackend& cmd_list, u32 dwStage)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    dwLastUsedFrame.store(RDEVICE.dwFrame, std::memory_order_relaxed);

    if (flags.bLoadedAsStaging)
        ProcessStaging();

    //if( !RImplementation.o.dx10_msaa )
    //   VERIFY( !((!pSurface)^(!m_pSRView)) );	//	Both present or both missing
    //else
    //{
    //if( ((!pSurface)^(!m_pSRView)) )
    //   return;
    //}

    if (dwStage < rstVertex) //	Pixel shader stage resources
    {
        //HW.pDevice->PSSetShaderResources(dwStage, 1, &m_pSRView);
        cmd_list.SRVSManager.SetPSResource(dwStage, m_pSRView);
    }
    else if (dwStage < rstGeometry) //	Vertex shader stage resources
    {
        //HW.pDevice->VSSetShaderResources(dwStage-rstVertex, 1, &m_pSRView);
        cmd_list.SRVSManager.SetVSResource(dwStage - rstVertex, m_pSRView);
    }
    else if (dwStage < rstHull) //	Geometry shader stage resources
    {
        //HW.pDevice->GSSetShaderResources(dwStage-rstGeometry, 1, &m_pSRView);
        cmd_list.SRVSManager.SetGSResource(dwStage - rstGeometry, m_pSRView);
    }
#ifdef USE_DX11
    else if (dwStage < rstDomain) //	Geometry shader stage resources
    {
        cmd_list.SRVSManager.SetHSResource(dwStage - rstHull, m_pSRView);
    }
    else if (dwStage < rstCompute) //	Geometry shader stage resources
    {
        cmd_list.SRVSManager.SetDSResource(dwStage - rstDomain, m_pSRView);
    }
    else if (dwStage < rstInvalid) //	Geometry shader stage resources
    {
        cmd_list.SRVSManager.SetCSResource(dwStage - rstCompute, m_pSRView);
    }
#endif
    else
        VERIFY("Invalid stage");
}

void CTexture::apply_theora(CBackend& cmd_list, u32 dwStage)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (pTheora->Update(m_play_time != 0xFFFFFFFF ? m_play_time : Device.dwTimeContinual))
    {
        D3D_RESOURCE_DIMENSION type;
        pSurface->GetType(&type);
        R_ASSERT(D3D_RESOURCE_DIMENSION_TEXTURE2D == type);
        ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
        D3D_MAPPED_TEXTURE2D mapData;
        RECT rect;
        rect.left = 0;
        rect.top = 0;
        rect.right = pTheora->Width(true);
        rect.bottom = pTheora->Height(true);

        u32 _w = pTheora->Width(false);

        //R_CHK				(T2D->LockRect(0,&R,&rect,0));
#ifdef USE_DX11
        R_CHK(HW.get_context(CHW::IMM_CTX_ID)->Map(T2D, 0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#else
        R_CHK(T2D->Map(0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#endif
        //R_ASSERT			(R.Pitch == int(pTheora->Width(false)*4));
        R_ASSERT(mapData.RowPitch == int(pTheora->Width(false) * 4));
        int _pos = 0;
        pTheora->DecompressFrame((u32*)mapData.pData, _w - rect.right, _pos);
        VERIFY(u32(_pos) == rect.bottom * _w);
        //R_CHK				(T2D->UnlockRect(0));
#ifdef USE_DX11
        HW.get_context(CHW::IMM_CTX_ID)->Unmap(T2D, 0);
#else
        T2D->Unmap(0);
#endif
    }
    Apply(cmd_list, dwStage);
    //CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::apply_avi(CBackend& cmd_list, u32 dwStage)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (pAVI->NeedUpdate())
    {
        D3D_RESOURCE_DIMENSION type;
        pSurface->GetType(&type);
        R_ASSERT(D3D_RESOURCE_DIMENSION_TEXTURE2D == type);
        ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
        D3D_MAPPED_TEXTURE2D mapData;

        // AVI
        //R_CHK	(T2D->LockRect(0,&R,NULL,0));
#ifdef USE_DX11
        R_CHK(HW.get_context(CHW::IMM_CTX_ID)->Map(T2D, 0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#else
        R_CHK(T2D->Map(0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#endif
        R_ASSERT(mapData.RowPitch == int(pAVI->m_dwWidth * 4));
        BYTE* ptr;
        pAVI->GetFrame(&ptr);
        CopyMemory(mapData.pData, ptr, pAVI->m_dwWidth * pAVI->m_dwHeight * 4);
        //R_CHK	(T2D->UnlockRect(0));
#ifdef USE_DX11
        HW.get_context(CHW::IMM_CTX_ID)->Unmap(T2D, 0);
#else
        T2D->Unmap(0);
#endif
    }
    //CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
    Apply(cmd_list, dwStage);
};

void CTexture::apply_seq(CBackend& cmd_list, u32 dwStage)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    // SEQ
    u32 frame = Device.dwTimeContinual / seqMSPF; //Device.dwTimeGlobal
    u32 frame_data = seqDATA.size();
    if (flags.seqCycles)
    {
        u32 frame_id = frame % (frame_data * 2);
        if (frame_id >= frame_data)
            frame_id = (frame_data - 1) - (frame_id % frame_data);
        pSurface = seqDATA[frame_id];
        m_pSRView = m_seqSRView[frame_id];
    }
    else
    {
        u32 frame_id = frame % frame_data;
        pSurface = seqDATA[frame_id];
        m_pSRView = m_seqSRView[frame_id];
    }
    //CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
    Apply(cmd_list, dwStage);
};

void CTexture::apply_gif(CBackend& cmd_list, u32 dwStage)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (gifPlayer->UpdateFrame())
    {
        const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
        R_ASSERT(gifFrame);

        pSurface = gifFrame->surface;
        m_pSRView = gifFrame->srv;
    }
    Apply(cmd_list, dwStage);
}

void CTexture::apply_normal(CBackend& cmd_list, u32 dwStage)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    //CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
    Apply(cmd_list, dwStage);
};

#ifdef USE_DX11
void CTexture::set_slice(int slice)
{
    if (slice < 0)
    {
        m_pSRView = srv_all;
    }
    else
    {
        VERIFY(u32(slice) < srv_per_slice.size());
        m_pSRView = srv_per_slice[slice];
    }
    curr_slice = slice;
}
#endif

void CTexture::Preload()
{
    if (!Core.ParamsData.test(ECoreParams::r4_dev))
    {
        // Store only on change so a Load() on a worker never writes it while bump_get() reads it
        shared_str bump = DEV->m_textures_description.GetBumpName(cName);
        if (!m_bumpmap.equal(bump))
            m_bumpmap = bump;
    }
    m_material = DEV->m_textures_description.GetMaterial(cName);
}

void CTexture::Load()
{
    PROF_EVENT("CTexture::Load", PROF_CAT(Streaming));

    if (flags.bLoaded)
        return;
    bool idle = false;
    if (!flags.bLoading.compare_exchange_strong(idle, true))
        return;
    // Another thread may have finished between the two checks
    if (flags.bLoaded)
    {
        flags.bLoading = false;
        return;
    }
#ifdef USE_DX11
    regularDDS.store(false, std::memory_order_relaxed);
#endif
    desc_cache = 0;
    if (pSurface)
    {
        flags.bLoaded = true;
        flags.bLoading = false;
        return;
    }

    flags.bUser = false;
    flags.MemoryUsage = 0;
    if (0 == stricmp(*cName, "$null"))
    {
        flags.bLoaded = true;
        flags.bLoading = false;
        return;
    }
    if (0 != strstr(*cName, "$user$"))
    {
        flags.bUser = true;
        flags.bLoaded = true;
        flags.bLoading = false;
        return;
    }

    Preload();

    bool bCreateView = true;

    // Check for OGM
    string_path fn;
    if (FS.exist(fn, "$game_textures$", *cName, ".ogm"))
    {
        // AVI
        pTheora = xr_new<CTheoraSurface>();
        m_play_time = 0xFFFFFFFF;

        if (!pTheora->Load(fn))
        {
            xr_delete(pTheora);
            FATAL("Can't open video stream");
        }
        else
        {
            flags.MemoryUsage = pTheora->Width(true) * pTheora->Height(true) * 4;
            pTheora->Play(TRUE, Device.dwTimeContinual);

            // Now create texture
            ID3DTexture2D* pTexture = 0;
            u32 _w = pTheora->Width(false);
            u32 _h = pTheora->Height(false);

            //			HRESULT hrr = HW.pDevice->CreateTexture(
            //				_w, _h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pTexture, NULL );
            D3D_TEXTURE2D_DESC desc;
            desc.Width = _w;
            desc.Height = _h;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Usage = D3D_USAGE_DYNAMIC;
            desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
            desc.MiscFlags = 0;
            HRESULT hrr = HW.pDevice->CreateTexture2D(&desc, 0, &pTexture);

            pSurface = pTexture;
            if (FAILED(hrr))
            {
                FATAL("Invalid video stream");
                R_CHK(hrr);
                xr_delete(pTheora);
                pSurface = 0;
                m_pSRView = 0;
            }
            else
            {
                CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, 0, &m_pSRView));
            }
        }
    }
    else if (FS.exist(fn, "$game_textures$", *cName, ".avi"))
    {
        // AVI
        pAVI = xr_new<CAviPlayerCustom>();

        if (!pAVI->Load(fn))
        {
            xr_delete(pAVI);
            FATAL("Can't open video stream");
        }
        else
        {
            flags.MemoryUsage = pAVI->m_dwWidth * pAVI->m_dwHeight * 4;

            // Now create texture
            ID3DTexture2D* pTexture = 0;
            //HRESULT hrr = HW.pDevice->CreateTexture(
            //pAVI->m_dwWidth,pAVI->m_dwHeight,1,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,
            //	&pTexture,NULL
            //	);
            D3D_TEXTURE2D_DESC desc;
            desc.Width = pAVI->m_dwWidth;
            desc.Height = pAVI->m_dwHeight;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.SampleDesc.Quality = 0;
            desc.Usage = D3D_USAGE_DYNAMIC;
            desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
            desc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
            desc.MiscFlags = 0;
            HRESULT hrr = HW.pDevice->CreateTexture2D(&desc, 0, &pTexture);

            pSurface = pTexture;
            if (FAILED(hrr))
            {
                FATAL("Invalid video stream");
                R_CHK(hrr);
                xr_delete(pAVI);
                pSurface = 0;
                m_pSRView = 0;
            }
            else
            {
                CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, 0, &m_pSRView));
            }
        }
    }
    else if (FS.exist(fn, "$game_textures$", *cName, ".seq"))
    {
        // Sequence
        string256 buffer;
        IReader* _fs = FS.r_open(fn);

        flags.seqCycles = FALSE;
        _fs->r_string(buffer, sizeof(buffer));
        if (0 == stricmp(buffer, "cycled"))
        {
            flags.seqCycles = TRUE;
            _fs->r_string(buffer, sizeof(buffer));
        }
        u32 fps = atoi(buffer);
        seqMSPF = 1000 / fps;

        // Resolved name of each seqDATA entry. A frame file that repeats is loaded once:
        // later entries share its surface and view, each holding its own reference, so
        // Unload() still releases every entry once. MemoryUsage counts it once.
        xr_vector<shared_str> seq_names;
        while (!_fs->eof())
        {
            _fs->r_string(buffer, sizeof(buffer));
            _Trim(buffer);
            if (buffer[0])
            {
                string_path resolved;
                xr_strcpy(resolved, buffer);
                fix_texture_name(resolved);
                xr_strlwr(resolved);
                const shared_str name = resolved;

                const auto it = std::find(seq_names.begin(), seq_names.end(), name);
                if (it != seq_names.end())
                {
                    const size_t first = it - seq_names.begin();
                    seqDATA.push_back(seqDATA[first]);
                    seqDATA.back()->AddRef();
                    m_seqSRView.push_back(m_seqSRView[first]);
                    if (m_seqSRView.back())
                        m_seqSRView.back()->AddRef();
                    seq_names.push_back(name);
                    continue;
                }

                // Load another texture
                u32 mem = 0;
                pSurface = ::RImplementation.texture_load(buffer, mem);
                if (pSurface)
                {
                    // pSurface->SetPriority	(PRIORITY_LOW);
                    seqDATA.push_back(pSurface);
                    m_seqSRView.push_back(0);
                    HW.pDevice->CreateShaderResourceView(seqDATA.back(), NULL, &m_seqSRView.back());
                    flags.MemoryUsage += mem;
                    seq_names.push_back(name);
                }
            }
        }
        pSurface = 0;
        FS.r_close(_fs);
    }
    else if (FS.exist(fn, "$game_textures$", *cName, ".gif"))
    {
        gifPlayer = xr_new<CGIFAnimationPlayer>();
        if (!gifPlayer->Load(fn))
        {
            xr_delete(gifPlayer);
            pSurface = nullptr;
            m_pSRView = nullptr;
        }
        else
        {
            flags.MemoryUsage = gifPlayer->GetUsedMemory();

            gifPlayer->Play();

            const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
            pSurface = gifFrame->surface;
            m_pSRView = gifFrame->srv;
        }
    }
    else
    {
        // Normal texture
        u32 mem = 0;
        //pSurface = ::RImplementation.texture_load	(*cName,mem);
        pSurface = ::RImplementation.texture_load(*cName, mem, true);
#ifdef USE_DX11
        regularDDS.store(pSurface != nullptr, std::memory_order_release);
#endif

        if (GetUsage() == D3D_USAGE_STAGING)
        {
            flags.bLoadedAsStaging = TRUE;
            bCreateView = false;
        }

        // Calc memory usage and preload into vid-mem
        if (pSurface)
        {
            // pSurface->SetPriority	(PRIORITY_NORMAL);
            flags.MemoryUsage = mem;
        }

        if (pSurface && bCreateView)
            CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, NULL, &m_pSRView));
    }
    PostLoad();
    flags.bLoaded = true;
#ifdef USE_DX11
    if (bCreateView)
        publish_async_binding();
#endif
    flags.bLoading = false;
}

void CTexture::Unload()
{
    PROF_WAIT_LOADING()
    // Takes the load claim so no Load() marks a surface loaded while it is released here
    for (bool idle = false; !flags.bLoading.compare_exchange_weak(idle, true); idle = false)
        SwitchToThread();

    // Already unloaded or never loaded: nothing to do.
    if (!flags.bLoaded)
    {
        flags.bLoading = false;
        return;
    }
#ifdef DEBUG
    string_path msg_buff;
    xr_sprintf(msg_buff, sizeof(msg_buff), "* Unloading texture [%s] pSurface RefCount=", cName.c_str());
#endif // DEBUG

    //.	if (flags.bLoaded)		Msg		("* Unloaded: %s",cName.c_str());

#ifdef USE_DX11
    m_async_bind_ready.store(false, std::memory_order_release);
#endif
    flags.bLoaded = false;
    flags.bLoadedAsStaging = FALSE;
    if (!seqDATA.empty())
    {
        for (u32 I = 0; I < seqDATA.size(); I++)
        {
            _RELEASE(seqDATA[I]);
            _RELEASE(m_seqSRView[I]);
        }
        seqDATA.clear();
        m_seqSRView.clear();
        pSurface = 0;
        m_pSRView = 0;
    }

    if (gifPlayer)
    {
        xr_delete(gifPlayer);
        pSurface = nullptr;
        m_pSRView = nullptr;
    }

#ifdef DEBUG
    _SHOW_REF(msg_buff, pSurface);
#endif // DEBUG
    _RELEASE(pSurface);
#ifdef USE_DX11
    if (m_pSRView == srv_all)
        m_pSRView = NULL;
    else
    {
        for (ID3DShaderResourceView* srv : srv_per_slice)
        {
            if (m_pSRView == srv)
            {
                m_pSRView = NULL;
                break;
            }
        }
    }
#endif
    _RELEASE(m_pSRView);
#ifdef USE_DX11
    _RELEASE(srv_all);
    for (ID3DShaderResourceView*& srv : srv_per_slice)
        _RELEASE(srv);
    srv_per_slice.clear();
    curr_slice = -1;
#endif

    xr_delete(pAVI);
    xr_delete(pTheora);

    bind = xr_make_delegate(this, &CTexture::apply_load);
    flags.bLoading = false;
}

void CTexture::desc_update()
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    desc_cache = pSurface;
    if (pSurface)
    {
        D3D_RESOURCE_DIMENSION type;
        pSurface->GetType(&type);
        if (D3D_RESOURCE_DIMENSION_TEXTURE2D == type)
        {
            ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
            T->GetDesc(&desc);
        }
    }
}

D3D_USAGE CTexture::GetUsage()
{
    D3D_USAGE res = D3D_USAGE_DEFAULT;

    if (pSurface)
    {
        D3D_RESOURCE_DIMENSION type;
        pSurface->GetType(&type);
        switch (type)
        {
        case D3D_RESOURCE_DIMENSION_TEXTURE1D: {
            ID3DTexture1D* T = (ID3DTexture1D*)pSurface;
            D3D_TEXTURE1D_DESC descr;
            T->GetDesc(&descr);
            res = descr.Usage;
        }
        break;

        case D3D_RESOURCE_DIMENSION_TEXTURE2D: {
            ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
            D3D_TEXTURE2D_DESC descr;
            T->GetDesc(&descr);
            res = descr.Usage;
        }
        break;

        case D3D_RESOURCE_DIMENSION_TEXTURE3D: {
            ID3DTexture3D* T = (ID3DTexture3D*)pSurface;
            D3D_TEXTURE3D_DESC descr;
            T->GetDesc(&descr);
            res = descr.Usage;
        }
        break;

        default:
            VERIFY(!"Unknown texture format???");
        }
    }

    return res;
}

void CTexture::video_Play(BOOL looped, u32 _time)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (pTheora)
        pTheora->Play(looped, (_time != 0xFFFFFFFF) ? (m_play_time = _time) : Device.dwTimeContinual);
}

void CTexture::video_Pause(BOOL state)
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (pTheora)
        pTheora->Pause(state);
}

void CTexture::video_Stop()
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    if (pTheora)
        pTheora->Stop();
}

BOOL CTexture::video_IsPlaying()
{
    PROF_WAIT_LOADING()
    while (flags.bLoading)
    {
        SwitchToThread();
    }
    return (pTheora) ? pTheora->IsPlaying() : FALSE;
}
