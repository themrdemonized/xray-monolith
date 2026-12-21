// vkSH_Texture.cpp : CTexture under USE_VK. Counterpart of dx10SH_Texture.cpp.
//
// Much smaller than the D3D version for one structural reason: on D3D11 a texture binds the moment it is
// applied (SRVSManager.SetPSResource inside Apply), so every apply_* variant does real work. On R5
// CBackend::set_Textures records the CTexture* into its stage arrays and the descriptor is pushed at draw
// time from those arrays, so by the time an apply_* delegate runs, the recording it would do has already
// happened. The delegates stay because PostLoad's dispatch (theora/avi/seq/gif) is how video textures
// advance frames.

#include "stdafx.h"
#include <mutex>
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "vkTexture.h"
#include "vkSH_Texture.h"
#pragma comment(lib, "Synchronization.lib") // WaitOnAddress / WakeByAddressAll
#include "vkResidency.h" // r5_vk_residency_unload_begin/_end, r5_vk_residency_task_pending, r5_vk_residency_emergency_evicted_this_frame
#include "vkLog.h"
#include "vkDraw.h"
#include "../../xrEngine/xrTheora_Surface.h"
#include "../../xrEngine/tntQAVI.h"  // CAviPlayerCustom, the .avi decoder
#include "../xrRender/gifPlayer.h"
#include "../../xrEngine/defines.h" // psTextureLOD

// Every wait for a texture's load goes through r5_texture_wait_loading (vkResourceManager_Resources.cpp):
// a load no worker has started yet runs on the waiting thread rather than behind the pool's queue.

// Failed-DDS-load retry backoff (the plain-DDS tail of CTexture::Load). Keyed by CTexture* in a dedicated
// small map and lock rather than new CTexture fields, because SH_Texture.h is shared with every other
// renderer. Consulted from apply_load (render thread) and written from Load() (a textures_load_tasks
// worker); CTexture::Load's bLoading guard allows at most one Load() per texture at a time, so writes are
// never concurrent with each other, only with a reader.
namespace
{
	struct R5_TextureRetry
	{
		u32 next_retry_frame = 0;
		u8 attempt = 0;
	};

	// Stepped backoff in frames (~60 Hz: 0.5s, 1s, 2s, 5s, 10s), the last step repeating for every further
	// failure. Bounded, so a texture whose file is missing or corrupt settles onto a fixed low-rate retry
	// cadence instead of retrying on every bind (a draw storm) or backing off without limit.
	const u32 s_texture_retry_frames[] = { 30, 60, 120, 300, 600 };
	enum { s_texture_retry_steps = sizeof(s_texture_retry_frames) / sizeof(s_texture_retry_frames[0]) };

	xrCriticalSection s_texture_retry_guard;
	xr_unordered_map<CTexture*, R5_TextureRetry> s_texture_retry;

	// No record at all (never failed, or cleared by a success) or past the backoff deadline: true means
	// apply_load may admit another load task this bind.
	bool r5_texture_retry_due(CTexture* t)
	{
		xrCriticalSectionGuard guard(s_texture_retry_guard);
		auto it = s_texture_retry.find(t);
		return it == s_texture_retry.end() || Device.dwFrame >= it->second.next_retry_frame;
	}

	void r5_texture_retry_note_failure(CTexture* t)
	{
		xrCriticalSectionGuard guard(s_texture_retry_guard);
		R5_TextureRetry& r = s_texture_retry[t];
		const u32 step = (r.attempt < s_texture_retry_steps) ? r.attempt : (s_texture_retry_steps - 1);
		r.next_retry_frame = Device.dwFrame + s_texture_retry_frames[step];
		if (r.attempt < 0xFF)
			++r.attempt;
	}

	// Success (Load's DDS path) and Unload both call this: a texture that just loaded has nothing left to
	// back off from, and Unload clears retry state.
	void r5_texture_retry_clear(CTexture* t)
	{
		xrCriticalSectionGuard guard(s_texture_retry_guard);
		s_texture_retry.erase(t);
	}
}
// The RAM-first path parks every loaded texture's decoded DDS in CTexture::m_ram_payload until its first
// bind. The byte cap is a quarter of physical RAM, never below r__vk_ram_payload_mb (xrRender_console.cpp,
// default 1536; 0 = no byte cap): a fixed 1.5 GB cap would evict most of a GAMMA level's ~8 GB parked
// during load before first bind, each eviction costing a disk re-read on the render thread. A
// GlobalMemoryStatusEx headroom guard bounds it further when physical RAM is short, so the cap is an
// upper bound, not a reservation. Over either limit the OLDEST published payloads are evicted (publish
// order, FIFO): their bytes are freed and the texture is remembered in s_ram_evicted, so its next bind
// (CTexture::surface_get_for_bind) queues an ordinary reload through textures_load_tasks (a transparent
// disk re-read); surface_get() reloads synchronously because its callers need the image now. A payload is
// evictable only while it is IN s_ram_order, i.e. while it sits unclaimed in m_ram_payload: every path
// that takes it (bind-time materialisation, surface_set, Unload) removes it from the order under the same
// guard first, so a texture being uploaded or bound is never touched.
extern int r__vk_ram_payload_mb; // xrRender_console.cpp

namespace
{
	xrCriticalSection s_ram_payload_guard;
	u32 s_ram_payload_count = 0;
	u64 s_ram_payload_bytes = 0;

	// Publish sequence -> owner, oldest first. Every access under s_ram_payload_guard.
	xr_map<u64, CTexture*> s_ram_order;
	u64 s_ram_order_next = 0;
	// Textures whose payload was evicted and have not been reloaded/unloaded yet.
	xr_set<CTexture*> s_ram_evicted;
	// Throttled GlobalMemoryStatusEx sample: a byte limit imposed while physical RAM was below the
	// headroom floor, held until the next sample.
	u64 s_ram_pressure_tick = 0;
	u64 s_ram_pressure_limit = u64(-1);
	// Floor of the OS-pressure limit. The limit is re-derived from the CURRENT parked bytes every sample,
	// so under sustained pressure an unfloored halving every 250 ms decays to 0 B and concurrent loader
	// workers then evict each other's freshly decoded payloads before their first bind.
	constexpr u64 s_ram_pressure_floor_bytes = u64(64) << 20;
	u32 s_ram_evicted_total = 0;
	u64 s_ram_evicted_bytes_total = 0;

	// Creation-time snapshot of the renderer's "keep textures in RAM" option; unlike the live console mask
	// it stays stable for the texture lifecycle. Set by vk_texture_set_ram_first before any texture is
	// created, and again when the renderer re-derives its options.
	std::atomic<bool> s_texture_ram_first{ true };

	// m_ram_materializing is 1 while one thread owns a texture's materialisation or teardown. The owner can
	// be in image creation and upload for milliseconds, so a contender sleeps on the address instead of
	// spinning. Every release wakes, so a waiter always sees the 0.
	void ram_materializing_claim(volatile LONG& flag)
	{
		while (_InterlockedCompareExchange(&flag, 1, 0) != 0)
		{
			LONG held = 1;
			WaitOnAddress(&flag, &held, sizeof(LONG), INFINITE);
		}
	}

	void ram_materializing_wait_clear(volatile LONG& flag)
	{
		for (;;)
		{
			LONG held = _InterlockedCompareExchange(&flag, 0, 0);
			if (!held)
				return;
			WaitOnAddress(&flag, &held, sizeof(LONG), INFINITE);
		}
	}

	void ram_materializing_release(volatile LONG& flag)
	{
		_InterlockedExchange(&flag, 0);
		WakeByAddressAll(const_cast<LONG*>(&flag));
	}
}

void vk_texture_set_ram_first(bool enabled)
{
	s_texture_ram_first.store(enabled, std::memory_order_relaxed);
}

static void r5_ram_payload_remove_locked(const VK_TexturePayload& payload)
{
	VERIFY(s_ram_payload_count && s_ram_payload_bytes >= payload.bytes.size());
	--s_ram_payload_count;
	s_ram_payload_bytes -= payload.bytes.size();
	s_ram_order.erase(payload.ram_order);
}

static bool r5_ram_status(MEMORYSTATUSEX& ms)
{
	ms = {};
	ms.dwLength = sizeof(ms);
	return GlobalMemoryStatusEx(&ms) != FALSE;
}

// The byte cap for a given quarter of RAM: never below r__vk_ram_payload_mb;
// u64(-1) (no cap) when the cvar is 0.
static u64 r5_ram_payload_cap_for(u64 quarter_of_ram)
{
	if (r__vk_ram_payload_mb <= 0)
		return u64(-1);
	return (std::max)(u64(r__vk_ram_payload_mb) << 20, quarter_of_ram);
}

static const char* r5_ram_cap_text(u64 cap_bytes, char (&out)[32])
{
	if (u64(-1) == cap_bytes)
		xr_strcpy(out, "uncapped");
	else
		xr_sprintf(out, "%llu MB", (unsigned long long)(cap_bytes >> 20));
	return out;
}

// A quarter of physical RAM. Physical RAM does not change while the process runs. The first call samples
// it and logs the policy, so it must happen outside s_ram_payload_guard: r5_ram_payload_prime is that
// call, made before every path that takes the guard to park a payload.
static u64 r5_ram_quarter_of_ram()
{
	static const u64 quarter = [] {
		MEMORYSTATUSEX ms;
		const u64 q = r5_ram_status(ms) ? ms.ullTotalPhys / 4 : 0;
		char cap_text[32];
		Msg("* VK ram payload: physical RAM %llu MB, payload cap %s", (unsigned long long)(ms.ullTotalPhys >> 20),
			r5_ram_cap_text(r5_ram_payload_cap_for(q), cap_text));
		return q;
	}();
	return quarter;
}

static void r5_ram_payload_prime()
{
	(void)r5_ram_quarter_of_ram();
}

static u64 r5_ram_payload_cap_bytes()
{
	return r5_ram_payload_cap_for(r__vk_ram_payload_mb <= 0 ? 0 : r5_ram_quarter_of_ram());
}

