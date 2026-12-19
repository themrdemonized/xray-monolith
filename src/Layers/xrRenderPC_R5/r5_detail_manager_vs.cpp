// r5_detail_manager_vs.cpp : the detail-object draw path under USE_VK.
// Counterpart of xrRenderDX10/dx10DetailManager_VS.cpp, the same way
// vkResourceManager_Resources.cpp is the counterpart of its dx10 file. The
// geometry half (hw_Load_Geom / hw_Unload) is shared and stays in
// xrRender/DetailManager_VS.cpp; only what talks to the backend lives here.
//
// Differences from the dx10 file, all of them things R5 does not have rather than choices:
//   - apply_lmaterial IS called after the element bind, matching the dx10 twin: details pack the G-buffer material word
//     from L_material.w.
//   - the GENERAL (non-shadow-pass) is_sector_visible reject that dx10 applies to every instance has a counterpart here:
//     GMBase is never populated on R5 (no DSGraphManager walk), so the port reads the camera's own TraverseSectors result,
//     m_camera_sector_frustums (the same reject render_scene_static's admission test applies to statics), seeded at
//     pLastSector as GMBase.traverse is on dx10. See hw_Render_dump for the check. The PHASE_SMAP-scoped light_sector_visible
//     reject has one too (see that field's comment in DetailManager.h). The per-slot HOM test in the shared visibility walk
//     is separately live on R5.
//   - no PHASE_SMAP arm of its own: r5_smap.cpp's r5_render_spot_smap_detail sets fade_distance/light_position/light_range
//     and calls hw_Render(nullptr) from inside render_spot_smap's PHASE_SMAP scope, so this file draws the grass/detail
//     caster for shadowed spot lights. `L` is always null: no light instance is built for R5. The `fade_distance <= -1`
//     branch further down is NOT that reject: it shrinks the blade and drops it once the size reaches zero, by a hardcoded
//     0.005 coefficient against XZ distance only, regardless of the light's range, as dx10 hw_Render_dump's shadow cutoff does.
//     The DX11-equivalent reject (3D distance_to_sqr against the light's range, `continue` per instance,
//     matching dx10 hw_Render_dump's range/sector reject, which is not `#if RENDER==R_R2`-gated - that ifdef guards only the
//     other, non-DX10/DX11/VK copy in DetailManager_VS.cpp) is the separate PHASE_SMAP-gated block next to the fade branch,
//     driven off light_position/light_range and applied only to light passes (fade_distance == -1), not the sun cascade.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRenderVK/vkConstantRing.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRender/DetailManager.h"
#include "r5_vk_demand.h"

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"

//	_mm_prefetch, for the instance walk in hw_Render_dump. DetailManager.cpp
//	pulls the same header in for the same reason.
#include <xmmintrin.h>

// Wind state of the previous frame, for motion vectors. Same file-scope shape
// the dx10 path uses.
static u32 prev_frame = -1;
static float prev_time = 0;
static Fvector4 prev_dir1 = {0, 0, 0}, prev_dir2 = {0, 0, 0};

const int quant = 16384;

//	One element of the `uniform float2x4 array[61]` the r3 detail shaders read when USE_DX11 is not defined: row 0 is
//	{hpb, scale}, row 1 is {pos, hemi}. Same layout as InstanceDataDX10 in dx10DetailManager_VS.cpp. R5 compiles
//	with -Zpr, so a float2x4 element is two consecutive float4 rows.
namespace
{
struct DetailInstanceRows
{
	Fvector hpb;
	float scale;
	Fvector pos;
	float hemi;
};
static_assert(sizeof(DetailInstanceRows) == 32, "a detail instance must occupy two float4 rows");

//	One element of the `StructuredBuffer<InstanceData> detail_buffer` the r3 detail shaders read under USE_DX11. Same
//	layout as InstanceData in dx10DetailManager_VS.cpp.
struct DetailInstance
{
	Fvector hpb;
	float scale;
	Fvector pos;
	float hemi;
	Fvector4 exdata; // terrain normal, alpha
};
static_assert(sizeof(DetailInstance) == 48, "must match InstanceData in the detail shaders");

//	The instanced blades of one dump: one block of the constant ring holding every object's run back to back. Each object
//	draws its run by first instance, so the buffer the shaders read stays the same from the first object to the last.
struct DetailInstanceBlock
{
	VkBuffer buffer = VK_NULL_HANDLE;
	u32 offset = 0;
	u32 count = 0; // blades; zero until the block is allocated
};
} // namespace

static float GoToValue(float& current, float go_to)
{
	//	dx10DetailManager_VS.cpp's GoToValue exactly: 1x fTimeDelta step per frame,
	//	snapped to go_to (not just zero-returned) once the remaining delta is
	//	inside that one step. The prior body here scaled the rate by 3x and
	//	never wrote `current`, which both sped the fade up 3x against R4 and
	//	left the final ~1-frame's worth of diff permanently unresolved (alpha
	//	asymptotically approaches alpha_target but never reaches it exactly).
	float diff = _abs(current - go_to);

	float r_value = Device.fTimeDelta;

	if (diff - r_value <= 0)
	{
		current = go_to;
		return 0;
	}

	return current < go_to ? r_value : -r_value;
}

// Every per-draw constant in the dump below is looked up by name, not through a
// resolved handle, and that is deliberate: the draw loop binds a different
// element on every object and pass, so the lookup has to re-resolve against
// whatever table is currently bound. An R_constant records an offset inside one
// specific table, so a handle resolved off details\set would write at the wrong
// place once a per-object detail shader is bound. (The hwc_* members are the
// DX9 path's; dx10 resolves them and then never uses them in its dump.)
//
// The cost of by-name is that a miss is silent. On R4 those tables come from
// the D3D reflection of a shader compiled from the same HLSL, so a miss is not
// a thing that happens. On R5 they come from SPIR-V reflection of DXC
// output, where a constant the compiler folded away, or one that landed in a
// differently-named block, simply is not there - and the failure mode is grass
// drawn with a zero transform, i.e. no grass, no error and nothing from the
// validation layer. So the first element R5 binds for details reports every
// name it did or did not find.
//
// One Msg per constant, and c_str() checked before it is passed anywhere, so
// the report can never itself be the fault: an empty name is the interesting
// finding rather than a null handed to a string function.
static void report_constant(shared_str& n)
{
	LPCSTR name = n.c_str();
	//	get_c answers null both for "no table bound" and "name not in it", which
	//	is the same outcome for every setter below, so one word covers both.
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"[DETAILS] %s = %s", name ? name : "<empty>", (name && RCache.get_c(n)) ? "ok" : "MISSING");
}

