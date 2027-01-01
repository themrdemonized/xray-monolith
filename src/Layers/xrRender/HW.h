// HW.h: interface for the CHW class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_HW_H__0E25CF4A_FFEC_11D3_B4E3_4854E82A090D__INCLUDED_)
#define AFX_HW_H__0E25CF4A_FFEC_11D3_B4E3_4854E82A090D__INCLUDED_
#pragma once

#if defined(USE_DX11)
#include <d3d11_4.h>
#include <dxgi1_4.h>
#endif

#include "hwcaps.h"
#include "render_context_defs.h"

#include "../../build_config_defines.h"

#ifndef _MAYA_EXPORT
#include "stats_manager.h"
#endif

class CHW
#if defined(USE_DX10) || defined(USE_DX11)
    : public pureAppActivate,
      public pureAppDeactivate
#endif //	USE_DX10
{
    //	Functions section
public:
    int maxRefreshRate; //ECO_RENDER add
    CHW();
    ~CHW();

#if defined(USE_DX11)
    static constexpr u32 D3DWorkerContextCount = RenderContext::DeferredContextCount;
    static constexpr u32 IMM_CTX_ID = D3DWorkerContextCount;
    static constexpr u32 D3DContextCount = RenderContext::ContextCount;
#elif defined(USE_DX10)
    static constexpr u32 IMM_CTX_ID = 0;
    static constexpr u32 D3DContextCount = 1;
#endif

    void CreateD3D();
    void DestroyD3D();
    void CreateDevice(HWND hw, bool move_window);

    void DestroyDevice();

    void Reset(HWND hw);

#if defined(USE_DX10) || defined(USE_DX11)
    IDXGIOutput* FindOutputOnCurrentAdapter(HMONITOR hMon);
#if defined(USE_DX11)
    IC ID3D11DeviceContext* get_context(u32 context_id)
#else
    IC ID3D10Device* get_context(u32 context_id)
#endif
    {
        VERIFY(context_id < D3DContextCount);
#if defined(USE_DX11)
        return d3d_contexts_pool[context_id];
#else
        return pContext;
#endif
    }
#endif

    void selectResolution(u32& dwWidth, u32& dwHeight, BOOL bWindowed);
    D3DFORMAT selectDepthStencil(D3DFORMAT);
    u32 selectPresentInterval();
    u32 selectGPU();
    u32 selectRefresh(u32 dwWidth, u32 dwHeight, D3DFORMAT fmt);
    void updateWindowProps(HWND hw);
    BOOL support(D3DFORMAT fmt, DWORD type, DWORD usage);

#ifdef DEBUG
#if defined(USE_DX10) || defined(USE_DX11)
    void Validate(void) {};
#else  //	USE_DX10
    void Validate(void)
    {
        VERIFY(pDevice);
        VERIFY(pD3D);
    };
#endif //	USE_DX10
#else
    void Validate(void) {
    };
#endif

    //	Variables section
#if defined(USE_DX11) //	USE_DX10
public:
    IDXGIFactory2* m_pFactory;      //  DXGI factory
    IDXGIAdapter1* m_pAdapter;      //	pD3D equivalent
    IDXGIOutput* m_pOutput;         //	the output we render to (belongs to m_pAdapter)
    ID3D11Device1* pDevice;         //	combine with DX9 pDevice via typedef
    ID3D11DeviceContext1* pContext; //	combine with DX9 pDevice via typedef
    IDXGISwapChain1* m_pSwapChain;
    ID3D11RenderTargetView* pBaseRT; //	combine with DX9 pBaseRT via typedef
    ID3D11DepthStencilView* pBaseZB;
    ID3D11ShaderResourceView* pBaseZB_SRV; // its depth
    ID3D11DeviceContext* d3d_contexts_pool[D3DContextCount]{};

    CHWCaps Caps;

    D3D_DRIVER_TYPE m_DriverType;      //	DevT equivalent
    DXGI_SWAP_CHAIN_DESC1 m_ChainDesc; //	DevPP equivalent
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC m_ChainDescFullscreen;
    HWND m_hWnd;
    bool m_bUsePerfhud;
    D3D_FEATURE_LEVEL FeatureLevel;
    bool m_SupportsVRR; // whether we can use DXGI_PRESENT_ALLOW_TEARING etc.
#elif defined(USE_DX10)
public:
    IDXGIAdapter* m_pAdapter; //	pD3D equivalent
    IDXGIOutput* m_pOutput;   //	the output we render to (belongs to m_pAdapter)
    ID3D10Device1* pDevice1;  //	combine with DX9 pDevice via typedef
    ID3D10Device* pDevice;    //	combine with DX9 pDevice via typedef
    ID3D10Device1* pContext1; //	combine with DX9 pDevice via typedef
    ID3D10Device* pContext;   //	combine with DX9 pDevice via typedef
    IDXGISwapChain* m_pSwapChain;
    ID3D10RenderTargetView* pBaseRT; //	combine with DX9 pBaseRT via typedef
    ID3D10DepthStencilView* pBaseZB;

    CHWCaps Caps;

    D3D10_DRIVER_TYPE m_DriverType;   //	DevT equivalent
    DXGI_SWAP_CHAIN_DESC m_ChainDesc; //	DevPP equivalent
    HWND m_hWnd;
    bool m_bUsePerfhud;
    D3D_FEATURE_LEVEL FeatureLevel;
#else
private:
    HINSTANCE hD3D;

public:
    IDirect3D9* pD3D;          // D3D
    IDirect3DDevice9* pDevice; // render device

    IDirect3DSurface9* pBaseRT;
    IDirect3DSurface9* pBaseZB;

    CHWCaps Caps;

    UINT DevAdapter;
    D3DDEVTYPE DevT;
    D3DPRESENT_PARAMETERS DevPP;
#endif //	USE_DX10

#ifndef _MAYA_EXPORT
    stats_manager stats_manager;
#endif
#if defined(USE_DX10) || defined(USE_DX11)
    void UpdateViews();
    DXGI_RATIONAL selectRefresh(u32 dwWidth, u32 dwHeight, DXGI_FORMAT fmt);

    virtual void OnAppActivate();
    virtual void OnAppDeactivate();
#endif //	USE_DX10

private:
#if defined(USE_DX10) || defined(USE_DX11)
    void AcquireDefaultOutput();
#endif
#if defined(USE_DX11)
    void SelectAdapterAndOutput(HMONITOR hTargetMonitor);
#endif
    bool m_move_window;
};

extern ECORE_API CHW HW;

#if !defined(USE_DX10) && !defined(USE_DX11)
extern bool g_dx9_reset_in_progress;
extern bool g_dx9_scene_active;

template <typename T>
void dx9_release_reset_resource(T*& resource, LPCSTR name)
{
    if (!resource)
        return;
    const ULONG references = resource->Release();
    resource = nullptr;
    if (g_dx9_reset_in_progress && references)
        Msg("! DX9 reset: resource still referenced: %s (%lu)", name, references);
}
#endif

#endif // !defined(AFX_HW_H__0E25CF4A_FFEC_11D3_B4E3_4854E82A090D__INCLUDED_)