// Evicts oldest-first until `incoming` more bytes fit under the cap and the pressure limit, appending the
// freed payloads to `victims` so the (large) heap frees happen after the guard is released. Guard held.
static void r5_ram_payload_make_room_locked(u64 incoming, xr_vector<VK_TexturePayload*>& victims)
{
	u64 limit = r5_ram_payload_cap_bytes();

	const u64 tick = GetTickCount64();
	if (tick - s_ram_pressure_tick >= 250)
	{
		s_ram_pressure_tick = tick;
		s_ram_pressure_limit = u64(-1);
		MEMORYSTATUSEX ms;
		if (r5_ram_status(ms))
		{
			//	Less than max(1 GiB, 1/16 of physical RAM) free: halve what is parked rather than push the
			//	machine into paging.
			const u64 floor_bytes = ms.ullTotalPhys / 16 > (u64(1) << 30) ? ms.ullTotalPhys / 16 : (u64(1) << 30);
			if (ms.ullAvailPhys < floor_bytes)
				s_ram_pressure_limit = (std::max)(s_ram_payload_bytes / 2, s_ram_pressure_floor_bytes);
		}
	}
	if (s_ram_pressure_limit < limit)
		limit = s_ram_pressure_limit;

	auto it = s_ram_order.begin();
	while (s_ram_payload_bytes + incoming > limit && it != s_ram_order.end())
	{
		const auto current = it++;
		CTexture* t = current->second;
		VK_TexturePayload* p = t->m_ram_payload;
		if (!p)
		{
			s_ram_order.erase(current); // stale entry; cannot normally exist
			continue;
		}
		t->m_ram_payload = nullptr;
		r5_ram_payload_remove_locked(*p); // erases `current`; `it` is already past it
		s_ram_evicted.insert(t);
		// Parked goes straight to evicted, never through "nothing": a lock-free bind that reads "nothing"
		// must not be able to miss a texture that still has a payload or a reload pending.
		t->m_ram_state.store(2, std::memory_order_release);
		victims.push_back(p);
		++s_ram_evicted_total;
		s_ram_evicted_bytes_total += p->bytes.size();
	}
}

// Publishes `payload` as `owner`'s parked payload accounting (the caller stores it in
// owner->m_ram_payload under the same guard hold; the state is published here for that reason). Keeps the
// payload's original publish order when it is put back after a failed materialisation. Guard held.
static void r5_ram_payload_add_locked(CTexture* owner, VK_TexturePayload& payload, xr_vector<VK_TexturePayload*>& victims)
{
	r5_ram_payload_make_room_locked(payload.bytes.size(), victims);
	if (0 == payload.ram_order)
		payload.ram_order = ++s_ram_order_next;
	s_ram_order.emplace(payload.ram_order, owner);
	s_ram_evicted.erase(owner);
	owner->m_ram_state.store(1, std::memory_order_release);
	++s_ram_payload_count;
	s_ram_payload_bytes += payload.bytes.size();
}

// Frees evicted payloads (guard NOT held) and reports the eviction.
static void r5_ram_payload_release_victims(xr_vector<VK_TexturePayload*>& victims)
{
	if (victims.empty())
		return;
	u64 bytes = 0;
	for (VK_TexturePayload* p : victims)
	{
		bytes += p->bytes.size();
		xr_delete(p);
	}
	static volatile LONG s_events = 0;
	const LONG n = _InterlockedIncrement(&s_events);
#if XR_PROFILER_ENABLED
	if (xrProfiler::IsConnected())
	{
		char msg[128];
		xr_sprintf(msg, "VK ram payload evicted: %u payloads, %llu MB", u32(victims.size()), (unsigned long long)(bytes >> 20));
		PROF_MSG_C(msg, 0xFFA040);
	}
#endif
	if (n <= 8 || 0 == (n & 63))
	{
		char cap_text[32];
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK ram payload: evicted %u payloads (%llu MB) to stay under the %s cap / RAM headroom (event %ld)",
			u32(victims.size()), (unsigned long long)(bytes >> 20),
			r5_ram_cap_text(r5_ram_payload_cap_bytes(), cap_text), n);
	}
	victims.clear();
}

static VK_TexturePayload* r5_ram_reload_evicted_sync(CTexture* t);
static VK_TexturePayload* r5_prepare_dds(LPCSTR name);

void r5_ram_payload_snapshot(u32& out_count, u64& out_bytes)
{
	xrCriticalSectionGuard guard(s_ram_payload_guard);
	out_count = s_ram_payload_count;
	out_bytes = s_ram_payload_bytes;
}

static void r5_skip_census_note(u32 content_skip, u32 pressure_skip, u32 effective_total_skip);

void fix_texture_name(LPSTR fn)
{
	LPSTR _ext = strext(fn);
	if (_ext &&
		(0 == stricmp(_ext, ".tga") ||
			0 == stricmp(_ext, ".dds") ||
			0 == stricmp(_ext, ".bmp") ||
			0 == stricmp(_ext, ".ogm") ||
			0 == stricmp(_ext, ".gif")))
		*_ext = 0;
}

void resptrcode_texture::create(LPCSTR _name)
{
	_set(DEV->_CreateTexture(_name));
	if (!_get())
		return;
	r5_texture_prefetch_adopt(_get());

	// _set must acquire the caller's reference before an asynchronous load can finish and release its
	// task-owned reference. During deferred level loading, ResourcesDeferredUpload owns the later bulk
	// Load() pass.
	if (!DEV->bDeferredLoad)
		(void)r5_texture_task_admit_load(_get()); // a drop is retried by the next bind via apply_load
}

CTexture::CTexture()
{
	pSurface = nullptr;
	invalidate_vk_view_cache();
	pAVI = nullptr;
	pTheora = nullptr;
	gifPlayer = nullptr;
	desc_cache = nullptr;
	seqMSPF = 0;
	flags.MemoryUsage = 0;
	flags.bLoaded = false;
	flags.bLoading = false;
	flags.bUser = false;
	flags.seqCycles = FALSE;
	m_material = 1.0f;
	bind = xr_make_delegate(this, &CTexture::apply_load);
}

CTexture::~CTexture()
{
	Unload();

	// DEV is dxRenderDeviceRender::Instance().Resources: null only outside a live device (before the
	// manager exists or after it is torn down), where there is nothing to unregister the texture from.
	if (DEV)
		DEV->_DeleteTexture(this);
}

void CTexture::surface_set(ID3DBaseTexture* surf)
{
	//	No inline load here: the residency publisher calls this inside its own bookkeeping, and Load()
	//	reports back into that same residency state.
	r5_texture_wait_loading(this, /*allow_inline_load=*/false);
	ram_materializing_wait_clear(m_ram_materializing);

	if (cName.size() && strstr(cName.c_str(), "$user$"))
		flags.bUser = true;

	VK_TexturePayload* payload = nullptr;
	{
		xrCriticalSectionGuard guard(s_ram_payload_guard);
		payload = m_ram_payload;
		m_ram_payload = nullptr;
		if (payload)
			r5_ram_payload_remove_locked(*payload);
		s_ram_evicted.erase(this);
		m_ram_state.store(0, std::memory_order_release);

		// Same COM discipline as D3D: AddRef incoming before Release outgoing, so re-setting the same
		// surface cannot free it in between.
		TexturesVK.AddRef(surf);
		invalidate_vk_view_cache();
		TexturesVK.Release(pSurface);
		pSurface = surf;
	}
	xr_delete(payload);

	if (pSurface)
		desc_update();
}

ID3DBaseTexture* CTexture::surface_get_for_bind(bool refresh_desc)
{
	return surface_get_for_bind_impl(nullptr, refresh_desc);
}

// `payload` is non-null only when surface_get's synchronous reload already claimed it (m_ram_materializing
// held, marker cleared, never in s_ram_order). m_ram_materializing is released on EVERY exit path that
// holds it: surface already present (payload freed here), materialisation failure (re-parked), success.
//
// `refresh_desc` false publishes the image and leaves desc/desc_cache alone, for callers that are not the
// render thread: those fields are only written by the thread that reads them (desc_enshure ->
// desc_update), and a parked or evicted texture has desc_cache == nullptr (CTexture::Load clears it when
// it parks; nothing sets it while pSurface is null), so the new image makes pSurface != desc_cache and the
// render thread's next get_Width/get_Height refreshes the description itself.
ID3DBaseTexture* CTexture::surface_get_for_bind_impl(VK_TexturePayload* payload, bool refresh_desc)
{
	bool reload_evicted = false;
	if (pSurface)
	{
		if (payload)
		{
			xr_delete(payload);
			ram_materializing_release(m_ram_materializing);
		}
		return pSurface;
	}
	if (!payload)
	{
		// No parked payload and no eviction marker: there is nothing to materialise or reload, so skip the
		// global guard. Every writer of the state holds the guard and moves parked to evicted without
		// passing through "nothing", so this never hides a texture that has work pending. The surface is
		// re-read because a materialisation on another thread may have published it since the check above.
		if (0 == m_ram_state.load(std::memory_order_acquire))
			return pSurface;
		xrCriticalSectionGuard guard(s_ram_payload_guard);
		if (pSurface)
			return pSurface;
		payload = m_ram_payload;
		if (!payload)
		{
			//	No parked payload: either nothing was ever loaded, or the byte cap evicted it. Only the
			//	latter is acted on, once (the marker is consumed here), honouring the failed-load backoff.
			//	The marker lookup comes first: this branch runs per draw for every surface-less texture, and
			//	the retry check takes its own lock.
			if (s_ram_evicted.empty() || 0 == s_ram_evicted.count(this) ||
				flags.bLoading || !r5_texture_retry_due(this))
				return nullptr;
			//	The reload holds m_ram_materializing until it has admitted the load, like every other path
			//	that consumes this texture's parked state: Unload() claims the same flag, so it either sees
			//	this request's pending task or runs wholly before it, and never dismantles the texture under
			//	a loader this bind just started.
			if (_InterlockedCompareExchange(&m_ram_materializing, 1, 0) != 0)
				return nullptr;
			s_ram_evicted.erase(this);
			m_ram_state.store(0, std::memory_order_release);
			reload_evicted = true;
		}
		else
		{
			if (flags.bLoading || !r5_texture_retry_due(this))
				return nullptr;
			if (_InterlockedCompareExchange(&m_ram_materializing, 1, 0) != 0)
				return nullptr;
			m_ram_payload = nullptr;
			m_ram_state.store(0, std::memory_order_release);
			r5_ram_payload_remove_locked(*payload);
		}
	}
	if (reload_evicted)
	{
		//	Same state an Unload()ed texture is in, so the ordinary reload path (apply_normal -> apply_load
		//	-> admission -> Load()) re-reads the file on a loader thread. This bind draws through the
		//	fallback view, like any texture still loading. `bind` is left alone: this can run off the render
		//	thread, and apply_normal sends a texture whose bLoaded is clear through apply_load itself.
		flags.bLoaded = FALSE;
		if (!r5_texture_task_admit_load(this, /*evicted_reload=*/true))
		{
			//	Admission dropped the request (a finishing worker's pending entry not yet erased, or
			//	admission gated off). The marker was consumed above, so put it back: without it nothing
			//	would ever reload this texture's surface-less state and surface_get() would return nullptr
			//	forever. bLoaded is already FALSE, so the next bind re-admits as well.
			xrCriticalSectionGuard guard(s_ram_payload_guard);
			if (!pSurface && !m_ram_payload)
			{
				s_ram_evicted.insert(this);
				m_ram_state.store(2, std::memory_order_release);
			}
		}
		ram_materializing_release(m_ram_materializing);
		return nullptr;
	}
	if (!payload)
		return nullptr;

	u32 mem = 0;
	//	A HUD model's texture keeps its full chain under pressure (see r5_load_dds).
	const bool hud_exempt = m_vk_eager.load(std::memory_order_relaxed);
	const u32 pressure_skip = hud_exempt ? 0 : HWVK.HeapPressureSkip();
	const VK_TextureRegistry::EAdmission admission = hud_exempt
		? VK_TextureRegistry::EAdmission::NoShed : VK_TextureRegistry::EAdmission::Normal;
	u32 effective_skip = payload->skipped_mips;
	VkImage img;
	{
		PROF_EVENT("VK::TexCreateImage", PROF_CAT(Rendering));
#if XR_PROFILER_ENABLED
		ZoneText(cName.c_str(), strlen(cName.c_str()));
#endif
		img = TexturesVK.CreatePrepared(cName.c_str(), *payload, mem,
			pressure_skip, admission, &effective_skip);
		if (!img && pressure_skip >= 4 && payload->original_mips > 1 &&
			effective_skip < payload->original_mips - 1)
		{
			const u32 retry_skip = payload->original_mips - 1;
			effective_skip = payload->skipped_mips;
			img = TexturesVK.CreatePrepared(cName.c_str(), *payload, mem,
				retry_skip - payload->skipped_mips, admission, &effective_skip);
		}
	}
	if (!img)
	{
		r5_texture_retry_note_failure(this);
		r5_ram_payload_prime();
		xr_vector<VK_TexturePayload*> victims;
		{
			xrCriticalSectionGuard guard(s_ram_payload_guard);
			r5_ram_payload_add_locked(this, *payload, victims);
			m_ram_payload = payload;
			ram_materializing_release(m_ram_materializing);
		}
		r5_ram_payload_release_victims(victims);
		return nullptr;
	}

	TexturesVK.SetSourceProvenance(img, payload->source);
	invalidate_vk_view_cache();
	TexturesVK.Release(pSurface);
	pSurface = img; // seq_cst store: the image is fully published before any reader can see it
	if (refresh_desc)
		desc_update();
	flags.MemoryUsage = mem;
	r5_vk_residency_note_normal_load(this, payload->skipped_mips,
		effective_skip, payload->original_mips);
	r5_skip_census_note(payload->skipped_mips, pressure_skip, effective_skip);
	xr_delete(payload);
	r5_texture_retry_clear(this);
	ram_materializing_release(m_ram_materializing);
	return pSurface;
}

