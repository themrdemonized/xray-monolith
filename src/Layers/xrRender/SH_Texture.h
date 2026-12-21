#ifndef SH_TEXTURE_H
#define SH_TEXTURE_H
#pragma once

#include "../../xrCore/xr_resource.h"

class ENGINE_API CAviPlayerCustom;
class CTheoraSurface;
class CGIFAnimationPlayer;
#if defined(USE_VK)
struct VK_TexturePayload;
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

public:
	void __stdcall apply_load(u32 stage);
	void __stdcall apply_theora(u32 stage);
	void __stdcall apply_avi(u32 stage);
	void __stdcall apply_seq(u32 stage);
    void __stdcall apply_gif(u32 stage);
	void __stdcall apply_normal(u32 stage);

	void Preload();
	void Load();
	void PostLoad();
	void Unload(void);
	//	void								Apply			(u32 dwStage);

	void surface_set(ID3DBaseTexture* surf);
	ID3DBaseTexture* surface_get();
#if defined(USE_VK)
	// Borrowed bind accessor. Unlike surface_get_raw(), this may materialize
	// a staged normal texture; unlike surface_get(), it takes no reference.
	// refresh_desc = false is for callers off the render thread: the image is
	// published without touching desc/desc_cache, which the render thread
	// refreshes itself on its next get_Width()/get_Height().
	ID3DBaseTexture* surface_get_for_bind(bool refresh_desc = true);
#endif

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
	ID3DShaderResourceView*				get_SRView() {return m_pSRView;}
	void								view_set(ID3DBaseTexture* surf, ID3DShaderResourceView* view);
