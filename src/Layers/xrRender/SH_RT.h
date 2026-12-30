#ifndef SH_RT_H
#define SH_RT_H
#pragma once

#ifdef USE_DX11
#include "render_context_defs.h"
#endif

//////////////////////////////////////////////////////////////////////////
class CRT : public xr_resource_named
{
public:
    CRT();
    ~CRT();
#ifdef USE_DX11
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, u32 slices_num = 1, bool useUAV = false, bool mips = false);
#elif defined(USE_DX10)
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool mips = false);
#else
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1);
#endif
    void destroy();
    void reset_begin();
    void reset_end();
    IC BOOL valid()
    {
        return !!pTexture;
    }
#ifdef USE_DX11
    void set_slice_read(int slice);
    void set_slice_write(u32 context_id, int slice);
    ID3DDepthStencilView* get_ZB(u32 context_id) const;
#endif

public:
    ID3DTexture2D* pSurface;
    ID3DRenderTargetView* pRT;
#if defined(USE_DX10) || defined(USE_DX11)
    // DX11 compatibility alias for legacy immediate-context call sites.
    ID3DDepthStencilView* pZRT;

#ifdef USE_DX11
    ID3DDepthStencilView* pZRTContexts[RenderContext::ContextCount]{};
    ID3DDepthStencilView* dsv_all;
    xr_vector<ID3DDepthStencilView*> dsv_per_slice;
    ID3D11UnorderedAccessView* pUAView;
    bool useUAV;
    u32 n_slices;
#endif

#endif //	USE_DX10
    ref_texture pTexture;

    u32 dwWidth;
    u32 dwHeight;
    D3DFORMAT fmt;
    u32 sampleCount;
#if defined(USE_DX10) || defined(USE_DX11)
    bool generate_mips = false;
#endif

    u64 _order;
};

struct resptrcode_crt : public resptr_base<CRT>
{
#ifdef USE_DX11
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool useUAV = false, bool mips = false);
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, u32 slices_num, bool useUAV, bool mips = false);
#elif defined(USE_DX10)
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool mips = false);
#else
    void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1);
#endif
    void destroy()
    {
        _set(NULL);
    }
};

typedef resptr_core<CRT, resptrcode_crt> ref_rt;

/*	//	DX10 cut
//////////////////////////////////////////////////////////////////////////
class		CRTC	:	public xr_resource_named	{
public:
    IDirect3DCubeTexture9*	pSurface;
    IDirect3DSurface9*		pRT[6];
    ref_texture				pTexture;

    u32						dwSize;
    D3DFORMAT				fmt;

    u64						_order;

    CRTC					();
    ~CRTC					();

    void				create			(LPCSTR name, u32 size, D3DFORMAT f);
    void				destroy			();
    void				reset_begin		();
    void				reset_end		();
    IC BOOL				valid			()	{ return !pTexture; }
};
struct 		resptrcode_crtc	: public resptr_base<CRTC>
{
    void				create			(LPCSTR Name, u32 size, D3DFORMAT f);
    void				destroy			()	{ _set(NULL);		}
};
typedef	resptr_core<CRTC,resptrcode_crtc>		ref_rtc;
*/

#endif // SH_RT_H
