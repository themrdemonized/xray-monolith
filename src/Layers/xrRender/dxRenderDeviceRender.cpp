#include "stdafx.h"
#include "dxRenderDeviceRender.h"

#include "ResourceManager.h"
#include "../../xrEngine/shader_bus.h"
#if defined(USE_DX11)
#include "../xrRenderDX10/dx10GpuTimeline.h"
#endif

// the $user$ name of a bus lane's texture or target, or of its float or uint buffer view
void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows)
{
    xr_sprintf(out, size, !buffer ? "$user$bus_%s" : uint_rows ? "$user$busbufu_%s"
                                                               : "$user$busbuf_%s",
               id);
}

// a shader bus texture lane's $user$bus_ alias and the texture it shows
struct bus_texture_slot
{
    ref_texture alias;
    ref_texture target;
    ID3DBaseTexture* applied;
};

extern xr_task_group textures_load_tasks;

static xr_vector<bus_texture_slot> bus_texture_slots;
static u32 bus_texture_serial = 0;

// empties every alias so no surface outlives a reset or the device
static void bus_textures_release()
{
    for (u32 i = 0; i < bus_texture_slots.size(); ++i)
    {
        bus_texture_slots[i].alias->surface_set(nullptr);
        bus_texture_slots[i].applied = nullptr;
    }
}

// rebuilds the slots when a lane's texture changed and follows targets whose surface moved
static void bus_textures_update()
{
    const u32 serial = ShaderBus::texture_serial();
    if (serial != bus_texture_serial)
    {
        bus_texture_serial = serial;

        // the old slots keep their textures loaded until the new slots take them
        xr_vector<bus_texture_slot> old_slots;
        old_slots.swap(bus_texture_slots);

        shared_str id, name;
        for (u32 i = 0; ShaderBus::texture_get(i, id, name); ++i)
        {
            if (!name.size())
                continue;

            // held until create so a texture nothing references yet is not freed in between
            const ref_texture existing = DEV->_FindTexture(name.c_str());
            const bool known = !!existing;
            bus_texture_slot slot;
            slot.target.create(name.c_str());
            if (!slot.target)
                continue;

            // create loads only a new texture, so one that eviction already dropped is queued here
            if (known && !slot.target->flags.bLoaded && !slot.target->flags.bLoading)
            {
                ref_texture target = slot.target;
                textures_load_tasks.run([target]()
                {
                    target->Load();
                });
            }

            string_path alias;
            bus_alias(alias, sizeof(alias), id.c_str(), false, false);
            slot.alias.create(alias);
            slot.applied = nullptr;
            bus_texture_slots.push_back(slot);
        }

        for (u32 i = 0; i < old_slots.size(); ++i)
            old_slots[i].alias->surface_set(nullptr);
    }

    for (u32 i = 0; i < bus_texture_slots.size(); ++i)
    {
        bus_texture_slot& slot = bus_texture_slots[i];
        // the lane never applies its texture, so it marks it used to keep eviction off it
        slot.target->dwLastUsedFrame = Device.dwFrame;
        ID3DBaseTexture* surface = slot.target->surface_get();
        if (surface != slot.applied)
        {
            slot.alias->surface_set(surface);
            slot.applied = surface;
        }
        _RELEASE(surface);
    }
}

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/dx10BufferUtils.h"
void bus_device_destroy();
void bus_device_reset();
void bus_frame_begin();
#endif
#if defined(USE_DX11)
void bus_readback_poll();
#endif

dxRenderDeviceRender::dxRenderDeviceRender()
    : Resources(0), QuadIB(nullptr), old_QuadIB(nullptr)
{
    ;
}

void dxRenderDeviceRender::Copy(IRenderDeviceRender& _in)
{
    *this = *(dxRenderDeviceRender*)&_in;
}

void dxRenderDeviceRender::setGamma(float fGamma)
{
    m_Gamma.Gamma(fGamma);
}

void dxRenderDeviceRender::setBrightness(float fGamma)
{
    m_Gamma.Brightness(fGamma);
}