#elif defined(USE_VK)
	// Raw handle, no reference and no load wait. Diagnostics/residency use this
	// accessor deliberately; it never materializes a staged payload.
	ID3DBaseTexture* surface_get_raw() const { return pSurface; }

	//	Residency helpers: read private members no free function outside
	//	this class can reach.
	bool is_seq() const { return !seqDATA.empty(); }
	bool is_gif() const { return nullptr != gifPlayer; }

	// Residency publish helper: explicitly forces the next
	// get_Width()/get_Height() (desc_enshure -> desc_valid) to recompute
	// against whatever surface_set() just published, rather than rely on
	// desc_update()'s own eager refresh (surface_set calls it already) as
	// the only invalidation - an explicit clear here, not merely a side
	// effect of another call.
	void invalidate_desc_cache() { desc_cache = nullptr; }

	//	Mip-residency state (`vk_residency` console command and the automatic
	//	controller). Lives on the CTexture object itself rather than a
	//	keyed sidecar so vk_residency_generation survives an Unload()/reload
	//	cycle on the SAME object - a sidecar entry erased and recreated on
	//	reload could let a stale worker completion's captured generation
	//	collide with a fresh entry's restarted counter (ABA). Every field in
	//	SVkResidency, including vk_residency_generation below, is read and
	//	written EXCLUSIVELY under the residency module's own critical section -
	//	never from a draw, and never as a bare unguarded load/increment. A
	//	plain u32 is correct specifically because that lock is what gives it
	//	its atomicity here; every write pairs the generation bump with the
	//	state change it invalidates/authorizes as ONE critical section, so a
	//	reader (the render-thread tick) that takes the same lock before
	//	comparing generation can never observe a half-applied cancellation.
	struct SVkResidency
	{
		u32 original_mips = 0;   // 0 == not yet computed (lazy DDS header peek)
		// Content/operator floor only - texture_lod + reduce_lod_texture_list
		// (or an operator's own vk_residency request), NEVER HeapPressureSkip.
		// A normal load records this separately from resident_skip below
		// specifically so a texture whose load-time skip was inflated by
		// heap pressure starts life already eligible for the automatic
		// controller's recovery pass - the controller (wanted_skip below)
		// never promotes past this floor.
		u32 requested_skip = 0;
		// Automatic controller's current target: the manual command sets
		// this to its own explicit skip; the controller (auto tick)
		// recomputes it from on-screen demand, clamped to
		// [requested_skip, original_mips-1]. Idle/auto-off default mirrors
		// requested_skip.
		u32 wanted_skip = 0;
		u32 resident_skip = 0;   // skip actually published on pSurface - content+pressure at load time, or the last published candidate's to_skip
		u32 pending_skip = 0;    // skip an in-flight Building candidate targets
		// Automatic controller dwell timer: Device.dwFrame of this
		// texture's last AUTO-initiated transition (promote or demote), 0 =
		// never. A manual vk_residency command does not touch this - dwell
		// only throttles the controller's own repeated action on one
		// texture, never an operator's explicit request. Resets to 0
		// whenever the rest of this struct resets (Unload, stop_and_wait
		// drain) - dwell has no meaning carried across an unrelated reload.
		u32 auto_last_transition_frame = 0;
		// Unloading: held for CTexture::Unload's ENTIRE body (bracketed by
		// r5_vk_residency_unload_begin/_end), not just at one
		// instant - a request's admission decision checks
		// this under the same lock right before it would bump the generation,
		// so a request whose EARLIER, unguarded flags.bLoaded/pSurface read
		// happened to land before Unload reached those fields still gets
		// refused: the generation bump alone only invalidates builds admitted
		// BEFORE an Unload starts, not ones that slip in admission DURING it.
		enum EState : u8 { Idle, Building, Failed, Unloading } state = Idle;
	} vk_residency;
	u32 vk_residency_generation = 0;

	// Automatic controller prerequisite (r5_vk_demand writes;
	// r5_vk_residency_auto_scan reads and
	// rolls): render-thread-owned draw-demand signal, PLAIN fields - not
	// SVkResidency above, and no lock. SVkResidency's lock exists because
	// the residency worker thread genuinely writes it off the render
	// thread (a Building candidate's completion callback); these three
	// fields have no such writer - r5_vk_demand_touch_pass, called only
	// from the R5 draw paths, is the per-frame writer, and the
	// automatic controller's own throttled scan (called from
	// r5_vk_residency_tick in CRenderDeviceRenderR5::Begin(), BEFORE this
	// frame's draws) is both the reader AND the one that rolls these back to zero
	// once consumed, so the next controller window starts clean instead of
	// a stale running max/flag set answering forever. Same thread as the
	// writer, strictly ordered (roll happens before this frame's draws can
	// write again), so no lock is correct here, unlike the residency
	// struct above.
	//
	// vk_demand_flags' bit meanings (EVkDemandFlags) live in
	// xrRenderVK/vkResidency.h, not here: this shared xrRender header stays
	// free of renderer-layer includes, so the field itself is an opaque u32.
	// The R5 writer (r5_vk_demand.h) and the residency controller both use
	// that one enum.
	u32 vk_demand_frame = 0;              // Device.dwFrame of the last admitted draw that sampled this texture
	float vk_projected_pixels_max = 0.f;  // largest projected size (see r5_vk_demand.cpp's formula comment) among this frame's admitted draws - stale once vk_demand_frame != Device.dwFrame
	u32 vk_demand_flags = 0;              // EVkDemandFlags bits OR'd across this frame's touches

	// Automatic controller emergency cold-eviction
	// guard: Device.dwFrame + 1 (NOT the bare frame number - Device.dwFrame
	// can legitimately BE 0 early in a run, which a bare stamp could not
	// tell apart from "never") stamped by r5_vk_residency_auto_scan's own
	// cold-eviction step, immediately after it calls this texture's
	// Unload() to manufacture headroom under free=0 pressure - 0 = never
	// emergency-evicted (or the stamp was already consumed, see below).
	// Read and written EXCLUSIVELY under the residency module's own
	// s_vk_residency_guard, same requirement as SVkResidency above and for
	// the same reason: the stamp (r5_vk_residency_auto_scan, render
	// thread) and its clear (r5_vk_residency_note_normal_load, a
	// textures_load_tasks WORKER thread) are genuinely cross-thread, and
	// apply_load's own read (render thread) is
	// concurrent with that worker-thread clear - a bare unguarded touch
	// anywhere would be a real race, not a theoretical one. apply_load
	// never reads this field directly; it calls
	// r5_vk_residency_emergency_evicted_this_frame(this),
	// which takes the lock, to refuse admitting a reload task for the
	// SAME frame the eviction ran in (no same-tick reload/request):
	// a real bind landing later in that
	// identical frame still resolves through the fallback view for the
	// one frame, and rebinds normally starting next frame, once
	// Device.dwFrame has moved on and the comparison no longer matches -
	// no permanent skip, no separate cooldown timer. Not reset by
	// Unload() (r5_vk_residency_unload_begin only resets vk_residency
	// above) - r5_vk_residency_note_normal_load clears it back to 0 the
	// one time a normal reload actually consumes it, at the same point it
	// stamps vk_residency.auto_last_transition_frame so the controller's
	// own dwell timer covers the freshly-reloaded texture too.
	u32 vk_emergency_evicted_frame = 0;

	//	Resolved-view cache for the descriptor walk (vkDraw.cpp PrepareDrawVK):
	//	the (VkImageView, VkImageViewType) that TexturesVK.ViewFor answered for
	//	one surface, so a draw whose texture still sits on the same surface
	//	skips the registry lock + record probe. Opaque integers on purpose -
	//	this shared header does not include <vulkan/vulkan.h>; the handle
	//	round-trips through uintptr_t, the type through u32. A fallback
	//	stand-in is NEVER stored here.
	//
	//	Cross-thread contract: the render thread reads and fills the entry
	//	while loader workers invalidate it (Load/Unload) and the render thread
	//	itself invalidates it (surface_set, apply_seq/apply_gif repoints). It is
	//	a seqlock: m_vk_view_seq is even when the entry is stable and odd while
	//	a writer owns it, and moves by 2 across every write. Readers copy the
	//	three fields between two reads of the sequence and discard the copy if
	//	it moved; the fields are relaxed atomics only so that copy is not a
	//	data race. Valid ONLY while the cached surface equals the current
	//	pSurface, which holds because EVERY write to pSurface (vkSH_Texture.cpp)
	//	calls invalidate_vk_view_cache() first.
	//
	//	Fill protocol (render thread, PrepareDrawVK):
	//	  const u32 tok = t->vk_view_token();          // before resolving
	//	  ... view = TexturesVK.ViewFor(surface, ...)  // may take the registry lock
	//	  t->vk_view_publish(surface, type, view, tok);// no-op if anything moved
	//	publish succeeds only when no write (invalidate or another fill)
	//	happened since the token, the texture is not mid-load and pSurface is
	//	still `surface`, all decided while the seqlock is held - so a fill for a
	//	surface that Load/Unload/seq repointed meanwhile is dropped, never left
	//	behind.
	//	Read protocol: vk_view_try_get(surface, view, type) - false on any miss,
	//	torn read, mid-load texture or surface mismatch; the caller then
	//	resolves through the registry.
	bool vk_is_loading() const { return flags.bLoading.load(std::memory_order_acquire); }
	// Blocks while a load is running or queued for this texture; returns at
	// once for one that is idle, loaded or not (vkSH_Texture.cpp).
	void vk_wait_for_load_to_settle();
	u32 vk_view_token() const { return m_vk_view_seq.load(std::memory_order_acquire); }
	bool vk_view_try_get(ID3DBaseTexture* surface, u64& view, u32& type) const
	{
		if (!surface || vk_is_loading())
			return false;
		const u32 s0 = m_vk_view_seq.load(std::memory_order_acquire);
		if (s0 & 1)
			return false;
		ID3DBaseTexture* const surf = m_vk_view_surface.load(std::memory_order_relaxed);
		const u64 v = m_vk_view.load(std::memory_order_relaxed);
		const u32 t = m_vk_view_type.load(std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (m_vk_view_seq.load(std::memory_order_relaxed) != s0 || surf != surface || 0 == v)
			return false;
		view = v;
		type = t;
		return true;
	}
	// Diagnostic snapshot (stale-audit dump): whatever the entry holds, if it
	// could be read consistently. No surface/loading condition.
	bool vk_view_peek(ID3DBaseTexture*& surface, u64& view, u32& type) const
	{
		const u32 s0 = m_vk_view_seq.load(std::memory_order_acquire);
		if (s0 & 1)
			return false;
		ID3DBaseTexture* const surf = m_vk_view_surface.load(std::memory_order_relaxed);
		const u64 v = m_vk_view.load(std::memory_order_relaxed);
		const u32 t = m_vk_view_type.load(std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_acquire);
		if (m_vk_view_seq.load(std::memory_order_relaxed) != s0)
			return false;
		surface = surf;
		view = v;
		type = t;
		return true;
	}
	// On success writes the token the entry now carries (token + 2) to
	// *out_published_token, if given. Only the caller whose CAS won knows its
	// own store, so it must not re-read the seq word to learn it.
	bool vk_view_publish(ID3DBaseTexture* surface, u32 type, u64 view, u32 token, u32* out_published_token = nullptr)
	{
		u32 expect = token;
		if ((token & 1) || !m_vk_view_seq.compare_exchange_strong(expect, token + 1, std::memory_order_acq_rel))
			return false;
		std::atomic_thread_fence(std::memory_order_release);
		const bool ok = surface && 0 != view && !vk_is_loading() && pSurface.load(std::memory_order_acquire) == surface;
		if (ok)
		{
			m_vk_view_surface.store(surface, std::memory_order_relaxed);
			m_vk_view.store(view, std::memory_order_relaxed);
			m_vk_view_type.store(type, std::memory_order_relaxed);
		}
		m_vk_view_seq.store(token + 2, std::memory_order_release);
		if (ok && out_published_token)
			*out_published_token = token + 2;
		return ok;
	}
	void invalidate_vk_view_cache()
	{
		u32 s = m_vk_view_seq.load(std::memory_order_relaxed);
		for (;;)
		{
			if (s & 1)
			{
				//	another writer owns the entry for a few stores
				SwitchToThread();
				s = m_vk_view_seq.load(std::memory_order_relaxed);
				continue;
			}
			if (m_vk_view_seq.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel))
				break;
		}
		std::atomic_thread_fence(std::memory_order_release);
		m_vk_view.store(0, std::memory_order_relaxed);
		m_vk_view_surface.store(nullptr, std::memory_order_relaxed);
		m_vk_view_type.store(0, std::memory_order_relaxed);
		m_vk_view_seq.store(s + 2, std::memory_order_release);
	}

