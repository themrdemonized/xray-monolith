#include "stdafx.h"
//#include "../../xrEngine/xr_effgamma.h"
#include "xr_effgamma.h"
#include "dxRenderDeviceRender.h"
#include "../xrRender/tga.h"
#include "../../xrEngine/xrImage_Resampler.h"
#include "../../xrEngine/igame_persistent.h"

#if defined(USE_DX10) || defined(USE_DX11)
#include "d3dx10tex.h"
#endif //	USE_DX10

#ifdef USE_DX11
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#endif //	USE_DX11

#define GAMESAVE_SIZE 128

extern u32 ps_r_screenshot_token;

IC u32 convert(float c)
{
    u32 C = iFloor(c);
    if (C > 255)
        C = 255;
    return C;
}

IC void MouseRayFromPoint(Fvector& direction, int x, int y, Fmatrix& m_CamMat)
{
    int halfwidth = Device.dwWidth / 2;
    int halfheight = Device.dwHeight / 2;

    Ivector2 point2;
    point2.set(x - halfwidth, halfheight - y);

    float size_y = VIEWPORT_NEAR * tanf(deg2rad(60.f) * 0.5f);
    float size_x = size_y / (Device.fHeight_2 / Device.fWidth_2);

    float r_pt = float(point2.x) * size_x / (float)halfwidth;
    float u_pt = float(point2.y) * size_y / (float)halfheight;

    direction.mul(m_CamMat.k, VIEWPORT_NEAR);
    direction.mad(direction, m_CamMat.j, u_pt);
    direction.mad(direction, m_CamMat.i, r_pt);
    direction.normalize();
}

#define SM_FOR_SEND_WIDTH 640
#define SM_FOR_SEND_HEIGHT 480

extern int ps_r4_hdr10_on;

#ifdef USE_DX11
// Inverse of HDR10_ToDisplay_* in hdr10.h. Returns a size x size (0 - source size) RGBA8 texture or NULL
static ID3DTexture2D* HDR10ToSDR(ID3DResource* pSrcTexture, u32 size)
{
    D3D_TEXTURE2D_DESC desc;
    static_cast<ID3DTexture2D*>(pSrcTexture)->GetDesc(&desc);
    const u32 src_w = desc.Width, src_h = desc.Height;
    const u32 w = size ? size : src_w, h = size ? size : src_h;

    ID3DTexture2D* pStaging = NULL;
    D3D_MAPPED_TEXTURE2D MappedData;
    desc.Usage = D3D_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    HRESULT hr = HW.pDevice->CreateTexture2D(&desc, NULL, &pStaging);
    if (SUCCEEDED(hr))
    {
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(pStaging, pSrcTexture);
        hr = HW.get_context(CHW::IMM_CTX_ID)->Map(pStaging, 0, D3D_MAP_READ, 0, &MappedData);
    }
    if (FAILED(hr))
    {
        Msg("! HDR10 screenshot: can't read the back buffer, hr=0x%08x", hr);
        _RELEASE(pStaging);
        return NULL;
    }

    // SDR white is the UI brightness, highlights roll off above the knee
    const float white_nits = ps_r4_hdr10_ui_nits, knee = 0.8f;
    const float t_peak = (_max(ps_r4_hdr10_whitepoint_nits / white_nits, 1.f) - knee) / (1.f - knee);

    // ST2084 PQ code -> linear (1 = SDR white); sqrt(linear) -> 8-bit 2.2 gamma, sqrt keeps precision in the darks
    float lin[1024];
    u8 gamma[1024];
    for (u32 i = 0; i < 1024; i++)
    {
        float p = powf(i / 1023.f, 32.f / 2523.f);
        float n = _max(p - 3424.f / 4096.f, 0.f) / (2413.f / 128.f - 2392.f / 128.f * p);
        lin[i] = powf(n, 16384.f / 2610.f) * 10000.f / white_nits;
        gamma[i] = u8(powf(i / 1023.f, 2.f / 2.2f) * 255.f + .5f);
    }

    // Resized output averages a fixed 4x4 grid of source pixels, so the cost doesn't depend on resolution
    const u32 taps = size ? 4 : 1, taps2 = taps * taps;
    xr_vector<u32> pixels(w * h);
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++)
        {
            u32 r = taps2 / 2, g = r, b = r;
            for (u32 i = 0; i < taps2; i++)
            {
                const u32 sx = (2 * (x * taps + i % taps) + 1) * src_w / (2 * w * taps);
                const u32 sy = (2 * (y * taps + i / taps) + 1) * src_h / (2 * h * taps);
                const u32 p = ((const u32*)((const u8*)MappedData.pData + sy * MappedData.RowPitch))[sx];
                r += p & 1023;
                g += (p >> 10) & 1023;
                b += (p >> 20) & 1023;
            }
            const float R = lin[r / taps2], G = lin[g / taps2], B = lin[b / taps2];

            // Rec.2020 -> Rec.709
            const float c[3] = {
                1.66049100f * R - 0.58764114f * G - 0.07284986f * B,
                -0.12455047f * R + 1.13289990f * G - 0.00834942f * B,
                -0.01815076f * R - 0.10057890f * G + 1.11872966f * B};
            u32 out = 0xff000000;
            for (u32 i = 0; i < 3; i++)
            {
                // Extended Reinhard above the knee, peak maps to 1
                float v = _max(c[i], 0.f);
                const float t = (v - knee) / (1.f - knee);
                if (t > 0.f)
                    v = _min(knee + (1.f - knee) * t * (1.f + t / (t_peak * t_peak)) / (1.f + t), 1.f);
                out |= u32(gamma[u32(_sqrt(v) * 1023.f + .5f)]) << (8 * i);
            }
            pixels[y * w + x] = out;
        }

    HW.get_context(CHW::IMM_CTX_ID)->Unmap(pStaging, 0);
    _RELEASE(pStaging);

    desc.Width = w;
    desc.Height = h;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.Usage = D3D_USAGE_DEFAULT;
    desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = 0;
    D3D_SUBRESOURCE_DATA data = {pixels.data(), w * 4, 0};
    ID3DTexture2D* pResult = NULL;
    hr = HW.pDevice->CreateTexture2D(&desc, &data, &pResult);
    if (FAILED(hr))
        Msg("! HDR10 screenshot: can't create the SDR texture, hr=0x%08x", hr);
    return pResult;
}