void dxRenderDeviceRender::setContrast(float fGamma)
{
    m_Gamma.Contrast(fGamma);
}

void dxRenderDeviceRender::updateGamma()
{
    m_Gamma.Update();
}

void dxRenderDeviceRender::OnDeviceDestroy(BOOL bKeepTextures)
{
    m_WireShader.destroy();
    m_SelectionShader.destroy();

    bus_textures_release();
#if defined(USE_DX10) || defined(USE_DX11)
    bus_device_destroy();
#endif
    bus_texture_slots.clear();
    bus_texture_serial = 0;
    Resources->OnDeviceDestroy(bKeepTextures);
#if RENDER == R_R1
    RCache.OnDeviceDestroy();
#endif

    Index.Destroy();
    Vertex.Destroy();

    // Quad
    HW.stats_manager.decrement_stats_ib(QuadIB);
    _RELEASE(QuadIB);
}

void dxRenderDeviceRender::ValidateHW()
{
    HW.Validate();
}

void dxRenderDeviceRender::DestroyHW()
{
    // A load task can free its texture, which needs the manager
    textures_load_tasks.wait();
    xr_delete(Resources);
    HW.DestroyDevice();
}

void dxRenderDeviceRender::Reset(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2)
{
#ifdef DEBUG
    _SHOW_REF("*ref -CRenderDevice::ResetTotal: DeviceREF:", HW.pDevice);
#endif // DEBUG

#if RENDER != R_R1
    // Deferred recordings may reference texture aliases and bus resources.
    // Drain their tasks before changing surfaces or releasing resources.
    RImplementation.discard_calculations();
#endif
    bus_textures_release();
#if defined(USE_DX10) || defined(USE_DX11)
    bus_device_reset();
#endif
    ::Render->reset_begin();
    Memory.mem_compact();

#if !defined(USE_DX10) && !defined(USE_DX11)
    const bool noTexturesInRAM = RImplementation.o.no_ram_textures;
    if (noTexturesInRAM)
        ResourcesDeferredUnload();
#endif

    HW.Reset(hWnd);

#if defined(USE_DX11)
    dwWidth = HW.m_ChainDesc.Width;
    dwHeight = HW.m_ChainDesc.Height;
#elif defined(USE_DX10)
    dwWidth = HW.m_ChainDesc.BufferDesc.Width;
    dwHeight = HW.m_ChainDesc.BufferDesc.Height;
#else  //	USE_DX10
    if (noTexturesInRAM)
        ResourcesDeferredUpload();

    dwWidth = HW.DevPP.BackBufferWidth;
    dwHeight = HW.DevPP.BackBufferHeight;
#endif //	USE_DX10

#if defined(USE_DX11)
    // The DX11 frame and render targets use these dimensions instead of dwWidth/dwHeight.
    // Refresh them from the resized swap chain before recreating any targets.
    Device.Target_Width = dwWidth;
    Device.Target_Height = dwHeight;
    Device.Device_CalcUpscaling();
#endif

    fWidth_2 = float(dwWidth / 2);
    fHeight_2 = float(dwHeight / 2);
    Resources->reset_end();

#ifdef DEBUG
    _SHOW_REF("*ref +CRenderDevice::ResetTotal: DeviceREF:", HW.pDevice);
#endif // DEBUG
}

void dxRenderDeviceRender::SetupStates()
{
    RCache.SetupStates();
#if RENDER != R_R1
    if (RImplementation.DSGraphPool.initialized())
        RImplementation.DSGraphPool.setup_states(false);
#endif
}

