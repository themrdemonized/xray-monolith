#include "stdafx.h"
#pragma hdrstop

#include "TextureResidency.h"
#include "TextureStreaming.h"

#if defined(USE_DX11)

#include "ResourceManager.h"
#include "dxRenderDeviceRender.h"
#include "xrRender_console.h"
#include "../../xrCore/tex_load_context.h"
#include "../../xrEngine/IGame_Level.h"

namespace
{
std::atomic<u32> s_render_thread_id{0};

// Textures that stay legacy whatever the scopes say, by name. "$..." covers $user$ aliases and render targets and $null.
// LUTs are created by ColorMapManager at render time, outside every class scope, so no
// rule here needs to catch them. Sequences, gifs and video are found by Load() instead.
const LPCSTR always_legacy_prefixes[] =
{
	"ui\\",
	"ui/",
	"fx\\fx_noise",
	"fx\\blue_noise",
	"shaders\\noise\\",
	"shaders\\gasmasks\\mask_noise",
};

bool always_legacy(LPCSTR name)
{
	if (!name || !name[0] || name[0] == '$')
		return true;
	for (LPCSTR prefix : always_legacy_prefixes)
	{
		if (0 == _strnicmp(name, prefix, xr_strlen(prefix)))
			return true;
	}
	return false;
}

bool class_enabled(u8 res_class)
{
	switch (res_class)
	{
	case trc_weather: return ps_r__tex_res_weather != 0;
	case trc_weapon: return ps_r__tex_res_weapon != 0;
	case trc_character: return ps_r__tex_res_character != 0;
	case trc_level: return ps_r__tex_res_level != 0;
	default: return false;
	}
}

// The inventory object (weapon) and character classes' in-class scopes (spawn, hud,
// prefetch: many wpn\ textures are requested only by prefetch and never bound, so a
// texture created under one and looked up under another must stay in the class)
bool item_scope(u16 innermost)
{
	return innermost == tlc_spawn || innermost == tlc_hud || innermost == tlc_prefetch;
}

// The class folder lists: top-level texture folders per class, from
// gamedata/configs/tex_residency.ltx ([weapon] and [character], key folders). Modpacks
// extend them with DLTX (mod_tex_residency_<name>.ltx, ">folders = ..."). A missing file
// or section keeps the built-in vanilla Anomaly default. Read once, before the first
// texture is classed, and never changed after.
struct class_folder_lists
{
	// Inventory objects: weapons, their attachments and items (cvar r__tex_res_weapon)
	xr_vector<xr_string> weapon;
	// Character models: stalkers, outfits, heads, mutants (cvar r__tex_res_character)
	xr_vector<xr_string> character;
};

void read_class_folders(CInifile* ini, LPCSTR section, LPCSTR fallback, xr_vector<xr_string>& folders, LPCSTR& source)
{
	LPCSTR list = fallback;
	source = "built-in";
	if (ini && ini->section_exist(section) && ini->line_exist(section, "folders"))
	{
		list = ini->r_string(section, "folders");
		source = "tex_residency.ltx";
	}
	const int count = list ? _GetItemCount(list) : 0;
	string256 item;
	for (int i = 0; i < count; ++i)
	{
		_GetItem(list, i, item, sizeof(item));
		xr_string folder = _Trim(item);
		// Accept "wpn", "wpn\" and "wpn/"
		while (!folder.empty() && (folder.back() == '\\' || folder.back() == '/'))
			folder.pop_back();
		if (!folder.empty())
			folders.push_back(folder);
	}
}

void log_class_folders(LPCSTR name, const xr_vector<xr_string>& folders, LPCSTR source)
{
	xr_string joined;
	for (const xr_string& folder : folders)
	{
		if (!joined.empty())
			joined += ", ";
		joined += folder;
	}
	Msg("* [TexRes] %s folders (%s): %s", name, source, joined.empty() ? "none" : joined.c_str());
}

const class_folder_lists& class_folders()
{
	// A function-local static: initialized once, thread-safe
	static const class_folder_lists lists = []
	{
		class_folder_lists result;
		string_path path;
		CInifile* ini = nullptr;
		if (FS.exist(path, "$game_config$", "tex_residency.ltx"))
			ini = xr_new<CInifile>(path, TRUE, TRUE, FALSE);
		else
			Msg("* [TexRes] tex_residency.ltx not found, using the built-in class folders");
		LPCSTR weapon_source, character_source;
		read_class_folders(ini, "weapon", "wpn", result.weapon, weapon_source);
		read_class_folders(ini, "character", "act", result.character, character_source);
		xr_delete(ini);
		log_class_folders("inventory object (weapon)", result.weapon, weapon_source);
		log_class_folders("character", result.character, character_source);
		return result;
	}();
	return lists;
}

// Whether name's top-level folder is one of folders. A bump (*_bump, *_bump#) is named
// after its base texture, so it follows the base's folder.
bool in_folders(LPCSTR name, const xr_vector<xr_string>& folders)
{
	for (const xr_string& folder : folders)
	{
		const size_t len = folder.size();
		if (0 == _strnicmp(name, folder.c_str(), len) && (name[len] == '\\' || name[len] == '/'))
			return true;
	}
	return false;
}

// The class a texture created with this innermost scope and name joins, before the
// always-legacy test
u8 class_for(u16 innermost, LPCSTR name)
{
	// weather: any path, because the weather .ltx files name the textures
	if (innermost == tlc_weather)
		return trc_weather;
	if (!item_scope(innermost))
		return trc_legacy;
	const class_folder_lists& folders = class_folders();
	if (in_folders(name, folders.weapon))
		return trc_weapon;
	if (in_folders(name, folders.character))
		return trc_character;
	return trc_legacy;
}

// Whether a lookup from this innermost scope keeps a texture in its class (the merge rule)
bool scope_in_class(u8 res_class, u16 innermost)
{
	switch (res_class)
	{
	case trc_weather: return innermost == tlc_weather;
	case trc_weapon:
	case trc_character: return item_scope(innermost);
	// Moving objects that draw with a level texture report their demand too
	case trc_level: return item_scope(innermost) || innermost == tlc_level_load;
	default: return false;
	}
}

u32 res_age_frames(u8 res_class)
{
	switch (res_class)
	{
	case trc_weather: return u32(ps_r__tex_res_weather_age);
	case trc_weapon: return u32(ps_r__tex_res_weapon_age);
	case trc_character: return u32(ps_r__tex_res_character_age);
	default: return u32(-1);
	}
}
} // namespace