// Saves raw PQ codes as 16-bit RGB, D3DX can't save 16-bit PNG
static void HDR10SavePNG(ID3DResource* pSrcTexture)
{
    ID3DBlob* pPixels = NULL;
    IStream* pStream = NULL;
    IWICImagingFactory* pFactory = NULL;
    IWICBitmapEncoder* pEncoder = NULL;
    IWICBitmapFrameEncode* pFrame = NULL;
    WICPixelFormatGUID format = GUID_WICPixelFormat48bppRGB;
    HRESULT hr;

    if (SUCCEEDED(hr = D3DX11SaveTextureToMemory(HW.get_context(CHW::IMM_CTX_ID), pSrcTexture, D3DX11_IFF_DDS, &pPixels, 0)) &&
        SUCCEEDED(hr = CreateStreamOnHGlobal(NULL, TRUE, &pStream)) &&
        SUCCEEDED(hr = CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pFactory))) &&
        SUCCEEDED(hr = pFactory->CreateEncoder(GUID_ContainerFormatPng, NULL, &pEncoder)) &&
        SUCCEEDED(hr = pEncoder->Initialize(pStream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(hr = pEncoder->CreateNewFrame(&pFrame, NULL)) &&
        SUCCEEDED(hr = pFrame->Initialize(NULL)) &&
        SUCCEEDED(hr = pFrame->SetPixelFormat(&format)))
    {
        // DDS: height and width are in the header, pixels are tightly packed at the end
        const u32* dds = (const u32*)pPixels->GetBufferPointer();
        const u32 w = dds[4], h = dds[3];
        const u32* src = dds + pPixels->GetBufferSize() / 4 - w * h;

        hr = pFrame->SetSize(w, h);
        xr_vector<u16> row(w * 3);
        for (u32 y = 0; y < h && SUCCEEDED(hr); y++, src += w)
        {
            for (u32 x = 0; x < w * 3; x++)
            {
                const u32 v = (src[x / 3] >> (10 * (x % 3))) & 1023;
                row[x] = u16((v << 6) | (v >> 4));
            }
            hr = pFrame->WritePixels(1, w * 6, w * 6, (BYTE*)row.data());
        }
    }

    HGLOBAL mem;
    STATSTG stat;
    const u8* png = NULL;
    if (SUCCEEDED(hr) && SUCCEEDED(hr = pFrame->Commit()) && SUCCEEDED(hr = pEncoder->Commit()) &&
        SUCCEEDED(hr = pStream->Stat(&stat, STATFLAG_NONAME)) && SUCCEEDED(hr = GetHGlobalFromStream(pStream, &mem)))
        png = (const u8*)GlobalLock(mem);

    if (png)
    {
        string64 t_stemp;
        string_path buf;
        xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).png", Core.UserName, timestamp(t_stemp),
                   (g_pGameLevel) ? g_pGameLevel->name().c_str() : "mainmenu");
        IWriter* fs = FS.w_open("$screenshots$", buf);
        R_ASSERT(fs);

        // Length, type, BT.2020 primaries, PQ, RGB, full range, CRC (constant, crc32() is CRC-32C on SSE4.2)
        static const u8 cICP[] = {0, 0, 0, 4, 'c', 'I', 'C', 'P', 9, 16, 0, 1, 0x4d, 0x23, 0x23, 0xfe};

        // Insert cICP after IHDR and keep only the critical chunks (WIC adds sRGB and gAMA)
        fs->w(png, 8);
        for (u32 pos = 8, size; pos < stat.cbSize.LowPart; pos += size)
        {
            size = _byteswap_ulong(*(const u32*)(png + pos)) + 12;
            if (!(png[pos + 4] & 0x20))
                fs->w(png + pos, size);
            if (pos == 8)
                fs->w(cICP, sizeof(cICP));
        }
        FS.w_close(fs);
        GlobalUnlock(mem);
    }
    else
        Msg("! HDR10 screenshot: can't encode PNG, hr=0x%08x", hr);

    _RELEASE(pFrame);
    _RELEASE(pEncoder);
    _RELEASE(pFactory);
    _RELEASE(pStream);
    _RELEASE(pPixels);
}
#endif //	USE_DX11