//	R4 walks S->E[i]->passes[0]->constants unguarded, and on DX11 that is safe:
//	a shader that failed to compile never gets this far. On R5 an element whose
//	single pass failed to build leaves an empty pass list behind, so the same
//	three dereferences are three ways to take the process down during a level
//	load. The table is optional here anyway - the draw path sets constants by
//	name off the bound element, not through these refs - so a missing one is
//	worth a log line, not a crash.
static R_constant_table* detail_ctable(ref_shader& S, u32 element)
{
	if (!S || !S->E[element] || S->E[element]->passes.empty())
		return nullptr;
	return &*S->E[element]->passes[0]->constants;
}

void CDetailManager::hw_Load_Shaders()
{
	// Create shader to access constant storage
	ref_shader S;
	S.create("details\\set");

	R_constant_table* T0 = detail_ctable(S, 0);
	R_constant_table* T1 = detail_ctable(S, 1);
	if (T0)
	{
		hwc_consts = T0->get("consts");
		hwc_wave = T0->get("wave");
		hwc_wind = T0->get("dir2D");
		hwc_array = T0->get("array");
	}
	if (T1)
	{
		hwc_s_consts = T1->get("consts");
		hwc_s_xform = T1->get("xform");
		hwc_s_array = T1->get("array");
	}

	// Checked at load rather than at first draw: if details\set itself reflects
	// none of these, no detail object's shader will either, and the log says so
	// before a single frame of missing grass has been blamed on the geometry.
	if (!T0 || !T1)
	{
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"[DETAILS] details\\set has no usable %s element - "
			    "the detail shader did not build",
			    T0 ? "still (E[1])" : "wave (E[0])");
	}
	if (RenderDebug::Enabled())
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"[DETAILS] details\\set constants - wave(consts %s, wave %s, dir2D %s, array %s), "
		    "still(consts %s, xform %s, array %s)",
		    hwc_consts ? "ok" : "MISSING", hwc_wave ? "ok" : "MISSING",
		    hwc_wind ? "ok" : "MISSING", hwc_array ? "ok" : "MISSING",
		    hwc_s_consts ? "ok" : "MISSING", hwc_s_xform ? "ok" : "MISSING",
		    hwc_s_array ? "ok" : "MISSING");

	//	How the detail objects' own shaders take their blades (DetailManager.h, hw_batched). The first `array` found sets
	//	the layout the batched buffer is built for; hw_Render_dump skips and names a pass that declares the other one.
	hw_batched = false;
	hw_array_rows = 2;
	u32 passes = 0, instanced = 0;
	for (const CDetail* D : objects)
	{
		for (u32 lod = 0; D->shader && lod < 2; ++lod)
		{
			const ShaderElement* E = D->shader->E[lod]._get();
			if (!E)
				continue;
			for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
			{
				R_constant_table* T = E->passes[iPass]->constants._get();
				if (!T)
					continue;
				++passes;
				if (T->get("detail_buffer"))
				{
					++instanced;
					continue;
				}
				const ref_constant A = T->get("array");
				if (A && !hw_batched)
				{
					hw_batched = true;
					hw_array_rows = hw_array_rows_of(*A);
				}
			}
		}
	}
	if (hw_batched)
		Msg("* [DETAILS] %u of %u detail shader passes instanced, the rest batched with %u rows per blade", instanced,
		    passes, hw_array_rows);
	else
		Msg("* [DETAILS] %u of %u detail shader passes instanced", instanced, passes);
}

//	Detail census. Device.Statistic->RenderDUMP_DT_Count (see hw_Render's comment for where it resets, and hw_Render_dump's
//	PHASE_SMAP early-return) is NOT a per-frame total on either backend: it is whatever the LAST hw_Render() episode of the
//	frame left behind, and that is almost always a per-light PHASE_SMAP shadow pass, not the scene pass (r4_R_render.cpp's
//	render_lights(LP_pending) runs last; R5's phase_accumulate per-light loop runs after render_scene_smap). Under PHASE_SMAP
//	the Still dump (var_id 0) early-returns before touching the counter on both backends (`if (phase == PHASE_SMAP && var_id ==
//	0) return;`), so only the two wave variants contribute, and the backends differ in how much of that survives:
//	dx10DetailManager_VS.cpp resets `= 0` INSIDE hw_Render_dump, once PER dump call, so only the second wave dump survives;
//	this file resets once per hw_Render episode, before all three dumps, so both wave variants survive, summed. Same shadow
//	pass, same admitted set, ~2x the displayed count, unrelated to how much grass is drawn. This census tracks the TRUE
//	per-frame total (every episode, every variant, never reset mid-frame) alongside the same phase/variant split the two
//	resets differ on, so one log line shows whether a frame's gap is this artifact or a larger admitted list. Fed from
//	hw_Render_dump's two `Device.Statistic->RenderDUMP_DT_Count +=` sites.
struct SDetailCensusFrame
{
	u32 frame = 0xffffffff;
	u32 episodes = 0; // hw_Render() calls this frame
	u32 episodes_smap = 0; // ...of those, called with RImplementation.phase == PHASE_SMAP
	u32 instances[2][3] = {}; // [0]=PHASE_NORMAL,[1]=PHASE_SMAP ; [var_id 0=still,1=wave0,2=wave1]
	u32 batches[2] = {}; // same phase split, summed across variants
};
static SDetailCensusFrame s_detail_census; // accumulating: the frame in progress
static SDetailCensusFrame s_detail_census_closed; // snapshot: the last fully-closed frame