void r5_texture_admit_reload_if_due(CTexture* t)
{
	// The same gate CTexture::apply_load puts on an evicted texture's reload: the failed-load backoff, and
	// no re-admit in the frame emergency eviction took it.
	if (r5_texture_retry_due(t) && !r5_vk_residency_emergency_evicted_this_frame(t))
		(void)r5_texture_task_admit_load(t);
}

CTexture* r5_bus_alias_texture(LPCSTR hlsl_name)
{
	if (!hlsl_name || 0 != strncmp(hlsl_name, "bus_", 4))
		return nullptr;
	string256 alias;
	xr_sprintf(alias, "$user$%s", hlsl_name); // the name CBlender_Compile::SetMapping binds
	//	DEV is null once device teardown has released the resource manager.
	CResourceManager* rm = DEV;
	return rm ? rm->FindTexture(alias) : nullptr;
}

void CTexture::vk_wait_for_load_to_settle()
{
	r5_texture_wait_loading(this);
}

ID3DBaseTexture* CTexture::surface_get()
{
	// Pinned for the whole call (the reload's disk decode and the materialisation below) and released only
	// after m_ram_materializing is back to 0: a last-reference drop by another owner meanwhile would run
	// ~CTexture -> Unload(), which waits on m_ram_materializing on this very thread. Zero-ref (prefetch
	// cache) textures are not pinned: releasing the pin would destroy them.
	//	The pin is taken with a CAS that refuses 0 -> 1: a last owner dropping the count concurrently is
	//	already deleting the object, and a plain load-then-fetch_add would hand it a second, dangling
	//	reference.
	ref_texture pin(vk_try_add_ref() ? this : nullptr, false);

	r5_texture_wait_loading(this);

	//	This caller needs the image now, so an evicted payload is re-read here rather than through the
	//	asynchronous reload a draw-time bind queues. The decoded payload is handed straight to the
	//	materialisation below (never parked in s_ram_order), so a loader worker's eviction pass cannot take
	//	it between decode and materialisation.
	VK_TexturePayload* claimed = nullptr;
	if (!pSurface)
		claimed = r5_ram_reload_evicted_sync(this);

	ID3DBaseTexture* surface = surface_get_for_bind_impl(claimed, /*refresh_desc=*/true);
	// D3D AddRefs here and the caller Releases; kept so a caller written against that contract balances on
	// R5 too.
	TexturesVK.AddRef(surface);
	return surface;
}

void CTexture::desc_update()
{
	//	One read: another thread may publish pSurface (null -> image) meanwhile, and the cache key must be
	//	the surface the description was read from.
	ID3DBaseTexture* const surface = pSurface;
	desc_cache = surface;
	if (surface)
	{
		u32 w = 0, h = 0, m = 0;
		if (TexturesVK.DescOf(surface, w, h, m))
		{
			desc.Width = w;
			desc.Height = h;
			desc.MipLevels = m;
			desc.ArraySize = 1;
		}
	}
}

void CTexture::PostLoad()
{
	if (pTheora) bind = xr_make_delegate(this, &CTexture::apply_theora);
	else if (pAVI) bind = xr_make_delegate(this, &CTexture::apply_avi);
	else if (!seqDATA.empty()) bind = xr_make_delegate(this, &CTexture::apply_seq);
	else if (gifPlayer) bind = xr_make_delegate(this, &CTexture::apply_gif);
	else bind = xr_make_delegate(this, &CTexture::apply_normal);
}

// The recording set_Textures already did is the whole job on R5 (see the file comment). apply_load
// additionally promotes the delegate the way D3D does, so a texture is not re-checked for "needs
// loading" on every subsequent apply.
//
// Control flow mirrors the evicted (!bLoaded) branch of CTexture::apply_load in dx10SH_Texture.cpp, with
// Load() moved off the render thread onto textures_load_tasks via r5_texture_task_admit_load
// (vkSH_Texture.h, vkResourceManager_Resources.cpp). Admission owns the duplicate guard (a texture already
// pending or loading no-ops), so several binds landing here before the task dequeues are safe.
// r5_texture_retry_due gates the call on a failed load's backoff window (the DDS tail of CTexture::Load),
// so a texture whose file is missing or corrupt is not re-admitted on every bind (a full-scene draw storm
// of failed loads otherwise). VK omits the "while (flags.bLoading) SwitchToThread();" spin DX's
// apply_normal and every DX apply_* variant carry: a render-thread stall is worse, and unnecessary, since
// the surface read funnels through the descriptor fallback in vkDraw.cpp's PrepareDrawVK, where a
// null/absent pSurface resolves to FallbackViewFor (transparent black), so a draw that lands mid-load
// stays legal. Once the queued Load() finishes, the first bind after it calls PostLoad(), which re-points
// `bind` at the real apply_* handler and subsequent applies stop landing here (the same handoff as
// CTexture::PostLoad in dx10SH_Texture.cpp).
void CTexture::apply_load(u32 dwStage)
{
	if (!flags.bLoaded.load(std::memory_order_acquire))
	{
		// Emergency cold-eviction guard: a texture the automatic controller Unload()'d THIS SAME frame to
		// manufacture headroom must not be re-admitted for reload the same frame. The bind below still
		// stamps dwLastUsedFrame, so a real bind landing here this frame resolves through the fallback
		// view for the one frame and rebinds normally from next frame, once Device.dwFrame has moved past
		// the eviction's own stamp.
		if (r5_texture_retry_due(this) && !r5_vk_residency_emergency_evicted_this_frame(this))
			(void)r5_texture_task_admit_load(this); // a drop is retried by the next bind
		//	Not apply_normal: that sends a !bLoaded texture back here.
		dwLastUsedFrame = Device.dwFrame;
		(void)surface_get_for_bind();
		return;
	}

	PostLoad();
	if (bind == xr_make_delegate(this, &CTexture::apply_load))
	{
		// Not expected: Load()/PostLoad() always re-point bind away from apply_load once bLoaded is true.
		// Same defensive fallback as the DX apply_load path.
		apply_normal(dwStage);
	}
	else
	{
		bind(dwStage);
	}
}

//	R4's CTexture::Apply stamps dwLastUsedFrame unconditionally before any binding work, and every DX
//	apply_* variant ends by calling Apply(). R5 has no equivalent choke point (set_Textures already
//	recorded the binding before any apply_* delegate runs), so the stamp is at the top of each handler,
//	ahead of every early return, so CResourceManager::EvictStalledTextures' age test (shared
//	ResourceManager.cpp) reads "still bound this frame" the same way on both renderers.
void CTexture::apply_normal(u32 dwStage)
{
	//	bLoaded can clear after this delegate was installed: the reload arm of surface_get_for_bind_impl
	//	clears it off the render thread and leaves `bind` alone. A texture with no load behind it goes
	//	through apply_load, which owns the admission and retry gate.
	if (!flags.bLoaded.load(std::memory_order_acquire))
	{
		apply_load(dwStage);
		return;
	}
	dwLastUsedFrame = Device.dwFrame;
	(void)surface_get_for_bind();
}