#if defined(USE_DX10) || defined(USE_DX11)
void CRender::ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer)
{
#ifndef USE_DX11
    // demonized: Disable screenshots if HDR is enabled
    if (ps_r4_hdr10_on)
    {
        return;
    }
#else
    PIX_EVENT(screenshot);
#endif

    ID3DResource* pSrcTexture;
    HW.pBaseRT->GetResource(&pSrcTexture);

    VERIFY(pSrcTexture);

#ifdef USE_DX11
    // D3DX can't handle the HDR10 back buffer: save HDR PNG, previews use an SDR copy, other modes are not supported
    if (HW.m_ChainDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        if (mode == SM_NORMAL)
        {
            HDR10SavePNG(pSrcTexture);
            _RELEASE(pSrcTexture);
            return;
        }

        ID3DTexture2D* pSDRTexture = NULL;
        if (mode == SM_FOR_GAMESAVE)
            pSDRTexture = HDR10ToSDR(pSrcTexture, GAMESAVE_SIZE);
        _RELEASE(pSrcTexture);
        if (!pSDRTexture)
            return;
        pSrcTexture = pSDRTexture;
    }
#endif

    // Save
    switch (mode)
    {
    case IRender_interface::SM_FOR_GAMESAVE: {
        ID3DTexture2D* pSrcSmallTexture;

        D3D_TEXTURE2D_DESC desc;
        ZeroMemory(&desc, sizeof(desc));
        desc.Width = GAMESAVE_SIZE;
        desc.Height = GAMESAVE_SIZE;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_BC1_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D_USAGE_DEFAULT;
        desc.BindFlags = D3D10_BIND_SHADER_RESOURCE;
        CHK_DX(HW.pDevice->CreateTexture2D(&desc, NULL, &pSrcSmallTexture));

        //	D3DX10_TEXTURE_LOAD_INFO *pLoadInfo

#ifdef USE_DX11
        CHK_DX(D3DX11LoadTextureFromTexture(HW.get_context(CHW::IMM_CTX_ID), pSrcTexture,
                                            NULL, pSrcSmallTexture));
#else
        CHK_DX(D3DX10LoadTextureFromTexture(pSrcTexture,
                                            NULL, pSrcSmallTexture));
#endif

        // save (logical & physical)
        ID3DBlob* saved = 0;
#ifdef USE_DX11
        HRESULT hr = D3DX11SaveTextureToMemory(HW.get_context(CHW::IMM_CTX_ID), pSrcSmallTexture, D3DX11_IFF_DDS, &saved, 0);
#else
        HRESULT hr = D3DX10SaveTextureToMemory(pSrcSmallTexture, D3DX10_IFF_DDS, &saved, 0);
        //HRESULT hr					= D3DXSaveTextureToFileInMemory (&saved,D3DXIFF_DDS,texture,0);
#endif
        if (hr == D3D_OK)
        {
            IWriter* fs = FS.w_open(name);
            if (fs)
            {
                const bool opened = fs->valid();
                fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
                FS.w_close(fs);
                if (opened)
                    dxRenderDeviceRender::Instance().Resources->ReloadTextureFile(name);
            }
        }
        _RELEASE(saved);

        // cleanup
        _RELEASE(pSrcSmallTexture);
    }
    break;
    case IRender_interface::SM_FOR_MPSENDING: {
        ID3DTexture2D* pSrcSmallTexture;

        D3D_TEXTURE2D_DESC desc;
        ZeroMemory(&desc, sizeof(desc));
        desc.Width = SM_FOR_SEND_WIDTH;
        desc.Height = SM_FOR_SEND_HEIGHT;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_BC1_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D_USAGE_DEFAULT;
        desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
        CHK_DX(HW.pDevice->CreateTexture2D(&desc, NULL, &pSrcSmallTexture));

        //	D3DX10_TEXTURE_LOAD_INFO *pLoadInfo

#ifdef USE_DX11
        CHK_DX(D3DX11LoadTextureFromTexture(HW.get_context(CHW::IMM_CTX_ID), pSrcTexture,
                                            NULL, pSrcSmallTexture));
#else
        CHK_DX(D3DX10LoadTextureFromTexture(pSrcTexture,
                                            NULL, pSrcSmallTexture));
#endif
        // save (logical & physical)
        ID3DBlob* saved = 0;
#ifdef USE_DX11
        HRESULT hr = D3DX11SaveTextureToMemory(HW.get_context(CHW::IMM_CTX_ID), pSrcSmallTexture, D3DX11_IFF_DDS, &saved, 0);
#else
        HRESULT hr = D3DX10SaveTextureToMemory(pSrcSmallTexture, D3DX10_IFF_DDS, &saved, 0);
        //HRESULT hr					= D3DXSaveTextureToFileInMemory (&saved,D3DXIFF_DDS,texture,0);
#endif
        if (hr == D3D_OK)
        {
            if (!memory_writer)
            {
                IWriter* fs = FS.w_open(name);
                if (fs)
                {
                    fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
                    FS.w_close(fs);
                }
            }
            else
            {
                memory_writer->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
            }
        }
        _RELEASE(saved);

        // cleanup
        _RELEASE(pSrcSmallTexture);
    }
    break;
    case IRender_interface::SM_NORMAL: {
        string64 t_stemp;
        string_path buf;
        xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(t_stemp),
                   (g_pGameLevel) ? g_pGameLevel->name().c_str() : "mainmenu", ps_r_screenshot_token == 0 ? "jpg" : (ps_r_screenshot_token == 1 ? "png" : "tga"));
        ID3DBlob* saved = 0;
#ifdef USE_DX11
        CHK_DX(D3DX11SaveTextureToMemory(HW.get_context(CHW::IMM_CTX_ID), pSrcTexture, ps_r_screenshot_token == 0 ? D3DX11_IFF_JPG : (ps_r_screenshot_token == 1 ? D3DX11_IFF_PNG : D3DX11_IFF_BMP), &saved, 0));
#else
        CHK_DX(D3DX10SaveTextureToMemory(pSrcTexture, ps_r_screenshot_token == 0 ? D3DX10_IFF_JPG : (ps_r_screenshot_token == 1 ? D3DX10_IFF_PNG : D3DX10_IFF_BMP), &saved, 0));
#endif
        IWriter* fs = FS.w_open("$screenshots$", buf);
        R_ASSERT(fs);
        fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
        FS.w_close(fs);
        _RELEASE(saved);
    }
    break;
    case IRender_interface::SM_FOR_LEVELMAP:
    case IRender_interface::SM_FOR_CUBEMAP: {
        string_path buf;
        VERIFY(name);
        strconcat(sizeof(buf), buf, name, ".tga");

        // TODO: this won't work due to texture format incompat
        ID3DTexture2D* pTex = Target->t_ss_async;
        HW.get_context(CHW::IMM_CTX_ID)->CopyResource(pTex, pSrcTexture);

        D3D_MAPPED_TEXTURE2D MappedData;
#ifdef USE_DX11
        HW.get_context(CHW::IMM_CTX_ID)->Map(pTex, 0, D3D_MAP_READ, 0, &MappedData);
#else
        pTex->Map(0, D3D_MAP_READ, 0, &MappedData);
#endif
        // Swap r and b, but don't kill alpha
        {
            u32* pPixel = (u32*)MappedData.pData;
            u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);

            for (; pPixel != pEnd; pPixel++)
            {
                u32 p = *pPixel;
                *pPixel = color_argb(color_get_A(p), color_get_B(p), color_get_G(p), color_get_R(p));
            }
        }

        u32* data = (u32*)xr_malloc(Device.dwHeight * Device.dwHeight * 4);
        imf_Process(data, Device.dwHeight, Device.dwHeight, (u32*)MappedData.pData, Device.dwWidth, Device.dwHeight, imf_lanczos3);
#ifdef USE_DX11
        HW.get_context(CHW::IMM_CTX_ID)->Unmap(pTex, 0);
#else
        pTex->Unmap(0);
#endif
        IWriter* fs = FS.w_open("$screenshots$", buf);
        R_ASSERT(fs);

        TGAdesc p;
        p.format = IMG_24B;
        p.scanlenght = Device.dwHeight * 4;
        p.width = Device.dwHeight;
        p.height = Device.dwHeight;
        p.data = data;
        p.maketga(*fs);
        xr_free(data);
        FS.w_close(fs);
    }
    break;
    }

    _RELEASE(pSrcTexture);
}