void res_class_assign(CTexture* T, u16 innermost)
{
	// Lazy particles: an attribute beside the class, so the texture stays legacy
	if (ps_r__tex_res_lazy_particles && innermost == tlc_particles && !always_legacy(T->cName.c_str()))
		T->res_lazy_particle.store(true, std::memory_order_relaxed);
	const u8 res_class = class_for(innermost, T->cName.c_str());
	if (res_class == trc_legacy || always_legacy(T->cName.c_str()))
		return;
	T->res_class.store(res_class, std::memory_order_relaxed);
}

void res_class_lookup(CTexture* T, u16 innermost)
{
	// The merge rule for lazy particles: a lookup from any other scope ends the laziness;
	// one never loaded is queued now, as it would have been without it
	if (innermost != tlc_particles && T->res_lazy_particle.exchange(false, std::memory_order_relaxed) &&
		ps_r__tex_res_lazy_particles && !T->loaded_once && RDEVICE.b_is_Ready)
		texture_load_queue(T);
	const u8 res_class = T->res_class.load(std::memory_order_relaxed);
	if (res_class == trc_legacy || scope_in_class(res_class, innermost))
		return;
	const bool was_lazy = res_class_lazy(T);
	T->res_class.store(trc_legacy, std::memory_order_relaxed);
	T->res_create_lod.store(0xFF, std::memory_order_relaxed);
	const bool was_deferred = T->res_level_deferred.load(std::memory_order_relaxed) && !T->loaded_once;
	if (was_deferred)
		res_stream_forget_deferred(T);
	// A texture left unloaded only because its class was lazy is loaded now,
	// as it would have been had it been legacy from the start
	if ((was_lazy || was_deferred) && !T->loaded_once && RDEVICE.b_is_Ready)
		texture_load_queue(T);
	// Legacy textures are at their normal resolution. One created at the floor
	// (or demoted) is promoted to its normal lod now, not at its next Apply(). A swap
	// already loading or waiting is left; Apply() catches it after that swap.
	const u8 normal_lod = T->res_normal_lod.load(std::memory_order_relaxed);
	if (T->is_loaded() && T->res_loaded_lod.load(std::memory_order_relaxed) > normal_lod)
		texture_swap_queue(T, normal_lod, tlp_now);
}