void CDetailManager::hw_Render(light* L)
{
	PROF_EVENT("CDetailManager::hw_Render");

	//	Census bookkeeping: frame-boundary snapshot + ~1 Hz throttled log. See
	//	the census struct's own comment (just above this function) for what
	//	this proves. File-local throttle rather than r5.h's r5_throttled
	//	helper: pulling that in would forward-declare a symbol this file
	//	does not otherwise depend on, for one counter (vkDraw.cpp already
	//	does that for its own reasons - this file has none).
	if (RenderDebug::Enabled())
	{
		if (Device.dwFrame != s_detail_census.frame)
		{
			s_detail_census_closed = s_detail_census;
			s_detail_census = SDetailCensusFrame();
			s_detail_census.frame = Device.dwFrame;

			static u32 s_census_last = 0;
			if (s_detail_census_closed.frame != 0xffffffff && RenderDebug::Throttled(s_census_last, 1000))
			{
				const u32 scene_total = s_detail_census_closed.instances[0][0] +
				                        s_detail_census_closed.instances[0][1] +
				                        s_detail_census_closed.instances[0][2];
				const u32 smap_total = s_detail_census_closed.instances[1][0] +
				                       s_detail_census_closed.instances[1][1] +
				                       s_detail_census_closed.instances[1][2];
				//	Read BEFORE this episode's own reset below touches it: this is
				//	exactly the value an overlay/-dxdebug capture would have shown
				//	for the frame that just closed - the "displayed DT_CNT" this
				//	whole census exists to explain.
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK detail census: frame %u closed - %u episodes (%u smap) | TRUE total %u instances, "
				    "%u batches | scene %u (still %u/wave0 %u/wave1 %u) | smap %u (still %u/wave0 %u/wave1 "
				    "%u) | displayed DT_CNT %u (last episode+dump only - see this file's reset comment above)",
				    s_detail_census_closed.frame, s_detail_census_closed.episodes,
				    s_detail_census_closed.episodes_smap, scene_total + smap_total,
				    s_detail_census_closed.batches[0] + s_detail_census_closed.batches[1],
				    scene_total, s_detail_census_closed.instances[0][0], s_detail_census_closed.instances[0][1],
				    s_detail_census_closed.instances[0][2],
				    smap_total, s_detail_census_closed.instances[1][0], s_detail_census_closed.instances[1][1],
				    s_detail_census_closed.instances[1][2],
				    Device.Statistic->RenderDUMP_DT_Count);
			}
		}
		++s_detail_census.episodes;
		if (RImplementation.phase == CRender::PHASE_SMAP)
			++s_detail_census.episodes_smap;
	}

	// Render-prepare
	//	Update timer
	//	Can't use Device.fTimeDelta since it is smoothed! Don't know why, but smoothed value looks more choppy!
	float fDelta = Device.fTimeGlobal - m_global_time_old;
	if ((fDelta < 0) || (fDelta > 1)) fDelta = 0.03f;
	m_global_time_old = Device.fTimeGlobal;

	m_time_rot_1 += (PI_MUL_2 * fDelta / swing_current.rot1);
	m_time_rot_2 += (PI_MUL_2 * fDelta / swing_current.rot2);
	m_time_pos += fDelta * swing_current.speed;

	float tm_rot1 = m_time_rot_1;
	float tm_rot2 = m_time_rot_2;

	Fvector4 dir1, dir2;
	dir1.set(_sin(tm_rot1), 0, _cos(tm_rot1), 0).normalize().mul(swing_current.amp1);
	dir2.set(_sin(tm_rot2), 0, _cos(tm_rot2), 0).normalize().mul(swing_current.amp2);

	//	Geometry is bound per pass in hw_Render_dump: the batched buffer or the object's own mesh.
	RCache.set_CullMode(CULL_NONE);
	RCache.set_xform_world(Fidentity);

	//	Zeroed once per hw_Render episode, not per dump. hw_Render_dump runs
	//	three times a frame (wave0, wave1, still), so a per-dump reset would
	//	discard what the previous two counted and the DT_Vis/Cnt overlay would
	//	only ever show the still-LOD's instances - a third of the grass, which
	//	reads as the detail load being small. This is the number compared
	//	against D3D11, so it has to mean "instances drawn
	//	this frame". dx10DetailManager_VS.cpp resets per dump instead; that
	//	file owns its own counter.
	Device.Statistic->RenderDUMP_DT_Count = 0;

	float scale = 1.f / float(quant);
	Fvector4 wave, prev_wave;
	Fvector4 consts;

	// Wave0
	consts.set(scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient);
	wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos);
	prev_wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, prev_time);
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir1, prev_wave.div(PI_MUL_2), prev_dir1, 1, 0, L);

	// Wave1
	wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos);
	prev_wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, prev_time);
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 2, 0, L);

	// Still
	consts.set(scale, scale, scale, 1.f);
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 0, 1, L);

	if (prev_frame != Device.dwFrame)
	{
		prev_frame = Device.dwFrame;

		// Prev Frame swing time
		prev_time = m_time_pos;

		// Prev frame dir
		prev_dir1.set(dir1);
		prev_dir2.set(dir2);
	}

	RCache.set_CullMode(CULL_CCW);
}

//	Dedupe stamp: a (table, dump call) pair per table whose invariant set
//	(dump parameters, xform, grass_align, benders) hw_Render_dump has already
//	written during that call. Eight slots, round-robin; an evicted table only
//	costs a rewrite, never a wrong value.
struct SVkDetailInvariantStamp
{
	const R_constant_table* table;
	u32 call;
};
static SVkDetailInvariantStamp s_invariant_stamp[8];
static u32 s_invariant_next = 0;
static u32 s_dump_call = 0;