#else //	USE_DX10

void CRender::ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer)
{
    if (!Device.b_is_Ready)
        return;

    // Create temp-surface
    IDirect3DSurface9* pFB;
    D3DLOCKED_RECT D;

    HRESULT hr = HW.pDevice->CreateOffscreenPlainSurface(Device.dwWidth, Device.dwHeight, HW.DevPP.BackBufferFormat,
                                                         D3DPOOL_SYSTEMMEM, &pFB, nullptr);
    if (FAILED(hr))
        return;

    hr = HW.pDevice->GetRenderTargetData(HW.pBaseRT, pFB);
    if (FAILED(hr))
        goto _end_;

    hr = pFB->LockRect(&D, 0, D3DLOCK_NOSYSLOCK);
    if (FAILED(hr))
        goto _end_;

    // Image processing (gamma-correct)
    u32* pPixel = (u32*)D.pBits;
    u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);

    //	Kill alpha
    for (; pPixel != pEnd; pPixel++)
    {
        u32 p = *pPixel;
        *pPixel = color_xrgb(color_get_R(p), color_get_G(p), color_get_B(p));
    }

    hr = pFB->UnlockRect();
    if (hr != D3D_OK)
        goto _end_;

    // Save
    switch (mode)
    {
    case IRender_interface::SM_FOR_GAMESAVE: {
        // texture
        ID3DTexture2D* texture = NULL;
        hr = D3DXCreateTexture(HW.pDevice, GAMESAVE_SIZE, GAMESAVE_SIZE, 1, 0, D3DFMT_DXT1, D3DPOOL_SCRATCH,
                               &texture);
        if (hr != D3D_OK)
            goto _end_;
        if (NULL == texture)
            goto _end_;

        // resize&convert to surface
        IDirect3DSurface9* surface = 0;
        hr = texture->GetSurfaceLevel(0, &surface);
        if (hr != D3D_OK)
            goto _end_;
        VERIFY(surface);
        hr = D3DXLoadSurfaceFromSurface(surface, 0, 0, pFB, 0, 0, D3DX_DEFAULT, 0);
        _RELEASE(surface);
        if (hr != D3D_OK)
            goto _end_;

        // save (logical & physical)
        ID3DBlob* saved = 0;
        hr = D3DXSaveTextureToFileInMemory(&saved, D3DXIFF_DDS, texture, 0);
        if (hr != D3D_OK)
            goto _end_;

        IWriter* fs = FS.w_open(name);
        if (fs)
        {
            const bool opened = fs->valid();
            fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
            FS.w_close(fs);
            if (opened)
                dxRenderDeviceRender::Instance().Resources->ReloadTextureFile(name);
        }
        _RELEASE(saved);

        // cleanup
        _RELEASE(texture);
    }
    break;
    case IRender_interface::SM_FOR_MPSENDING: {
        // texture
        ID3DTexture2D* texture = NULL;
        hr = D3DXCreateTexture(HW.pDevice, SM_FOR_SEND_WIDTH, SM_FOR_SEND_HEIGHT, 1, 0, D3DFMT_R8G8B8,
                               D3DPOOL_SCRATCH, &texture);
        if (hr != D3D_OK)
            goto _end_;
        if (NULL == texture)
            goto _end_;

        // resize&convert to surface
        IDirect3DSurface9* surface = 0;
        hr = texture->GetSurfaceLevel(0, &surface);
        if (hr != D3D_OK)
            goto _end_;
        VERIFY(surface);
        hr = D3DXLoadSurfaceFromSurface(surface, 0, 0, pFB, 0, 0, D3DX_DEFAULT, 0);
        _RELEASE(surface);
        if (hr != D3D_OK)
            goto _end_;

        // save (logical & physical)
        ID3DBlob* saved = 0;
        hr = D3DXSaveTextureToFileInMemory(&saved, D3DXIFF_DDS, texture, 0);
        if (hr != D3D_OK)
            goto _end_;

        if (!memory_writer)
        {
            IWriter* fs = FS.w_open(name);
            if (fs)
            {
                fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
                FS.w_close(fs);
            }
        }
        else
        {
            memory_writer->w(saved->GetBufferPointer(), saved->GetBufferSize());
        }

        _RELEASE(saved);

        // cleanup
        _RELEASE(texture);
    }
    break;
    case IRender_interface::SM_NORMAL: {
        string64 t_stemp;
        string_path buf;
        xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(t_stemp),
                   (g_pGameLevel) ? g_pGameLevel->name().c_str() : "mainmenu", ps_r_screenshot_token == 0 ? "jpg" : (ps_r_screenshot_token == 1 ? "png" : "tga"));
        ID3DBlob* saved = 0;
        CHK_DX(D3DXSaveSurfaceToFileInMemory(&saved, ps_r_screenshot_token == 0 ? D3DXIFF_JPG : (ps_r_screenshot_token == 1 ? D3DXIFF_PNG : D3DXIFF_TGA), pFB, 0, 0));
        IWriter* fs = FS.w_open("$screenshots$", buf);
        R_ASSERT(fs);
        fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
        FS.w_close(fs);
        _RELEASE(saved);
    }
    break;
    case IRender_interface::SM_FOR_LEVELMAP:
    case IRender_interface::SM_FOR_CUBEMAP: {
        //				string64			t_stemp;
        string_path buf;
        VERIFY(name);
        strconcat(sizeof(buf), buf, name, ".tga");
        IWriter* fs = FS.w_open("$screenshots$", buf);
        R_ASSERT(fs);
        TGAdesc p;
        p.format = IMG_24B;

        //	TODO: DX10: This is totally incorrect but mimics
        //	original behavior. Fix later.
        hr = pFB->LockRect(&D, 0, D3DLOCK_NOSYSLOCK);
        if (hr != D3D_OK)
            return;
        hr = pFB->UnlockRect();
        if (hr != D3D_OK)
            goto _end_;

        // save
        u32* data = (u32*)xr_malloc(Device.dwHeight * Device.dwHeight * 4);
        imf_Process(data, Device.dwHeight, Device.dwHeight, (u32*)D.pBits, Device.dwWidth, Device.dwHeight,
                    imf_lanczos3);
        p.scanlenght = Device.dwHeight * 4;
        p.width = Device.dwHeight;
        p.height = Device.dwHeight;
        p.data = data;
        p.maketga(*fs);
        xr_free(data);

        FS.w_close(fs);
    }
    break;
    }