bool res_class_lazy(const CTexture* T)
{
	// A floor-mode class is created at the floor instead (floor creation)
	const u8 res_class = res_effective_class(T);
	return ps_r__tex_res_lazy != 0 && res_class != trc_legacy && res_class != trc_level && res_floor_lod(T) < 0;
}

bool res_lazy_particle(const CTexture* T)
{
	return ps_r__tex_res_lazy_particles != 0 && T->res_lazy_particle.load(std::memory_order_relaxed);
}

int res_floor_lod(const CTexture* T)
{
	// Mode 1 is floor, 0 evict
	switch (res_effective_class(T))
	{
	case trc_weapon: return ps_r__tex_res_weapon_mode ? _min(_max(ps_r__tex_res_weapon_floor, 1), 4) : -1;
	case trc_character:
		return ps_r__tex_res_character_mode ? _min(_max(ps_r__tex_res_character_floor, 1), 4) : -1;
	default: return -1;
	}
}

bool res_floor_eligible(const CTexture* T, int floor)
{
	// Sequences, gifs, video, cubemaps and volumes never take the plain 2D path; a file
	// whose loads skip fewer than floor mips (max_lod: never the last mip, never a
	// block-compressed top under 4x4) can't drop floor of them
	return floor > 0 && T->res_plain_2d.load(std::memory_order_relaxed) && T->mips_full && int(T->max_lod) >= floor;
}

u8 res_effective_class(const CTexture* T)
{
	const u8 res_class = T->res_class.load(std::memory_order_relaxed);
	return class_enabled(res_class) ? res_class : u8(trc_legacy);
}

bool res_any_class_enabled()
{
	return ps_r__tex_res_weather != 0 || ps_r__tex_res_weapon != 0 || ps_r__tex_res_character != 0 ||
		ps_r__tex_res_level != 0;
}

void res_update_tagging()
{
	// Lazy particles need the particles scope
	g_tex_res_tagging = (res_any_class_enabled() || ps_r__tex_res_lazy_particles != 0) ? 1 : 0;
	res_stream_on_changed();
}

bool res_always_legacy_name(LPCSTR name)
{
	return always_legacy(name);
}

void res_pin(CTexture* T, res_pin_kind kind)
{
	T->res_pins.fetch_add(1, std::memory_order_relaxed);
	// Pinning an unloaded texture means it is needed now
	if (kind == rpk_hard)
		res_prefetch(T, tlp_now);
}

void res_unpin(CTexture* T)
{
	const u16 previous = T->res_pins.fetch_sub(1, std::memory_order_relaxed);
	VERIFY(previous > 0);
	// Aged from here: a weather texture that was current a moment ago is never Apply'd
	// (the sky alias draws it), so its bound frame would otherwise be stale
	if (previous == 1)
		T->bound_frame.store(Device.dwFrame, std::memory_order_relaxed);
}

void res_prefetch(CTexture* T, texture_load_priority priority)
{
	// As _CreateTexture: nothing is queued before the device is ready
	if (!T || T->is_loaded() || !RDEVICE.b_is_Ready)
		return;
	T->res_stamp_arrival.store(true, std::memory_order_relaxed);
	texture_load_queue(T, priority);
}

ref_texture res_prefetch(LPCSTR name, texture_load_priority priority)
{
	ref_texture T = dxRenderDeviceRender::Instance().Resources->_CreateTexture(name);
	res_prefetch(T._get(), priority);
	return T;
}