void CTexture::apply_theora(u32)
{
	dwLastUsedFrame = Device.dwFrame;

	if (!pTheora || !pSurface)
		return;

	if (!pTheora->Update(m_play_time != 0xFFFFFFFF ? m_play_time : Device.dwTimeContinual))
		return;

	//	Decode straight into this frame's staging slice. The copy to the image is not issued here: a
	//	buffer-to-image copy is illegal inside a rendering scope and this runs mid-draw, so the frame loop
	//	flushes every dirty video at the next frame begin.
	u32 row_pixels = 0;
	void* dst = TexturesVK.VideoSlice(pSurface, row_pixels);
	if (!dst)
		return;

	//	DecompressFrame's second argument is the padding between the real frame width and the decode
	//	stride, in pixels.
	const u32 real_w = pTheora->Width(true);
	int written = 0;
	pTheora->DecompressFrame((u32*)dst, row_pixels - real_w, written);

	TexturesVK.MarkVideoDirty(pSurface);
}

//	R4's CTexture::apply_avi (dx10SH_Texture.cpp) maps the DYNAMIC texture and memcpy's the decoded frame
//	into it. R5 cannot map an image, so the frame goes into the same per-frame staging slice the theora
//	path uses and the frame loop issues the copy at the next frame begin (see apply_theora).
void CTexture::apply_avi(u32)
{
	dwLastUsedFrame = Device.dwFrame;

	if (!pAVI || !pSurface || !pAVI->NeedUpdate())
		return;

	u32 row_pixels = 0;
	void* dst = TexturesVK.VideoSlice(pSurface, row_pixels);
	if (!dst)
		return;

	BYTE* src = nullptr;
	if (!pAVI->GetFrame(&src) || !src)
		return;

	//	CreateVideo was given the AVI's own width, so the slice stride equals the frame stride and this is
	//	one copy; the loop exists because VideoSlice reports the stride rather than promising it.
	const u32 w = pAVI->m_dwWidth, h = pAVI->m_dwHeight;
	for (u32 y = 0; y < h; ++y)
		memcpy((u8*)dst + size_t(y) * row_pixels * 4, src + size_t(y) * w * 4, w * 4);

	TexturesVK.MarkVideoDirty(pSurface);
}

//	R4's CTexture::apply_seq (dx10SH_Texture.cpp) picks a frame from dwTimeContinual and repoints pSurface
//	(and the SRV). R5 needs no per-frame view: vkDraw.cpp resolves one from the VkImage when it writes the
//	descriptor, so moving pSurface IS the rebind. Both renderers rely on set_Textures calling bind() only
//	when the bound list changes: the UI and HUD alternate lists constantly, which drives the animation.
void CTexture::apply_seq(u32)
{
	dwLastUsedFrame = Device.dwFrame;

	if (seqDATA.empty() || 0 == seqMSPF)
		return;

	const u32 frame = Device.dwTimeContinual / seqMSPF;
	const u32 frame_data = seqDATA.size();
	u32 frame_id = frame % (flags.seqCycles ? frame_data * 2 : frame_data);
	//	"cycled" plays the list forward then backward, so a 5-frame list has a 10-frame period whose second
	//	half mirrors the first.
	if (flags.seqCycles && frame_id >= frame_data)
		frame_id = (frame_data - 1) - (frame_id % frame_data);
	//	Repoints pSurface without surface_set, so the view cache is dropped here. Only on an actual move:
	//	the cache is keyed on the surface it was filled for, and an unchanged frame keeps a valid entry.
	if (pSurface != seqDATA[frame_id])
		invalidate_vk_view_cache();
	pSurface = seqDATA[frame_id];
}

void CTexture::apply_gif(u32)
{
	dwLastUsedFrame = Device.dwFrame;

	if (!gifPlayer || !gifPlayer->IsPlaying())
		return;
	//	UpdateFrame advances on the per-frame delays the file carries and answers TRUE only when the active
	//	frame actually moved.
	if (gifPlayer->UpdateFrame())
		if (const CGIFAnimationPlayer::Frame* f = gifPlayer->GetActiveFrame())
		{
			//	Same as apply_seq: no surface_set on this path.
			invalidate_vk_view_cache();
			pSurface = f->surface;
		}
}

void CTexture::Preload()
{
	//	Same associations the D3D renderers read here (SH_Texture.cpp): the .thm description manager
	//	supplies the bump name and the MATERIAL ID, which must be the real id: apply_lmaterial packs it into
	//	the G-buffer's material word, and metal/wood/flora each need their own row for the lighting LUT (sun
	//	spec, env spec, ambient response). A stubbed m_material would flatten every surface onto one LUT
	//	row. -r4_dev skips the bump name like the D3D renderers.
	if (!Core.ParamsData.test(ECoreParams::r4_dev))
	{
		//	Preload runs after the texture is registered (CResourceManager::_CreateTexture is its only
		//	caller), so another thread may already read m_bumpmap through bump_get(): store only on change.
		shared_str bump = DEV->m_textures_description.GetBumpName(cName);
		if (!m_bumpmap.equal(bump))
			m_bumpmap = bump;
	}
	m_material = DEV->m_textures_description.GetMaterial(cName);
}

//	R4's get_texture_load_lod (dx10Texture.cpp) minus the 32-bit address-space clause (R5 is x64-only),
//	plus a term R4 does not need. texture_lod 0 loads full resolution; higher values drop one or two top
//	mips at load, with the reduce_lod_texture_list section (system.ltx) naming the textures that reduce
//	earliest.
//
//	The added term is HeapPressureSkip() (applied in r5_load_dds). At texture_lod 0 a GAMMA-sized set is
//	~13 GB of texture content, which fits under D3D11 only because WDDM pages device memory. R5 cannot
//	page, so without the term the loader runs into vmaCreateImage failures and every later texture is the
//	1x1 stand-in. Trading the top mip of late-loaded textures for a level that renders is the right way
//	round; texture_lod stays the deterministic, uniform knob to reach for first.
//
//	This function is the content/operator term only (texture_lod + reduce_lod_texture_list), NEVER
//	HeapPressureSkip(): it becomes CTexture::SVkResidency::requested_skip, the floor the automatic
//	controller may never promote past, while the pressure term is exactly what that floor exists to let the
//	controller recover a texture FROM once the heap eases, so a load-order accident never becomes a
//	permanent skip.
static u32 r5_texture_content_skip(LPCSTR fn)
{
	CInifile::Sect& sect = pSettings->r_section("reduce_lod_texture_list");
	for (CInifile::SectCIt it = sect.Data.begin(); it != sect.Data.end(); ++it)
	{
		if (strstr(fn, it->first.c_str()))
			return (psTextureLOD < 1) ? 0 : ((psTextureLOD < 3) ? 1 : 2);
	}
	return (psTextureLOD < 2) ? 0 : ((psTextureLOD < 4) ? 1 : 2);
}

//	r5_resolve_dds_path (below) runs on loader worker threads concurrently, so a per-occurrence
//	RendererLog there would be spam: a fixed set of character-clothing assets fires every level load,
//	each with its plain "_bump" file but no "_bump#" companion (a content gap, not a load failure).
//	Counters are interlocked because loader threads call this concurrently; the flush is elected via
//	CompareExchange on the report-due timestamp (loaded atomically, since other threads update it), so
//	exactly one caller per ~1s window emits the summary and every other caller's increment is still
//	counted in it.
static long s_bump_fallback_companion_benign = 0; // "_bump#" missing, base "_bump" present - inert content gap
static long s_bump_fallback_companion_severe = 0; // "_bump#" missing AND base "_bump" missing
static long s_bump_fallback_primary_missing = 0;  // plain "_bump" itself missing - surface really goes flat
static long s_bump_fallback_next_report = 0;      // Device.dwTimeGlobal ms deadline (u32 bit pattern, 0 = unset) for the next flush

//	Counts alone answer "how bad", never "which asset", and the two actionable classes are the ones an
//	operator has to act on, so each keeps a fixed set of logical names for the current window. The benign
//	companion-only class stays count-only: its offenders are the same known content-gap assets every level
//	load.
//
//	Loader workers note names concurrently and the elected flusher reads and clears them, so the table and
//	its counts sit behind one mutex. The note path only runs for a missing bump, never per draw. Names past
//	capacity keep counting and surface as the "+N more" tail.
enum
{
	R5_BUMP_CLASS_COMPANION_SEVERE = 0, // "_bump#" missing AND base "_bump" missing
	R5_BUMP_CLASS_PRIMARY_MISSING = 1,  // plain "_bump" missing
	R5_BUMP_CLASS_COUNT = 2,
	R5_BUMP_NAME_SLOTS = 6,             // named offenders kept per class per window
	R5_BUMP_NAME_TAIL_RESERVE = 24,     // bytes the " +N more]" tail needs
};

static std::mutex s_bump_fallback_name_guard; // covers the three arrays below
static string_path s_bump_fallback_name[R5_BUMP_CLASS_COUNT][R5_BUMP_NAME_SLOTS] = {};
static long s_bump_fallback_name_stored[R5_BUMP_CLASS_COUNT] = {};  // names kept this window, <= R5_BUMP_NAME_SLOTS
static long s_bump_fallback_name_claimed[R5_BUMP_CLASS_COUNT] = {}; // distinct-name attempts this window, kept or not

static void r5_bump_fallback_name_note(long cls, LPCSTR name)
{
	std::lock_guard<std::mutex> lock(s_bump_fallback_name_guard);
	const long stored = s_bump_fallback_name_stored[cls];
	for (long i = 0; i < stored; ++i)
		if (0 == xr_strcmp(s_bump_fallback_name[cls][i], name))
			return;

	++s_bump_fallback_name_claimed[cls];
	if (stored >= R5_BUMP_NAME_SLOTS)
		return;

	xr_strcpy(s_bump_fallback_name[cls][stored], name);
	s_bump_fallback_name_stored[cls] = stored + 1;
}

//	Formats one class's names as a " [a, b +N more]" tail and clears that class's window state; only the
//	elected flusher calls this. A name that does not fit the tail budget is dropped from the list but
//	still counted in N, so the overflow term never under-reports.
static void r5_bump_fallback_names(long cls, string1024& out)
{
	out[0] = 0;
	int len = 0;
	long named = 0;
	long claimed;
	{
		std::lock_guard<std::mutex> lock(s_bump_fallback_name_guard);
		for (long i = 0; i < s_bump_fallback_name_stored[cls]; ++i)
		{
			LPCSTR name = s_bump_fallback_name[cls][i];
			if (len + (int)xr_strlen(name) + R5_BUMP_NAME_TAIL_RESERVE >= (int)sizeof(string1024))
				continue;
			len += xr_sprintf(out + len, sizeof(string1024) - len, "%s%s", named++ ? ", " : " [", name);
		}
		claimed = s_bump_fallback_name_claimed[cls];
		s_bump_fallback_name_stored[cls] = 0;
		s_bump_fallback_name_claimed[cls] = 0;
	}
	const long more = claimed - named;
	if (!named && more <= 0)
		return;
	if (more > 0)
		len += xr_sprintf(out + len, sizeof(string1024) - len, "%s+%ld more", named ? " " : " [", more);
	xr_sprintf(out + len, sizeof(string1024) - len, "]");
}

