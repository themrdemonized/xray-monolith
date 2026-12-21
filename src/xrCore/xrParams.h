#pragma once

enum class ECoreParams : u8
{
	// Core
	auto_load_arch,
	overlaypath,
	nolog,
	build,
	ebuild,
	mem_debug,

	// Engine
	xclsx,
	no_center_screen,
	dxdebug,
	perfhud_hack,
	nes_texture_storing,
	noprefetch,
	demomode,
	nosound,
	r2,
	r4,

	// Render
	nocolormap,
	skinw,
	disasm,
	nonvs,
	tsh,
	noshadows,
	ss_tga,
	no_occq,
	nodistort,

	// Game
	use_callstack,
	debug_ge,
	
	// API
	renderdoc,
	rdoc_refall,
	rdoc_cmdlists,

	// Anomaly
	no_dialog_header,
	game_designer,
	r4_dev,
	no_bump_mode1,
	no_bump_mode2,
	noramtex,
	nodf24,
	r4xx,
	smap1536,
	smap2048,
	smap2560,
	smap3072,
	smap4096,
	bug,
	sunfilter,
	sjitter,
	depth16,
	mt_cdb,
	pure_alloc,
	memo,
	x86,
	editor,
	tune,
	dbg,
	dbgdev,
	ltx,
	r2a,
	slowdown,
	slowdown2x,
	dbgact,
	dbgbullet,
	nointro,
	skiplogo,
	designer,
	netsim,
	dump_traffic,
	nojit,
	_g,
	break_on_assert,
	prefetch_sounds,
	keep_lua,
	_60hz,
	dxgi_old,
	dxgi_dbg,
	gloss,
	start,
	load,
	psp,
	ignore_save_incompatibility,
	sound_constant_speed,
	savescreenshots,
	lua_studio,
	clear_cs_constants,

    //.peak volumetrics
    volumetric1,
    volumetric2,
    volumetric4,
};

namespace xrParams {
	void LoadParams();

	// A flag is a whitespace-delimited command-line token that starts with one or more dashes. Names compare
	// case-insensitively with '-' and '_' interchangeable, so -dxgi-dbg, --dxgi_dbg and -DXGI_DBG are one flag.
	// Quoted spans never split a token.

	// True when the exact token -name (any number of leading dashes) is present.
	XRCORE_API bool HasFlag(LPCSTR name);

	// Value of the first occurrence of -name that carries one: `-name val`, `-name=val`, either with a quoted
	// value. A bare -name followed by another flag has no value and is skipped. Truncates to cap - 1 characters.
	XRCORE_API bool GetFlagValue(LPCSTR name, char* out, size_t cap);
}
