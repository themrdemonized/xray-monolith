#pragma once

// Texture residency classes. DX11 only.
// A class groups textures with one owner that knows when they are needed; each class
// has its own enable cvar, all off by default. With every class off, nothing here acts:
// every texture's effective class is legacy and the frame clock handles it as before.

#if defined(USE_DX11)

#include "ResourceManager.h"

// Residency classes, stored in CTexture::res_class
enum texture_res_class : u8
{
	trc_legacy = 0, // the frame clock (r__tex_evict_*) decides, as for every texture before
	trc_weather,
	trc_weapon, // weapons, attachments and items
	trc_character,
	trc_level, // drawn by the static level (TextureStreaming.h)
	trc_count
};

// _CreateTexture, under creationGuard, while tagging is on. innermost is the innermost
// scope at the call (tex_load_context).
// assign: a texture just created joins the class whose rule it passes, or stays legacy.
void res_class_assign(CTexture* T, u16 innermost);
// lookup (the merge rule): a cache hit from outside the class's in-class scopes moves
// the texture to legacy for good
void res_class_lookup(CTexture* T, u16 innermost);

// The texture's class if that class's enable cvar is on, otherwise trc_legacy
u8 res_effective_class(const CTexture* T);
// The effective class is not legacy and r__tex_res_lazy is on. Such a texture
// is not loaded at creation or by DeferredUpload, only on demand.
bool res_class_lazy(const CTexture* T);
// Lazy particles: T was created under the particles scope while r__tex_res_lazy_particles
// was on, no other scope has looked it up since, and the cvar is still on. Not loaded at
// creation or by DeferredUpload; apply_unloaded() queues it at tlp_now.
bool res_lazy_particle(const CTexture* T);
// Either kind of lazy: not loaded at creation or by DeferredUpload
IC bool res_lazy(const CTexture* T) { return res_class_lazy(T) || res_lazy_particle(T); }
// Mip-floor mode. The floor (top mips skipped) of the texture's effective
// class if that class is in floor mode, otherwise -1. Load() creates the texture at it.
int res_floor_lod(const CTexture* T);
// Floor mode can demote T to floor: the last Load() took the plain 2D path (not a
// sequence, gif, video, cubemap or volume) and the file has at least floor + 1 mips.
// Otherwise the texture falls back to evict.
bool res_floor_eligible(const CTexture* T, int floor);

// True when any class enable cvar is on (and so g_tex_res_tagging is set)
bool res_any_class_enabled();
// Recomputes g_tex_res_tagging from the cvars
void res_update_tagging();
// Names that stay legacy whatever the scopes say ($ aliases, ui\, noise)
bool res_always_legacy_name(LPCSTR name);

// ---------------------------------------------------------------------------------
// Pin and hint API
// ---------------------------------------------------------------------------------

// While a texture's pin count is above zero, no class policy unloads it. res_unpin
// writes bound_frame when the count drops to zero, so the texture ages from the moment
// it stopped being pinned. The count is shared by both kinds; the kind only decides
// what pinning does to a texture that isn't loaded.
enum res_pin_kind : u8
{
	// Needed now: an unloaded texture is queued at tlp_now (res_prefetch)
	rpk_hard,
	// Only protects from eviction, queues nothing. For a texture its owner queues
	// itself, at its own time: the weather successors, pinned a full keyframe early
	// and queued by the lead time.
	rpk_hold
};
void res_pin(CTexture* T, res_pin_kind kind);
void res_unpin(CTexture* T);

// Asks for a texture ahead of time. Queues it if it isn't loaded (when the device
// is ready), or moves it up if it is already waiting at a lower priority. The load
// writes bound_frame when it completes, so the texture ages from its arrival.
void res_prefetch(CTexture* T, texture_load_priority priority);
// By name: creates the texture (under the caller's load scope) and prefetches it.
ref_texture res_prefetch(LPCSTR name, texture_load_priority priority);