static void r5_bump_fallback_note(bool is_companion, bool base_exists, LPCSTR name)
{
	_InterlockedIncrement(is_companion
		? (base_exists ? &s_bump_fallback_companion_benign : &s_bump_fallback_companion_severe)
		: &s_bump_fallback_primary_missing);
	if (!is_companion || !base_exists)
		r5_bump_fallback_name_note(is_companion ? R5_BUMP_CLASS_COMPANION_SEVERE : R5_BUMP_CLASS_PRIMARY_MISSING, name);

	//	Wrap-safe deadline: the stamp holds a u32 engine-clock value, 0 = never set. Unsigned subtraction
	//	avoids signed overflow as the clock grows.
	const u32 now_ms = Device.dwTimeGlobal;
	const u32 due = (u32)_InterlockedCompareExchange(&s_bump_fallback_next_report, 0, 0); // atomic load
	if (due && s32(now_ms - due) < 0)
		return;
	if (_InterlockedCompareExchange(&s_bump_fallback_next_report, (long)(now_ms + 1000), (long)due) != (long)due)
		return; // another thread won the flush race for this window

	const long benign = _InterlockedExchange(&s_bump_fallback_companion_benign, 0);
	const long severe = _InterlockedExchange(&s_bump_fallback_companion_severe, 0);
	const long primary = _InterlockedExchange(&s_bump_fallback_primary_missing, 0);
	if (!benign && !severe && !primary)
		return;

	string1024 severe_names, primary_names;
	r5_bump_fallback_names(R5_BUMP_CLASS_COMPANION_SEVERE, severe_names);
	r5_bump_fallback_names(R5_BUMP_CLASS_PRIMARY_MISSING, primary_names);

	RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
		"VK textures: bump fallback summary (1s) - %ld companion-only (benign, base bump present), "
		"%ld companion+base missing%s, %ld primary bump missing%s",
		benign, severe, severe_names, primary, primary_names);
}

//	r5_load_dds (below) computes content_skip and pressure_skip separately on every DDS load; this tallies
//	both terms plus the effective (post-clamp) total the create call used, as per-window histograms, so a
//	combined figure can be attributed to texture_lod/reduce_lod_texture_list content policy or to
//	HWVK.HeapPressureSkip() reacting to a full heap. A per-load RendererLog would flood worker-thread
//	loading with one line per texture. Same CompareExchange-elected flush as r5_bump_fallback_note above:
//	interlocked counters (loader threads call concurrently), one elected flusher per window, every other
//	caller's increment still lands in it. content_skip is capped at 2 (r5_texture_content_skip) and
//	pressure_skip at 4 (VK_HW::HeapPressureSkip), so 3 and 5 buckets cover both exactly; total_skip's 7th
//	bucket is "6 or more", unreachable (2+4 = 6 is the sum's ceiling) but it keeps a wider term from
//	silently under-reporting.
static long s_skip_content_hist[3] = {};
static long s_skip_pressure_hist[5] = {};
static long s_skip_total_hist[7] = {};
static long s_skip_census_loads = 0;
static long s_skip_census_next_report = 0;

// Cumulative, session-lifetime, never-reset counterparts to the windowed histograms above.
// r5_skip_census_totals (declared in vkSH_Texture.h) lets vkResidency.cpp's per-sweep record
// ("VK vram sweep:") report a loader-skip DELTA across a sweep window without depending on this file's 1 s
// flush cadence lining up with a sweep boundary. Incremented in the same spot as the windowed histograms
// (r5_skip_census_note), shared by immediate and prepared uploads, and never touched by its 1 s reset.
static long s_skip_content_cum[3] = {};
static long s_skip_pressure_cum[5] = {};
static long s_skip_total_cum[7] = {};
static long s_skip_census_loads_cum = 0;

static void r5_skip_census_note(u32 content_skip, u32 pressure_skip, u32 effective_total_skip)
{
	_InterlockedIncrement(&s_skip_content_hist[content_skip < 2 ? content_skip : 2]);
	_InterlockedIncrement(&s_skip_pressure_hist[pressure_skip < 4 ? pressure_skip : 4]);
	_InterlockedIncrement(&s_skip_total_hist[effective_total_skip < 6 ? effective_total_skip : 6]);
	_InterlockedIncrement(&s_skip_census_loads);

	// Same increment, cumulative never-reset counterparts (see their declaration above). Sits in this
	// function, not a second call site, so no new lock and no way to double-count or skip a load between
	// the two histograms.
	_InterlockedIncrement(&s_skip_content_cum[content_skip < 2 ? content_skip : 2]);
	_InterlockedIncrement(&s_skip_pressure_cum[pressure_skip < 4 ? pressure_skip : 4]);
	_InterlockedIncrement(&s_skip_total_cum[effective_total_skip < 6 ? effective_total_skip : 6]);
	_InterlockedIncrement(&s_skip_census_loads_cum);

	const u32 now_ms = Device.dwTimeGlobal;
	const u32 due = (u32)_InterlockedCompareExchange(&s_skip_census_next_report, 0, 0); // atomic load
	if (due && s32(now_ms - due) < 0)
		return;
	if (_InterlockedCompareExchange(&s_skip_census_next_report, (long)(now_ms + 1000), (long)due) != (long)due)
		return; // another thread won the flush race for this window

	const long loads = _InterlockedExchange(&s_skip_census_loads, 0);
	if (!loads)
		return;

	long c[3], p[5], t[7];
	for (long i = 0; i < 3; ++i) c[i] = _InterlockedExchange(&s_skip_content_hist[i], 0);
	for (long i = 0; i < 5; ++i) p[i] = _InterlockedExchange(&s_skip_pressure_hist[i], 0);
	for (long i = 0; i < 7; ++i) t[i] = _InterlockedExchange(&s_skip_total_hist[i], 0);

	//	DedicatedOnly: a periodic figure, not a fault, so it stays out of the main log and prints only under
	//	-dxdebug.
	RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK vram skip: window=1s | loads=%ld | psTextureLOD=%d | "
		"content_skip[0]=%ld [1]=%ld [2]=%ld | "
		"pressure_skip[0]=%ld [1]=%ld [2]=%ld [3]=%ld [4]=%ld | "
		"total_skip[0]=%ld [1]=%ld [2]=%ld [3]=%ld [4]=%ld [5]=%ld [6+]=%ld",
		loads, psTextureLOD,
		c[0], c[1], c[2],
		p[0], p[1], p[2], p[3], p[4],
		t[0], t[1], t[2], t[3], t[4], t[5], t[6]);
}

// Non-resetting session-lifetime read of the cumulative skip counters above (contract: vkSH_Texture.h).
// Each counter is read via CompareExchange(&x, 0, 0), the same atomic-load idiom the census flush uses on
// s_skip_census_next_report, so a concurrent loader-thread increment cannot tear the read. Never resets
// anything; the caller (vkResidency.cpp's per-sweep record) subtracts its previous-sweep snapshot to
// report a per-sweep delta.
void r5_skip_census_totals(u32& out_loads, u32 out_content[3], u32 out_pressure[5], u32 out_total[7])
{
	out_loads = (u32)_InterlockedCompareExchange(&s_skip_census_loads_cum, 0, 0);
	for (long i = 0; i < 3; ++i) out_content[i] = (u32)_InterlockedCompareExchange(&s_skip_content_cum[i], 0, 0);
	for (long i = 0; i < 5; ++i) out_pressure[i] = (u32)_InterlockedCompareExchange(&s_skip_pressure_cum[i], 0, 0);
	for (long i = 0; i < 7; ++i) out_total[i] = (u32)_InterlockedCompareExchange(&s_skip_total_cum[i], 0, 0);
}

//	Shared file-resolution shell for the DDS half of Load(): a .seq frame list needs the same probe order
//	and loader once per listed frame (R4 reaches it through RImplementation.texture_load, which R5 has no
//	equivalent of), and the explicit-skip promotion path (r5_load_dds_explicit_skip) must reopen the exact
//	file the original load did, not re-derive its own fallback rules.
//
//	Resolution decides only WHICH file is read; whether an outcome deserves an operator warning is loader
//	policy, held by r5_resolve_dds_path below. A read-only query resolves through this core precisely
//	because it must NOT inherit that policy: it adds no records of its own and refuses to describe a
//	stand-in as if it were the asset.
enum class R5TexSource
{
	Asset,       // the logical name's own file
	DummyBump,   // present bump asset overridden by a no_bump switch: neutral dummy
	MissingBump, // real bump asset absent: same neutral dummy, and a real content gap
	NotExisting, // nothing resolved - the editor's red-text stand-in
};

//	The four resolution outcomes collapse onto the registry's three-value provenance contract
//	(vkTexture.h): DummyBump, MissingBump and NotExisting all mean "the loader chose which file to read,
//	the caller's name did not", the one fact a reader of the spot-cookie record
//	(CRenderTarget::phase_accumulate) needs; only Asset means the requested name's own file was read. Kept
//	apart from R5TexSource because that enum also drives this file's warning policy, which needs all four.
static VK_TextureRegistry::ESourceProvenance r5_provenance_of(R5TexSource kind)
{
	return R5TexSource::Asset == kind ? VK_TextureRegistry::ESourceProvenance::RequestedAsset
	                                  : VK_TextureRegistry::ESourceProvenance::LoaderStandIn;
}