_end_:
    _RELEASE(pFB);
}

#endif //	USE_DX10

// Screenshots from scripts, from off the render thread or after a scope frame, taken at the end of the next presented frame
// Scripts run beside the render thread, so the lock guards both
struct delayed_texture_shot
{
    xr_string path;
    Fvector2 dimensions;
    IRender_interface::DxEncoding encoding;
};
static xr_vector<delayed_texture_shot> delayed_texture_shots;
static bool delayed_screenshot = false;
static DWORD render_thread = 0;
static xrCriticalSection delayed_shots_lock;

static void CaptureTexture(LPCSTR path, Fvector2 dimensions, IRender_interface::DxEncoding encoding);

bool ScreenshotPending()
{
    // A save picture waits for a presented frame, so a scope frame counts too
    if (RImplementation.m_bMakeAsyncSS || Device.m_SecondViewport.isFrameHidden)
        return true;

    // The main menu takes its save picture from the back buffer a frame or two after the request
    IMainMenu* pMainMenu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : 0;
    if (pMainMenu && pMainMenu->SaveScreenshotPending())
        return true;

    xrCriticalSectionGuard guard(delayed_shots_lock);
    return delayed_screenshot || !delayed_texture_shots.empty();
}

void CRender::Screenshot(ScreenshotMode mode, LPCSTR name)
{
    if (mode == SM_NORMAL)
    {
        xrCriticalSectionGuard guard(delayed_shots_lock);
        if (GetCurrentThreadId() != render_thread || Device.m_SecondViewport.isFrameHidden)
        {
            delayed_screenshot = true;
            return;
        }
    }
    ScreenshotImpl(mode, name, NULL);
}