void dxRenderDeviceRender::OnDeviceCreate(LPCSTR shName)
{
    // Signal everyone - device created
    CreateQuadIB();
    Vertex.Create();
    Index.Create();

    RCache.OnDeviceCreate();
    RCache.SetupStates();
    m_Gamma.Update();
    Resources->OnDeviceCreate(shName);
    ::Render->create();
    Device.Statistic->OnDeviceCreate();
#if defined(USE_DX11)
    ShaderBus::enable_gpu_lanes();
    ShaderBus::set_pass_slots(_min(CBackend::mtMaxPixelShaderTextures, CBackend::mtMaxComputeShaderTextures));
#elif defined(USE_DX10)
    ShaderBus::set_pass_slots(CBackend::mtMaxPixelShaderTextures);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
    ShaderBus::enable_buffers();
    ShaderBus::enable_mask();
    ShaderBus::set_mask_msaa(RImplementation.o.dx10_msaa);
    ShaderBus::set_enable_targets(true);
#endif

    //#ifndef DEDICATED_SERVER
    if (!g_dedicated_server)
    {
        m_WireShader.create("editor\\wire");
        m_SelectionShader.create("editor\\selection");

        DUImpl.OnDeviceCreate();
    }
    //#endif
}

void dxRenderDeviceRender::Create(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2,
                                  bool move_window)
{
    HW.CreateDevice(hWnd, move_window);
#if defined(USE_DX11)
    dwWidth = HW.m_ChainDesc.Width;
    dwHeight = HW.m_ChainDesc.Height;
#elif defined(USE_DX10)
    dwWidth = HW.m_ChainDesc.BufferDesc.Width;
    dwHeight = HW.m_ChainDesc.BufferDesc.Height;
#else  //	USE_DX10
    dwWidth = HW.DevPP.BackBufferWidth;
    dwHeight = HW.DevPP.BackBufferHeight;
#endif //	USE_DX10
    fWidth_2 = float(dwWidth / 2);
    fHeight_2 = float(dwHeight / 2);
    Resources = xr_new<CResourceManager>();
}

#if defined(USE_DX10) || defined(USE_DX11)

void dxRenderDeviceRender::RestoreQuadIBData()
{
}

void dxRenderDeviceRender::CreateQuadIB()
{
    constexpr u32 dwTriCount = 4 * (4096 * 8);
    constexpr u32 dwIdxCount = dwTriCount * 2 * 3;
    static u16 IndexBuffer[dwIdxCount];
    u16* Indices = IndexBuffer;

    D3D_BUFFER_DESC desc;
    desc.ByteWidth = dwIdxCount * 2;

    desc.Usage = D3D_USAGE_DEFAULT;
    desc.BindFlags = D3D_BIND_INDEX_BUFFER;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = 0;

    D3D_SUBRESOURCE_DATA subData;
    subData.pSysMem = IndexBuffer;

    {
        int Cnt = 0;
        int ICnt = 0;
        for (int i = 0; i < dwTriCount; i++)
        {
            Indices[ICnt++] = u16(Cnt + 0);
            Indices[ICnt++] = u16(Cnt + 1);
            Indices[ICnt++] = u16(Cnt + 2);

            Indices[ICnt++] = u16(Cnt + 3);
            Indices[ICnt++] = u16(Cnt + 2);
            Indices[ICnt++] = u16(Cnt + 1);

            Cnt += 4;
        }
    }

    R_CHK(HW.pDevice->CreateBuffer(&desc, &subData, &QuadIB));
    HW.stats_manager.increment_stats_ib(QuadIB);
}

#else //	USE_DX10 || USE_DX11

void dxRenderDeviceRender::RestoreQuadIBData()
{
    const u32 dwTriCount = 4 * 1024;
    u16* Indices = 0;
    R_CHK(QuadIB->Lock(0, 0, (void**)&Indices, 0));
    {
        int Cnt = 0;
        int ICnt = 0;
        for (int i = 0; i < dwTriCount; i++)
        {
            Indices[ICnt++] = u16(Cnt + 0);
            Indices[ICnt++] = u16(Cnt + 1);
            Indices[ICnt++] = u16(Cnt + 2);

            Indices[ICnt++] = u16(Cnt + 3);
            Indices[ICnt++] = u16(Cnt + 2);
            Indices[ICnt++] = u16(Cnt + 1);

            Cnt += 4;
        }
    }
    R_CHK(QuadIB->Unlock());
}