res_pin_guard::res_pin_guard(CTexture* T, res_pin_kind kind) : m_texture(T)
{
	if (T)
		res_pin(T, kind);
}

res_pin_guard::res_pin_guard(res_pin_guard&& other) noexcept : m_texture(other.m_texture)
{
	other.m_texture = nullptr;
}

res_pin_guard& res_pin_guard::operator=(res_pin_guard&& other) noexcept
{
	if (this != &other)
	{
		reset();
		m_texture = other.m_texture;
		other.m_texture = nullptr;
	}
	return *this;
}

void res_pin_guard::reset()
{
	// Unpin before dropping the reference, which may destroy the texture
	if (CTexture* T = m_texture._get())
		res_unpin(T);
	m_texture = nullptr;
}

void res_pin_set::pin(CTexture* T, res_pin_kind kind)
{
	if (!T)
		return;
	if (m_pins.find(T) == m_pins.end())
		m_pins.emplace(T, res_pin_guard(T, kind));
	else if (kind == rpk_hard)
		res_prefetch(T, tlp_now);
}

bool res_pin_set::unpin(CTexture* T)
{
	auto it = m_pins.find(T);
	if (it == m_pins.end())
		return false;
	m_pins.erase(it);
	return true;
}

static void res_pressure_tick(bool from_interval);