//	Returns FALSE only when the substitute its chosen outcome names is itself absent; out_kind still
//	reports that outcome, because which ORIGINAL went missing holds either way. out_fname is the fixed
//	base name (CreateFromDDS's debug_name, and r5_texture_content_skip's reduce_lod_texture_list probe
//	key); out_fn is the resolved on-disk path FS.r_open takes.
static BOOL r5_resolve_dds_path_quiet(LPCSTR name, string_path& out_fname, string_path& out_fn, R5TexSource& out_kind)
{
	xr_strcpy(out_fname, name);
	fix_texture_name(out_fname);

	//	Level-local first (terrain and lmaps ship inside the level), then saves (the game-save
	//	thumbnails), then the texture tree; the editor's red-text stand-in when all three miss, except a
	//	"_bump" name, which never falls to that texture (R4 parity). It substitutes the shipped neutral
	//	dummy bump asset instead (ed\ed_dummy_bump# for the height-packed "_bump#" companion,
	//	ed\ed_dummy_bump otherwise), probing only $game_textures$ for the original as R4 does (the corpus
	//	never ships a level-local bump variant, so $level$/$game_saves$ are skipped for this probe).
	//	no_bump_mode1/no_bump_mode2 force the same substitution even when the real asset exists (mode2 for
	//	any bump name, mode1 only for the "_bump#" companion), mirroring R4's loader so a forced-no-bump
	//	run and the reported texture source agree on which file loaded.
	const bool is_bump = strstr(out_fname, "_bump") != nullptr;
	const bool is_companion = is_bump && strstr(out_fname, "_bump#") != nullptr;
	LPCSTR dummy = is_companion ? "ed\\ed_dummy_bump#" : "ed\\ed_dummy_bump";

	if (is_bump && !FS.exist(out_fn, "$game_textures$", out_fname, ".dds"))
	{
		out_kind = R5TexSource::MissingBump;
		return FS.exist(out_fn, "$game_textures$", dummy, ".dds") != nullptr;
	}

	if (is_bump && (Core.ParamsData.test(ECoreParams::no_bump_mode2) ||
		(is_companion && Core.ParamsData.test(ECoreParams::no_bump_mode1))))
	{
		//	Asset exists on disk but an operator switch forces the neutral dummy anyway: same substitution
		//	target as the missing-asset branch above, reached without a real content gap.
		out_kind = R5TexSource::DummyBump;
		return FS.exist(out_fn, "$game_textures$", dummy, ".dds") != nullptr;
	}

	if (FS.exist(out_fn, "$level$", out_fname, ".dds") ||
		FS.exist(out_fn, "$game_saves$", out_fname, ".dds") ||
		FS.exist(out_fn, "$game_textures$", out_fname, ".dds"))
	{
		out_kind = R5TexSource::Asset;
		return TRUE;
	}

	out_kind = R5TexSource::NotExisting;
	return FS.exist(out_fn, "$game_textures$", "ed\\ed_not_existing_texture", ".dds") != nullptr;
}

//	Loader-facing resolution: the same file choice as the core above, plus the reporting policy a real
//	load owes an operator. Every load path goes through here, so a missing asset is announced once per
//	occurrence class, at the cadence r5_bump_fallback_note sets.
static BOOL r5_resolve_dds_path(LPCSTR name, string_path& out_fname, string_path& out_fn,
                                R5TexSource* out_kind = nullptr)
{
	PROF_EVENT("VK::TexResolvePath", PROF_CAT(IO));
	R5TexSource kind = R5TexSource::Asset;
	const BOOL resolved = r5_resolve_dds_path_quiet(name, out_fname, out_fn, kind);

	if (R5TexSource::MissingBump == kind)
	{
		//	Two classes reach MissingBump and must not read as one alarm: a missing "_bump#" name is the
		//	optional height/gloss companion channel (uber_deffer.cpp probes base+"#" whenever any bump
		//	exists, whether or not the asset ships one), benign when the primary "_bump" map is present
		//	since only a couple of shipped pixel shaders sample the companion. A missing plain "_bump" name
		//	means the primary normal map is absent and the surface goes flat. Both substitute the same
		//	R4-parity neutral dummy, so telling them apart is reporting only and the base probe belongs here,
		//	not in resolution. r5_bump_fallback_note throttles it to a summary: loads run on worker threads,
		//	so a per-occurrence warning would be spam.
		const bool is_companion = strstr(out_fname, "_bump#") != nullptr;
		bool base_exists = true;
		if (is_companion)
		{
			string_path base_name, base_probe;
			xr_strcpy(base_name, out_fname);
			base_name[xr_strlen(base_name) - 1] = 0; // drop trailing '#'
			base_exists = FS.exist(base_probe, "$game_textures$", base_name, ".dds") != nullptr;
		}
		r5_bump_fallback_note(is_companion, base_exists, out_fname);
	}
	else if (R5TexSource::NotExisting == kind)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated, "VK textures: '%s' not found, using ed_not_existing_texture", out_fname);

	//	The outcome the caller records on the created image, so the fact survives past this call.
	if (out_kind)
		*out_kind = kind;
	return resolved;
}

//	`out_content_skip`/`out_total_skip`, when non-null, receive the two terms combined on a SUCCESSFUL
//	create only: content-only (r5_texture_content_skip) and content + HeapPressureSkip. The residency
//	normal-load recorder (CTexture::Load's DDS branch) uses them to populate
//	SVkResidency.requested_skip/resident_skip without re-deriving either term. Null for the .seq
//	frame-list loop (a .seq is never residency-eligible). `out_original_mips`, when non-null, receives
//	VK_TextureRegistry::PeekDDSMips against the SAME already-open blob `file` holds, so the recorder
//	never performs filesystem I/O under vkResidency.cpp's own lock.
//
//	hud_exempt is CTexture::m_vk_eager: a HUD model's texture gets no pressure skip and no admission
//	shed, only the texture_lod content skip R4 applies too. Its shaders (BaS reticles) read a fixed mip-0
//	window, so a smaller top mip shifts the image rather than just blurring it.
static VkImage r5_load_dds(LPCSTR name, u32& mem, bool hud_exempt, u32* out_content_skip = nullptr,
	u32* out_total_skip = nullptr, u32* out_original_mips = nullptr)
{
	mem = 0;
	PROF_EVENT("VK::TexLoadDDS", PROF_CAT(IO));
#if XR_PROFILER_ENABLED
	ZoneText(name, strlen(name));
#endif
	string_path fname, fn;
	R5TexSource kind = R5TexSource::Asset;
	if (!r5_resolve_dds_path(name, fname, fn, &kind))
		return VK_NULL_HANDLE;

	IReader* file;
	{
		PROF_EVENT("VK::TexFileRead", PROF_CAT(IO));
		file = FS.r_open(fn);
	}
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: open failed for '%s'", fn);
		return VK_NULL_HANDLE;
	}
	const u32 content_skip = r5_texture_content_skip(fn);
	const u32 pressure_skip = hud_exempt ? 0 : HWVK.HeapPressureSkip();
	const VK_TextureRegistry::EAdmission admission = hud_exempt
		? VK_TextureRegistry::EAdmission::NoShed : VK_TextureRegistry::EAdmission::Normal;
	const u32 total_skip = content_skip > u32(-1) - pressure_skip ? u32(-1) : content_skip + pressure_skip;
	const u32 original_mips = VK_TextureRegistry::PeekDDSMips(file->pointer(), file->length());
	// Keep residency bookkeeping equal to CreateFromDDS's retained-one-level rule. PNG reports one mip
	// through the same peek boundary, so both normal load and later explicit reopen clamp every requested
	// skip to zero.
	const u32 max_skip = original_mips > 1 ? original_mips - 1 : 0;
	const u32 effective_content_skip = content_skip < max_skip ? content_skip : max_skip;
	u32 effective_total_skip = total_skip < max_skip ? total_skip : max_skip;
	// actual_effective_skip is CreateFromDDS's own post-admission report (vkTexture.h contract): the mips
	// this call actually skipped (content + pressure request, plus whatever the soft device-local target
	// added). The census below reports it.
	u32 actual_effective_skip = effective_total_skip;
	VkImage img;
	{
		PROF_EVENT("VK::TexCreateImage", PROF_CAT(Rendering));
		img = TexturesVK.CreateFromDDS(fname, file->pointer(), file->length(), mem, effective_total_skip,
		                               admission, &actual_effective_skip);
		if (!img && pressure_skip >= 4 && effective_total_skip < max_skip)
		{
			effective_total_skip = max_skip;
			RendererLog(ELogCategory::Memory, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			      "VK textures: '%s' failed at raw-pressure skip %u; retrying smallest mip at skip %u",
			      fname, total_skip, effective_total_skip);
			img = TexturesVK.CreateFromDDS(fname, file->pointer(), file->length(), mem, effective_total_skip,
			                               admission, &actual_effective_skip);
		}
	}
	FS.r_close(file);
	if (img)
	{
		//	Stamped before the texture is reachable: CTexture::Load assigns pSurface only after this
		//	returns, with a plain store that is not a fence, so the ordering relies on the registry's own
		//	guard, which covers both this store and the reader's lookup. A reader that outruns the record
		//	gets Unknown rather than a wrong answer, which is why no lock belongs on this path.
		TexturesVK.SetSourceProvenance(img, r5_provenance_of(kind));
		if (out_content_skip)
			*out_content_skip = effective_content_skip;
		if (out_total_skip)
			*out_total_skip = actual_effective_skip;
		if (out_original_mips)
			*out_original_mips = original_mips ? original_mips : 1; // matches CreateFromDDS's own mipless floor
		// Census a SUCCESSFUL load's actual applied skip: content_skip and pressure_skip are the two raw
		// terms, and the third is actual_effective_skip, what CreateFromDDS used (it may exceed the
		// pre-create request if target admission shrank the candidate further).
		r5_skip_census_note(content_skip, pressure_skip, actual_effective_skip);
	}
	return img;
}

static VK_TexturePayload* r5_prepare_dds(LPCSTR name)
{
	PROF_EVENT("VK::TexPrepareDDS", PROF_CAT(IO));
#if XR_PROFILER_ENABLED
	ZoneText(name, strlen(name));
#endif
	string_path fname, fn;
	R5TexSource kind = R5TexSource::Asset;
	if (!r5_resolve_dds_path(name, fname, fn, &kind))
		return nullptr;

	IReader* file;
	{
		PROF_EVENT("VK::TexFileRead", PROF_CAT(IO));
		file = FS.r_open(fn);
	}
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error,
			ERendererLogVisibility::MainAndDedicated, "VK textures: open failed for '%s'", fn);
		return nullptr;
	}

	VK_TexturePayload* payload = xr_new<VK_TexturePayload>();
	const u32 content_skip = r5_texture_content_skip(fn);
	BOOL prepared;
	{
		PROF_EVENT("VK::TexDecode", PROF_CAT(Streaming));
		prepared = TexturesVK.PrepareFromDDS(fname, file->pointer(),
			file->length(), content_skip, *payload);
	}
	FS.r_close(file);
	if (!prepared)
	{
		xr_delete(payload);
		return nullptr;
	}

	payload->source = r5_provenance_of(kind);
	return payload;
}