// One pin, released when the guard is destroyed or reset, so a destroyed owner can't
// leak a pin. Holds a reference, so the texture outlives the pin.
class res_pin_guard
{
public:
	res_pin_guard() = default;
	res_pin_guard(CTexture* T, res_pin_kind kind);
	~res_pin_guard() { reset(); }
	res_pin_guard(res_pin_guard&& other) noexcept;
	res_pin_guard& operator=(res_pin_guard&& other) noexcept;
	res_pin_guard(const res_pin_guard&) = delete;
	res_pin_guard& operator=(const res_pin_guard&) = delete;

	void reset();
	CTexture* get() const { return m_texture._get(); }

private:
	ref_texture m_texture;
};

// An owner's pins: each texture pinned once however often it is asked for, looked up by
// hash (owners such as the budget pass and the weapon and character classes pin far
// more textures than weather). Everything left is unpinned when the set is destroyed.
class res_pin_set
{
public:
	// Pins T once for this owner. rpk_hard also queues it at tlp_now if it isn't loaded,
	// whether or not this owner already held it.
	void pin(CTexture* T, res_pin_kind kind);
	// Returns whether this owner held T
	bool unpin(CTexture* T);
	bool contains(const CTexture* T) const { return m_pins.find(const_cast<CTexture*>(T)) != m_pins.end(); }
	u32 size() const { return u32(m_pins.size()); }
	void clear() { m_pins.clear(); }
	// Unpins every texture keep(T) is false for
	template <typename Keep>
	void retain(Keep keep)
	{
		for (auto it = m_pins.begin(); it != m_pins.end();)
		{
			if (keep(it->first))
				++it;
			else
				it = m_pins.erase(it);
		}
	}

private:
	xr_unordered_map<CTexture*, res_pin_guard> m_pins;
};

void res_mark_render_thread();
bool res_on_render_thread();

// ---------------------------------------------------------------------------------
// Budget trigger and event hints
// ---------------------------------------------------------------------------------

// Sets T's share of the video memory total: its MemoryUsage once its surface is on the GPU
// or a swap changes it, 0 for a staging copy not drawn yet and when the surface goes
void res_bytes_track(CTexture* T, u32 bytes);
// Bytes of the textures in video memory, the memory DXGI reports. Kept by res_bytes_track().
u64 res_resident_bytes();

// Render thread, every frame (dxRenderDeviceRender::Begin): the main menu baseline
// sample, hints queued from other threads, and the per-frame pressure pass above
// r__tex_res_budget_hi
void res_frame();
// IGame_Level::Load(), before the level's textures: a new level for the once-per-level
// rules, and the baseline sample if the main menu never gave one
void res_level_load_start();
// A predictable VRAM spike is about to happen (teleport, level change, arrival spawn
// burst, a script's fast travel): one immediate pass demotes floor-mode class textures
// not pinned and not bound within r__tex_res_hint_age frames. Nothing with
// r__tex_res_budget 0. From another thread it runs at the render thread's next frame.
void res_pressure_hint(LPCSTR reason);

// What CResourceManager::ResidencyPressurePass() is asked to do, and what it did
struct res_pressure_pass_args
{
	// In: bytes to free (estimated; demotions free theirs when the swap lands), the most
	// textures to act on, the age floor in frames, and whether only demotions are allowed
	// (event hints)
	u64 need = 0;
	u32 cap = 0;
	u32 min_age = 0;
	bool demote_only = false;
	// Out
	u64 inflight = 0;		// expected savings of pressure demotions still in flight
	u64 demoted_bytes = 0;	// expected savings of the demotions queued now
	u64 evicted_bytes = 0;	// weather
	u64 legacy_bytes = 0;	// resident legacy bytes, untouchable here
	// In: what must be freed to bring pressure below budget_hi. The last tier runs only
	// when the others can't free it (0: it never runs).
	u64 hi_need = 0;
	bool exhausted = false;	// ran out of candidates before freeing need
	bool level_spent = false;	// no level texture can or is about to give anything more
	u64 need_left = 0;
};

// The class policy pass (CResourceManager::ResidencyPass). Render thread, in the frame
// clock's slot, every r__tex_res_interval frames.
void res_pass();

#endif
