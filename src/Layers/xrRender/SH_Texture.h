#ifndef SH_TEXTURE_H
#define SH_TEXTURE_H
#pragma once

#include "../../xrCore/xr_resource.h"
#include "TextureLoadState.h"

class ENGINE_API CAviPlayerCustom;
class CTheoraSurface;
class CGIFAnimationPlayer;

class ECORE_API CTexture : public xr_resource_named
{
public:
	//	Since DX10 allows up to 128 unique textures, 
	//	distance between enum values should be at leas 128
	enum ResourceShaderType //	Don't change this since it's hardware-dependent
	{
		rstPixel = 0,
		//	Default texture offset
		rstVertex = D3DVERTEXTEXTURESAMPLER0,
		rstGeometry = rstVertex + 256,
		rstHull = rstGeometry + 256,
		rstDomain = rstHull + 256,
		rstCompute = rstDomain + 256,
		rstInvalid = rstCompute + 256
	};

public:
	void __stdcall apply_load(u32 stage);
	void __stdcall apply_theora(u32 stage);
	void __stdcall apply_avi(u32 stage);
	void __stdcall apply_seq(u32 stage);
    void __stdcall apply_gif(u32 stage);
	void __stdcall apply_normal(u32 stage);

	void Preload();
	void Load();
	void QueueLoad();
	bool IsLoaded() const { return load_state.loaded(); }
	bool IsLoading() const { return load_state.busy(); }
	void PostLoad();
	void Unload(void);
	// Safe for eviction under the registry lock: skips queued/running loads.
	bool TryUnload();
	//	void								Apply			(u32 dwStage);

	void surface_set(ID3DBaseTexture* surf);
	ID3DBaseTexture* surface_get();
	bool surface_get_if_loaded(ID3DBaseTexture*& surface);
	bool surface_set_if_loaded(ID3DBaseTexture* surface);
	bool surface_copy_if_loaded(CTexture* source);
	static bool surface_copy_pair_if_loaded(CTexture* target0, CTexture* target1, CTexture* source0, CTexture* source1);

	IC BOOL isUser() { return flags.bUser; }
	IC u32 get_Width()
	{
		desc_enshure();
		return desc.Width;
	}

	IC u32 get_Height()
	{
		desc_enshure();
		return desc.Height;
	}

	void video_Sync(u32 _time) { m_play_time = _time; }
	void video_Play(BOOL looped, u32 _time = 0xFFFFFFFF);
	void video_Pause(BOOL state);
	void video_Stop();
	BOOL video_IsPlaying();

	CTexture();
	virtual ~CTexture();

#if defined(USE_DX10) || defined(USE_DX11)
	bool apply_if_loaded(u32 stage);
	void apply_wait(u32 stage);
	ID3DShaderResourceView*				get_SRView() {return m_pSRView;}
	void								view_set(ID3DBaseTexture* surf, ID3DShaderResourceView* view);
#endif	//	USE_DX10

private:
	TextureLoadState load_state;
	void LoadImpl();
	void UnloadImpl();
	void surface_set_impl(ID3DBaseTexture* surf);
	IC void wait_for_loading() const { load_state.wait(); }
	IC BOOL desc_valid() { wait_for_loading(); return pSurface==desc_cache; }
	IC void desc_enshure() { wait_for_loading(); if (!desc_valid()) desc_update(); }
	void desc_update();
	void desc_update_impl();
#if defined(USE_DX10) || defined(USE_DX11)
	void								Apply			(u32 dwStage);
	static void ApplyView(u32 dwStage, ID3DShaderResourceView* view);
	void								ProcessStaging();
	D3D_USAGE							GetUsage();
#endif	//	USE_DX10

	//	Class data
public: //	Public class members (must be encapsulated furthur)
	struct
	{
		u32 bUser : 1;
		u32 seqCycles : 1;
		u32 MemoryUsage : 27;
#if defined(USE_DX10) || defined(USE_DX11)
		u32					bLoadedAsStaging: 1;
#endif	//	USE_DX10
	} flags;

    u32 dwLastUsedFrame = 0; // frame index of last Apply() call — used for eviction
    // Set by owners that copy the surface instead of applying it, eviction skips these
    bool bNoEvict = false;

	xr_delegate<void(u32)> bind;


	CAviPlayerCustom* pAVI;
	CTheoraSurface* pTheora;
	float m_material;
	shared_str m_bumpmap;

	bool m_is_hot = false;		//--DSR-- HeatVision
	bool m_is_glowing = false;	//--DSR-- SilencerOverheat

	union
	{
		u32 m_play_time; // sync theora time
		u32 seqMSPF; // Sequence data milliseconds per frame
	};

private:
	ID3DBaseTexture* pSurface;
	// Sequence data
	xr_vector<ID3DBaseTexture*> seqDATA;

	// Description
	ID3DBaseTexture* desc_cache;
	D3D_TEXTURE2D_DESC desc;

    CGIFAnimationPlayer* gifPlayer;

#if defined(USE_DX10) || defined(USE_DX11)
	ID3DShaderResourceView*			m_pSRView;
	// Sequence view data
	xr_vector<ID3DShaderResourceView*>m_seqSRView;
#endif	//	USE_DX10
};

struct resptrcode_texture : public resptr_base<CTexture>
{
	void create(LPCSTR _name);
	void destroy() { _set(NULL); }
	// No load wait: Preload() set m_bumpmap in _CreateTexture(), Load() only re-stores it if the description changed
	shared_str bump_get() { return _get()->m_bumpmap; }
	bool bump_exist() { return 0!=bump_get().size(); }
};

typedef resptr_core<CTexture, resptrcode_texture>
ref_texture;

// Call under the texture registry lock: a zero count belongs to a texture
// whose destructor is already running and must never be resurrected.
inline ref_texture try_ref_texture(CTexture* texture)
{
	u32 count = texture->dwReference.load(std::memory_order_relaxed);
	while (count != 0)
	{
		if (texture->dwReference.compare_exchange_weak(count, count + 1,
			std::memory_order_relaxed, std::memory_order_relaxed))
			return ref_texture(texture, false);
	}
	return ref_texture();
}

#endif