void dxRenderDeviceRender::CreateQuadIB()
{
    const u32 dwTriCount = 4 * 1024;
    const u32 dwIdxCount = dwTriCount * 2 * 3;
    u16* Indices = 0;
    u32 dwUsage = D3DUSAGE_WRITEONLY;
    if (HW.Caps.geometry.bSoftware)
        dwUsage |= D3DUSAGE_SOFTWAREPROCESSING;
    R_CHK(HW.pDevice->CreateIndexBuffer(dwIdxCount * 2, dwUsage, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &QuadIB, NULL));
    HW.stats_manager.increment_stats_ib(QuadIB);

    R_CHK(QuadIB->Lock(0, 0, (void**)&Indices, 0));
    {
        int Cnt = 0;
        int ICnt = 0;
        for (int i = 0; i < dwTriCount; i++)
        {
            Indices[ICnt++] = u16(Cnt + 0);
            Indices[ICnt++] = u16(Cnt + 1);
            Indices[ICnt++] = u16(Cnt + 2);

            Indices[ICnt++] = u16(Cnt + 3);
            Indices[ICnt++] = u16(Cnt + 2);
            Indices[ICnt++] = u16(Cnt + 1);

            Cnt += 4;
        }
    }
    R_CHK(QuadIB->Unlock());
}

#endif //	USE_DX10 || USE_DX11

void dxRenderDeviceRender::SetupGPU(BOOL bForceGPU_SW, BOOL bForceGPU_NonPure, BOOL bForceGPU_REF)
{
    HW.Caps.bForceGPU_SW = bForceGPU_SW;
    HW.Caps.bForceGPU_NonPure = bForceGPU_NonPure;
    HW.Caps.bForceGPU_REF = bForceGPU_REF;
}

void dxRenderDeviceRender::overdrawBegin()
{
#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO: DX10: Implement overdrawBegin
    VERIFY(!"dxRenderDeviceRender::overdrawBegin not implemented.");
#else  //	USE_DX10
    // Turn stenciling
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILENABLE, TRUE));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_ALWAYS));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILREF, 0));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILMASK, 0x00000000));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILWRITEMASK, 0xffffffff));

    // Increment the stencil buffer for each pixel drawn
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_INCRSAT));

    if (1 == HW.Caps.SceneMode)
    {
        CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP));
    } // Overdraw
    else
    {
        CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_INCRSAT));
    } // ZB access
#endif //	USE_DX10
}

void dxRenderDeviceRender::overdrawEnd()
{
#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO: DX10: Implement overdrawEnd
    VERIFY(!"dxRenderDeviceRender::overdrawBegin not implemented.");
#else  //	USE_DX10
    // Set up the stencil states
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILFUNC, D3DCMP_EQUAL));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILMASK, 0xff));

    // Set the background to black
    CHK_DX(HW.pDevice->Clear(0, 0, D3DCLEAR_TARGET, D3DCOLOR_XRGB(255, 0, 0), 0, 0));

    // Draw a rectangle wherever the count equal I
    RCache.OnFrameEnd();
    CHK_DX(HW.pDevice->SetFVF(FVF::F_TL));

    // Render gradients
    for (int I = 0; I < 12; I++)
    {
        u32 _c = I * 256 / 13;
        u32 c = D3DCOLOR_XRGB(_c, _c, _c);

        FVF::TL pv[4];
        pv[0].set(float(0), float(Device.dwHeight), c, 0, 0);
        pv[1].set(float(0), float(0), c, 0, 0);
        pv[2].set(float(Device.dwWidth), float(Device.dwHeight), c, 0, 0);
        pv[3].set(float(Device.dwWidth), float(0), c, 0, 0);

        CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILREF, I));
        CHK_DX(HW.pDevice->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, pv, sizeof(FVF::TL)));
    }
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_STENCILENABLE, FALSE));
#endif //	USE_DX10
}

void dxRenderDeviceRender::DeferredLoad(BOOL E)
{
    Resources->DeferredLoad(E);
}

void dxRenderDeviceRender::ResourcesDeferredUpload()
{
    Resources->DeferredUpload();
}

