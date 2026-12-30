#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/ResourceManager.h"

#include "../xrRender/dxRenderDeviceRender.h"

#include "dx10TextureUtils.h"
#include "dx10DebugName.h"

CRT::CRT()
{
    pSurface = NULL;
    pRT = NULL;
    pZRT = NULL;
    sampleCount = 1;
#ifdef USE_DX11
    dsv_all = NULL;
    pUAView = NULL;
    useUAV = false;
    n_slices = 1;
#endif
    dwWidth = 0;
    dwHeight = 0;
    fmt = D3DFMT_UNKNOWN;
}

CRT::~CRT()
{
    destroy();

    // release external reference
    DEV->_DeleteRT(this);
}

#ifdef USE_DX11
void CRT::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, u32 slices_num, bool useUAV, bool mips)
#else
void CRT::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, bool mips)
#endif
{
    PROF_EVENT("CRT::create", PROF_CAT(Rendering));
    if (pSurface)
        return;

    R_ASSERT(HW.pDevice && Name && Name[0] && w && h);
    _order = CPU::GetCLK(); //Device.GetTimerGlobal()->GetElapsed_clk();

    //HRESULT		_hr;

    dwWidth = w;
    dwHeight = h;
    fmt = f;
    sampleCount = SampleCount;
    generate_mips = mips;
#ifdef USE_DX11
    this->useUAV = useUAV;
    R_ASSERT(slices_num >= 1);
    n_slices = slices_num;
#endif

    // Get caps
    //D3DCAPS9	caps;
    //R_CHK		(HW.pDevice->GetDeviceCaps(&caps));

    //	DirectX 10 supports non-power of two textures
    // Pow2
    //if (!btwIsPow2(w) || !btwIsPow2(h))
    //{
    //	if (!HW.Caps.raster.bNonPow2)	return;
    //}

    // Check width-and-height of render target surface
    if (w > D3D_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return;
    if (h > D3D_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        return;

    // Select usage
    u32 usage = 0;
    if (D3DFMT_D24X8 == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else if (D3DFMT_D24S8 == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else if (D3DFMT_D15S1 == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else if (D3DFMT_D16 == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else if (D3DFMT_D16_LOCKABLE == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else if (D3DFMT_D32F_LOCKABLE == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else if ((D3DFORMAT)MAKEFOURCC('D', 'F', '2', '4') == fmt)
        usage = D3DUSAGE_DEPTHSTENCIL;
    else
        usage = D3DUSAGE_RENDERTARGET;

    DXGI_FORMAT dx10FMT;

    if (fmt != D3DFMT_D24S8)
        dx10FMT = dx10TextureUtils::ConvertTextureFormat(fmt);
    else
    {
        dx10FMT = DXGI_FORMAT_R24G8_TYPELESS;
        usage = D3DUSAGE_DEPTHSTENCIL;
    }

    bool bUseAsDepth = (usage == D3DUSAGE_RENDERTARGET) ? false : true;

    // Validate render-target usage
    //_hr = HW.pD3D->CheckDeviceFormat(
    //HW.DevAdapter,
    //HW.DevT,
    //HW.Caps.fTarget,
    //usage,
    //D3DRTYPE_TEXTURE,
    //f
    //);
    //	TODO: DX10: implement format support check
    //UINT	FormatSupport;
    //_hr = HW.pDevice->CheckFormatSupport( dx10FMT, &FormatSupport);
    //if (FAILED(_hr)) return;
    //if (!(
    //(FormatSupport&D3Dxx_FORMAT_SUPPORT_TEXTURE2D)
    //&&	(FormatSupport&(bUseAsDepth?D3Dxx_FORMAT_SUPPORT_DEPTH_STENCIL:D3Dxx_FORMAT_SUPPORT_RENDER_TARGET))
    //))
    //return;

    // Try to create texture/surface
    DEV->Evict();
    //_hr = HW.pDevice->CreateTexture		(w, h, 1, usage, f, D3DPOOL_DEFAULT, &pSurface,NULL);
    //if (FAILED(_hr) || (0==pSurface))	return;
    // Create the render target texture
    D3D_TEXTURE2D_DESC desc;
    ZeroMemory(&desc, sizeof(desc));
    desc.Width = dwWidth;
    desc.Height = dwHeight;
    // SSS24 uses -1 samples to request a mip chain; the shader bus uses mips.
    if (SampleCount == u32(-1))
    {
        SampleCount = 1;
        mips = true;
    }
    desc.MipLevels = mips && !bUseAsDepth && SampleCount == 1 ? 0 : 1;
#ifdef USE_DX11
    desc.ArraySize = n_slices;
#else
    desc.ArraySize = 1;
#endif
    desc.Format = dx10FMT;
    desc.SampleDesc.Count = SampleCount;
    desc.Usage = D3D_USAGE_DEFAULT;
    if (SampleCount <= 1)
        desc.BindFlags = D3D_BIND_SHADER_RESOURCE | (bUseAsDepth ? D3D_BIND_DEPTH_STENCIL : D3D_BIND_RENDER_TARGET);
    else
    {
        desc.BindFlags = (bUseAsDepth ? D3D_BIND_DEPTH_STENCIL : (D3D_BIND_SHADER_RESOURCE | D3D_BIND_RENDER_TARGET));
        if (RImplementation.o.dx10_msaa_opt)
        {
            desc.SampleDesc.Quality = UINT(D3D_STANDARD_MULTISAMPLE_PATTERN);
        }
    }
    // level 0 fills the chain through GenerateMips
    if (desc.MipLevels == 0)
        desc.MiscFlags = D3D_RESOURCE_MISC_GENERATE_MIPS;

#ifdef USE_DX11
    if (HW.FeatureLevel >= D3D_FEATURE_LEVEL_11_0 && !bUseAsDepth && SampleCount == 1 && useUAV)
        desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
#endif

    CHK_DX(HW.pDevice->CreateTexture2D(&desc, NULL, &pSurface));
    HW.stats_manager.increment_stats_rtarget(pSurface);
    dx10_set_debug_name(pSurface, Name);
    // OK
#ifdef DEBUG
    Msg("* created RT(%s), %dx%d, format = %d samples = %d", Name, w, h, dx10FMT, SampleCount);
#endif // DEBUG
    //R_CHK		(pSurface->GetSurfaceLevel	(0,&pRT));
    if (bUseAsDepth)
    {
        D3D_DEPTH_STENCIL_VIEW_DESC ViewDesc;
        ZeroMemory(&ViewDesc, sizeof(ViewDesc));

        ViewDesc.Format = DXGI_FORMAT_UNKNOWN;
        if (SampleCount <= 1)
        {
#ifdef USE_DX11
            ViewDesc.ViewDimension = (n_slices > 1) ? D3D_DSV_DIMENSION_TEXTURE2DARRAY : D3D_DSV_DIMENSION_TEXTURE2D;
#else
            ViewDesc.ViewDimension = D3D_DSV_DIMENSION_TEXTURE2D;
#endif
        }
        else
        {
#ifdef USE_DX11
            VERIFY(n_slices == 1);
#endif
            ViewDesc.ViewDimension = D3D_DSV_DIMENSION_TEXTURE2DMS;
            ViewDesc.Texture2DMS.UnusedField_NothingToDefine = 0;
        }

#ifdef USE_DX11
        if (n_slices > 1)
            ViewDesc.Texture2DArray.MipSlice = 0;
        else
#endif
            ViewDesc.Texture2D.MipSlice = 0;
        switch (desc.Format)
        {
        case DXGI_FORMAT_R24G8_TYPELESS:
            ViewDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            break;
        case DXGI_FORMAT_R32_TYPELESS:
            ViewDesc.Format = DXGI_FORMAT_D32_FLOAT;
            break;
        }

#ifdef USE_DX11
        if (n_slices > 1)
            ViewDesc.Texture2DArray.ArraySize = n_slices;

        CHK_DX(HW.pDevice->CreateDepthStencilView(pSurface, &ViewDesc, &dsv_all));

        dsv_per_slice.resize(n_slices);
        for (u32 idx = 0; idx < n_slices; ++idx)
        {
            if (n_slices > 1)
            {
                ViewDesc.Texture2DArray.ArraySize = 1;
                ViewDesc.Texture2DArray.FirstArraySlice = idx;
            }
            CHK_DX(HW.pDevice->CreateDepthStencilView(pSurface, &ViewDesc, &dsv_per_slice[idx]));
        }
        for (u32 context_id = 0; context_id < RenderContext::ContextCount; ++context_id)
            set_slice_write(context_id, -1);
#else
        CHK_DX(HW.pDevice->CreateDepthStencilView(pSurface, &ViewDesc, &pZRT));
#endif
    }
    else
        CHK_DX(HW.pDevice->CreateRenderTargetView(pSurface, 0, &pRT));

#ifdef USE_DX11
    if (HW.FeatureLevel >= D3D_FEATURE_LEVEL_11_0 && !bUseAsDepth && SampleCount == 1 && useUAV)
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC UAVDesc;
        ZeroMemory(&UAVDesc, sizeof(D3D11_UNORDERED_ACCESS_VIEW_DESC));
        UAVDesc.Format = dx10FMT;
        UAVDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        UAVDesc.Buffer.FirstElement = 0;
        UAVDesc.Buffer.NumElements = dwWidth * dwHeight;
        CHK_DX(HW.pDevice->CreateUnorderedAccessView(pSurface, &UAVDesc, &pUAView));
    }
#endif

    pTexture = DEV->_CreateTexture(Name);
    pTexture->surface_set(pSurface);
}

void CRT::destroy()
{
    if (pTexture._get())
    {
        pTexture->surface_set(0);
        pTexture.destroy();
        pTexture = nullptr;
    }
    _RELEASE(pRT);
#ifdef USE_DX11
    for (ID3DDepthStencilView*& dsv : dsv_per_slice)
        _RELEASE(dsv);
    dsv_per_slice.clear();
    _RELEASE(dsv_all);
    ZeroMemory(pZRTContexts, sizeof(pZRTContexts));
    pZRT = NULL;
#else
    _RELEASE(pZRT);
#endif

    HW.stats_manager.decrement_stats_rtarget(pSurface);
    _RELEASE(pSurface);
#ifdef USE_DX11
    _RELEASE(pUAView);
#endif
}

void CRT::reset_begin()
{
    destroy();
}

void CRT::reset_end()
{
#ifdef USE_DX11
    create(*cName, dwWidth, dwHeight, fmt, sampleCount, n_slices, useUAV, generate_mips);
#else
    create(*cName, dwWidth, dwHeight, fmt, sampleCount, generate_mips);
#endif
}

#ifdef USE_DX11
void CRT::set_slice_read(int slice)
{
    VERIFY(slice < 0 || u32(slice) < n_slices);
    VERIFY(pTexture);
    pTexture->set_slice(slice);
}

void CRT::set_slice_write(u32 context_id, int slice)
{
    VERIFY(context_id < RenderContext::ContextCount);
    VERIFY(slice < 0 || u32(slice) < n_slices);
    if (slice < 0)
    {
        VERIFY(dsv_all);
        pZRTContexts[context_id] = dsv_all;
    }
    else
    {
        VERIFY(u32(slice) < dsv_per_slice.size());
        VERIFY(dsv_per_slice[slice]);
        pZRTContexts[context_id] = dsv_per_slice[slice];
    }

    // Legacy immediate-only paths still use pZRT directly.
    if (context_id == CHW::IMM_CTX_ID)
        pZRT = pZRTContexts[context_id];
}

ID3DDepthStencilView* CRT::get_ZB(u32 context_id) const
{
    VERIFY(context_id < RenderContext::ContextCount);
    return pZRTContexts[context_id];
}

void resptrcode_crt::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, bool useUAV, bool mips)
{
    _set(DEV->_CreateRT(Name, w, h, f, SampleCount, 1, useUAV, mips));
}

void resptrcode_crt::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, u32 slices_num, bool useUAV, bool mips)
{
    R_ASSERT(slices_num >= 1);
    _set(DEV->_CreateRT(Name, w, h, f, SampleCount, slices_num, useUAV, mips));
}
#else
void resptrcode_crt::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, bool mips)
{
    _set(DEV->_CreateRT(Name, w, h, f, SampleCount, mips));
}
#endif

//////////////////////////////////////////////////////////////////////////
/*	DX10 cut
CRTC::CRTC			()
{
    if (pSurface)	return;

    pSurface									= NULL;
    pRT[0]=pRT[1]=pRT[2]=pRT[3]=pRT[4]=pRT[5]	= NULL;
    dwSize										= 0;
    fmt											= D3DFMT_UNKNOWN;
}
CRTC::~CRTC			()
{
    destroy			();

    // release external reference
    DEV->_DeleteRTC	(this);
}

void CRTC::create	(LPCSTR Name, u32 size,	D3DFORMAT f)
{
    R_ASSERT	(HW.pDevice && Name && Name[0] && size && btwIsPow2(size));
    _order		= CPU::GetCLK();	//Device.GetTimerGlobal()->GetElapsed_clk();

    HRESULT		_hr;

    dwSize		= size;
    fmt			= f;

    // Get caps
    //D3DCAPS9	caps;
    //R_CHK		(HW.pDevice->GetDeviceCaps(&caps));

    //	DirectX 10 supports non-power of two textures
    // Pow2
    //if (!btwIsPow2(size))
    //{
    //	if (!HW.Caps.raster.bNonPow2)	return;
    //}

    // Check width-and-height of render target surface
    if (size>D3Dxx_REQ_TEXTURECUBE_DIMENSION)		return;

    //	TODO: DX10: Validate cube texture format
    // Validate render-target usage
    //_hr = HW.pD3D->CheckDeviceFormat(
    //	HW.DevAdapter,
    //	HW.DevT,
    //	HW.Caps.fTarget,
    //	D3DUSAGE_RENDERTARGET,
    //	D3DRTYPE_CUBETEXTURE,
    //	f
    //	);
    //if (FAILED(_hr))					return;

    // Try to create texture/surface
    DEV->Evict					();
    _hr = HW.pDevice->CreateCubeTexture	(size, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, &pSurface,NULL);
    if (FAILED(_hr) || (0==pSurface))	return;

    // OK
    Msg			("* created RTc(%s), 6(%d)",Name,size);
    for (u32 face=0; face<6; face++)
        R_CHK	(pSurface->GetCubeMapSurface	((D3DCUBEMAP_FACES)face, 0, pRT+face));
    pTexture	= DEV->_CreateTexture	(Name);
    pTexture->surface_set						(pSurface);
}

void CRTC::destroy		()
{
    pTexture->surface_set	(0);
    pTexture				= NULL;
    for (u32 face=0; face<6; face++)
        _RELEASE	(pRT[face]	);
    _RELEASE	(pSurface	);
}
void CRTC::reset_begin	()
{
    destroy		();
}
void CRTC::reset_end	()
{
    create		(*cName,dwSize,fmt);
}

void resptrcode_crtc::create(LPCSTR Name, u32 size, D3DFORMAT f)
{
    _set		(DEV->_CreateRTC(Name,size,f));
}
*/