//	Synchronous counterpart of the draw-time evicted-payload reload (see the RAM-first block comment at the
//	top of this file): re-reads an evicted texture's DDS into a fresh payload on the CALLING thread. Disk
//	read and decode run outside every lock; publishing re-checks that nobody reloaded or unloaded the
//	texture meanwhile. A failed read leaves the texture marked evicted so the ordinary retry/async path
//	still applies.
//
//	The caller (CTexture::surface_get) holds the texture pinned. The decoded payload is CLAIMED rather than
//	parked: under one guard hold the evicted marker is cleared and m_ram_materializing taken, and the
//	payload is returned to the caller for surface_get_for_bind_impl without entering
//	s_ram_order/m_ram_payload, so a loader worker's pressure eviction cannot re-evict it. Returns nullptr
//	when nothing was claimed (m_ram_materializing then untouched); a non-null return obliges the caller to
//	hand it to surface_get_for_bind_impl, which releases the claim.
static VK_TexturePayload* r5_ram_reload_evicted_sync(CTexture* t)
{
	{
		xrCriticalSectionGuard guard(s_ram_payload_guard);
		if (t->m_ram_payload || 0 == s_ram_evicted.count(t))
			return nullptr;
	}

	string_path fname;
	xr_strcpy(fname, t->cName.c_str());
	fix_texture_name(fname);
	VK_TexturePayload* payload = r5_prepare_dds(fname);
	if (!payload)
		return nullptr;

	{
		xrCriticalSectionGuard guard(s_ram_payload_guard);
		if (!t->m_ram_payload && s_ram_evicted.count(t) &&
			_InterlockedCompareExchange(&t->m_ram_materializing, 1, 0) == 0)
		{
			s_ram_evicted.erase(t);
			t->m_ram_state.store(0, std::memory_order_release);
			return payload;
		}
	}
	xr_delete(payload);
	return nullptr;
}

//	Residency promotion; contract in vkSH_Texture.h. Same file resolution and parser as r5_load_dds; the
//	skip is the caller's (no reduce_lod_texture_list or HeapPressureSkip() term), then the shared
//	retained-one-level clamp is applied.
ID3DBaseTexture* r5_load_dds_explicit_skip(LPCSTR name, u32 skip, u32& out_mem_usage)
{
	out_mem_usage = 0;
	string_path fname, fn;
	R5TexSource kind = R5TexSource::Asset;
	if (!r5_resolve_dds_path(name, fname, fn, &kind))
		return nullptr;

	IReader* file = FS.r_open(fn);
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: open failed for '%s'", fn);
		return nullptr;
	}
	const u32 original_mips = VK_TextureRegistry::PeekDDSMips(file->pointer(), file->length());
	const u32 max_skip = original_mips > 1 ? original_mips - 1 : 0;
	const u32 effective_skip = skip < max_skip ? skip : max_skip;
	// Explicit residency promotion opts out of target admission entirely (vkTexture.h contract): a manual
	// re-request already named its own skip and must not be second-guessed or host-deferred by the
	// load-time target the automatic controller reasons about on its own schedule.
	VkImage img = TexturesVK.CreateFromDDS(fname, file->pointer(), file->length(), out_mem_usage, effective_skip,
	                                       VK_TextureRegistry::EAdmission::Bypass);
	if (img)
		TexturesVK.SetSourceProvenance(img, r5_provenance_of(kind));
	FS.r_close(file);
	return (ID3DBaseTexture*)img;
}

//	Residency status; contract in vkSH_Texture.h. Opens the same resolved file r5_load_dds would, but only
//	asks VK_TextureRegistry::PeekDDSMips for the top-level mip count and never creates an image.
u32 r5_dds_original_mips(LPCSTR name)
{
	string_path fname, fn;
	if (!r5_resolve_dds_path(name, fname, fn))
		return 1;
	IReader* file = FS.r_open(fn);
	if (!file)
		return 1;
	const u32 mips = TexturesVK.PeekDDSMips(file->pointer(), file->length());
	FS.r_close(file);
	return mips ? mips : 1;
}

//	Runs on a textures_load_tasks worker, or synchronously from a caller that holds the texture. It never
//	touches `bind`: that delegate is render-thread state, and apply_load runs PostLoad() on the first bind
//	after bLoaded is published. Everything Load() writes is ordered before the release store of bLoaded
//	that ends each successful path.
void CTexture::Load()
{
	//	bLoaded is set at each completion point, not up front, and bLoading is part of the entry guard (R4
	//	holds the same contract). apply_load queues an evicted texture's reload off-thread, so an early
	//	bLoaded would let a bind between admission and upload see bLoaded true with pSurface still null:
	//	vkDraw stands that in with FallbackViewFor and reports '! VK slot ... with no surface'. Setting
	//	bLoaded at the exits, on the failure paths too, keeps the "never retry a broken texture on every
	//	apply" property.
	//	The check and the claim are one exchange: two threads reaching Load() (a loader worker and a
	//	synchronous caller) must not both see bLoading false and both run the load.
	if (flags.bLoaded || flags.bLoading.exchange(true, std::memory_order_acq_rel))
		return;
	//	A winner that published bLoaded and dropped bLoading between the check above and the claim leaves
	//	the claim ours on an already-loaded texture.
	if (flags.bLoaded)
	{
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	PROF_EVENT("CTexture::Load", PROF_CAT(Streaming));
#if XR_PROFILER_ENABLED
	ZoneText(cName.c_str(), strlen(cName.c_str()));
#endif

	// $user$ textures are engine-generated surfaces (render targets, video frames); there is nothing on
	// disk to open.
	if (0 == xr_strcmp(*cName, "$null") || strstr(*cName, "$user$"))
	{
		flags.bLoaded.store(true, std::memory_order_release);
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	string_path fname;
	xr_strcpy(fname, *cName);
	fix_texture_name(fname);

	// The animated-texture family is probed ahead of the plain DDS path, in dx10SH_Texture.cpp's order.
	string_path fn;

	// .seq: an optional "cycled" marker, an fps line, then one texture name per line (R4's parse). Every
	// frame becomes its own image and apply_seq swaps between them; keeping only the first frame would
	// freeze the menu cursor (ui\ui_ani_cursor) and every HUD indicator animation.
	if (FS.exist(fn, "$game_textures$", fname, ".seq"))
	{
		if (IReader* _fs = FS.r_open(fn))
		{
			string256 buffer;
			flags.seqCycles = FALSE;
			_fs->r_string(buffer, sizeof(buffer));
			if (0 == stricmp(buffer, "cycled"))
			{
				flags.seqCycles = TRUE;
				_fs->r_string(buffer, sizeof(buffer));
			}
			//	R4 divides by the parsed fps unguarded, so a blank or zero fps line faults there; here it
			//	freezes on one frame.
			const int fps = atoi(buffer);
			seqMSPF = (fps > 0) ? u32(1000 / fps) : 1000;

			u32 total = 0;
			while (!_fs->eof())
			{
				_fs->r_string(buffer, sizeof(buffer));
				_Trim(buffer);
				if (!buffer[0])
					continue;
				u32 mem = 0;
				if (VkImage frame = r5_load_dds(buffer, mem, m_vk_eager.load(std::memory_order_relaxed)))
				{
					seqDATA.push_back(frame);
					total += mem;
				}
			}
			FS.r_close(_fs);
			flags.MemoryUsage = total;
		}

		if (!seqDATA.empty())
		{
			//	Not surface_set and no AddRef: seqDATA holds the creation reference for every frame, and
			//	pSurface only ALIASES one of them (apply_seq rewrites it per frame). Unload drops the alias
			//	before releasing the list.
			invalidate_vk_view_cache();
			pSurface = seqDATA[0];
			desc_update();
		}
		flags.bLoaded.store(true, std::memory_order_release);
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	// .ogm: theora video. The decoder is the engine's; R5 supplies the image it decodes into (see
	// VK_TextureRegistry::CreateVideo).
	if (FS.exist(fn, "$game_textures$", fname, ".ogm"))
	{
		pTheora = xr_new<CTheoraSurface>();
		m_play_time = 0xFFFFFFFF;
		if (!pTheora->Load(fn))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated, "VK textures: '%s' is not a readable video stream", fn);
			xr_delete(pTheora);
		}
		else
		{
			//	Intro and outro clips stop on the last frame; everything else (menu backgrounds, panels)
			//	loops. Same test dx10 uses.
			const BOOL stop_at_end = (0 != strstr(cName.c_str(), "intro\\")) ||
				(0 != strstr(cName.c_str(), "outro\\"));
			pTheora->Play(!stop_at_end, Device.dwTimeContinual);

			//	Width(false) is the padded decode width, the row stride the decoder writes, so the image is
			//	that wide and the shader's texture coordinates cover the real Width(true) portion.
			const u32 w = pTheora->Width(false);
			const u32 h = pTheora->Height(false);
			VkImage img = TexturesVK.CreateVideo(fname, w, h);
			if (img)
			{
				invalidate_vk_view_cache();
				TexturesVK.Release(pSurface);
				pSurface = img;
				desc_update();
				flags.MemoryUsage = w * h * 4;
			}
			else
				xr_delete(pTheora);
		}

		flags.bLoaded.store(true, std::memory_order_release);
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	// .avi: the engine's own VFW decoder (tntQAVI.h), the same one R4 uses. It decodes into a per-frame
	// staging slice rather than a mapped texture (as theora does, for the same reason), and CreateVideo's
	// R8G8B8A8_UNORM image is byte-for-byte the format R4 gives an AVI texture.
	if (FS.exist(fn, "$game_textures$", fname, ".avi"))
	{
		pAVI = xr_new<CAviPlayerCustom>();
		if (!pAVI->Load(fn))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated, "VK textures: '%s' is not a readable AVI stream", fn);
			xr_delete(pAVI);
		}
		else
		{
			const u32 w = pAVI->m_dwWidth;
			const u32 h = pAVI->m_dwHeight;
			VkImage img = TexturesVK.CreateVideo(fname, w, h);
			if (img)
			{
				invalidate_vk_view_cache();
				TexturesVK.Release(pSurface);
				pSurface = img;
				desc_update();
				flags.MemoryUsage = w * h * 4;
			}
			else
				xr_delete(pAVI);
		}
		flags.bLoaded.store(true, std::memory_order_release);
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	// .gif: decoded by the engine's giflib wrapper (GIFResource.cpp) into RGBA frames, one image per frame,
	// through the shared CGIFAnimationPlayer (which has a USE_VK arm for the upload). Without this branch a
	// .gif would fall through to the DDS probe and resolve to the missing-texture stand-in.
	if (FS.exist(fn, "$game_textures$", fname, ".gif"))
	{
		gifPlayer = xr_new<CGIFAnimationPlayer>();
		if (!gifPlayer->Load(fn))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated, "VK textures: '%s' is not a readable GIF", fn);
			xr_delete(gifPlayer);
		}
		else
		{
			flags.MemoryUsage = gifPlayer->GetUsedMemory();
			gifPlayer->Play();
			//	Aliases a player-owned frame, like the .seq path above; Unload drops the alias before the
			//	player frees its images.
			if (const CGIFAnimationPlayer::Frame* f = gifPlayer->GetActiveFrame())
			{
				invalidate_vk_view_cache();
				pSurface = f->surface;
				desc_update();
			}
		}
		flags.bLoaded.store(true, std::memory_order_release);
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	//	A HUD model's texture (m_vk_eager) skips the park: the image is made here, on the loading thread,
	//	not at first bind on the render thread.
	if (s_texture_ram_first.load(std::memory_order_relaxed) && !m_vk_eager.load(std::memory_order_relaxed))
	{
		if (VK_TexturePayload* payload = r5_prepare_dds(fname))
		{
			const u32 payload_width = payload->desc.width;
			const u32 payload_height = payload->desc.height;
			const u32 payload_mips = payload->desc.mips;
			const u32 payload_layers = payload->desc.layers;
			r5_texture_retry_clear(this);
			desc.Width = payload_width;
			desc.Height = payload_height;
			desc.MipLevels = payload_mips;
			desc.ArraySize = payload_layers;
			desc_cache = nullptr;
			r5_ram_payload_prime();
			xr_vector<VK_TexturePayload*> victims;
			{
				xrCriticalSectionGuard guard(s_ram_payload_guard);
				r5_ram_payload_add_locked(this, *payload, victims);
				m_ram_payload = payload;
				flags.bLoaded.store(true, std::memory_order_release);
				flags.bLoading.store(false, std::memory_order_release);
			}
			r5_ram_payload_release_victims(victims);
			return;
		}

	}

	u32 mem = 0, content_skip = 0, total_skip = 0, original_mips = 0;
	VkImage img = r5_load_dds(fname, mem, m_vk_eager.load(std::memory_order_relaxed),
		&content_skip, &total_skip, &original_mips);
	if (img)
	{
		// Not surface_set: that AddRefs, and CreateFromDDS already handed us the creation reference. Assign
		// and update the description directly.
		invalidate_vk_view_cache();
		TexturesVK.Release(pSurface);
		pSurface = img;
		desc_update();
		flags.MemoryUsage = mem;
		//	The image exists now, so no marker or parked payload may outlive it. A bind's evicted-texture
		//	reload whose admission was dropped restores the marker (m_ram_state 2), and this task (the entry
		//	that blocked it) then loads directly (eager texture or RAM-first off); the stale marker would
		//	otherwise stay until Unload. Always under the guard, never a lock-free state check first: the
		//	restore decides on pSurface under this same guard, so one of the two orders always sees the other
		//	(a lock-free read here could miss a marker being restored just as the image above is published).
		VK_TexturePayload* stale = nullptr;
		{
			xrCriticalSectionGuard guard(s_ram_payload_guard);
			stale = m_ram_payload;
			m_ram_payload = nullptr;
			if (stale)
				r5_ram_payload_remove_locked(*stale);
			s_ram_evicted.erase(this);
			m_ram_state.store(0, std::memory_order_release);
		}
		xr_delete(stale);
		// Record content-requested vs. actually-resident skip on EVERY successful normal load, auto
		// controller on or off (see vkResidency.h on why the split exists and
		// r5_vk_residency_note_normal_load for the contract). `original_mips` came from r5_load_dds's
		// already-open blob, so there is no second file open under vkResidency.cpp's lock.
		r5_vk_residency_note_normal_load(this, content_skip, total_skip, original_mips);
		r5_texture_retry_clear(this);
		flags.bLoaded.store(true, std::memory_order_release);
		flags.bLoading.store(false, std::memory_order_release);
		return;
	}

	//	Failed image create (malformed/unreadable DDS, unsupported format, VMA allocation failure;
	//	r5_load_dds/CreateFromDDS already logged which): pSurface is left as it was (null on a first load,
	//	or the still-valid PREVIOUS surface on a reload an eviction pass forced), so a valid surface is
	//	never dropped on failure. bLoaded stays FALSE (unlike every other exit above) so apply_load keeps
	//	treating this as evicted; `bind` is left as it is, since apply_load ignores it while bLoaded is
	//	false. r5_texture_retry_note_failure schedules the next admission window, so the re-admit is bounded
	//	instead of happening on every bind.
	r5_texture_retry_note_failure(this);
	flags.bLoading = false;
}