void dxRenderDeviceRender::ResourcesDeferredUnload()
{
    Resources->DeferredUnload();
}

void dxRenderDeviceRender::ResourcesPrefetchCreateTexture(LPCSTR name)
{
    Resources->_PrefetchTexture(name);
}

xrCriticalSection resources_lock;
bool dxRenderDeviceRender::ResourcesGetMemoryUsage(u64& m_base, u32& c_base, u64& m_lmaps, u32& c_lmaps)
{
    bool measured = false;
    // __finally releases the lock on an exception, the renderer builds without C++ unwinding
    resources_lock.Enter();
    __try
    {
        if (Resources)
            measured = Resources->_GetMemoryUsage(m_base, c_base, m_lmaps, c_lmaps);
    }
    __finally
    {
        resources_lock.Leave();
    }
    return measured;
}

void dxRenderDeviceRender::ResourcesStoreNecessaryTextures()
{
    dxRenderDeviceRender::Instance().Resources->StoreNecessaryTextures();
}

void dxRenderDeviceRender::ResourcesDumpMemoryUsage()
{
    dxRenderDeviceRender::Instance().Resources->_DumpMemoryUsage();
}

bool ScreenshotPending();

dxRenderDeviceRender::DeviceState dxRenderDeviceRender::GetDeviceState()
{
    HW.Validate();
#if defined(USE_DX10) || defined(USE_DX11)
    HRESULT _hr = HW.m_pSwapChain->Present(0, DXGI_PRESENT_TEST);

    if (FAILED(_hr))
    {
        //LV: Check if it's correct. If so - that should be fix for AMD issues. Thank me later. Yo
        // If the device was lost, do not render until we get it back
        if (DXGI_ERROR_DEVICE_REMOVED == _hr)
            return dsLost;

        // Check if the device is ready to be reset
        if (DXGI_ERROR_DEVICE_RESET == _hr)
            return dsNeedReset;
    }
#else  //	USE_DX10
    HRESULT _hr = HW.pDevice->TestCooperativeLevel();

    if (FAILED(_hr))
    {
        // If the device was lost, do not render until we get it back
        if (D3DERR_DEVICELOST == _hr)
            return dsLost;

        // Check if the device is ready to be reset
        if (D3DERR_DEVICENOTRESET == _hr)
            return dsNeedReset;
    }
#endif //	USE_DX10

    // Nobody sees a minimised window, so only loads, queued screenshots and an open editor still draw there
    const bool hidden = Device.isRendering.load(std::memory_order_acquire) && !Device.dwPrecacheFrame && IsIconic(Device.m_hWnd) &&
                        !Device.imgui_shown() && !ScreenshotPending();
    return hidden ? dsLost : dsOK;
}

bool dxRenderDeviceRender::IsFullscreen()
{
#if defined(USE_DX10) || defined(USE_DX11)
    BOOL fullscreen = TRUE;
    return FAILED(HW.m_pSwapChain->GetFullscreenState(&fullscreen, NULL)) || fullscreen;
#else
    return true; // DX9 reports a lost device instead
#endif
}

BOOL dxRenderDeviceRender::GetForceGPU_REF()
{
    return HW.Caps.bForceGPU_REF;
}

u32 dxRenderDeviceRender::GetCacheStatPolys()
{
    return RCache.stat.polys;
}

void dxRenderDeviceRender::Begin()
{
#if RENDER == R_R4
    // Reset before any scene or menu draws, even while rs_stats is disabled.
    RImplementation.stats = {};
    Device.Statistic->RenderDUMP_DT_Count = 0;
#endif
#if !defined(USE_DX10) && !defined(USE_DX11)
    const HRESULT sceneResult = HW.pDevice->BeginScene();
    if (SUCCEEDED(sceneResult))
        g_dx9_scene_active = true;
    CHK_DX(sceneResult);
#endif //	USE_DX10

#if defined(USE_DX11)
    if (ps_r__gpu_timeline)
        gpu_timeline::frame_start();
#endif

#if RENDER != R_R1
    if (RImplementation.DSGraphPool.initialized())
        RImplementation.DSGraphPool.on_frame_begin();
    else
#endif
    {
        RCache.OnFrameBegin();
        RCache.set_CullMode(CULL_CW);
        RCache.set_CullMode(CULL_CCW);
    }
    Vertex.Flush();
    Index.Flush();
    if (HW.Caps.SceneMode)
        overdrawBegin();
    bus_textures_update();
#if defined(USE_DX10) || defined(USE_DX11)
    bus_frame_begin();
#endif
}