void res_mark_render_thread()
{
	s_render_thread_id.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

bool res_on_render_thread()
{
	return GetCurrentThreadId() == s_render_thread_id.load(std::memory_order_relaxed);
}

void res_pass()
{
	dxRenderDeviceRender::Instance().Resources->ResidencyPass();
	// The pressure pass at the normal interval, after the age pass
	res_pressure_tick(true);
}

void CResourceManager::ResidencyPass()
{
	if (!res_any_class_enabled() || !RDEVICE.b_is_Ready)
		return;

	const u32 cur_frame = RDEVICE.dwFrame;
	const u32 batch_size = u32(ps_r__tex_res_batch);
	static xr_string s_cursor;

	// Unload() runs under creationGuard, as in EvictStalledTextures(): _DeleteTexture
	// takes the same lock, so no texture is destroyed while it is being unloaded
	xrCriticalSectionGuard guard(creationGuard);

	map_Texture::iterator I;
	if (s_cursor.empty())
	{
		I = m_textures.begin();
	}
	else
	{
		I = m_textures.lower_bound(s_cursor.c_str());
		if (I == m_textures.end())
			I = m_textures.begin();
	}

	u32 scanned = 0;
	for (; I != m_textures.end() && scanned < batch_size; ++I, ++scanned)
	{
		CTexture* tex = I->second;
		// Refcount is ignored: the class owner decides, through pins and bound frames
		const u8 res_class = res_effective_class(tex);
		// Demand decides for level textures, not age
		if (res_class == trc_legacy || res_class == trc_level)
			continue;
		if (!tex->is_loaded())
			continue;
		if (tex->res_pinned())
			continue;
		if (cur_frame - tex->bound_frame.load(std::memory_order_relaxed) < res_age_frames(res_class))
			continue;
		// Floor mode: demote instead of unloading. Ineligible textures fall
		// back to evict below.
		const int floor = res_floor_lod(tex);
		if (floor >= 0 && res_floor_eligible(tex, floor))
		{
			// Already at or below the floor (texture_lod may skip as much)
			if (tex->res_loaded_lod.load(std::memory_order_relaxed) >= floor ||
				tex->res_normal_lod.load(std::memory_order_relaxed) >= floor)
				continue;
			// Hysteresis: not within r__tex_res_promote_hold frames of a promotion
			if (cur_frame - tex->res_promote_frame.load(std::memory_order_relaxed) < u32(ps_r__tex_res_promote_hold))
				continue;
			if (tex->res_pending_state.load(std::memory_order_relaxed) != tps_none)
				continue;
			texture_swap_queue(tex, u8(floor), tlp_background);
			continue;
		}
		tex->Unload();
	}

	s_cursor = (I != m_textures.end()) ? xr_string(I->first) : xr_string();
}

// ---------------------------------------------------------------------------------
// Budget trigger and event hints
// ---------------------------------------------------------------------------------

extern ENGINE_API BOOL g_appLoaded;
extern bool IsMainMenuActive();

namespace
{
std::atomic<u64> s_resident_bytes{0};

enum pressure_band : u8
{
	pb_off,			// r__tex_res_budget 0, or no level
	pb_no_dxgi,		// no budget to compare against: pressure mode never starts
	pb_below,		// at or below the target: age rules only
	pb_target,		// between the target and budget_hi: passes at the normal interval
	pb_hi			// above budget_hi: a pass every frame
};

// Everything below is touched on the render thread only, except where noted.
u64 s_baseline = 0;
bool s_baseline_valid = false;
u32 s_menu_frames = 0;

u64 s_budget = 0;			// the last budget read
u64 s_usage = 0;
u64 s_pressure = 0;			// resident bytes + baseline at the last pass
u8 s_band = pb_off;
u32 s_level_epoch = 0;		// bumped by res_level_load_start()

// Once the class textures can't bring pressure to the target, passes stop for the rest
// of the level (logged once), until pressure drops to the target or the level changes
bool s_blocked = false;
u32 s_blocked_epoch = u32(-1);

// The spill warning: DXGI usage within 3% of the budget while the resident total grows
bool s_spill_episode = false;
bool s_spill_warned = false;
u64 s_spill_start_bytes = 0;
u32 s_spill_warnings = 0;
u32 s_spill_last_log_ms = 0;

// Hints can come from any thread. Under s_hint_lock.
xrCriticalSection s_hint_lock;
bool s_hint_pending = false;	// from another thread, runs at the next frame
u32 s_last_hint_frame = 0;
bool s_hint_ran = false;
u32 s_arrival_hint_epoch = u32(-1);

constexpr u64 mb = 1024ull * 1024ull;

u64 baseline_bytes()
{
	if (ps_r__tex_res_baseline_mb > 0)
		return u64(ps_r__tex_res_baseline_mb) * mb;
	return s_baseline_valid ? s_baseline : 0;
}

// Samples the baseline: DXGI usage minus the resident texture bytes. Once per session.
void measure_baseline(LPCSTR source)
{
	if (s_baseline_valid)
		return;
	u64 budget, usage;
	if (!HW.QueryVideoMemory(budget, usage))
		return;
	const u64 textures = res_resident_bytes();
	s_baseline = usage > textures ? usage - textures : 0;
	s_baseline_valid = true;
	Msg("* [TexRes] budget baseline (%s): usage %llu MB, textures %llu MB, baseline %llu MB, budget %llu MB", source,
		usage / mb, textures / mb, s_baseline / mb, budget / mb);
}

// Reads the budget. False without DXGI.
bool read_budget()
{
	u64 budget, usage;
	if (!HW.QueryVideoMemory(budget, usage))
		return false;
	s_budget = budget;
	s_usage = usage;
	return budget != 0;
}

u64 band_bytes(int percent)
{
	return s_budget / 100 * u64(percent);
}

u64 target_bytes()
{
	return band_bytes(ps_r__tex_res_budget_target);
}

u64 hi_bytes()
{
	// Kept above the target whatever the cvars say
	return band_bytes(_max(ps_r__tex_res_budget_hi, ps_r__tex_res_budget_target + 1));
}

u8 band_for(u64 pressure)
{
	if (pressure > hi_bytes())
		return pb_hi;
	if (pressure > target_bytes())
		return pb_target;
	return pb_below;
}

void spill_check()
{
	const u64 resident = res_resident_bytes();
	const bool near_budget = s_usage * 100 >= s_budget * 97;
	if (!near_budget)
	{
		s_spill_episode = false;
		return;
	}
	if (!s_spill_episode)
	{
		s_spill_episode = true;
		s_spill_warned = false;
		s_spill_start_bytes = resident;
		return;
	}
	// The textures keep growing while DXGI usage sits at the budget: the growth is going
	// to memory DXGI doesn't count
	if (s_spill_warned || resident < s_spill_start_bytes + 64 * mb)
		return;
	s_spill_warned = true;
	++s_spill_warnings;
	const u32 now = Device.dwTimeGlobal;
	if (s_spill_warnings == 1 || now - s_spill_last_log_ms >= 30000)
	{
		s_spill_last_log_ms = now;
		Msg("! [TexRes] spill suspected: usage %llu of %llu MB budget, flat, while textures grew +%llu MB",
			s_usage / mb, s_budget / mb, (resident - s_spill_start_bytes) / mb);
	}
}

bool budget_active()
{
	return ps_r__tex_res_budget != 0 && g_pGameLevel && RDEVICE.b_is_Ready;
}

// One pressure pass (or none): reads the budget, works out the band and, when it calls
// for it, frees class textures down towards the target
void pressure_tick(bool from_interval)
{
	if (!budget_active())
	{
		s_band = pb_off;
		res_stream_level_bias_set(0);
		return;
	}
	if (!read_budget())
	{
		s_band = pb_no_dxgi;
		res_stream_level_bias_set(0);
		return;
	}
	// No sample yet (budget turned on in a level reached without a menu or loading
	// screen sample): the level itself is the last resort
	if (!s_baseline_valid && ps_r__tex_res_baseline_mb <= 0)
		measure_baseline("in_level");
	spill_check();

	s_pressure = res_resident_bytes() + baseline_bytes();
	s_band = band_for(s_pressure);
	if (s_blocked && (s_band == pb_below || s_blocked_epoch != s_level_epoch))
		s_blocked = false;
	if (s_band == pb_below)
	{
		// The level bias goes back one step once what that would load again fits well under
		// the target, so it does not push the total over it
		const int bias = res_stream_level_bias();
		if (from_interval && bias > 0 && res_stream_level_bias_settled())
		{
			const u64 margin = band_bytes(ps_r__tex_stream_bias_headroom);
			const u64 limit = target_bytes() > margin ? target_bytes() - margin : 0;
			if (s_pressure + res_stream_level_growth(bias - 1) <= limit)
				res_stream_level_bias_set(bias - 1);
		}
		return;
	}
	// Between the target and budget_hi only at the normal interval; above it every frame
	if (s_band == pb_target && !from_interval)
		return;
	// Class textures alone couldn't get there: only the interval passes look again
	if (s_blocked && !from_interval)
		return;

	res_pressure_pass_args args;
	args.need = s_pressure - target_bytes();
	args.hi_need = s_pressure > hi_bytes() ? s_pressure - hi_bytes() : 0;
	args.cap = u32(ps_r__tex_res_pressure_batch);
	args.min_age = u32(ps_r__tex_res_min_age);
	dxRenderDeviceRender::Instance().Resources->ResidencyPressurePass(args);

	// Nothing else is left: every level texture gets one more mip less than it asks for
	if (ps_r__tex_res_level && args.need_left && args.level_spent &&
		res_stream_level_bias() < 2 && res_stream_level_bias_settled())
		res_stream_level_bias_set(res_stream_level_bias() + 1);

	if (args.exhausted)
	{
		if (!s_blocked && s_blocked_epoch != s_level_epoch)
		{
			Msg("! [TexRes] pressure: class textures can't reach the target (%llu of %llu MB, target %llu MB); "
				"%llu MB more needed, legacy holds %llu MB. Pressure passes stop until it drops or the level changes.",
				s_pressure / mb, s_budget / mb, target_bytes() / mb,
				(args.need - std::min(args.need, args.inflight + args.demoted_bytes + args.evicted_bytes)) / mb,
				args.legacy_bytes / mb);
		}
		s_blocked = true;
		s_blocked_epoch = s_level_epoch;
	}
}

// Runs a hint now (render thread)
void run_hint()
{
	const u32 frame = RDEVICE.dwFrame;
	const bool merge = s_hint_ran && frame - s_last_hint_frame < u32(ps_r__tex_res_hint_age);
	if (merge)
		return;
	s_hint_ran = true;
	s_last_hint_frame = frame;

	res_pressure_pass_args args;
	args.need = u64(-1);
	args.cap = u32(ps_r__tex_res_hint_batch);
	args.min_age = u32(ps_r__tex_res_hint_age);
	args.demote_only = true;
	dxRenderDeviceRender::Instance().Resources->ResidencyPressurePass(args);
}
} // namespace

static void res_pressure_tick(bool from_interval)
{
	pressure_tick(from_interval);
}

void res_bytes_track(CTexture* T, u32 bytes)
{
	const u32 previous = T->res_counted_bytes.exchange(bytes, std::memory_order_acq_rel);
	if (bytes >= previous)
		s_resident_bytes.fetch_add(bytes - previous, std::memory_order_relaxed);
	else
		s_resident_bytes.fetch_sub(previous - bytes, std::memory_order_relaxed);
}

u64 res_resident_bytes()
{
	return s_resident_bytes.load(std::memory_order_relaxed);
}

void res_frame()
{
	// Every frame, whether or not the scene is drawn, so its time limit holds
	res_settle_tick();

	if (!RDEVICE.b_is_Ready)
		return;
	// The baseline: the main menu, up for a moment with no level, once per session
	if (!s_baseline_valid && !g_pGameLevel && g_appLoaded && IsMainMenuActive())
	{
		if (++s_menu_frames >= 60)
			measure_baseline("main_menu");
	}
	else
		s_menu_frames = 0;

	// Hints that came from other threads
	bool pending;
	{
		xrCriticalSectionGuard guard(s_hint_lock);
		pending = s_hint_pending;
		s_hint_pending = false;
	}
	if (pending && budget_active())
		run_hint();

	// Above budget_hi: a pass every frame. Checked against the last budget read, so
	// entering the band between interval passes is caught too.
	if (!budget_active() || !s_budget)
		return;
	if (s_band == pb_hi || res_resident_bytes() + baseline_bytes() > hi_bytes())
		pressure_tick(false);
}

void res_level_load_start()
{
	++s_level_epoch;
	s_blocked = false;
	// The main menu was skipped (a save loaded from the command line): the first loading
	// screen, before the level's textures upload
	if (!s_baseline_valid && RDEVICE.b_is_Ready)
		measure_baseline("loading_screen");
}

void res_pressure_hint(LPCSTR reason)
{
	if (!ps_r__tex_res_budget)
		return;
	{
		xrCriticalSectionGuard guard(s_hint_lock);
		// Many spawns make up one arrival: only the first of a level counts
		if (reason && 0 == xr_strcmp(reason, "arrival_spawn"))
		{
			if (s_arrival_hint_epoch == s_level_epoch)
				return;
			s_arrival_hint_epoch = s_level_epoch;
		}
		if (!res_on_render_thread())
		{
			s_hint_pending = true;
			return;
		}
	}
	if (budget_active())
		run_hint();
}

void CResourceManager::ResidencyPressurePass(res_pressure_pass_args& args)
{
	if (!RDEVICE.b_is_Ready)
		return;
	const u32 cur_frame = RDEVICE.dwFrame;
	struct candidate
	{
		CTexture* texture;
		u32 bound_frame;
		u32 saving;
		u8 floor;
	};
	// In this order: level textures finer than their demand reduced to it, floor-mode
	// textures reduced to the floor (they stay bindable), weather unloaded, then weapon and
	// character textures already at the floor or not eligible for it unloaded
	enum { tier_level, tier_demote, tier_weather, tier_floor, tier_count };
	xr_vector<candidate> tiers[tier_count];

	// Unload() runs under creationGuard, as in ResidencyPass()
	xrCriticalSectionGuard guard(creationGuard);
	args.level_spent = true;
	for (auto& it : m_textures)
	{
		CTexture* tex = it.second;
		const u8 res_class = res_effective_class(tex);
		if (!tex->is_loaded())
			continue;
		if (res_class == trc_legacy)
		{
			args.legacy_bytes += tex->res_counted_bytes.load(std::memory_order_relaxed);
			continue;
		}
		// A pressure demotion in flight counts as freed; its saving is dropped once the
		// swap has landed or been released
		if (tex->res_pending_state.load(std::memory_order_relaxed) != tps_none)
		{
			args.inflight += tex->res_pressure_saving;
			if (res_class == trc_level && tex->res_pressure_saving)
				args.level_spent = false;
			continue;
		}
		tex->res_pressure_saving = 0;
		// No age limit here. What a level texture needs only the bias can free, so it counts
		// as legacy. Not in hints, whose demand is for the place being left.
		if (res_class == trc_level)
		{
			u8 target;
			u32 saving;
			if (!args.demote_only && res_stream_level_excess(tex, target, saving))
			{
				tiers[tier_level].push_back({tex, tex->bound_frame.load(std::memory_order_relaxed), saving, target});
				args.level_spent = false;
			}
			else
				args.legacy_bytes += tex->res_counted_bytes.load(std::memory_order_relaxed);
			continue;
		}
		if (tex->res_pinned())
			continue;
		const u32 bound = tex->bound_frame.load(std::memory_order_relaxed);
		if (cur_frame - bound < args.min_age)
			continue;
		// A staging copy not drawn yet has no video memory to give
		const u32 bytes = tex->res_counted_bytes.load(std::memory_order_relaxed);
		if (!bytes)
			continue;
		const int floor = res_floor_lod(tex);
		const u8 loaded_lod = tex->res_loaded_lod.load(std::memory_order_relaxed);
		if (floor >= 0 && res_floor_eligible(tex, floor) && loaded_lod < floor &&
			tex->res_normal_lod.load(std::memory_order_relaxed) < floor &&
			loaded_lod != tex->res_promote_futile.load(std::memory_order_relaxed))
		{
			// Each mip level dropped leaves about a quarter
			const u32 kept = bytes >> (2 * (floor - loaded_lod));
			tiers[tier_demote].push_back({tex, bound, bytes - kept, u8(floor)});
			continue;
		}
		if (args.demote_only)
			continue;
		tiers[res_class == trc_weather ? tier_weather : tier_floor].push_back({tex, bound, bytes, 0});
	}

	u64 need = args.need > args.inflight ? args.need - args.inflight : 0;
	u32 acted = 0;
	bool floor_kept = false;
	for (u32 tier = 0; tier < tier_count && need && acted < args.cap; ++tier)
	{
		xr_vector<candidate>& list = tiers[tier];
		// Level textures are mostly in view, so the largest saving first. The others by age.
		if (tier == tier_level)
			std::sort(list.begin(), list.end(), [](const candidate& a, const candidate& b) { return a.saving > b.saving; });
		else
			std::sort(list.begin(), list.end(),
				[cur_frame](const candidate& a, const candidate& b) { return cur_frame - a.bound_frame > cur_frame - b.bound_frame; });
		// The last tier only runs when it finishes the job: what the others freed, the
		// demotions in flight and what it could evict in this pass must together bring
		// pressure below budget_hi. Otherwise its textures stay resident.
		if (tier == tier_floor)
		{
			const u64 freed = args.inflight + args.demoted_bytes + args.evicted_bytes;
			u64 potential = 0;
			u32 slots = args.cap - acted;
			for (const candidate& c : list)
			{
				if (!slots--)
					break;
				potential += c.saving;
			}
			if (freed >= args.hi_need || freed + potential < args.hi_need)
			{
				floor_kept = true;
				break;
			}
		}
		for (const candidate& c : list)
		{
			if (!need || acted >= args.cap)
				break;
			if (tier <= tier_demote)
			{
				if (!texture_swap_queue(c.texture, c.floor, tlp_soon))
					continue;
				c.texture->res_pressure_saving = c.saving;
				args.demoted_bytes += c.saving;
			}
			else
			{
				c.texture->Unload();
				if (c.texture->is_loaded())
					continue;
				if (tier == tier_weather)
					args.evicted_bytes += c.saving;
			}
			++acted;
			need = need > c.saving ? need - c.saving : 0;
		}
	}
	args.need_left = need;
	// Out of candidates with bytes still to free. Not when the last tier was skipped
	// because the others already got below budget_hi.
	const bool below_hi = args.inflight + args.demoted_bytes + args.evicted_bytes >= args.hi_need;
	args.exhausted = need != 0 && acted < args.cap && args.need != u64(-1) && !(floor_kept && below_hi);
}

#endif