void CTexture::Unload()
{
	//	Mark this texture Unloading and cancel any in-flight vk_residency build FIRST, before anything below
	//	touches pSurface/pTheora/pAVI/seqDATA/gifPlayer. Held for the rest of this function
	//	(r5_vk_residency_unload_end at the tail) so a NEW request cannot be admitted for this texture while
	//	it is mid-unload, however early that request's own (unguarded) eligibility read landed (see the
	//	SVkResidency comment in vkResidency.h/SH_Texture.h).
	r5_vk_residency_unload_begin(this);

	// Wait out an in-flight load before touching anything Load() reads, as DX's Unload does; otherwise a
	// worker mid-Load()/PostLoad() could see pTheora/pAVI/gifPlayer xr_delete'd and seqDATA cleared. This
	// cannot deadlock: VK's Load() reaches no resource-manager entry point (no _CreateTexture /
	// Device.Resources / DEV-> call in this file), so the worker never needs creationGuard to finish and
	// clear bLoading, and the only lock order in play is creationGuard -> texture-registry m_guard, which
	// has no inverse; DX spins under the identical guard in the identical place.
	// r5_texture_task_pending extends the wait to a task ADMITTED but not yet dequeued (flags.bLoading is
	// set by Load() itself, not by admission), which routinely happens with no global stop/resume bracket
	// (the per-frame stale-texture eviction sweep calls Unload() directly). It takes only
	// vkResourceManager_Resources.cpp's own admission lock, never creationGuard, and nothing under that
	// lock calls back in, so the same lock-order argument holds.
	// r5_vk_residency_task_pending extends the wait to an in-flight vk_residency worker: its read of
	// t->surface_get_raw() (r5_vk_residency_build, vkResidency.cpp) is the same class of cross-thread
	// pSurface access as Load()'s worker.
	while (flags.bLoading || r5_texture_task_pending(this) || r5_vk_residency_task_pending(this))
		SwitchToThread();
	//	CLAIM m_ram_materializing rather than only wait for it to read 0: a bind-time materialisation
	//	(surface_get_for_bind_impl) starting between a plain wait and the teardown below would publish a
	//	fresh pSurface into a texture this Unload is dismantling. Both evictors reach this body
	//	(CResourceManager::EvictStalledTextures and the residency controller's emergency cold-eviction), so
	//	the claim is what makes them cooperate with a concurrent bind. Released at the tail; nothing below
	//	re-enters the materialisation path.
	ram_materializing_claim(m_ram_materializing);
	//	A bind's evicted-texture reload holds this claim while it admits a load task, and that admission can
	//	land after the wait above passed. The claim now excludes any further one, so this second wait drains
	//	the last task before teardown starts. Load() never takes the claim, so waiting on it here cannot
	//	deadlock.
	while (flags.bLoading || r5_texture_task_pending(this))
		SwitchToThread();
	VK_TexturePayload* payload = nullptr;
	{
		xrCriticalSectionGuard guard(s_ram_payload_guard);
		payload = m_ram_payload;
		m_ram_payload = nullptr;
		if (payload)
			r5_ram_payload_remove_locked(*payload);
		s_ram_evicted.erase(this);
		m_ram_state.store(0, std::memory_order_release);
	}
	xr_delete(payload);

	xr_delete(pTheora);
	xr_delete(pAVI);

	//	pSurface ALIASES a frame owned by seqDATA or by the gif player whenever one of those is live
	//	(apply_seq / apply_gif repoint it every frame), so releasing it here as well as through the owner is
	//	a double free. Drop the alias first and let the owner free it, as R4's Unload does by nulling
	//	pSurface inside its seqDATA block (dx10SH_Texture.cpp). The view cache goes first, before the alias
	//	is dropped and before any surface is released, so nothing can resolve a view of a freed image.
	invalidate_vk_view_cache();
	if (!seqDATA.empty() || gifPlayer)
		pSurface = nullptr;

	for (ID3DBaseTexture*& s : seqDATA)
		TexturesVK.Release(s);
	seqDATA.clear();
	xr_delete(gifPlayer);

	TexturesVK.Release(pSurface);
	pSurface = nullptr;

	flags.bLoaded = FALSE;
	desc_cache = nullptr;
	desc.Width = 0;
	desc.Height = 0;
	desc.MipLevels = 0;
	desc.ArraySize = 0;
	bind = xr_make_delegate(this, &CTexture::apply_load);

	//	Retry state: a texture reloaded after this Unload (a fresh Load() off apply_load/_CreateTexture)
	//	starts its own backoff clean rather than inheriting an unrelated earlier failure's attempt count.
	r5_texture_retry_clear(this);

	ram_materializing_release(m_ram_materializing);

	//	Clear the Unloading marker set at the top: a request landing after this point re-validates
	//	flags.bLoaded/pSurface fresh, like any other texture vk_residency has not touched.

	r5_vk_residency_unload_end(this);
}

void CTexture::video_Play(BOOL looped, u32 _time)
{
	if (pTheora)
		pTheora->Play(looped, (0xFFFFFFFF == _time) ? Device.dwTimeContinual : _time);
}

void CTexture::video_Pause(BOOL state)
{
	if (pTheora)
		pTheora->Pause(state);
}

void CTexture::video_Stop()
{
	if (pTheora)
		pTheora->Stop();
}

BOOL CTexture::video_IsPlaying()
{
	return pTheora ? pTheora->IsPlaying() : FALSE;
}