void dxRenderDeviceRender::Clear()
{
#if defined(USE_DX10) || defined(USE_DX11)
    RCache.ClearZB(RCache.get_ZB(), 1.0f, 0);

    if (psDeviceFlags.test(rsClearBB))
    {
        FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        RCache.ClearRT(RCache.get_RT(), ColorRGBA);
    }
#else  //	USE_DX10
    CHK_DX(HW.pDevice->Clear(0, 0,
                             D3DCLEAR_ZBUFFER |
                                 (psDeviceFlags.test(rsClearBB) ? D3DCLEAR_TARGET : 0) |
                                 (HW.Caps.bStencil ? D3DCLEAR_STENCIL : 0),
                             D3DCOLOR_XRGB(0, 0, 0), 1, 0));
#endif //	USE_DX10
}

void DoAsyncScreenshot();

void dxRenderDeviceRender::End()
{
    VERIFY(HW.pDevice);

    {
        PROF_EVENT("Render: EndFrameState", PROF_CAT(Rendering));
        if (HW.Caps.SceneMode)
            overdrawEnd();

        // Draw calls and polys this frame
        PROF_TAG("draws", RCache.stat.calls);
        PROF_TAG("polys", RCache.stat.polys);
#if RENDER != R_R1
        if (RImplementation.DSGraphPool.initialized())
            RImplementation.DSGraphPool.on_frame_end();
        else
#endif
            RCache.OnFrameEnd();
        Memory.dbg_check();
    }

    Device.m_SecondViewport.isFrameHidden = Device.m_SecondViewport.IsSVPFrame() || Device.m_SecondViewport.isCamReady;
    {
        PROF_EVENT("Async Screenshot", PROF_CAT(IO));
        DoAsyncScreenshot();
    }

#if defined(USE_DX10) || defined(USE_DX11)
    UINT present_flags = 0;
    bool use_vsync = !!psDeviceFlags.test(rsVSync);
    UINT present_interval = (use_vsync) ? 1 : 0;

#if defined(USE_DX11)
    // NOTE: https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/variable-refresh-rate-displays
    BOOL is_windowed = HW.m_ChainDescFullscreen.Windowed;
    if (is_windowed && !use_vsync && HW.m_SupportsVRR)
    {
        present_flags |= DXGI_PRESENT_ALLOW_TEARING;
    }

    if (ps_r__gpu_timeline)
    {
        PROF_EVENT("gpu_timeline::frame_end", PROF_CAT(Debug));
        gpu_timeline::frame_end();
    }
#endif

    CRenderDevice::FrameRecord* const record = Device.frame_record_on ? &Device.frame_record : nullptr;
    if (record)
    {
        record->present[0] = CPU::QPC();
        record->presented = false;
    }
    if (!Device.m_SecondViewport.IsSVPFrame() && !Device.m_SecondViewport.isCamReady)
    {
        Device.SetStreamlineMarker(sl::PCLMarker::ePresentStart);
        HRESULT hr = S_OK;
        {
            PROF_EVENT("SwapChain::Present", PROF_CAT(Wait));
            hr = HW.m_pSwapChain->Present(present_interval, present_flags);
        }
        Device.SetStreamlineMarker(sl::PCLMarker::ePresentEnd);
        // Occluded windows or failed Presents show nothing
        if (record)
            record->presented = hr == S_OK;
#if defined(USE_DX11)
        if (ps_r__gpu_timeline)
            gpu_timeline::frame_presented();
#endif
    }
    if (record)
        record->present[1] = CPU::QPC();
#else  //!USE_DX10 || USE_DX11
    {
        PROF_EVENT("Device::EndScene", PROF_CAT(Rendering));
        const HRESULT sceneResult = HW.pDevice->EndScene();
        if (SUCCEEDED(sceneResult))
            g_dx9_scene_active = false;
        CHK_DX(sceneResult);
    }

    if (!Device.m_SecondViewport.IsSVPFrame() && !Device.m_SecondViewport.isCamReady)
    {
        Device.SetStreamlineMarker(sl::PCLMarker::ePresentStart);
        {
            PROF_EVENT("Device::Present", PROF_CAT(Wait));
            HW.pDevice->Present(NULL, NULL, NULL, NULL);
        }
        Device.SetStreamlineMarker(sl::PCLMarker::ePresentEnd);
    }
#endif //-USE_DX10
#if defined(USE_DX11)
    {
        PROF_EVENT("ShaderBus::ReadbackPoll", PROF_CAT(Rendering));
        bus_readback_poll();
    }
#endif
    //HRESULT _hr		= HW.pDevice->Present( NULL, NULL, NULL, NULL );
    //if				(D3DERR_DEVICELOST==_hr)	return;			// we will handle this later
}