private:
	std::atomic<u32>               m_vk_view_seq{0};
	std::atomic<ID3DBaseTexture*>  m_vk_view_surface{nullptr};
	std::atomic<u64>               m_vk_view{0};
	std::atomic<u32>               m_vk_view_type{0};
public:
#endif	//	USE_DX10

private:
	IC void wait_for_loading() const { while (flags.bLoading){SwitchToThread();} }
#if defined(USE_VK)
public:
	// Takes a reference only if the count is still non-zero. A plain
	// "load != 0, then fetch_add" lets 1 -> 0 -> 1 resurrect an object whose
	// last owner already released it (and is deleting it).
	bool vk_try_add_ref()
	{
		u32 n = dwReference.load(std::memory_order_relaxed);
		while (0 != n)
		{
			if (dwReference.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel, std::memory_order_relaxed))
				return true;
		}
		return false;
	}
private:
#endif
	IC BOOL desc_valid() { wait_for_loading(); return pSurface==desc_cache; }
	IC void desc_enshure() { wait_for_loading(); if (!desc_valid()) desc_update(); }
	void desc_update();
#if defined(USE_VK)
	// surface_get_for_bind with an optionally pre-claimed payload (see
	// vkSH_Texture.cpp); releases m_ram_materializing on every exit path.
	ID3DBaseTexture* surface_get_for_bind_impl(VK_TexturePayload* preclaimed, bool refresh_desc);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
	void								Apply			(u32 dwStage);
	void								ProcessStaging();
	D3D_USAGE							GetUsage();
