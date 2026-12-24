#ifndef SH_TEXTURE_H
#define SH_TEXTURE_H
#pragma once

#include "../../xrCore/xr_resource.h"
#include "../../xrCore/tex_load_context.h"
#include "TextureLoadQueue.h"

class ENGINE_API CAviPlayerCustom;
class CTheoraSurface;
class CGIFAnimationPlayer;

class CTexture;

// A texture's place in the load queue. A swap entry loads a Loaded texture again at
// another mip level and never touches its load state.
struct texture_load_entry : texture_queue_entry
{
	CTexture* const texture;
	const bool swap;
	explicit texture_load_entry(CTexture* t, bool is_swap = false) : texture(t), swap(is_swap) {}
};

#ifdef USE_DX11
struct texture_load_info;

// CTexture::res_pending_state, the slot of a load at another mip level
enum texture_pending_state : u8
{
	tps_none = 0,
	tps_queued,
	tps_loading,
	tps_ready // waits for the next frame start
};
#endif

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

	// flags.load_state. Each claim is one compare-exchange:
	//   Unloaded -> Queued        try_queue(), from texture_load_queue() only
	//   Unloaded/Queued -> Loading    Load() claiming the load; a failed claim returns
	//   Loading -> Loaded         Load() finishing, a release store after every resource is written
	//   Loaded -> Unloading       Unload() claiming the teardown
	//   Unloading -> Unloaded     Unload() finishing, a release store after every resource is released
	enum load_state_t : u8
	{
		lsUnloaded = 0,
		lsQueued,
		lsLoading,
		lsLoaded,
		lsUnloading
	};

public:
	void __stdcall apply_load(u32 stage);
	void __stdcall apply_theora(u32 stage);
	void __stdcall apply_avi(u32 stage);
	void __stdcall apply_seq(u32 stage);
    void __stdcall apply_gif(u32 stage);
	void __stdcall apply_normal(u32 stage);

	void Preload();
	// False if the claim failed: another Load() owns or finished it
	bool Load();
	void PostLoad();
	void Unload(void);
	//	void								Apply			(u32 dwStage);

	void surface_set(ID3DBaseTexture* surf);
	ID3DBaseTexture* surface_get();
#ifdef USE_DX11
	// Loads this texture with `lod` top mips skipped into the pending slot. The live
	// surface and the load state are untouched. False if that failed.
	bool res_load_pending(u8 lod);
	// Render thread at frame start, under texture_swap_lock: makes the pending surface the
	// live one and releases the old one
	void res_swap_pending();
	// Under texture_swap_lock
	void res_release_pending();