void dxRenderDeviceRender::ResourcesDestroyNecessaryTextures()
{
    Resources->DestroyNecessaryTextures();
}

void dxRenderDeviceRender::ClearTarget()
{
#if defined(USE_DX10) || defined(USE_DX11)
    FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    RCache.ClearRT(RCache.get_RT(), ColorRGBA);
#else  //	USE_DX10
    CHK_DX(HW.pDevice->Clear(0, 0, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1, 0));
#endif //	USE_DX10
}

void dxRenderDeviceRender::SetCacheXform(Fmatrix& mView, Fmatrix& mProject)
{
#if RENDER != R_R1
    if (RImplementation.DSGraphPool.initialized())
    {
        RImplementation.DSGraphPool.set_cache_xform(mView, mProject);
        return;
    }
#endif
    RCache.set_xform_view(mView);
    RCache.set_xform_project(mProject);
}

void dxRenderDeviceRender::SetCacheXform_prev(Fmatrix& mView, Fmatrix& mProject)
{
#if RENDER != R_R1
    if (RImplementation.DSGraphPool.initialized())
    {
        RImplementation.DSGraphPool.set_cache_xform_prev(mView, mProject);
        return;
    }
#endif
    RCache.set_xform_view_prev(mView);
    RCache.set_xform_project_prev(mProject);
}

bool dxRenderDeviceRender::HWSupportsShaderYUV2RGB()
{
    u32 v_dev = CAP_VERSION(HW.Caps.raster_major, HW.Caps.raster_minor);
    u32 v_need = CAP_VERSION(2, 0);
    return (v_dev >= v_need);
}

void dxRenderDeviceRender::OnAssetsChanged()
{
    Resources->m_textures_description.UnLoad();
    Resources->m_textures_description.Load();
}

extern ENGINE_API void SetStartupMonitor(HMONITOR h);
extern XRAPI_API xr_token* vid_mode_token;
#if defined(USE_DX11) || defined(USE_DX10)
void fill_vid_mode_list(CHW* _hw);
void free_vid_mode_list();
#endif