void CRender::Screenshot(ScreenshotMode mode, CMemoryWriter& memory_writer)
{
    if (mode != SM_FOR_MPSENDING)
    {
        Log("~ Not implemented screenshot mode...");
        return;
    }
    ScreenshotImpl(mode, NULL, &memory_writer);
}

void CRender::ScreenshotAsyncBegin()
{
    VERIFY(!m_bMakeAsyncSS);
    m_bMakeAsyncSS = true;
}

#if defined(USE_DX10) || defined(USE_DX11)

void CRender::ScreenshotAsyncEnd(CMemoryWriter& memory_writer)
{
    VERIFY(!m_bMakeAsyncSS);

    //	Don't own. No need to release.
    ID3DTexture2D* pTex = Target->t_ss_async;

    D3D_MAPPED_TEXTURE2D MappedData;

#ifdef USE_DX11
    HW.get_context(CHW::IMM_CTX_ID)->Map(pTex, 0, D3D_MAP_READ, 0, &MappedData);
#else
    pTex->Map(0, D3D_MAP_READ, 0, &MappedData);
#endif

    {
        u32* pPixel = (u32*)MappedData.pData;
        u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);

        //	Kill alpha and swap r and b.
        for (; pPixel != pEnd; pPixel++)
        {
            u32 p = *pPixel;
            *pPixel = color_xrgb(
                color_get_B(p),
                color_get_G(p),
                color_get_R(p));
        }

        memory_writer.w(&Device.dwWidth, sizeof(Device.dwWidth));
        memory_writer.w(&Device.dwHeight, sizeof(Device.dwHeight));
        memory_writer.w(MappedData.pData, (Device.dwWidth * Device.dwHeight) * 4);
    }

#ifdef USE_DX11
    HW.get_context(CHW::IMM_CTX_ID)->Unmap(pTex, 0);
#else
    pTex->Unmap(0);
#endif
}

#else //	USE_DX10

void CRender::ScreenshotAsyncEnd(CMemoryWriter& memory_writer)
{
    if (!Device.b_is_Ready)
        return;

    VERIFY(!m_bMakeAsyncSS);

    D3DLOCKED_RECT D;
    HRESULT hr;
    IDirect3DSurface9* pFB;

    pFB = Target->pFB;

    hr = pFB->LockRect(&D, 0, D3DLOCK_NOSYSLOCK);
    if (hr != D3D_OK)
        return;

#if RENDER == R_R1
    u32 rtWidth = Target->get_rtwidth();
    u32 rtHeight = Target->get_rtheight();
#else  //	RENDER != R_R1
    u32 rtWidth = Device.dwWidth;
    u32 rtHeight = Device.dwHeight;
#endif //	RENDER != R_R1

    // Image processing (gamma-correct)
    u32* pPixel = (u32*)D.pBits;
    u32* pOrigin = pPixel;
    u32* pEnd = pPixel + (rtWidth * rtHeight);

    //	Kill alpha
#if RENDER != R_R1
    if (Target->rt_Color->fmt == D3DFMT_A16B16G16R16F)
    {
        static const int iMaxPixelsInARow = 1024;
        D3DXFLOAT16* pPixelElement16 = (D3DXFLOAT16*)pPixel;

        FLOAT tmpArray[4 * iMaxPixelsInARow];
        while (pPixel != pEnd)
        {
            const int iProcessPixels = _min(iMaxPixelsInARow, (s32)(pEnd - pPixel));

            D3DXFloat16To32Array(tmpArray, pPixelElement16, iProcessPixels * 4);

            for (int i = 0; i < iProcessPixels; ++i)
            {
                *pPixel = color_argb_f(
                    1.0f,
                    tmpArray[i * 4],
                    tmpArray[i * 4 + 1],
                    tmpArray[i * 4 + 2]);

                ++pPixel;
            }

            pPixelElement16 += iProcessPixels * 4;
        }
    }
    else
#endif //	RENDER != R_R1
    {
        for (; pPixel != pEnd; pPixel++)
        {
            u32 p = *pPixel;
            *pPixel = color_xrgb(
                color_get_R(p),
                color_get_G(p),
                color_get_B(p));
        }
    }

    {
        memory_writer.w(&rtWidth, sizeof(rtWidth));
        memory_writer.w(&rtHeight, sizeof(rtHeight));
        memory_writer.w(pOrigin, (rtWidth * rtHeight) * 4);
    }

    hr = pFB->UnlockRect();
}

