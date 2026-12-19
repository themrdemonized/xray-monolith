#ifndef SH_RT_H
#define SH_RT_H
#pragma once

//////////////////////////////////////////////////////////////////////////
class CRT : public xr_resource_named
{
public:
	CRT();
	~CRT();
#if defined(USE_DX11) || defined(USE_VK)
	void	create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool useUAV = false, bool mips = false );
#elif defined(USE_DX10)
	void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool mips = false);
#else
	void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1);
#endif
	void destroy();
	void reset_begin();
	void reset_end();
	IC BOOL valid() { return !!pTexture; }

public:
	ID3DTexture2D* pSurface;
	ID3DRenderTargetView* pRT;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ID3DDepthStencilView*	pZRT;

#ifdef USE_DX11
	ID3D11UnorderedAccessView*	pUAView;
#endif

#endif	//	USE_DX10
	ref_texture pTexture;

	u32 dwWidth;
	u32 dwHeight;
	D3DFORMAT fmt;

#ifdef USE_VK
	// What create() was asked for beyond the extent/format, kept so reset_end()
	// rebuilds the same target (a compute-written RT must stay storage-capable).
	u32 m_sample_count;
	bool m_use_uav;
	bool m_mip_chain;
#endif

	u64 _order;
};

struct resptrcode_crt : public resptr_base<CRT>
{
#if defined(USE_DX11) || defined(USE_VK)
	void				create			(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool useUAV = false, bool mips = false );
#elif defined(USE_DX10)
	void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool mips = false);
#else
	void create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1);
#endif
	void destroy() { _set(NULL); }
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