// Windowed: keep user's pick if present in vid_mode_token, else monitor native.
// Borderless/fullscreen: always monitor native.  Moves the window to match.
// Caller must have set HW.m_pOutput / vid_mode_token to reflect the target
// monitor before calling.
static void FinalizeMonitorGeometry(const MONITORINFO& mi, HWND hWnd,
                                    u32 g_screenmode_,
                                    u32& vidModeW, u32& vidModeH)
{
    const int monX = mi.rcMonitor.left;
    const int monY = mi.rcMonitor.top;
    const int monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const int monH = mi.rcMonitor.bottom - mi.rcMonitor.top;

    u32 finalW = (u32)monW;
    u32 finalH = (u32)monH;
    if (g_screenmode_ == 0)
    {
        string32 cur_buf;
        xr_sprintf(cur_buf, sizeof(cur_buf), "%ux%u", vidModeW, vidModeH);
        for (xr_token* t = vid_mode_token; t && t->name; ++t)
        {
            if (!xr_strcmp(t->name, cur_buf))
            {
                finalW = vidModeW;
                finalH = vidModeH;
                break;
            }
        }
    }
    vidModeW = finalW;
    vidModeH = finalH;

    int wx, wy, ww = (int)finalW, wh = (int)finalH;
    if (g_screenmode_ == 0)
    {
        wx = monX + (monW - ww) / 2;
        wy = monY + (monH - wh) / 2;
    }
    else
    {
        wx = monX;
        wy = monY;
    }
    SetWindowPos(hWnd, HWND_TOP, wx, wy, ww, wh,
                 SWP_FRAMECHANGED | SWP_NOCOPYBITS | SWP_DRAWFRAME |
                     (Device.unattended_background() ? SWP_NOACTIVATE : 0));
}

bool dxRenderDeviceRender::SwitchOutputMonitor(HMONITOR hTargetMon, HWND hWnd,
                                               u32 g_screenmode_,
                                               u32& vidModeW, u32& vidModeH)
{
    if (hTargetMon == NULL)
        return false;

    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoA(hTargetMon, &mi))
    {
        Msg("! vid_monitor: GetMonitorInfoA failed for target monitor");
        return false;
    }

#if defined(USE_DX11) || defined(USE_DX10)
    IDXGIOutput* new_output = HW.FindOutputOnCurrentAdapter(hTargetMon);
    if (!new_output)
    {
        Msg("! vid_monitor: target monitor is not on the current adapter, restart to apply");
        return false;
    }

    SetStartupMonitor(hTargetMon);

    if (g_screenmode_ == 2)
        HW.m_pSwapChain->SetFullscreenState(FALSE, NULL); // best-effort

    _RELEASE(HW.m_pOutput);
    HW.m_pOutput = new_output;

    free_vid_mode_list();
    fill_vid_mode_list(&HW);

    FinalizeMonitorGeometry(mi, hWnd, g_screenmode_, vidModeW, vidModeH);
    Msg("* vid_monitor: output swapped, final mode %ux%u", vidModeW, vidModeH);
    return true;

#elif !defined(USE_DX10) && !defined(USE_DX11)
    UINT target_adapter = UINT(-1);
    for (UINT a = 0; a < HW.pD3D->GetAdapterCount(); ++a)
    {
        if (HW.pD3D->GetAdapterMonitor(a) == hTargetMon)
        {
            target_adapter = a;
            break;
        }
    }
    if (target_adapter == UINT(-1))
    {
        Msg("! vid_monitor: target monitor not found among D3D9 adapters, restart to apply");
        return false;
    }

    if (target_adapter != HW.DevAdapter)
    {
        D3DADAPTER_IDENTIFIER9 id_cur, id_new;
        HRESULT hr1 = HW.pD3D->GetAdapterIdentifier(HW.DevAdapter, 0, &id_cur);
        HRESULT hr2 = HW.pD3D->GetAdapterIdentifier(target_adapter, 0, &id_new);
        const bool same_gpu = SUCCEEDED(hr1) && SUCCEEDED(hr2) && memcmp(&id_cur.DeviceIdentifier, &id_new.DeviceIdentifier, sizeof(GUID)) == 0;
        if (!same_gpu)
        {
            Msg("! vid_monitor: target monitor is on a different D3D9 adapter, restart to apply");
            return false;
        }
    }
    if (g_screenmode_ == 2)
    {
        Msg("! vid_monitor: DX9 exclusive fullscreen across monitors requires restart to apply");
        return false;
    }

    SetStartupMonitor(hTargetMon);

    FinalizeMonitorGeometry(mi, hWnd, g_screenmode_, vidModeW, vidModeH);
    Msg("* vid_monitor: DX9 output swapped, final mode %ux%u", vidModeW, vidModeH);
    return true;

#else
    return false;
#endif
}