void CDetailManager::hw_Render_dump(const Fvector4& consts, const Fvector4& wave, const Fvector4& wind,
                                    const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id,
                                    light* L)
{
	if (RImplementation.phase == CRender::PHASE_SMAP && var_id == 0)
		return;

	//	Where the detail frame actually goes. DT_RENDER measures the whole of CDetailManager::Render (shared DetailManager.cpp);
	//	this narrows it to the dump and divides by batches. A batch is one draw: up to 61 blades for a shader that reads
	//	`array`, an object's whole run for one that reads `detail_buffer`.
	//
	//	No per-batch CTimer pair anywhere in this function, deliberately: CTimer::GetElapsed_sec brackets its arithmetic with
	//	FPU::m64r()/m24r() - two pipeline-serialising control-word writes - on top of two QueryPerformanceCounter calls. A
	//	grass-heavy view issues thousands of batches a frame, so a per-batch pair costs on the order of a millisecond of the frame
	//	it measures. Wall-clock throttled, no switch.
	static float s_t_dump = 0.f;
	static u32 s_batches = 0, s_last_dump_ms = 0;

	//	DT_RENDER submit-vs-fill split. Submit ticks bracket ONLY the two
	//	RCache.Render() call sites below - two raw CPU::QPC() reads per batch,
	//	never CTimer::GetElapsed_sec, for the reason the comment above this one
	//	gives. Fill is derived (total dump time minus submit), never separately
	//	timed, so the hot per-instance loop below carries zero added
	//	instrumentation cost. Gather is read from the existing DX-standard
	//	DetailManager.cpp timers (RenderDUMP_DT_VIS/DT_Cache - shared code,
	//	identical cost model on both backends) rather than re-measured here.
	static u64 s_probe_submit_ticks = 0;
	static u32 s_probe_items = 0;
	static u32 s_probe_batches = 0;
	//	Timer started only under -dxdebug: its result feeds nothing but the
	//	dxdebug-gated VK details log below, and Start() is a QPC read.
	CTimer t_total;
	if (RenderDebug::Enabled())
		t_total.Start();

	//	Function-local rather than file-scope, and that is not a style choice.
	//	g_pStringContainer is created at runtime, by xrMemory::_initialize, so
	//	any file-scope shared_str runs its constructor before the container
	//	exists. _set stores a null in that case rather than faulting, so the
	//	object is permanently empty and every lookup below misses in silence -
	//	which draws as grass with no transform, no error, no validation message.
	//	Linkage is irrelevant: this holds in a DLL exactly as in the exe. A local
	//	static initialises on first call, long after xrCore is up. Same reason
	//	dx10DetailManager_VS.cpp declares its copies inside this function.
	static shared_str strConsts("consts");
	static shared_str strWave("wave");
	static shared_str strDir2D("dir2D");
	static shared_str strArray("array");
	static shared_str strXForm("xform");

	// Vanilla grass/trees wind
	static shared_str strWavePrev("wave_prev");
	static shared_str strDir2DPrev("dir2D_prev");

	// Grass Benders
	static shared_str strPrevPos("benders_prevpos");
	static shared_str strPos("benders_pos");
	static shared_str strGrassSetup("benders_setup");

	static shared_str strExData("exdata");
	static shared_str strGrassAlign("grass_align");

	// Grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;
	Fvector4 player_pos = {0, 0, 0, 0};
	int BendersQty = _min(16, ps_ssfx_grass_interactive.y + 1);

	// Add Player?
	if (ps_ssfx_grass_interactive.x > 0)
		player_pos.set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);

	// Matrices and offsets
	u32 vOffset = 0;
	u32 iOffset = 0;

	vis_list& list = m_visibles[var_id];

	//	Once per dump: neither operand of the sector-visibility test below, nor light_sector_visible, is written anywhere
	//	reachable from this function during one hw_Render_dump call - pOutdoorSector/pLastSector only change in
	//	LoadSectors/UnloadSectors and once per frame in CRender::Calculate; m_camera_sector_frustums is only cleared+refilled by
	//	render_scene_static (a sibling top-level phase never called from here); light_sector_visible is a caller-set member,
	//	written only around the caller's own hw_Render(...) call sites (saved/restored there), never in this file. Both are
	//	hoisted once per dump/light instead of once per instance; the per-instance light-RANGE test, cleanup and offset-advancement
	//	below are unchanged.
	const bool sector_reject = RImplementation.pOutdoorSector != RImplementation.pLastSector &&
	    !RImplementation.m_camera_sector_frustums.is_reached(RImplementation.pOutdoorSector);
	const bool smap_light_visible = light_sector_visible;
	const bool smap_phase = RImplementation.phase == CRender::PHASE_SMAP;
	//	Both reject tests are per-dump constants, so when either holds EVERY
	//	instance of every object would `continue`: skip the pass loop (binds,
	//	constant maps, blade loop) outright. The per-object `vis.clear_not_free()`
	//	below still runs - skipping it would leave m_visibles pointing into the
	//	pool next frame.
	const bool skip_batches = sector_reject || (smap_phase && !smap_light_visible);
	const float light_range_sq = _sqr(light_range);
	//	Per-call identity for the invariant stamp. Keyed on the call, not on
	//	(table, var_id, frame): hw_Render runs several times a frame, and
	//	prev_wave/prev_wind change between those calls (prev_time advances at the
	//	end of each frame's first call), so a frame-keyed stamp would keep the
	//	first call's prev values for the rest of the frame.
	const u32 dump_call = ++s_dump_call;
	//	Hoisted out of the blade loop: fade_distance is not written by anything
	//	reachable from this dump, so the test is the same for every instance.
	const bool fade_by_light = fade_distance <= -1;

	//	Whether this dump draws the blade, and the factor its size is multiplied by. A shadow pass shrinks a blade with distance
	//	and drops it when the factor reaches zero, as the dx10 twin does; the scene pass draws it at its own size, so the
	//	factor is exactly 1 there.
	//	A shadow pass rejects by the light's range only when a light supplied a position, as the dx10 twin does only with a
	//	light pointer. Every light pass sets fade_distance to -1 and the sun cascade sets it to a non-negative distance, so
	//	fade_by_light tells them apart; the sun pass leaves light_position unset and must not read it. Past that, the pass
	//	fades by fade_distance: -1 means by distance to light_position, anything else past fade_distance. The sector tests
	//	that file makes per blade are the same for every blade here and sit in skip_batches. Only the scene pass steps the
	//	blade's alpha toward its target: the shadow passes run several times a frame and must not speed the fade up. Out of
	//	the shadow pass no fade applies.
	auto blade_visible = [&](SlotItem& Instance, float& fade_scale) -> bool
	{
		fade_scale = 1.f;
		if (smap_phase)
		{
			if (fade_by_light && Instance.pos.distance_to_sqr(light_position) >= light_range_sq)
				return false;

			if (fade_by_light)
				fade_scale -= Instance.pos.distance_to_xz_sqr(light_position) * 0.005f;
			else if (Instance.distance > fade_distance)
				fade_scale -= (Instance.distance - fade_distance) * 0.005f;
			if (fade_scale <= 0.f)
				return false;
		}
		//	A blade already at its target would get the same value written back; leave its cache line clean.
		else if (Instance.alpha != Instance.alpha_target)
			Instance.alpha += GoToValue(Instance.alpha, Instance.alpha_target);

		return Instance.alpha > 0;
	};

	//	One draw and its bookkeeping. The submit time is two raw QPC reads around the draw, under -dxdebug only, for the
	//	reason the note on s_probe_submit_ticks gives.
	auto submit = [&](u32 blades, u32 verts_per_blade, auto&& draw)
	{
		Device.Statistic->RenderDUMP_DT_Count += blades;
		const bool probe = RenderDebug::Enabled();
		const u64 probe_t0 = probe ? CPU::QPC() : 0;
		draw();
		if (probe)
		{
			s_probe_submit_ticks += CPU::QPC() - probe_t0;
			const u32 cp = smap_phase ? 1u : 0u;
			s_detail_census.instances[cp][var_id] += blades;
			++s_detail_census.batches[cp];
			++s_batches;
			s_probe_items += blades;
			++s_probe_batches;
		}
		RCache.stat.r.s_details.add(blades * verts_per_blade);
	};

	//	Detail textures reach the screen only through this function, so this is where their demand is stamped: before the
	//	clear below drops the visible list when grass shadows are off, which the scene pass would otherwise find empty. The
	//	three dumps of a frame (wave0, wave1, still) each see their own (var_id, lod_id) element and list, so every blade
	//	is stamped once. The shadow passes draw the same blades and add no demand of their own. SlotItem::distance is already
	//	squared, so the size proxy has the `radius^2 / distSQ` shape every other demand site uses.
	if (RImplementation.phase == CRender::PHASE_NORMAL && RImplementation.has_details() && psDeviceFlags.is(rsDetails))
	{
		for (u32 O = 0; O < objects.size(); ++O)
		{
			const CDetail* Object = objects[O];
			const ShaderElement* E = Object && Object->shader ? Object->shader->E[lod_id]._get() : nullptr;
			if (!E)
				continue;

			float max_ssa = 0.f;
			for (const SlotItemVec* items : list[O])
			{
				for (const SlotItem* item : *items)
				{
					if (item->distance <= 0.f)
						continue;
					const float r = Object->bv_sphere.R * item->scale;
					max_ssa = _max(max_ssa, (r * r) / item->distance);
				}
			}
			if (max_ssa <= 0.f)
				continue;

			for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
				r5_vk_demand_touch_pass(E->passes[iPass]._get(), max_ssa, 0, EVkDemandPath::Details);
		}
	}

	static shared_str strDetailBuffer("detail_buffer");
	DetailInstanceBlock block;
	bool batched_geom_bound = false;

	//	Every instanced object's blades are in the block before the first draw. A draw takes its own uniform block from the
	//	same ring, and when that lands on a full spill buffer the buffer holding the blades is retired and flushed on the spot,
	//	so a blade written after the first draw would never reach the device on a non-coherent heap. One allocation per dump
	//	also means a failed one is reported once, and the instanced objects of the dump are skipped; the objects that read
	//	`array` do not need the block.
	//
	//	The visible blades are staged in ordinary memory first, so the ring is asked for exactly the number that draw: a shadow
	//	pass culls most of the camera's blades, and a count taken before culling would reserve all of them. Staging also keeps
	//	blade_visible to one call per blade, which matters because outside the shadow pass it steps the blade's fade alpha.
	struct InstanceRun
	{
		u32 first, count; // instances, in the block
	};
	static xr_vector<InstanceRun> runs;
	static xr_vector<DetailInstance> staged;
	if (!skip_batches)
	{
		runs.assign(objects.size(), InstanceRun{0, 0});
		staged.clear();

		for (u32 O = 0; O < objects.size(); ++O)
		{
			VisibleSlotList& vis = list[O];
			const ShaderElement* E = objects[O]->shader ? objects[O]->shader->E[lod_id]._get() : nullptr;
			if (vis.empty() || !E)
				continue;

			bool instanced = false;
			for (u32 iPass = 0; !instanced && iPass < E->passes.size(); ++iPass)
			{
				R_constant_table* T = E->passes[iPass]->constants._get();
				instanced = T && T->get(strDetailBuffer);
			}
			if (!instanced)
				continue;

			const u32 first = u32(staged.size());
			for (const SlotItemVec* items : vis)
			{
				const size_t count = items->size();
				for (size_t i = 0; i < count; ++i)
				{
					//	The items are pointers into a pool, so the next ones are fetched by hand (see the batched loop).
					if (count - i > 4)
						_mm_prefetch((const char*)(*items)[i + 4], _MM_HINT_T0);

					SlotItem& Instance = *(*items)[i];
					float fade_scale;
					if (!blade_visible(Instance, fade_scale))
						continue;

					DetailInstance& d = staged.emplace_back();
					d.hpb = Instance.hpb;
					d.scale = Instance.scale_calculated * fade_scale;
					d.pos = Instance.pos;
					d.hemi = Instance.c_hemi;
					d.exdata.set(Instance.normal.x, Instance.normal.y, Instance.normal.z, Instance.alpha);
				}
			}
			runs[O] = {first, u32(staged.size()) - first};
		}

		if (!staged.empty())
		{
			void* rows = ConstantRingVK.Alloc(VkDeviceSize(staged.size()) * sizeof(DetailInstance), block.offset, block.buffer);
			if (rows)
			{
				//	One sequential pass over write-combined memory.
				memcpy(rows, staged.data(), staged.size() * sizeof(DetailInstance));
				block.count = u32(staged.size());
			}
		}

		if (!block.count)
			runs.assign(objects.size(), InstanceRun{0, 0});
	}

	// Iterate
	for (u32 O = 0; O < objects.size(); O++)
	{
		CDetail& Object = *objects[O];
		VisibleSlotList& vis = list[O];
		if (!vis.empty())
		{
			//	A detail whose shader never produced this LOD element cannot
			//	draw. The visible list is still cleared below and the VB/IB
			//	offsets still advance at the bottom of the loop, so one broken
			//	detail shader costs its own grass and nothing else's.
			ShaderElement* E = Object.shader ? Object.shader->E[lod_id]._get() : nullptr;
			//	DX11 dereferences this element unguarded, so it is never null
			//	there - a null here is R5 failing to build something R4 built,
			//	and it costs exactly this model's grass everywhere it grows.
			//	Patchy detail that moves with the view looks identical to
			//	culling from the outside, so count it rather than infer it.
			if (!E)
			{
				static u32 reported = 0;
				//	dxdebug MUST short-circuit first, same reason as
				//	r5_report_gap (vkLog.cpp): ++reported spends this
				//	topic's budget, so evaluating it while un-instrumented
				//	would burn all 4 slots on ordinary play before a
				//	-dxdebug run ever gets to see one.
				if (RenderDebug::Enabled() && reported < 4)
				{
					++reported;
					RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"[DETAILS] model %u has no element %u - its grass never draws",
					    O, lod_id);
				}
			}
			for (u32 iPass = 0; E && !skip_batches && iPass < E->passes.size(); ++iPass)
			{
				RCache.set_Element(E, iPass);
				//	Same call the dx10 detail manager makes after its bind:
				//	without it the grass packs whatever material the previous
				//	walker applied.
				RImplementation.apply_lmaterial();
				//	Probed here rather than at shader load because this is the
				//	element the constants actually go to; details\set reflecting
				//	a name says nothing about what a detail shader reflected.
				//	Same dxdebug-first ordering as the reported-count guard
				//	above: constants_reported is this topic's one-shot budget.
				static bool constants_reported = false;
				if (RenderDebug::Enabled() && !constants_reported)
				{
					constants_reported = true;
					report_constant(strConsts);
					report_constant(strWave);
					report_constant(strDir2D);
					report_constant(strArray);
					report_constant(strXForm);
					report_constant(strWavePrev);
					report_constant(strDir2DPrev);
					report_constant(strPrevPos);
					report_constant(strPos);
					report_constant(strGrassSetup);
					report_constant(strExData);
					report_constant(strGrassAlign);
				}

				//	The dump parameters, xform, grass_align and the benders are
				//	identical for every object and pass of this call, so they are written
				//	once per bound table per call instead of once per pass.
				bool write_invariants = true;
				for (const SVkDetailInvariantStamp& st : s_invariant_stamp)
				{
					if (st.table == RCache.get_ctable() && st.call == dump_call)
					{
						write_invariants = false;
						break;
					}
				}
				if (write_invariants)
				{
					s_invariant_stamp[s_invariant_next] = {RCache.get_ctable(), dump_call};
					s_invariant_next = (s_invariant_next + 1) % 8;

					RCache.set_c(strConsts, consts);
					RCache.set_c(strWave, wave);
					RCache.set_c(strDir2D, wind);
					RCache.set_c(strXForm, Device.mFullTransform);
					RCache.set_c(strGrassAlign, ps_ssfx_terrain_grass_align);

					RCache.set_c(strWavePrev, prev_wave);
					RCache.set_c(strDir2DPrev, prev_wind);
				}

				if (write_invariants && ps_ssfx_grass_interactive.y > 0)
				{
					RCache.set_c(strGrassSetup, ps_ssfx_int_grass_params_1);

					Fvector4* c_grass;
					{
						void* GrassData;
						RCache.get_ConstantDirect(strPos, BendersQty * sizeof(Fvector4) * 2, &GrassData, 0, 0);
						c_grass = (Fvector4*)GrassData;
					}

					if (c_grass)
					{
						c_grass[0].set(player_pos);
						c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

						for (int Bend = 1; Bend < BendersQty; Bend++)
						{
							c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z,
							                  GData.radius_curr[Bend]);
							c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z,
							                       GData.str[Bend]);
						}
					}

					Fvector4* c_prev_grass;
					{
						void* prev_GrassData;
						RCache.get_ConstantDirect(strPrevPos, BendersQty * sizeof(Fvector4) * 2, &prev_GrassData, 0, 0);
						c_prev_grass = (Fvector4*)prev_GrassData;
					}

					if (c_prev_grass)
					{
						for (int Bend = 0; Bend < BendersQty; Bend++)
						{
							c_prev_grass[Bend].set(GData.prev_pos[Bend]);
							c_prev_grass[Bend + 16].set(GData.prev_dir[Bend]);
						}
					}
				}

				//	A shader that declares `detail_buffer` takes its blades by instance from the block and draws the
				//	object's own mesh. Every other shader takes them from `array`, below.
				if (const R_constant* const C_buffer = RCache.get_c(strDetailBuffer))
				{
					const InstanceRun run = runs[O];
					if (run.count)
					{
						vk_bind_structured_srv(C_buffer->samp.index, block.buffer, block.offset,
						                       VkDeviceSize(block.count) * sizeof(DetailInstance));
						RCache.set_Geometry(Object.hw_Geom);
						batched_geom_bound = false;
						submit(run.count, Object.number_vertices, [&]
						{
							RCache.RenderInstancedIndexed(D3DPT_TRIANGLELIST, 0, 0, Object.number_vertices, 0,
							                              Object.number_indices / 3, run.count, run.first);
						});
					}
					continue;
				}

				//	`exdata` is an SSFX addition; the stock r3 detail shader does
				//	not declare it, and then this resolves to null for every batch
				//	of every object for the whole level. Whether it exists is a
				//	property of the bound element, not of the batch, so it is
				//	settled once here and the per-batch remap below is skipped
				//	when it does not - which is the vanilla shader set.
				//	The two constants every batch re-arms, resolved ONCE for the table this
				//	pass bound (set_Element above): the by-name lookup per batch bought the
				//	same answer every time. Only the R_constant* is cached - the data
				//	pointers (pVData/pExtraData) are ring memory that changes at every
				//	batch flush and are re-fetched through these on each one.
				R_constant* const C_exdata = RCache.get_c(strExData);
				R_constant* const C_array = RCache.get_c(strArray);
				Fvector4* c_ExData = 0;
				{
					void* pExtraData;
					RCache.get_ConstantDirect(C_exdata, hw_BatchSize * sizeof(Fvector4), &pExtraData, 0, 0);
					c_ExData = (Fvector4*)pExtraData;
				}
				const bool have_exdata = (0 != c_ExData);

				//	The vertex buffer's blade index was built for one `array` layout (hw_Load_Geom, from details\set). A pass
				//	whose shader declares the other one would read its neighbours' rows as its own transform, so it is skipped
				//	and named once.
				if (C_array && hw_array_rows_of(*C_array) != hw_array_rows)
				{
					static bool reported = false;
					if (!reported)
					{
						reported = true;
						RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						            "[DETAILS] a detail shader declares `array` as %u bytes, a %u-row layout, but the batched "
						            "buffer is built for %u rows per blade - its grass is not drawn. The detail shaders in the "
						            "game data are from different versions.",
						            u32(C_array->vs.size), hw_array_rows_of(*C_array), hw_array_rows);
					}
					continue;
				}
				const u32 array_bytes = hw_BatchSize * hw_array_rows * sizeof(Fvector4);

				//	The per-instance transform array. A null here means the
				//	whole batch would draw at the origin with a zero matrix, so
				//	there is nothing to salvage - skip the pass instead of
				//	filling a null pointer. The resolve report above already
				//	named it.
				void* c_storage = 0;
				RCache.get_ConstantDirect(C_array, array_bytes, &c_storage, 0, 0);
				if (!c_storage)
					continue;

				if (!batched_geom_bound)
				{
					RCache.set_Geometry(hw_Geom);
					batched_geom_bound = true;
				}
				auto flush = [&](u32 blades)
				{
					submit(blades, Object.number_vertices, [&]
					{
						RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, blades * Object.number_vertices, iOffset,
						              (blades * Object.number_indices) / 3);
					});
				};

				u32 dwBatch = 0;

				auto _vI = vis.begin();
				auto _vE = vis.end();
				for (; _vI != _vE; _vI++)
				{
					const SlotItemVec* items = *_vI;
					auto _iI = items->begin();
					auto _iE = items->end();
					for (; _iI != _iE; _iI++)
					{
						//	The list holds POINTERS into the SlotItem pool, so the hardware prefetcher sees a linear walk of the pointer array and
						//	nothing about the objects it names. Each iteration reads the blade's transform and hemi and writes alpha, two to
						//	three cache lines at an address the CPU cannot guess.
						//
						//	Prefetch four ahead: at 104 bytes an item that is about 6.5 lines of lookahead, enough to cover a DRAM hit at this loop's issue
						//	rate without evicting what the current iteration needs. The bound is checked because _mm_prefetch on a wild address is
						//	defined (it never faults) but the pointer load that feeds it is not. Written as a distance rather than `_iI + 4 < _iE` so a
						//	debug-iterator build does not trip forming the past-the-end iterator.
						if ((_iE - _iI) > 4)
							_mm_prefetch((const char*)_iI[4], _MM_HINT_T0);

						SlotItem& Instance = **_iI;

						float fade_scale;
						if (!blade_visible(Instance, fade_scale))
							continue;

						if (hw_array_rows == 4)
						{
							//	Three matrix rows and a colour. The rotation is Fmatrix::setHPB's, rebuilt from the sines and
							//	cosines stored at decompression with its exact expressions, and hemi drops the sign that
							//	carries the sun term for the two-row shaders.
							Fvector4* rows = (Fvector4*)c_storage + dwBatch * 4;
							//	Every item is a SlotItemTrig here: hw_array_rows is fixed before the first slot is decompressed
							//	(slot_item_create) and both read it.
							VERIFY(Instance.has_hpb_trig);
							const float* trig = static_cast<const SlotItemTrig&>(Instance).hpb_trig;
							const float _sh = trig[0], _ch = trig[1];
							const float _sp = trig[2], _cp = trig[3];
							const float _sb = trig[4], _cb = trig[5];
							const float _cc = _ch * _cb;
							const float _cs = _ch * _sb;
							const float _sc = _sh * _cb;
							const float _ss = _sh * _sb;
							const float s = Instance.scale_calculated * fade_scale;
							rows[0].set((_cc - _sp * _ss) * s, (_sp * _sc + _cs) * s, (-_cp * _sh) * s, Instance.pos.x);
							rows[1].set((-_cp * _sb) * s, (_cp * _cb) * s, _sp * s, Instance.pos.y);
							rows[2].set((_sp * _cs + _sc) * s, (_ss - _sp * _cc) * s, (_cp * _ch) * s, Instance.pos.z);
							rows[3].set(Instance.c_sun, Instance.c_sun, Instance.c_sun, _abs(Instance.c_hemi));
						}
						else
						{
							//	The shader rebuilds the rotation from hpb and takes the sun term from the sign of hemi.
							((DetailInstanceRows*)c_storage)[dwBatch] = {Instance.hpb, Instance.scale_calculated * fade_scale,
							                                           Instance.pos, Instance.c_hemi};
						}

						if (c_ExData)
							c_ExData[dwBatch].set(Instance.normal.x, Instance.normal.y, Instance.normal.z,
							                      Instance.alpha);

						dwBatch++;
						if (dwBatch == hw_BatchSize)
						{
							flush(dwBatch);

							// restart
							dwBatch = 0;

							//	Re-arm the constant block after the flush. On D3D
							//	this genuinely remapped a buffer the draw had
							//	consumed; under VK it sets the dirty flag Access()
							//	raises, without which every batch after the first
							//	drew with the first batch's transforms. It must
							//	not be hoisted out of the loop.
							RCache.get_ConstantDirect(C_array, array_bytes, &c_storage, 0, 0);
							if (!c_storage)
								break;

							//	Only when the bound element declares it; see the
							//	note where c_ExData is first resolved. Null stays
							//	null, so re-asking every batch bought a failed name
							//	lookup per batch and nothing else.
							if (have_exdata)
							{
								void* pExtraData;
								RCache.get_ConstantDirect(C_exdata, hw_BatchSize * sizeof(Fvector4), &pExtraData, 0,
								                          0);
								c_ExData = (Fvector4*)pExtraData;
							}
						}
					}

					if (!c_storage)
						break;
				}
				// flush if nessecary
				if (dwBatch && c_storage)
					flush(dwBatch);
			}
			// Clean up
			// KD: we must not clear vis on r2 since we want details shadows
			if (ps_ssfx_grass_shadows.x <= 0)
			{
				if (!psDeviceFlags2.test(rsGrassShadow) || RImplementation.PHASE_NORMAL == RImplementation.phase)
					vis.clear_not_free();
			}
		}
		vOffset += hw_BatchSize * Object.number_vertices;
		iOffset += hw_BatchSize * Object.number_indices;
	}

	if (block.count)
		vk_unbind_structured_srv();

	//	Accumulated across every call this frame: hw_Render_dump runs once per
	//	detail variant and LOD, so one call's numbers would say nothing. One timer
	//	pair per dump, three a frame - never one per batch, for the reason the
	//	note at the top of the function gives.
	//
	//	Read this ONLY from a run without -dxgi-dbg. Validation cost is
	//	per-command and this path issues a push-descriptor plus a draw per batch,
	//	so the layers land almost entirely in here and would frame a validation
	//	artefact as a draw-path defect.
	if (RenderDebug::Enabled())
		s_t_dump += t_total.GetElapsed_sec() * 1000.f;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_last_dump_ms, 10000))
	{
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK details: %u batches in %.2f ms, %.1f us per batch | validation %s",
		    s_batches, s_t_dump,
		    s_batches ? s_t_dump * 1000.f / float(s_batches) : 0.f,
		    RenderDebug::ValidationEnabled() ? "ON - figures are void" : "off");

		//	The gather/submit/fill split. 'gather' is the shared
		//	UpdateVisibleM+cache_Update walk (DetailManager.cpp, byte-identical
		//	code on both backends - printed for context, not itself a
		//	VK-specific cost). 'submit' is measured directly (see the statics'
		//	own comment above this function). 'fill' is derived: total dump time
		//	minus submit, i.e. everything else in the dump (element/pass bind,
		//	per-instance transform+colour build, constant remaps). Read only from
		//	a run without -dxgi-dbg - the validation layers tax every vkCmd
		//	call; -dxdebug alone does not void these figures.
		{
			const float submit_ms = float(double(s_probe_submit_ticks) * 1000.0 / double(CPU::qpc_freq ? CPU::qpc_freq : 1));
			const float fill_ms = s_t_dump - submit_ms;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK detail probe: gather %.2f/%.2f ms (vis/cache) | fill %.2f ms | submit %.2f ms (%.1f us/batch) | "
			    "%u items, %u batches | validation %s",
			    Device.Statistic->RenderDUMP_DT_VIS.result, Device.Statistic->RenderDUMP_DT_Cache.result,
			    fill_ms, submit_ms,
			    s_probe_batches ? submit_ms * 1000.f / float(s_probe_batches) : 0.f,
			    s_probe_items, s_probe_batches,
			    RenderDebug::ValidationEnabled() ? "ON - figures are void" : "off");
		}

		//	What the SlotItem pool holds. cache_pool is the one array of Slots the cache grid points into
		//	(cache_Initialize), and cache_Decompress is the only place that fills their item lists. A slot
		//	that is pending or empty has no items. One pass over dm_cache_size slots, only inside this
		//	throttled block, so it costs nothing in a normal frame.
		{
			u64 live_items = 0;
			u32 ready_slots = 0;
			for (u32 s = 0; s < u32(dm_cache_size); ++s)
			{
				const Slot& slot = cache_pool[s];
				if (slot.empty || slot.type != stReady)
					continue;
				++ready_slots;
				for (u32 g = 0; g < dm_obj_in_slot; ++g)
					live_items += slot.G[g].items.size();
			}
			constexpr double mb = 1024.0 * 1024.0;
			//	Items carry the cached sines and cosines only under the four-row layout (slot_item_create).
			const bool trig = hw_array_rows == 4;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK detail pool: %llu live items in %u decompressed slots, %.1f MB items (%.1f MB of it the cached sines and cosines)",
			    (unsigned long long)live_items, ready_slots,
			    double(live_items) * (trig ? sizeof(SlotItemTrig) : sizeof(SlotItem)) / mb,
			    trig ? double(live_items) * sizeof(SlotItemTrig::hpb_trig) / mb : 0.0);
		}

		s_t_dump = 0.f;
		s_batches = 0;
		s_probe_submit_ticks = 0;
		s_probe_items = 0;
		s_probe_batches = 0;
	}
}