#endif

	IC BOOL isUser() { return flags.bUser.load(std::memory_order_relaxed); }
	IC bool is_loaded() const { return flags.load_state.load(std::memory_order_acquire) == lsLoaded; }
	// Queued, Loading or Unloading: a load or unload will write the resources
	IC bool is_loading() const
	{
		const u8 state = flags.load_state.load(std::memory_order_acquire);
		return state == lsQueued || state == lsLoading || state == lsUnloading;
	}
	// Unloaded -> Queued. Only the caller that wins this may queue a Load()
	IC bool try_queue()
	{
		u8 expected = lsUnloaded;
		return flags.load_state.compare_exchange_strong(expected, lsQueued, std::memory_order_acq_rel);
	}
	// For CPU-side readers (never the render path): returns once the texture is Loaded.
	// Queued or Unloaded: claims the load and runs it on this thread. Loading or
	// Unloading: spins, since another thread is running it. Defined in ResourceManager.cpp.
	void wait_for_loading();
	IC u32 get_Width()
	{
#ifdef USE_DX11
		// Not loaded: the size from the last load, without loading it again
		if (res_size_valid.load(std::memory_order_acquire) && !is_loaded())
			return res_width.load(std::memory_order_relaxed);
#endif
		desc_enshure();
		return desc.Width;
	}

	IC u32 get_Height()
	{
#ifdef USE_DX11
		if (res_size_valid.load(std::memory_order_acquire) && !is_loaded())
			return res_height.load(std::memory_order_relaxed);
#endif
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
	ID3DShaderResourceView*				get_SRView() {return m_pSRView;}
	void								view_set(ID3DBaseTexture* surf, ID3DShaderResourceView* view);
#endif	//	USE_DX10

private:
	// Render path: if the texture isn't Loaded, queues it (if nothing is in flight) and
	// binds nothing at dwStage for this draw. Never waits. Returns true if it did that.
	bool apply_unloaded(u32 dwStage);
	IC BOOL desc_valid() { wait_for_loading(); return pSurface==desc_cache; }
	IC void desc_enshure() { wait_for_loading(); if (!desc_valid()) desc_update(); }
	void desc_update();
#if defined(USE_DX10) || defined(USE_DX11)
	void								Apply			(u32 dwStage);
	void								bind_srv		(u32 dwStage, ID3DShaderResourceView* view);
	void								ProcessStaging();
	// These two never wait for a load, so they can run under texture_swap_lock
	void								set_surface		(ID3DBaseTexture* surf);
	void								read_desc		();
#ifdef USE_DX11
	void								store_size		();
#endif
	D3D_USAGE							GetUsage();
#endif	//	USE_DX10

	//	Class data
public: //	Public class members (must be encapsulated furthur)
	// Separate atomics, not a bitfield: loader tasks, the render thread, eviction and
	// surface_set() write them concurrently, and a read-modify-write of a shared word
	// could write back a stale neighbour (a resurrected Loading, a lost bLoadedAsStaging)
	struct
	{
		std::atomic<u8> load_state;
		// Written by Load() and by surface_set() on other threads
		std::atomic<bool> bUser;
		// Written by whichever worker's Load() wins the claim
		std::atomic<bool> seqCycles;
		std::atomic<u32> MemoryUsage;
#if defined(USE_DX10) || defined(USE_DX11)
		// Set once by the Load() that won the claim, cleared by staging_untrack()'s exchange
		std::atomic<bool>	bLoadedAsStaging;
#endif	//	USE_DX10
	} flags;

    u32 dwLastUsedFrame = 0; // frame index of last Apply() call — used for eviction
    // Set by owners that copy the surface instead of applying it, eviction skips these
    bool bNoEvict = false;
	// The resource manager holds one reference until the first owner asks for this texture.
	// Protected by CResourceManager::creationGuard.
	bool prefetched = false;
	texture_load_entry load_entry{this};
#ifdef USE_DX11
	// Residency (TextureResidency.h). Written by class assignment and lookups under
	// creationGuard, and set to legacy by a Load() that finds more than one surface.
	std::atomic<u8> res_class{0};
	std::atomic<u16> res_pins{0};
	// No residency policy unloads or demotes a pinned texture
	bool res_pinned() const { return bNoEvict || res_pins.load(std::memory_order_relaxed) > 0; }
	// Last frame this texture was used, kept while tagging is on
	std::atomic<u32> bound_frame{0};
	void stamp_bound()
	{
		if (tex_tagging_active())
			bound_frame.store(Device.dwFrame, std::memory_order_relaxed);
	}
	// The next Load() sets bound_frame when it finishes, so the texture ages from then
	std::atomic<bool> res_stamp_arrival{false};
	// Created by a particle effect and wanted by nothing else: loads at its first draw
	std::atomic<bool> res_lazy_particle{false};
	// What this texture adds to the video memory total: 0 until its staging copy is drawn
	std::atomic<u32> res_counted_bytes{0};
	// What the demotion in flight should free. Render thread.
	u32 res_pressure_saving = 0;
	// Size and mips of the last loaded surface, kept while unloaded
	std::atomic<u32> res_width{0};
	std::atomic<u32> res_height{0};
	std::atomic<u32> res_mips{0};
	std::atomic<u32> res_format{0};	// DXGI_FORMAT
	std::atomic<bool> res_size_valid{false};
	std::atomic<bool> loaded_once{false};
	// Level streaming (TextureStreaming.h). The scope it was created in.
	u8 res_create_context = 0;
	// Its entry in the stream table, -1 if no level visual draws with it. Render thread.
	u32 res_stream_index = u32(-1);
	// The mips to skip for the current demand, 0xFF without any
	std::atomic<u8> res_stream_wanted{0xFF};
	// Created during a level load and not queued until its first resolution is known
	std::atomic<bool> res_level_deferred{false};
	// It was put on the list of those. Under creationGuard.
	bool res_deferred_listed = false;
	// The mips the next Load() skips, 0xFF for the usual. Taken by that Load().
	std::atomic<u8> res_create_lod{0xFF};
	// Load() left out mips that no swap has added yet
	std::atomic<bool> res_created_low{false};
	// Written by Load() before it publishes Loaded
	u8 mips_full = 0; // in the file, 0 if it isn't a single .dds
	u8 max_lod = 0; // the most top mips a load of the file can skip
	// Top mips the live surface goes without, and what a plain Load() skips
	std::atomic<u8> res_loaded_lod{0};
	std::atomic<u8> res_normal_lod{0};
	// A single 2D .dds, the only kind that can change its mip level
	std::atomic<bool> res_plain_2d{false};
	// A promotion from this loaded lod gave the same lod, so it isn't asked for again until
	// the loaded lod changes. 0xFF: none.
	std::atomic<u8> res_promote_futile{0xFF};
	// Frame of the last promotion
	std::atomic<u32> res_promote_frame{0};
	// The pending slot. All of it is written under texture_swap_lock, except by the one
	// thread that fills it while it is tps_loading.
	texture_load_entry swap_entry{this, true};
	std::atomic<u8> res_pending_state{tps_none};
	u8 res_pending_target = 0;
	u8 res_pending_lod = 0;
	u32 res_pending_mem = 0;
	ID3DBaseTexture* res_pending_surface = nullptr;
	ID3DShaderResourceView* res_pending_srv = nullptr;
#endif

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

#endif