#endif	//	USE_DX10

	//	Class data
public: //	Public class members (must be encapsulated furthur)
	struct
	{
#if defined(USE_VK)
		//	Loader workers write these while the render thread polls them (and
		//	the apply_*/draw paths spin on bLoading). Kept as atomics outside the
		//	bit-field word: neighbouring bit-field stores are read-modify-write
		//	of the whole word and would clobber a concurrent flag update, and a
		//	plain load in a polling loop may be hoisted. Same member names as
		//	the DX bit-fields, so shared readers are unchanged.
		std::atomic<bool> bLoaded{false};
		std::atomic<bool> bLoading{false};
#else
		u32 bLoaded : 1;
		u32 bLoading : 1;
#endif
		u32 bUser : 1;
		u32 seqCycles : 1;
#if defined(USE_VK)
		//	Written by whichever thread loads or materialises the surface and read
		//	by the budget and eviction code on either. Outside the bit-field word
		//	for the same reason as bLoaded: a neighbouring bit-field store is a
		//	read-modify-write of the whole word. Full 32 bits, so a texture past
		//	128 MB reports its real size instead of a 27-bit truncation.
		std::atomic<u32> MemoryUsage{0};
#else
		u32 MemoryUsage : 27;
#endif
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

#if defined(USE_VK)
	VK_TexturePayload* m_ram_payload = nullptr;
	volatile LONG m_ram_materializing = 0;
	//	What the RAM-first bookkeeping holds for this texture: 0 = nothing (no
	//	parked payload and no eviction marker), 1 = payload parked in
	//	m_ram_payload, 2 = payload evicted and the texture queued for a reload.
	//	Written only under the payload guard in vkSH_Texture.cpp, together with
	//	m_ram_payload and the eviction set; read without it so a bind of a
	//	surface-less texture with nothing parked skips the global lock.
	std::atomic<u8> m_ram_state{0};
	//	Created for a HUD model: its image is made when it loads, not at first
	//	bind. Set by CResourceManager::_CreateTexture while the creating thread
	//	has hud_loading set; CTexture::Load then skips the RAM-first park.
	std::atomic<bool> m_vk_eager{false};
#endif

private:
#if defined(USE_VK)
	//	Written by loader workers and the render thread, read by the draw path
	//	without a lock: an atomic so a reader sees either the old or the new
	//	handle, never a stale register copy.
	std::atomic<ID3DBaseTexture*> pSurface;
#else
	ID3DBaseTexture* pSurface;
#endif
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