#endif //	USE_DX10

void DoAsyncScreenshot()
{
    RImplementation.Target->DoAsyncScreenshot();

    bool screenshot = false;
    xr_vector<delayed_texture_shot> texture_shots;
    {
        xrCriticalSectionGuard guard(delayed_shots_lock);
        render_thread = GetCurrentThreadId();
        if (Device.m_SecondViewport.isFrameHidden)
            return;
        std::swap(screenshot, delayed_screenshot);
        texture_shots.swap(delayed_texture_shots);
    }

    if (screenshot)
        RImplementation.Screenshot(IRender_interface::SM_NORMAL, nullptr);
    for (const delayed_texture_shot& shot : texture_shots)
        CaptureTexture(shot.path.c_str(), shot.dimensions, shot.encoding);
}

// Antglobes: Export Screenshot Func + variable resolution & encoding
void CRender::TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding)
{
    if (!Device.b_is_Ready)
        return;

    xrCriticalSectionGuard guard(delayed_shots_lock);
    delayed_texture_shots.push_back({path, dimensions, encoding});
}

#if defined(USE_DX10) || defined(USE_DX11)
static void CaptureTexture(LPCSTR path, Fvector2 dimensions, IRender_interface::DxEncoding encoding)
{
#ifndef USE_DX11
    // demonized: Disable screenshots if HDR is enabled
    if (ps_r4_hdr10_on)
    {
        return;
    }
#endif

    string_path fname;
    if (0 == strext(path))
        strconcat(sizeof(fname), fname, path, ".dds");
    else
        xr_strcpy(fname, sizeof(fname), path);
    FS.update_path(fname, "$game_textures$", fname);

    // Clamp image dimensions
    int actual_width = Device.dwWidth;
    int actual_height = Device.dwHeight;
    int width = dimensions.x;
    int height = dimensions.y;
    clamp(width, 0, actual_width);
    clamp(height, 0, actual_height);

    ID3DResource* pSrcTexture;
    HW.pBaseRT->GetResource(&pSrcTexture);

    VERIFY(pSrcTexture);

    ID3DTexture2D* pSDRTexture = NULL;
#ifdef USE_DX11
    if (HW.m_ChainDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
    {
        pSDRTexture = HDR10ToSDR(pSrcTexture, 0);
        _RELEASE(pSrcTexture);
        if (!pSDRTexture)
            return;
        pSrcTexture = pSDRTexture;
    }
#endif

    DXGI_FORMAT dx_encoding;
    clamp(encoding, IRender_interface::eDXE_A8R8G8B8, IRender_interface::eDXE_DXT5);
    switch (encoding)
    {
    case IRender_interface::eDXE_A8R8G8B8: {
        dx_encoding = DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    break;
    case IRender_interface::eDXE_DXT1: {
        dx_encoding = DXGI_FORMAT_BC1_UNORM;
    }
    break;
    case IRender_interface::eDXE_DXT5: {
        dx_encoding = DXGI_FORMAT_BC3_UNORM;
    }
    break;
    case IRender_interface::eDXE_BC7: {
        dx_encoding = DXGI_FORMAT_BC7_UNORM;
    }
    break;
    default:
        dx_encoding = DXGI_FORMAT_R8G8B8A8_UNORM;
        break;
    }

    // Block compressed textures need dimensions that are multiples of 4
    if (encoding != IRender_interface::eDXE_A8R8G8B8)
    {
        width &= ~3;
        height &= ~3;
    }

    ID3DTexture2D* pSrcSmallTexture = NULL;

    D3D_TEXTURE2D_DESC desc;
    ZeroMemory(&desc, sizeof(desc));
    desc.Width = u32(width);
    desc.Height = u32(height);
    desc.MipLevels = encoding == IRender_interface::eDXE_A8R8G8B8 ? 0 : 1;
    desc.ArraySize = 1;
    desc.Format = dx_encoding;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D_USAGE_DEFAULT;
    desc.BindFlags = D3D10_BIND_SHADER_RESOURCE;
    if (FAILED(HW.pDevice->CreateTexture2D(&desc, NULL, &pSrcSmallTexture)))
    {
        Msg("! Can't create a %dx%d screenshot texture for '%s'", width, height, fname);
        _RELEASE(pSrcTexture);
        return;
    }

    //	D3DX10_TEXTURE_LOAD_INFO *pLoadInfo

#ifdef USE_DX11
    CHK_DX(D3DX11LoadTextureFromTexture(HW.get_context(CHW::IMM_CTX_ID), pSrcTexture,
                                        NULL, pSrcSmallTexture));
#else
    CHK_DX(D3DX10LoadTextureFromTexture(pSrcTexture,
                                        NULL, pSrcSmallTexture));
#endif

    // save (logical & physical)
    ID3DBlob* saved = 0;
#ifdef USE_DX11
    HRESULT hr = D3DX11SaveTextureToMemory(HW.get_context(CHW::IMM_CTX_ID), pSrcSmallTexture, D3DX11_IFF_DDS, &saved, 0);
#else
    HRESULT hr = D3DX10SaveTextureToMemory(pSrcSmallTexture, D3DX10_IFF_DDS, &saved, 0);
    //HRESULT hr					= D3DXSaveTextureToFileInMemory (&saved,D3DXIFF_DDS,texture,0);
#endif
    if (hr == D3D_OK)
    {
        IWriter* fs = FS.w_open(fname);
        if (fs)
        {
            const bool opened = fs->valid();
            fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
            FS.w_close(fs);
            if (opened)
                dxRenderDeviceRender::Instance().Resources->ReloadTextureFile(fname);
        }
    }
    _RELEASE(saved);

    // cleanup
    _RELEASE(pSrcSmallTexture);
    _RELEASE(pSrcTexture);
}
#else //DX
static void CaptureTexture(LPCSTR path, Fvector2 dimensions, IRender_interface::DxEncoding encoding)
{
    string_path fname;
    if (0 == strext(path))
        strconcat(sizeof(fname), fname, path, ".dds");
    else
        xr_strcpy(fname, sizeof(fname), path);
    FS.update_path(fname, "$game_textures$", fname);

    // Clamp image dimensions
    int actual_width = Device.dwWidth;
    int actual_height = Device.dwHeight;
    int width = int(dimensions.x);
    int height = int(dimensions.y);
    clamp(width, 0, actual_width);
    clamp(height, 0, actual_height);

    // antglobes: dx encoding
    D3DFORMAT dx_encoding;
    switch (encoding)
    {
    case IRender_interface::eDXE_A8R8G8B8: {
        dx_encoding = D3DFMT_A8R8G8B8;
    }
    break;
    case IRender_interface::eDXE_DXT1: {
        dx_encoding = D3DFMT_DXT1;
    }
    break;
    case IRender_interface::eDXE_DXT5: {
        dx_encoding = D3DFMT_DXT5;
    }
    break;
    default:
        dx_encoding = D3DFMT_A8R8G8B8;
        break;
    }
    // Antglobes: DDS Image Prep from ScreenshotImpl

    // Create temp-surface
    IDirect3DSurface9* pFB;
    D3DLOCKED_RECT D;
    HRESULT hr = HW.pDevice->CreateOffscreenPlainSurface(Device.dwWidth, Device.dwHeight, HW.DevPP.BackBufferFormat,
                                                         D3DPOOL_SYSTEMMEM, &pFB, nullptr);
    if (FAILED(hr))
        return;

    hr = HW.pDevice->GetRenderTargetData(HW.pBaseRT, pFB);
    if (FAILED(hr))
        goto _end_;

    hr = pFB->LockRect(&D, 0, D3DLOCK_NOSYSLOCK);
    if (FAILED(hr))
        goto _end_;
    // Image processing (gamma-correct)
    u32* pPixel = (u32*)D.pBits;
    u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);
    //	Kill alpha
    for (; pPixel != pEnd; pPixel++)
    {
        u32 p = *pPixel;
        *pPixel = color_xrgb(color_get_R(p), color_get_G(p), color_get_B(p));
    }

    hr = pFB->UnlockRect();
    if (hr != D3D_OK)
        goto _end_;
    // texture width/height = resolution
    ID3DTexture2D* texture = NULL;
    hr = D3DXCreateTexture(HW.pDevice, u32(width), u32(height), 1, 0, dx_encoding, D3DPOOL_SCRATCH,
                           &texture);
    if (hr != D3D_OK)
        goto _end_;
    if (NULL == texture)
        goto _end_;
    // resize&convert to surface
    IDirect3DSurface9* surface = 0;
    hr = texture->GetSurfaceLevel(0, &surface);
    if (hr != D3D_OK)
        goto _end_;
    VERIFY(surface);

    hr = D3DXLoadSurfaceFromSurface(surface, 0, 0, pFB, 0, 0, D3DX_DEFAULT, 0);
    _RELEASE(surface);
    if (hr != D3D_OK)
        goto _end_;
    // save (logical & physical)
    ID3DBlob* saved = 0;
    hr = D3DXSaveTextureToFileInMemory(&saved, D3DXIFF_DDS, texture, 0);
    if (hr != D3D_OK)
        goto _end_;

    IWriter* fs = FS.w_open(fname);
    if (fs)
    {
        const bool opened = fs->valid();
        fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
        FS.w_close(fs);
        if (opened)
            dxRenderDeviceRender::Instance().Resources->ReloadTextureFile(fname);
    }
    _RELEASE(saved);

    // cleanup
    _RELEASE(texture);

_end_:
    _RELEASE(pFB);
}
#endif
