// r5.h : the R5 render implementation. Counterpart of xrRenderPC_R4/r4.h.
// The class keeps the D3D-era names CRender / RImplementation because shared xrRender code spells them directly
// (`RImplementation.o.ssfx_water`, `CRender::PHASE_SMAP`). Only what R5 implements lives here; R4 members that R5
// does not need are not declared as null placeholders.

#pragma once

#include "../../xrEngine/Render.h"
#include "../../xrEngine/fmesh.h"
#include "../xrRender/PSLibrary.h"
#include "../xrRender/HOM.h"
//	The wallmark engine and its shader-array type, for the forwarding
//	entry-points below. The engine lives in shared xrRender and is compiled into
//	this project; its header needs the renderer include surface (ref_geom, FVF,
//	CDB) that the stdafx.h prelude provides.
#include "../xrRender/WallmarksEngine.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../xrRender/dxUIShader.h"
#include "../xrRenderVK/vkLog.h"
// R5-owned sector/portal element types (see that header for why they are not
// the shared xrRender CSector/CPortal).
#include "r5_sectors.h"

//	The shared sun ray without r_sun_cascades.h, whose sun::cascade embeds R4's dsgraph manager.
#include "../xrRender/r_sun_ray.h"
#include "../xrRender/R_sun_support.h"


//	Per-call state shared by the phases of CRender::render_scene_static / CRender::Render; defined in r5_scene.cpp.
struct R5StaticFrame;
struct R5RenderFrame;

class IBlender;
class CModelPool;
class dxRender_Visual;
class CRenderTarget;
class CDetailManager;
class IRender_DetailModel;
class FLOD;
// The per-item HOM cache for dynamic/particle objects (m_hom_dyn_cache) is keyed
// by spatial object identity, so a forward declaration of ISpatial suffices;
// ISpatial.h is included only by the CRender translation units.
class ISpatial;
// rmPortals only needs a pointer; the full CDB::MODEL (xrCDB.h) is included by
// r5_sectors.cpp, which builds and tears it down.
namespace CDB { class MODEL; }

// RenderDebug::Enabled() (-dxdebug or -vkdebug) gates INSTRUMENTATION only: `! VK`
// failures and `~ VK` gap reports stay unconditional.
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRenderVK/vkGpuPhaseTimer.h"
#include "../xrRenderVK/vkGpuProfiler.h"

// ---------------------------------------------------------------------------
// Frame phases. Each slot names one GPU timeline entry (gpu_timeline window, `VK gpu` line) and one Tracy zone.
enum eR5Phase
{
	R5P_hom,        // HOM.MT_RENDER - occluder rasterisation
	R5P_sky_layer,  // phase_sky_begin + RenderSky/RenderClouds (the fog layer)
	R5P_sky_mv,     // the velocity-only RenderSky(true) draw into rt_MotionVectors
	R5P_scene_begin,// CRenderTarget::phase_scene_begin: the RT clears/binds, outside render_scene_static;
	                // the "scene begin" scope starts here, not at R5P_flat
	R5P_flat,       // render_scene_static: walk, admission, state sort and the sorted draw loop
	R5P_fluid,      // r5_fluid_update over visible volumetricfog volumes,
	                //   between render_scene_static and render_scene_dynamic
	R5P_dynamic,    // render_scene_dynamic
	R5P_part_gb,    // render_scene_particles_gbuffer
	R5P_hud,        // g_hud->Render_Last (the viewmodel into the G-buffer)
	R5P_lods,       // render_scene_lods
	R5P_details,    // CDetailManager::Render (grass)
	R5P_prehud_snap,// gbuffer_prehud_snapshot: the pre-HUD position/depth copies
	R5P_wmarks,     // phase_wallmarks + the engine wallmark draw
	R5P_ssfx_data,  // SSS24 special-position draw + terrain height map update
	R5P_smap,       // render_scene_smap (bracketed by its own VK_GpuPhaseScope, not an R5_PHASE scope)
	R5P_rain,       // render_rain_smap + phase_rain
	R5P_ssfx_sss,   // phase_ssfx_sss
	R5P_sky_depth,  // the depth-tested sky/cloud draw into rt_Color
	R5P_water,      // render_scene_water
	R5P_distort,    // render_scene_distort
	R5P_accum,      // phase_accumulate
	R5P_smap_spot,  //   per-pack spot shadow depth pass, nested in R5P_accum: CRender::render_spot_smap per tile
	R5P_smap_point, //   point shadow depth walk, nested in phase_accumulate's point branch:
	                //   CRender::render_point_smap. One timer covers all six faces, as R5P_smap_spot
	                //   covers one light's walk regardless of caster count.
	R5P_vol_spot,   //   per-light volumetric cone march, nested in R5P_accum (CRenderTarget::phase_accumulate,
	                //   spot branch); also covers the standalone CRenderTarget::phase_volumetric_spot combine draw
	R5P_emissive,   // render_scene_emissive
	R5P_ssao,       // phase_ssao
	R5P_ssfx_ao,    //   SSFX AO build and history save, nested in R5P_ssao
	R5P_ssfx_ao_blur, // its four blur passes
	R5P_ssfx_il,    //   SSFX indirect light, build and blur, nested in R5P_ssao
	R5P_composite,  // phase_composite
	R5P_ssfx_ssr,   // phase_ssfx_ssr
	R5P_ssfx_water, // phase_ssfx_water_blur + phase_ssfx_water_waves
	R5P_ssfx_rain,  // phase_ssfx_rain, R4's slot: right before the frame's Environment().RenderLast() call
	R5P_forward,    // phase_forward_begin + RenderLast + forward + particles
	R5P_volsun,     // phase_volumetric_sun
	R5P_shafts,     // phase_sunshafts
	R5P_lum,        // phase_luminance, all three stages (nested in phase_bloom)
	R5P_bloom,      // phase_bloom MINUS phase_luminance
	R5P_ssfx_fog,   // phase_ssfx_fog_scattering
	R5P_ssfx_mblur, // phase_ssfx_motion_blur, R4's slot: right after fog scattering, before the
	                // blur-pyramid rebuild (R5P_ppchain)
	R5P_3dss_reticle, // phase_3DSSReticle (3D shader scopes), R4's slots: vanilla path, between motion
	                // blur and the pp chain; o.ssfx_core path, after TAA together with the
	                // upscaled-position pass (phase_ssfx_upscale_pos). Gated on scope_3D_fake_enabled as in R4.
	R5P_ppchain,    // phase_pp_chain (blur/pp_bloom/dof/lut/gasmask/nightvision/heatvision/fakescope),
	                // R4's slot: before phase_smaa on the vanilla path, after TAA and the 3DSS stages
	                // on the o.ssfx_core path
	R5P_smaa,       // phase_smaa (vanilla path only)
	R5P_ssfx_taa,   // phase_ssfx_taa, R4's slot: first stage of the o.ssfx_core path, before the pp chain
	R5P_upscale,    // phase_ssfx_upscale / phase_ssfx_upscale_blit: the same slot while an upscaler
	                // is active, in place of TAA
	R5P_prevpos,    // ssfx_prevpos_update: rt_Position -> rt_ssfx_prevPos copy
	R5P_combine2,   // phase_combine_final
	R5P_flares,     // RenderFlares
	R5P_pp,         // phase_pp
	R5P_ui3d,       // the HUD item / cam-attached 3D UI tail
	R5P_ppui,       // OnRenderPPUI_main (menu, PP UI)
	R5P_COUNT
};

// Per-bucket-allocation census for the spot/point shadow-map size-bucket cache.
// Incremented once per actual GPU allocation (a bucket's first use this level),
// not per pointer-repoint bucket switch; read and reset once a second by the
// phase census block as '* VK smap: N resizes'.
extern u32 g_r5_smap_resizes;

// HUD-light basis-move census (CLight_R5::hud_to_world_apply), drained once a
// second by the phase census block on its '* VK smap:' line. `applies` counts
// every accepted apply bracket (one per HUD light per frame) and is the
// denominator for `resets`, the subset where the >EPS basis-move gate dropped
// that light's frozen static-caster window. Defined in r5_smap.cpp; incremented
// only when RenderDebug::Enabled().
extern u32 g_r5_hud_basis_applies;
extern u32 g_r5_hud_basis_resets;

// Per-cause m_static_caster_frames reset counters, one per reset SITE
// (set_position/set_rotation/set_cone/set_range real moves, set_active's SPOT
// activation edge, set_shadow's POINT re-enable edge). They count events, not
// slots: the move/point_shadow resets zero all 6 slots, spot_activate zeroes slot
// 0 only (R4's set_active(true)->spatial_move() never touches a SPOT's omnipart
// children, which do not exist). Printed and reset once a second by the phase
// census; incremented only when RenderDebug::Enabled().
extern u32 g_r5_br_reset_position;
extern u32 g_r5_br_reset_rotation;
extern u32 g_r5_br_reset_cone;
extern u32 g_r5_br_reset_range;
extern u32 g_r5_br_reset_spot_activate;
extern u32 g_r5_br_reset_point_shadow;

//	Drops a capture-tool marker for phase `id` into the frame command buffer
//	(r5.cpp). Callers gate it on RenderDebug::MarkersEnabled().
void r5_phase_marker(u32 id);

//	The phase's short display name for the GPU timer's per-scope timeline.
//	Static storage; `id` < R5P_COUNT.
LPCWSTR r5_phase_wname(u32 id);

//	The same display name, narrow, and a category colour (0xRRGGBB: shadows / scene / lighting / water / postfx / ui) for the
//	Tracy "Vulkan Graphics" GPU timeline (vkGpuProfiler). Static storage; `id` < R5P_COUNT.
LPCSTR r5_phase_name(u32 id);
u32 r5_phase_color(u32 id);

//	Brackets phase `id` on the profiler's GPU timeline, independently of
//	RenderDebug::Enabled() / r__gpu_timeline, and opens a CPU zone of the same name on the
//	calling thread whether or not a frame is recording. The command buffer is
//	latched in the constructor so Enter and Leave land on the same one even if
//	the frame is torn down in between. Compiles away without XR_PROFILER_ENABLED.
#if XR_PROFILER_ENABLED
const xrProfiler::SrcLoc* r5_phase_srcloc(u32 id);

struct R5ProfPhase
{
	// First member: opened before and closed after the GPU bracket.
	xrProfiler::ScopedSrcZone cpu_zone;
	VkCommandBuffer cmd;
	ICF explicit R5ProfPhase(u32 i) : cpu_zone(r5_phase_srcloc(i)), cmd(VK_NULL_HANDLE)
	{
		if (FrameLoopVK.m_frame_valid)
		{
			cmd = FrameLoopVK.current().cmd;
			vkGpuProfiler::EnterPhase(cmd, i, r5_phase_name(i), r5_phase_color(i));
		}
	}
	ICF ~R5ProfPhase()
	{
		if (VK_NULL_HANDLE != cmd)
			vkGpuProfiler::LeavePhase(cmd);
	}
	R5ProfPhase(const R5ProfPhase&) = delete;
	R5ProfPhase& operator=(const R5ProfPhase&) = delete;
};
#else
struct R5ProfPhase
{
	ICF explicit R5ProfPhase(u32) {}
};
#endif

//	Brackets one phase for the Tracy zone (R5ProfPhase), the capture-tool marker and the GPU timer
//	(vkGpuPhaseTimer.h). The GPU timer runs under -vkdebug and while the gpu_timeline window records
//	(r__gpu_timeline), either of which can toggle at any frame, so the decision is latched in the
//	constructor and the destructor acts on the latched value only: Enter and Leave cannot diverge.
struct R5PhaseScope
{
	bool gpu_timed;
	R5ProfPhase prof;
	ICF R5PhaseScope(u32 i)
	    : gpu_timed(RenderDebug::Enabled() || 0 != ps_r__gpu_timeline), prof(i)
	{
		if (RenderDebug::MarkersEnabled())
			r5_phase_marker(i);
		if (gpu_timed)
			GpuPhaseTimerVK.Enter(i, r5_phase_wname(i));
	}
	ICF ~R5PhaseScope()
	{
		if (gpu_timed)
			GpuPhaseTimerVK.Leave();
	}
};

#define R5_PHASE(slot) R5PhaseScope _r5_phase_scope(slot)

// The previous frame's scene and light figures for the rs_stats screen
// (CRender::Statistics). The scene walk and phase_accumulate overwrite these
// fields once per frame with values they already count, unconditionally (the
// debug census keeps its own copies); the stats screen only reads them. Light,
// shadow-map and occlusion-query figures that live on the lights themselves are
// read from them when the screen is drawn.
struct R5FrameStats
{
	// Camera-seeded portal walk of render_scene_static.
	SectorTraverseStats walk;
	u32 sectors_reached = 0;
	// Static visuals: tested, drawn, frustum-culled, HOM-occluded.
	u32 vis_considered = 0, vis_drawn = 0, vis_culled = 0, vis_occluded = 0;
	// Local lights as phase_accumulate admitted them.
	u32 l_point = 0, l_spot = 0, l_shadowing = 0, l_behind = 0, l_offscreen = 0;
	u32 l_smap_rendered = 0, l_smap_casters = 0, l_smap_draws = 0, l_vol_spot = 0, l_vol_point = 0;
	// Telemetry only (Tracy plots), kept apart from the rs_stats fields above so
	// their R4-format meaning is untouched. l_smap_rendered is spot-only; the point
	// counts are lights with at least one cube face captured and the faces captured.
	// The two drop counts are spot lights counted in l_shadowing that never reached
	// l_spot (no casters, or hidden by the occlusion query).
	u32 l_point_smap_lights = 0, l_point_smap_faces = 0;
	u32 l_spot_dropped_no_casters = 0, l_spot_dropped_occluded = 0;
};

// Which shadow-map kind a shared caster-walk call (gather_sector_casters /
// render_smap_static / render_smap_static_cached) is serving (the rain walk skips
// strict and secondary-priority leaves). Sun cascades are not a member:
// render_scene_smap runs its own inline sector walk.
enum ESmapSplitKind
{
	SMAP_SPLIT_SPOT = 0,
	SMAP_SPLIT_POINT,
	SMAP_SPLIT_RAIN,
	SMAP_SPLIT_COUNT
};

// ---------------------------------------------------------------------------
// R5's counterpart of R4's CRender::_options: every knob that changes generated shader code. Only the members the
// define engine reads live here, plus distortion_enabled (render_scene_distort's collection sites honour -nodistort)
// and light_occq (the light occlusion queries honour -no_occq). R4's o.distortion is not ported: it is never read.
// ---------------------------------------------------------------------------
struct R5_ShaderOptions
{
	u32 smapsize = 2048;
	BOOL no_ram_textures = FALSE;
	BOOL fp16_filter = FALSE, fp16_blend = FALSE;
	BOOL HW_smap = FALSE, HW_smap_PCF = FALSE, HW_smap_FETCH4 = FALSE;
	BOOL use_branching = FALSE, use_vtf = FALSE;
	BOOL sjitter = FALSE, Tshadows = FALSE, sunfilter = FALSE, sunstatic = FALSE;
	BOOL forceskinw = FALSE, advancedpp = FALSE;
	BOOL distortion_enabled = TRUE;
	BOOL light_occq = TRUE; // FALSE under -no_occq: no per-light occlusion query is issued, nothing is gated

	BOOL ssao_blur_on = FALSE, ssao_half_data = FALSE, ssao_opt_data = FALSE;
	BOOL ssao_hbao = FALSE, ssao_hdao = FALSE, hbao_vectorized = FALSE;

	BOOL dx10_msaa = FALSE, dx10_msaa_opt = FALSE;
	u32 dx10_msaa_samples = 1, dx10_msaa_alphatest = 0;

	BOOL dx10_sm4_1 = FALSE, sm_5 = FALSE;
	u32 dx10_minmax_sm = 0;
	BOOL vendor_amd = FALSE, vendor_nvidia = FALSE;

	// file-probe feature flags, as R4 derives them. Engine-side pass gates,
	// never emitted as preprocessor defines - see the SSFX_* values instead.
	u32 ssfx_core = 0, ssfx_rain = 0, ssfx_blood = 0, ssfx_branches = 0;
	u32 ssfx_hud_raindrops = 0, ssfx_ssr = 0, ssfx_terrain = 0, ssfx_volumetric = 0;
	u32 ssfx_water = 0, ssfx_ice = 0, ssfx_ao = 0, ssfx_il = 0, ssfx_sss = 0, ssfx_bloom = 0;
	u32 ssfx_taa = 0, ssfx_fog = 0, ssfx_motionblur = 0, ssfx_motionvectors = 0;
	u32 ssfx_glass = 0;

	// Read by shared blender code, never by the define engine; here so that
	// RImplementation.o carries every bit shared files ask about.
	u32 no_detail_textures = 0;
	u32 dx11_hdr10 = 0;
	u32 dx11_enable_tessellation = 0;

	// R4's level.fog_vol load gate. Not a #define (no shipped shader reads it);
	// the renderer-local flag r5_fluid_load() tests before touching the file, like
	// o.no_detail_textures and dx11_hdr10 above.
	u32 volumetricfog = 0;

	// R4's -volumetric1/-volumetric2/-volumetric4 launch switches divide the SSFX
	// volumetric blur target's resolution: default 8 (1/8-res), narrowed to 4/2/1 by
	// whichever switch is present. Derived once in r5_setup_shader_options
	// (r5_shader_options.cpp); consumed by rt_ssfx_volumetric/_tmp's create-time size
	// and phase_ssfx_volumetric_blur's blur_setup dims (r5_rendertarget_ssfx.cpp).
	u32 volsize = 8;
};

//	R4's CRenderTarget param_* post-process block (r4_rendertarget.h, the set_blur/set_gray/... group), lifted out of the
//	target object because on R5 the engine writes it through IRender_Target (CCameraManager::ApplyDevice, every frame) in a
//	different translation unit from its reader, CRenderTarget::phase_pp (r5_rendertarget_pp.cpp). Seeded to pp_identity so a
//	frame with no camera manager yet (main menu) is a no-op rather than black. CCameraManager::ResetPP writes these values back.
struct R5_PPParams
{
	float blur = 0.f;
	float gray = 0.f;
	float duality_h = 0.f;
	float duality_v = 0.f;
	float noise = 0.f;
	float noise_scale = 1.f;
	float noise_fps = 30.f;
	//	D3DCOLOR, as R4 stores them: SPPInfo::SColor::operator u32 quantises
	//	(.5,.5,.5) to 0x808080 and (.333,.333,.333) to 0x555555.
	u32 color_base = 0x00808080;
	u32 color_gray = 0x00555555;
	Fvector color_add = {};

	//	The colour-map .ppe arm (postprocess_cm.ps, s_grad0/s_grad1): R4's
	//	param_color_map_influence/interpolate. CCameraManager::ResetPP's identity is
	//	influence=0, interpolate=1, so cm_interpolate defaults to 1.f unlike every
	//	other param above.
	float cm_influence = 0.f;
	float cm_interpolate = 1.f;
	//	The two gradient textures R4's ColorMapManager aliases into $user$cmap0/
	//	$user$cmap1. R5 binds textures by explicit STextureList, so there is no
	//	ColorMapManager: the name / ref_texture / dirty-flag idiom of CLight_R5's
	//	projected spot texture applies. Store the name, resolve lazily to a
	//	ref_texture on first read; an empty name clears back to none.
	shared_str cm_tex0_name, cm_tex1_name;
	mutable ref_texture cm_tex0, cm_tex1;
	mutable bool cm_tex0_dirty = false, cm_tex1_dirty = false;

	const ref_texture& get_cm_tex0() const
	{
		if (cm_tex0_dirty)
		{
			if (cm_tex0_name.size())
				cm_tex0.create(cm_tex0_name.c_str());
			else
				cm_tex0.destroy();
			cm_tex0_dirty = false;
		}
		return cm_tex0;
	}
	const ref_texture& get_cm_tex1() const
	{
		if (cm_tex1_dirty)
		{
			if (cm_tex1_name.size())
				cm_tex1.create(cm_tex1_name.c_str());
			else
				cm_tex1.destroy();
			cm_tex1_dirty = false;
		}
		return cm_tex1;
	}
};

extern R5_PPParams r5_pp;

// Stands in for R4's render-target pool. get_width/get_height answer from the
// ENGINE dims (see their definition in r5.cpp). The post-process setters store
// into r5_pp; CRenderTarget::phase_pp consumes them.
class CRenderTargetR5 : public IRender_Target
{
public:
	virtual void set_blur(float f) { r5_pp.blur = f; }
	virtual void set_gray(float f) { r5_pp.gray = f; }
	//	_abs, as in R4 (r4_rendertarget.h): a negative duality offset would shift
	//	the second image the wrong way and the effect is symmetric.
	//	set_noise_fps below follows the same rule: R1-R4 take the magnitude
	//	(_abs(f) + EPS_S), not a lower clamp, so a negative .ppe value still
	//	advances noise instead of freezing it at EPS_S.
	virtual void set_duality_h(float f) { r5_pp.duality_h = _abs(f); }
	virtual void set_duality_v(float f) { r5_pp.duality_v = _abs(f); }
	virtual void set_noise(float f) { r5_pp.noise = f; }
	virtual void set_noise_scale(float f) { r5_pp.noise_scale = f; }
	virtual void set_noise_fps(float f) { r5_pp.noise_fps = _abs(f) + EPS_S; }
	virtual void set_color_base(u32 f) { r5_pp.color_base = f; }
	virtual void set_color_gray(u32 f) { r5_pp.color_gray = f; }
	virtual void set_color_add(const Fvector& f) { r5_pp.color_add = f; }
	virtual u32 get_width();
	virtual u32 get_height();
	//	The colour-map arm (postprocess_cm.ps, s_grad0/s_grad1) is wired through;
	//	the shipped .ppe set drives it (the anomaly/psy-effect set). State lives in
	//	R5_PPParams above; the shader arm and texture binds live in
	//	CRenderTarget::pp_init/phase_pp.
	virtual void set_cm_imfluence(float f) { r5_pp.cm_influence = f; }
	virtual void set_cm_interpolate(float f) { r5_pp.cm_interpolate = f; }
	virtual void set_cm_textures(const shared_str& t0, const shared_str& t1)
	{
		if (!t0.equal(r5_pp.cm_tex0_name))
		{
			r5_pp.cm_tex0_name = t0;
			r5_pp.cm_tex0_dirty = true;
		}
		if (!t1.equal(r5_pp.cm_tex1_name))
		{
			r5_pp.cm_tex1_name = t1;
			r5_pp.cm_tex1_dirty = true;
		}
	}
};

// Per-object lighting state is CROS_impl (xrRender/LightTrack.h) on R5 too, the class R1/R2/R4 hand out (CRender::ros_create).
// ros_create MUST produce only CROS_impl, because apply_object makes R4's unchecked downcast.
// Lights and glows are stand-ins that hold only what the game sets, not traced state. CTorch dereferences light_create()'s
// result on the next line, so they must be objects, not nulls. R4's shadow-map slot and dsgraph package do not exist on R5.
// They still register in the spatial database because ~ISpatialOwner dereferences SpatialComponent unconditionally.
//
// One resolved static-caster draw command, the unit CLight_R5::m_static_caster_cache
// records (see that field for the R4 settle-window port). It holds what
// render_smap_static resolves per accepted (visual, pass) before drawing: the
// ShaderElement/pass CBackend::set_Element needs and the LOD V->Render takes,
// frozen at the walk that produced them.
struct CachedStaticCasterDraw
{
	dxRender_Visual* V;
	ShaderElement* E;
	u32 iPass;
	float LOD;
	//	The ssa render_smap_static computed for this draw (the value that fed
	//	calcLOD into LOD above), kept so a frozen replay can feed the real
	//	demand-estimation conversion instead of a pixel estimate derived from LOD.
	float ssa;
};

//	No Visuals[] entry (sector without a root, child outside Visuals[]).
constexpr u32 R5_NO_VISUAL = u32(-1);

//	Per-walk leaf dedup: one bit per visual replaces the per-walk xr_set and,
//	unlike R4's V->vis.marker, never mutates the shared visual, so concurrent
//	shadow walks each carry their own. One instance per walk context (camera
//	walk, each sun cascade, each local-light job). `touched` lists the words a
//	walk set, so begin() clears O(touched) words and reallocates only when the
//	visual count changes the array size.
struct R5_WalkScratch
{
	xr_vector<u64> bits;
	xr_vector<u32> touched;

	void begin(size_t visual_count)
	{
		const size_t words = (visual_count + 63) / 64;
		if (bits.size() != words)
		{
			bits.assign(words, 0);
			touched.clear();
			return;
		}
		for (u32 w : touched)
			bits[w] = 0;
		touched.clear();
	}
	bool seen(u32 vi) const { return (bits[vi >> 6] >> (vi & 63)) & 1; }
	void mark(u32 vi)
	{
		u64& word = bits[vi >> 6];
		if (!word)
			touched.push_back(vi >> 6);
		word |= u64(1) << (vi & 63);
	}
};

//	One admitted sun-cascade static caster, resolved on the cull worker and
//	replayed serially on the render thread. One entry per (visual, non-null
//	pass): the worker expands the element's passes (all of them, one for a
//	strict-B2F element, none for a passless one) so the replay can group by
//	pass. `pass` is E->passes[iPass]; `geom` is the visual's rm_geom for
//	MT_NORMAL/MT_PROGRESSIVE and nullptr otherwise. Both are read from E/V
//	while the worker still holds them.
struct R5SunDraw
{
	dxRender_Visual* V;
	ShaderElement* E;
	SPass* pass;
	const SGeometry* geom;
	float ssa;
	float LOD;
	u32 iPass;
	u32 vi;
};

//	Everything one sun cascade's cull produces. Persistent per cascade
//	(CRender::m_sun_work): the vectors keep their capacity across frames. The
//	worker owns it while the cull runs; the render thread reads it only after
//	the join, so no field needs synchronisation. Counters are plain u32s reduced
//	serially into the frame totals.
struct R5CascadeWork
{
	R5_SectorFrustums frustums;
	R5_WalkScratch scratch;
	xr_vector<u32> cand; // visual indices the walk admitted, ascending
	xr_vector<R5SunDraw> draws;
	SectorTraverseStats trav;
	u32 sectors_visited_cb = 0; // TraverseSectors' visitor count
	//	Counters, reduced into render_scene_smap's frame totals.
	struct Counters
	{
		u32 considered = 0, no_sector = 0, unreached = 0, frustum_culled = 0, ssa_rejected = 0;
		u32 flora_considered = 0, flora_admitted = 0, flora_no_sector = 0, flora_unreached = 0;
		u32 flora_frustum = 0, flora_ssa = 0, flora_no_element = 0;
	} n;
};

class CLight_R5;

//	One local-light (spot, or one point face) static-caster job: inputs are
//	computed serially, gather + cull + resolve run on a worker, and
//	render_smap_static_cached consumes the result serially. `items` is what the
//	inline path would have drawn and recorded into the light's cache slot, in
//	the same sorted order.
struct R5LightWalkJob
{
	CLight_R5* L = nullptr;
	u32 slot = 0;
	ESmapSplitKind kind = SMAP_SPLIT_COUNT;
	u32 frame = 0; // Device.dwFrame the inputs were built for
	CSector_R5* seed = nullptr;
	CFrustum F;
	Fmatrix xform;
	Fvector vBase;
	bool consumed = false;
	//	Worker output; valid only after the light task group has joined.
	xr_vector<CachedStaticCasterDraw> items;
	xr_vector<dxRender_Visual*> casters; // gather scratch (every node the walk visited)
	R5_SectorFrustums frustums;
	R5_WalkScratch scratch;
	SectorTraverseStats trav;
	bool outdoor_reached = false;
	u32 considered = 0, ssa_rejected = 0;
	bool forward_seen = false;
};

//	-noshadows / -r4_dev suppression of local and static shadows. R4 derives
//	`o.noshadows = -noshadows || -r4_dev` at boot and re-applies it to every
//	light's flags.bShadow each frame in add_light. R5 has no per-frame per-light
//	traversal for that, so it is computed at option setup and read by
//	CLight_R5::is_shadowing(), which every shadow-facing consumer calls first.
extern bool g_r5_noshadows;

//	R4's progressive shadow-LOD curve, the same r_ssaGLOD_start/end pair calcLOD()
//	uses for geometry, declared here so CLight_R5::get_LOD() can read it.
//	Computed once per frame in CRender::Calculate(), alongside r_ssaLOD_A/B.
extern float r_ssaGLOD_start, r_ssaGLOD_end;

//	Async per-light occlusion queries (r5_o.light_occq, cleared by -no_occq): a shadowed spot / point face whose stored
//	verdict is not visible is skipped (shadow render and accumulation); see CRender::light_occq_visible.
//	R5_OCCQ_HYSTERESIS: consecutive hidden results before a face is marked not visible.
constexpr u32 R5_OCCQ_HYSTERESIS = 4;
//	A face that is not visible and has had no result for MORE than this many frames is treated as visible again: its hull
//	was off-screen or culled and never re-queried, so its old `false` is stale. Read by CRender::light_occq_state_visible
//	and reset by CRenderTarget::phase_occq.
constexpr u32 R5_OCCQ_STALE_FRAMES = 4;
//	Per-light occlusion state slots: 6 point faces (R4's cmDir order), or slot 0
//	for a spot.
constexpr u32 R5_OCCQ_FACE_SLOTS = 7;

class CLight_R5 : public IRender_Light
{
	//	render_smap_static_cached reads and writes m_static_caster_frames/_gen/_cache
	//	directly. These three fields skip a public accessor pair because CRender is
	//	both their sole reader and sole writer; the sector seed has a wrapper
	//	(resolve_smap_sector) because set_position/set_rotation also write it.
	friend class CRender;
	//	r5_compute_smap_size is a free function in r5_smap.cpp, like the smap walk
	//	helpers, but it owns m_smap_size's read/write hysteresis, so it gets friend
	//	access instead of a single-caller accessor pair.
	friend u32 r5_compute_smap_size(CLight_R5* L, const Fvector& sphere_P, float sphere_R,
	                                const Fvector& direction, float cone, u32 slot);
	LT m_type = POINT;
	bool m_active = false, m_hud = false, m_occq = true;
	bool m_shadow = false;
	CObject* m_ignore = nullptr;
	CObject* m_decor[6] = {};
	vis_data m_hom{};

	//	m_occq is READ by CRenderTarget::phase_occq as R4's flags.bOccq (light::vis_prepare skips the test and keeps the
	//	light visible when it is clear). m_hom/get_homdata() stay unused: they exist because IRender_Light declares the
	//	virtuals (R4's get_homdata() is equally dead).
	//	The occlusion gate skips the shadow-map caster walk of a face whose hull the query proved invisible; the image is
	//	unchanged because every pixel that face's wedge could light is hidden behind scene depth. The accumulate draw needs no
	//	gate for correctness: Ldynamic_pos.w = 1/range^2 feeds att = saturate(1 - distSq*invRangeSq) and att<=0 discards the pixel.
	//	Light bleed through structures is not the query's job: R4's shadow-map gather traverses the light's own sector, so a
	//	shadowed light's map only contains geometry its sector graph reaches through portals. phase_accumulate draws every
	//	light R4 would draw.

	//	Stored light state for the accumulation phase: the game sets it through the IRender_Light virtuals and the accumulator
	//	reads it back, so every field MUST be kept. Defaults are R4's unset-light defaults (light::light in xrRender/light.cpp):
	//	an unpositioned light is parked 1000 m BELOW the origin pointing straight down, so a light activated before its
	//	owner's first Update (the player torch) contributes nothing instead of casting a static shadow walk from the origin.
	Fvector stored_position = {0, -1000, 0};
	Fvector stored_direction = {0, -1, 0};
	//	The light's own ROLL reference, supplied by the owner alongside the direction (a torch hands its camera's right
	//	vector). Either unit or exactly zero; zero means "none supplied" and the basis builders use the world-up fallback.
	//	It must be kept: without it every cookie and shadow frustum is framed on the fallback basis, so a rolled light would
	//	not roll.
	Fvector stored_right = {0, 0, 0};
	float stored_range = 8.f;
	float stored_cone = deg2rad(60.f);
	Fcolor stored_color = {1.f, 1.f, 1.f, 1.f};

	//	Per-face occlusion state: R4's light::vis (light.h) with the pending bookkeeping moved out of the light; pending
	//	queries live in CRender::m_occq_pending keyed by (light, face, generation). Defaults are fail-open: visible, test due
	//	immediately.
	//	  visible            the stored verdict; true until `hysteresis` consecutive hidden results arrive.
	//	  inv_streak         consecutive Hidden results, saturating at 255.
	//	  frame2test         Device.dwFrame at/after which the face may be queried again (R4's vis.frame2test).
	//	  last_result_frame  Device.dwFrame a result for this face last landed (harvest or inside-volume rule); drives the
	//	                     R5_OCCQ_STALE_FRAMES staleness reset.
	//	The struct is public (callers name it); the array stays private.
public:
	struct OccqFace
	{
		u32 frame2test = 0;
		u32 last_result_frame = 0;
		u8 inv_streak = 0;
		bool visible = true;
	};
private:
	OccqFace m_occq_face[R5_OCCQ_FACE_SLOTS];
	//	Bumped by every event that makes older pending queries meaningless (set_active edge, set_shadow/set_type change,
	//	destruction). A pending entry whose recorded generation differs is dropped at harvest instead of applied.
	u32 m_occq_gen = 1;

	//	R4's hud_light_apply/hud_light_restore save slot (lights_render.cpp). A HUD-mode light's owner authors position/direction
	//	in the HUD projection, while everything downstream of the light walk reads world space, so the walk transforms once at its
	//	top and restores once at its bottom (CRender::Render); the HUD-space value is what the owner's setters compare against
	//	next tick. R4 keeps this in a per-call xr_map; here it lives on the light, so no allocation.
	//	stored_right is transformed alongside them: R4's bracket saves only position and direction and leaves the roll
	//	reference in the owner's space. Transforming keeps the basis consistent (a world-space aim crossed with a HUD-space
	//	right would roll the cookie and shadow frustum) but applies a roll R4 never does, so a HUD light's cone is framed
	//	differently from R4 by construction.
	//	m_hud_xformed makes restore exact rather than flag-dependent: R4 re-tests get_hud_mode() on the way out, so a light
	//	whose owner clears the flag mid-walk keeps its transformed position forever.
	Fvector m_hud_saved_position = {0, 0, 0};
	Fvector m_hud_saved_direction = {0, 0, 0};
	Fvector m_hud_saved_right = {0, 0, 0};
	bool m_hud_xformed = false;

	//	The transformed basis the last accepted hud_to_world_apply() installed. Compared against the fresh transform there to
	//	detect that the world-space basis moved between brackets (see that function for why a moved basis must drop the frozen
	//	static-caster list and the bracket alone must not).
	Fvector m_hud_world_position = {0, 0, 0};
	Fvector m_hud_world_direction = {0, 0, 0};
	Fvector m_hud_world_right = {0, 0, 0};

	//	The shadow-caster gather's per-light sector seed, lazily resolved from stored_position, plus the dirty bit that
	//	invalidates it. R4's chain is light::spatial_move() -> get_sectors() -> ISpatial::spatial_updatesector() ->
	//	::Render->detectSector(sector_point), the entry point this renderer owns. The fields live on CLight_R5 rather than in a
	//	side table because no ISpatialOwner/SpatialComponent exists to hang the cache off.
	//	Dirty rule: set_position/set_rotation set a plain 'moved -> stale' bit, cleared by resolve_smap_sector() on the next real
	//	read (a light that never renders never pays a detectSector probe). m_smap_sector_dirty must stay a conservative
	//	superset of 'the seed might be stale'; mutable because const-shaped call sites resolve it. The sector-visibility
	//	admission gate re-arms it (seed_unresolved retry) when resolve_smap_sector() found no seed, since that function clears
	//	the bit even on a miss and the miss would otherwise be cached forever.
	//	m_smap_sector_gen guards what the dirty bit cannot: a light surviving a level transition. CRender::m_sectors is a
	//	by-value xr_vector<CSector_R5>, so UnloadSectors' clear() and LoadSectors' resize() invalidate every CSector_R5* taken
	//	into it (dangling, or reading as an unrelated sector of the new level). CRender::m_sectors_generation increments on both;
	//	resolve_smap_sector() re-resolves whenever its cached stamp disagrees, independent of the dirty bit.
	mutable CSector_R5* m_smap_sector = nullptr;
	mutable bool m_smap_sector_dirty = true;
	mutable u32 m_smap_sector_gen = 0;

	//	Owner-sector cache for the sector-visibility admission gate in phase_accumulate (r5_rendertarget_accum.cpp): R5's port of
	//	light::has_light_visible_from_sectors' loop over light::m_sectors, populated through detectSectorsBox (POINT) /
	//	detectSectorsFrustum (SPOT). CRender::light_visible_from_sectors (r5_sectors.cpp) is its sole reader and writer.
	//	Its dirty bit is separate from m_smap_sector_dirty: that one is cleared by whichever caller reaches
	//	resolve_smap_sector() first each frame, so a shared bit would let one reader's clear starve the other's refresh. This
	//	cache also depends on range and cone, and needs its own unresolved-owner retries.
	mutable xr_vector<CSector_R5*> m_light_sectors;
	mutable bool m_light_sectors_dirty = true;
	mutable u32 m_light_sectors_gen = 0;

	//	R4's static-caster cache, gated by its m_moving_frames settle counter (`< 32u`): R4 stops re-entering the sector/portal walk
	//	after 32 frames and renders the last populated static-pass containers untouched. R5 has no dsgraph, so the cache holds the
	//	walk's output per slot: render_smap_static_cached records each caster's (ShaderElement*, pass, LOD) as render_smap_static
	//	does, and a frozen frame replays that list with no traversal or frustum test. LOD is frozen too, as in R4.
	//	Six slots: slot 0 for a SPOT's walk, [0..5] for a POINT's faces (R4's six omnipart sublights each own a settle counter).
	//	Invalidation mirrors R4's spatial_move() gate on all four real triggers (set_position/set_rotation/set_range/set_cone), each
	//	comparing against the stored value with R4's eps before zeroing every slot's counter. It is not m_smap_sector_dirty, which is
	//	unconditional and would defeat the cache for owners that call a setter every tick with an unchanged value.
	//	m_static_caster_gen covers a hazard R4 lacks: the cached list holds raw dxRender_Visual* into the CPU scene graph, which
	//	LoadSectors/UnloadSectors free and rebuild per level (bumping RImplementation.m_sectors_generation).
	//	As in R2/R3/R4, reset_end() sets m_bFirstFrameAfterReset and the next Render() zeroes every light's m_static_caster_frames
	//	before returning, because camera position and other data are not ready in the first frame.
	mutable u8 m_static_caster_frames[6] = {};
	mutable u32 m_static_caster_gen = 0;
	mutable xr_vector<CachedStaticCasterDraw> m_static_caster_cache[6];
	//	1 = this slot's cache is in (SPass*, SGeometry*) order, 0 = the (E, iPass, V) order every writer produces. Cleared at
	//	the one clear site, render_smap_static_cached's fresh branch, because every rewrite of m_static_caster_cache happens
	//	inside that branch; a new writer elsewhere must clear it too. The frozen replay re-sorts in place once per freeze
	//	while this is 0.
	mutable u8 m_static_caster_mdi_order[6] = {};

	//	R4's is_sector_visible(pOutdoorSector) answer for this slot's walk, cached like m_static_caster_cache: refreshed only on
	//	a fresh walk and held across frozen frames, since R4's per-light traverse only runs inside its settle window. One slot per
	//	m_static_caster_frames slot (a point's six faces each run their own walk). The default true matches the detail
	//	manager's light_sector_visible default, so readers before the first walk, or with no outdoor sector loaded, see "visible".
	mutable bool m_static_caster_sector_visible[6] = {true, true, true, true, true, true};

public:
	//	Public reader for m_static_caster_sector_visible. Its readers are file-local free functions in r5_smap.cpp that the
	//	`friend class CRender` grant does not cover and that cannot be named friends (the friend declaration here would be
	//	their first, with external linkage, conflicting with their later `static` forward declaration).
	//	render_smap_static_cached is the sole writer, through its friend access.
	bool static_caster_sector_visible(u32 slot) const { return m_static_caster_sector_visible[slot]; }
private:

	//	R4's shadow-map size hysteresis: a cached previous size per light so a borderline light does not thrash its resolution
	//	on sub-1% noise and pay the destroy/create cost. Six slots like m_static_caster_frames (spot: slot 0, point: one per
	//	face). Zero = no cached size yet; the first call adopts the fresh value.
	mutable u32 m_smap_size[6] = {};

	//	Projected spot texture. R4's light::set_texture builds a dedicated shader per texture name; R5's accumulate pass is one
	//	embedded pipeline for every spot, so only the bound texture varies. Resolved eagerly by set_texture, at the owner's
	//	configuration call, because that is where R4 creates the cookie shader and starts the image load. An empty name clears
	//	back to no texture, as in R4.
	shared_str m_texture_name;
	ref_texture m_texture;

	//	Volumetric cone state. R4's `light` class carries the same four fields (flags.bVolumetric,
	//	m_volumetric_quality/_intensity/_distance) set by the same IRender_Light virtuals below. Only designated lights (the
	//	player flashlight, some lamps) get set_volumetric(true) from their config: a per-light opt-in.
	//	R4 initialises the distance to 0.1f, where it is the shadow projection's near plane; same default here.
	float m_virtual_size = 0.1f;

	bool m_volumetric = false;
	float m_volumetric_quality = 1.f;
	float m_volumetric_intensity = 1.f;
	float m_volumetric_distance = 15.f;

	//	Mirrors R4's player-light flag on `light`. The torch and the flashlight call set_is_playerlight(true);
	//	phase_accumulate applies the same headlamp intensity dim R4 applies in accum_volumetric.
	bool m_is_playerlight = false;

	//	IRender_Light::set_ortho/get_ortho. R4's light::export_ builds the spot shadow projection with
	//	build_projection_ortho when set; build_spot_xform reads it directly (CRender is a friend) to do the same.
	//	Nothing in xrGame calls set_ortho, so the default is false.
	bool m_ortho = false;

	//	Reflected/GI photon-mapped bounce samples. Mirrors shared light.h's indirect vector and photon count minus the
	//	IRender_Sector* field (R5's synthetic reflected draw registers no real IRender_Light/SpatialComponent). Regenerated lazily by
	//	CLight_R5::gi_generate() (out of line: it needs RImplementation's raycast DB) from gi_resolve_indirect().
	//	Seven sets, as in R4: a SPOT or unshadowed POINT accumulates from its own set (INDIRECT_WHOLE); a shadowed point accumulates
	//	from its six omnipart children's sets, one per face generated with that face's axis and PI_DIV_2 (R4's light::export_ pushes
	//	only the children into v_shadowed).
	//	m_indirect_built is one bit per slot, set once built against the current light state and photon budget, and cleared wholesale
	//	at the real-move gates R4's spatial_move() regenerates on (eps-gated set_position/_rotation/_range/_cone) plus set_active's
	//	activation edge. m_indirect_photon_budget records the build count so a live r2_gi_photons edit is honoured.
public:
	//	Public only because r5_rendertarget_accum.cpp's free functions (r5_render_indirect/r5_accum_reflected) name
	//	CLight_R5::Indirect for gi_resolve_indirect()'s return type; the fields that store it stay private, below.
	struct Indirect
	{
		Fvector P, D;
		float E;
	};
	//	Slots 0..5 are R4's cmDir face order (+X,-X,+Y,-Y,+Z,-Z); slot 6 is the
	//	light's own set.
	enum { INDIRECT_WHOLE = 6, INDIRECT_SLOTS = 7 };
private:
	mutable xr_vector<Indirect> m_indirect[INDIRECT_SLOTS];
	mutable int m_indirect_photon_budget = -1;
	mutable u32 m_indirect_built = 0;
	void gi_generate(u32 slot) const;

public:
	CLight_R5();
	virtual ~CLight_R5();

	virtual void set_type(LT type)
	{
		if (type != m_type)
			occq_reset();
		m_type = type;
	}
	virtual LT get_type() { return m_type; }
	//	Occlusion state access. Public because CRenderTarget::phase_occq (r5_rendertarget_accum.cpp) writes it; CRender's
	//	harvest and accessor use the same entry points. `slot` < R5_OCCQ_FACE_SLOTS: point face 0..5, or 0 for a spot.
	OccqFace& occq_face(u32 slot) { return m_occq_face[slot]; }
	const OccqFace& occq_face(u32 slot) const { return m_occq_face[slot]; }
	u32 occq_generation() const { return m_occq_gen; }
	//	Every face back to visible/test-now, and a new generation so queries already in flight are ignored when they land.
	void occq_reset()
	{
		++m_occq_gen;
		for (OccqFace& f : m_occq_face)
			f = OccqFace();
	}
	//	Activation edge only, as R4's set_active(true) -> spatial_register()+spatial_move(): the first indirect generation a
	//	newly-activated light gets. Re-calling with true on an active light is a no-op in R4 too (no position/rotation/range/cone
	//	changed), so this fires only on the false->true transition.
	virtual void set_active(bool b)
	{
		//	Any activation edge (torch toggles etc.) forces every face visible and orphans the queries still in flight. Edge only: an
		//	owner that re-asserts the same value each tick must not invalidate every pending result each frame.
		if (b != m_active)
			occq_reset();
		if (b && !m_active)
		{
			m_indirect_built = 0;
			//	R4's set_active(true) -> spatial_move() also zeroes m_moving_frames for a SPOT (light.cpp); a POINT's omnipart children
			//	are independent light* objects R4 never touches on the parent's activation, so only slot 0 (the spot walk's own slot)
			//	resets here and POINT face slots are untouched. Counts as 1 of the 6 m_static_caster_frames slots per event.
			if (SPOT == m_type)
			{
				if (RenderDebug::Enabled())
					++g_r5_br_reset_spot_activate;
				m_static_caster_frames[0] = 0;
			}
		}
		m_active = b;
	}
	virtual bool get_active() { return m_active; }
	//	R4's set_shadow(true) on a POINT deletes and recreates all six omnipart children (light.cpp): fresh light* objects, fresh
	//	settle counters. Only the off->on transition gets fresh casters; repeated true and a SPOT's own toggle (no omnipart
	//	children) leave the cache untouched. Counts as all 6 m_static_caster_frames slots per event.
	virtual void set_shadow(bool b)
	{
		//	A shadow toggle changes whether the light is queried at all (R4 recreates the omnipart children on it), so older state
		//	and pending queries are meaningless.
		if (b != m_shadow)
			occq_reset();
		if (b && !m_shadow && POINT == m_type)
		{
			if (RenderDebug::Enabled())
				++g_r5_br_reset_point_shadow;
			for (u8& f : m_static_caster_frames) f = 0;
		}
		m_shadow = b;
	}
	//	Raw m_shadow read, deliberately separate from is_shadowing(): the
	//	full-admission-drop test in phase_accumulate (progressive shadow-LOD
	//	residual) needs the light's own configured shadow flag, not the
	//	g_r5_noshadows-suppressed view (see that call site for why folding it in
	//	would diverge from R4 under -noshadows).
	bool get_shadow() const { return m_shadow; }
	//	R4's light::spatial_move OMNIPART arm: the registration sphere of one face of a shadowed point light's six-way split.
	//	R4's distance-driven per-face decisions read exactly this sphere, never the light's own position/range sphere (the
	//	parent's). `axis` is that face's cmDir[f].
	static void face_sphere(const Fvector& pos, const Fvector& axis, float range,
	                        Fvector& out_P, float& out_R)
	{
		out_R = range * M_SQRT1_2;
		out_P.mad(pos, axis, out_R);
	}
	//	R4's light::get_LOD() fade, evaluated against an explicit bounding sphere. A shadowed point light accumulates through
	//	its six OMNIPART children, whose spheres are face_sphere above, so the sphere is a parameter instead of derived from the
	//	light. R4's `distance = distSQ` side effect is not reproduced: its only consumer is SSS-slot bookkeeping, which R5 answers
	//	with a fresh per-frame distance read.
	static float lod_from_sphere(const Fvector& sphere_P, float sphere_R)
	{
		const float distSQ = Device.vCameraPosition.distance_to_sqr(sphere_P) + EPS;
		const float ssa = ps_r2_slight_fade * sphere_R / distSQ;
		return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
	}
	//	R4's light::spatial_move POINT/SPOT arms: this light's own registration sphere. POINT is the position/range sphere,
	//	SPOT the minimal enclosing cone sphere (obtuse, cone >= 90d, versus acute, as R4 branches it). Every consumer that meters
	//	a camera distance to a light (the LOD fade, grass-shadow admission, SSS-ext admission) reproduces R4's vis.distance,
	//	which is measured to this centre, never to the raw light position.
	void registration_sphere(Fvector& out_P, float& out_R) const
	{
		if (POINT == m_type)
		{
			out_P = stored_position;
			out_R = stored_range;
			return;
		}
		if (stored_cone >= PI_DIV_2)
		{
			out_P.mad(stored_position, stored_direction, stored_range);
			out_R = stored_range * tanf(stored_cone / 2.f);
			return;
		}
		out_R = stored_range / (2.f * _sqr(_cos(stored_cone / 2.f)));
		out_P.mad(stored_position, stored_direction, out_R);
	}
	//	R4's light::get_LOD(). `if (!flags.bShadow) return 1`, so it only matters for a shadowing light: unshadowed callers
	//	always see 1. Reads this light's own registration sphere; a shadowed point light's per-face draws use face_sphere and
	//	phase_accumulate's per-face fade instead.
	float get_LOD() const
	{
		if (!m_shadow)
			return 1.f;
		Fvector sphere_P;
		float sphere_R;
		registration_sphere(sphere_P, sphere_R);
		return lod_from_sphere(sphere_P, sphere_R);
	}
	//	Progressive shadow-LOD fade and -noshadows/-r4_dev suppression, folded onto this one accessor: every shadow-facing
	//	consumer reads is_shadowing() first, and unlike get_active() it is not part of IRender_Light, so xrGame never calls it and
	//	renderer-only admission logic here cannot corrupt gameplay-visible state.
	//	g_r5_noshadows: R4's suppression, re-tested live.
	//	get_LOD() > ps_r2_shadow_lod_min: R4's progressive-LOD admission gate. R4 drops a rejected light from the frame
	//	entirely; R5's admission loop lives in the render-target layer, so a rejected light still accumulates unshadowed.
	//	R4's other AND term, has_light_visible_from_sectors(*this), is CRender::light_visible_from_sectors (r5_sectors.cpp),
	//	gated in phase_accumulate's admission loop.
	bool is_shadowing() const
	{
		if (!m_shadow || g_r5_noshadows)
			return false;
		return get_LOD() > ps_r2_shadow_lod_min;
	}
	//	All three discard the caller's value as R4 does: storing the config value faithfully produces a visibly different game.
	//	  * set_volumetric: R4 forces b TRUE for every light whenever ps_ssfx_volumetric.x > 0 (shipped at 1.0), so on R4
	//	    essentially every light is volumetric. Honouring the per-light flag leaves a camp full of lamps with a single
	//	    volumetric light, the player's torch.
	//	  * set_volumetric_intensity: R4 ignores the argument and re-reads the global ps_ssfx_volumetric.y.
	//	  * set_volumetric_distance: R4 pins 1.0 unconditionally, regardless of the config key.
	//	Keeping the caller's value while phase_accumulate caps the march at min(range, distance) would collapse the cone to
	//	one metre against R4's distance*range*0.95 (see the cone-reach note there).
	virtual void set_volumetric(bool b)
	{
		if (ps_ssfx_volumetric.x > 0)
			b = true;
		m_volumetric = b;
	}
	virtual void set_volumetric_quality(float f) { m_volumetric_quality = f; }
	virtual void set_volumetric_intensity(float) { m_volumetric_intensity = ps_ssfx_volumetric.y; }
	virtual void set_volumetric_distance(float) { m_volumetric_distance = 1.0f; }
	//	The float is the interface's change-detection epsilon, not a range: callers pass their own eps on every move, and
	//	treating it as a radius collapses the beam to a centimetre light. Range moves only through set_range.
	//	Both flip m_smap_sector_dirty (see that field for why rotation dirties the seed too) and carry R4's eps-gate, which
	//	resets m_static_caster_frames only on a real move. R4's light::set_position returns before touching anything when the
	//	value is within eps, so a sub-epsilon move neither re-stores the position nor re-seeds the smap sector.
	virtual void set_position(const Fvector& P, const float eps = EPS)
	{
		if (stored_position.similar(P, eps))
			return;
		//	A real move resets all 6 m_static_caster_frames slots.
		if (RenderDebug::Enabled())
			++g_r5_br_reset_position;
		for (u8& f : m_static_caster_frames) f = 0;
		m_indirect_built = 0;
		stored_position.set(P);
		m_smap_sector_dirty = true;
		m_light_sectors_dirty = true;
	}
	virtual void set_rotation(const Fvector& D, const Fvector& R, const float eps = EPS)
	{
		//	R4's eps-gate (xrRender/light.cpp): the dot test reads the old stored direction against the raw incoming D and, on a
		//	real change, gates both the caster-frame reset and spatial_move()'s registration-sphere refresh (a SPOT's sphere is
		//	position+direction*R), so a sub-epsilon rotation must not re-seed m_light_sectors. Counted as its own cause.
		//	m_smap_sector_dirty stays unconditional below (see its field comment).
		if (!fsimilar(1.f, stored_direction.dotproduct(D), eps))
		{
			if (RenderDebug::Enabled())
				++g_r5_br_reset_rotation;
			for (u8& f : m_static_caster_frames) f = 0;
			m_indirect_built = 0;
			m_light_sectors_dirty = true;
		}
		//	Normalized at store time, as R4's unconditional direction.normalize(D) (light.cpp): the basis builders' magnitude test
		//	must see a unit vector, never the raw caller input.
		stored_direction.normalize(D);
		//	Right diverges from R4's unconditional right.normalize(R): "none supplied" needs a safe zero state (see stored_right).
		if (R.square_magnitude() > EPS)
			stored_right.normalize(R);
		else
			stored_right.set(0.f, 0.f, 0.f);
		m_smap_sector_dirty = true;
	}
	//	R4's eps-gate for range/cone resets m_static_caster_frames like set_position/set_rotation above. set_range scales its
	//	epsilon by the range (eps = max(range*0.1f, EPS)); set_cone uses fsimilar's default EPS. Reproduced so an owner that
	//	re-applies an effectively-unchanged value every tick does not keep zeroing the 32-frame settle counters. As in
	//	set_position, a sub-epsilon cone/range is not re-stored either.
	virtual void set_cone(float angle)
	{
		if (fsimilar(stored_cone, angle))
			return;
		//	A real move resets all 6 m_static_caster_frames slots.
		if (RenderDebug::Enabled())
			++g_r5_br_reset_cone;
		for (u8& f : m_static_caster_frames) f = 0;
		m_indirect_built = 0;
		stored_cone = angle;
		m_light_sectors_dirty = true;
	}
	virtual void set_range(float R)
	{
		float eps = _max(stored_range * 0.1f, EPS);
		if (fsimilar(stored_range, R, eps))
			return;
		//	A real move resets all 6 m_static_caster_frames slots.
		if (RenderDebug::Enabled())
			++g_r5_br_reset_range;
		for (u8& f : m_static_caster_frames) f = 0;
		m_indirect_built = 0;
		stored_range = R;
		m_light_sectors_dirty = true;
	}
	//	Stored, not discarded: R4 uses virtual_size as the shadow projection's NEAR plane (its light export builds the
	//	projection from cone+tan_shift, 1.f, virtual_size, range+EPS_S), default 0.1. A hardcoded 0.05 would give a 500:1
	//	far/near ratio that crushes the usable depth range into the top 0.16 of the buffer; the flat bias then swamps surface
	//	separation and shadowed lights read as self-occluded.
	virtual void set_virtual_size(float R) { m_virtual_size = R; }
	float get_virtual_size() const { return m_virtual_size; }
	//	Eager create, as R4's light::set_texture (xrRender/light.cpp) builds the cookie shader at the owner's configuration call.
	//	ref_texture::create registers the texture and admits its load onto the loader pool (resptrcode_texture::create,
	//	xrRenderVK/vkSH_Texture.cpp); the load stays asynchronous. It MUST stay here, not move to the first read: resolving at the
	//	first accumulate starts the load from the very draw that needs it, which then binds an unresident image.
	virtual void set_texture(LPCSTR name)
	{
		shared_str new_name = (name && name[0]) ? shared_str(name) : shared_str();
		if (new_name.equal(m_texture_name))
			return;
		m_texture_name = new_name;
		if (m_texture_name.size())
			m_texture.create(m_texture_name.c_str());
		else
			m_texture.destroy();
	}
	//	Null when the owner set no cookie.
	const ref_texture& get_texture() const { return m_texture; }
	virtual void set_color(const Fcolor& C) { stored_color.set(C); }
	virtual void set_color(float r, float g, float b) { stored_color.set(r, g, b, 1.f); }
	virtual void set_hud_mode(bool b) { m_hud = b; }
	//	Accumulation accessors. R4 transforms the position to view space in accum_point/accum_spot via Device.mView; R5 does the
	//	same in phase_accumulate before upload.
	virtual const Fvector& get_position() const { return stored_position; }
	const Fvector& get_direction() const { return stored_direction; }
	//	IRender_Light::get_rotation: as R4's light::get_rotation, the unit direction passed to set_rotation (the same value as
	//	stored_direction), not the roll vector (that is get_right).
	virtual const Fvector& get_rotation() const { return stored_direction; }
	//	Unit, or exactly zero when the owner supplied none (see stored_right). Pass it to any basis builder whose result must
	//	carry the light's roll; pass a zero vector where the hull is roll-invariant, so the fallback branch is selected on purpose.
	virtual const Fvector& get_right() const { return stored_right; }
	float get_range() const { return stored_range; }
	virtual const float& get_cone() const { return stored_cone; }
	const Fcolor& get_color() const { return stored_color; }
	//	The seed sector for this light's shadow-caster gather: m_smap_sector's lazy resolution, out of line because it needs
	//	RImplementation. Called from render_spot_smap/render_point_smap once per light per frame. nullptr means the light's
	//	position resolved to no loaded sector (detectSector's miss case); callers MUST treat that as "fall back to the flat
	//	walk", never as "no casters".
	CSector_R5* resolve_smap_sector() const;
	//	Lazy-resolves one slot of m_indirect, out of line like resolve_smap_sector() above (it needs RImplementation's raycast
	//	DB). Rebuilds the slot when it has not been built since the last real move or activation, or r2_gi_photons no longer
	//	matches the budget the sets were built with. Called once per drawn face of an admitted shadowed POINT, or once with
	//	INDIRECT_WHOLE for a spot or unshadowed point, per frame; gated on R2FLAG_GI before this is reached.
	const xr_vector<Indirect>& gi_resolve_indirect(u32 slot = INDIRECT_WHOLE) const;
	bool get_volumetric() const { return m_volumetric; }
	float get_volumetric_quality() const { return m_volumetric_quality; }
	float get_volumetric_intensity() const { return m_volumetric_intensity; }
	float get_volumetric_distance() const { return m_volumetric_distance; }
	virtual bool get_hud_mode() { return m_hud; }
	//	R4's hud_light_apply/hud_light_restore, called once each by CRender::Render around the whole light walk; the
	//	m_hud_saved_* fields carry the contract. Idempotent both ways: a second apply cannot double-transform and a restore
	//	without an apply is a no-op.
	void hud_to_world_apply()
	{
		if (!get_hud_mode() || m_hud_xformed)
			return;
		//	Denominator for g_r5_hud_basis_resets: counted after the two early returns, so it is exactly the population that can
		//	reach that gate. RenderDebug::Enabled() is read at the site, never cached.
		if (RenderDebug::Enabled())
			++g_r5_hud_basis_applies;
		m_hud_saved_position = stored_position;
		m_hud_saved_direction = stored_direction;
		m_hud_saved_right = stored_right;
		Device.hud_to_world(stored_position);
		Device.hud_to_world_dir(stored_direction);
		Device.hud_to_world_dir(stored_right);
		//	The settle counter is not reset merely because the bracket ran. R4's hud_light_apply (lights_render.cpp) assigns
		//	position/direction as fields, reaching none of the paths that zero m_moving_frames (spatial_move(), or the
		//	m_bFirstFrameAfterReset arm of CRender::Render): an R4 HUD light refreshes its static casters through its ordinary settle
		//	window and then freezes. Zeroing on every bracket would pin the counter at 0 and pay a full sector traverse plus static walk
		//	every frame.
		//	It is reset when the transformed basis itself moved. R4 builds a HUD light's shadow frustum in light::export_ (frame-guarded
		//	xform_calc, reached from CLight_DB::add_light before hud_light_apply), so it freezes its list against the frustum that
		//	gathered it. R5's build_spot_xform/build_point_xform read get_position()/get_direction() live inside this bracket every
		//	frame, so without this gate a frozen list could be replayed under a frustum that has since moved. The epsilon is the
		//	eps-gated setters' own, so a bracket that reproduces the same world basis costs nothing.
		//	The sector seed and the GI photon set reset with it: R5 rebuilds all three from the transformed basis inside this bracket
		//	(resolve_smap_sector() seeds the re-enabled static walk; gi_generate() ray-casts from stored_position/stored_direction),
		//	where R4 computes its equivalents outside, in spatial_move(). Nothing else refreshes them for a light placed once.
		if (!m_hud_world_position.similar(stored_position, EPS) ||
		    !m_hud_world_direction.similar(stored_direction, EPS) ||
		    !m_hud_world_right.similar(stored_right, EPS))
		{
			//	The one cause-attributed reset count: only this branch means the basis-move gate fired. The walk-site counters in
			//	r5_smap.cpp cannot separate this cause from an eps-gated setter, a sector-generation change or a truncated retry.
			if (RenderDebug::Enabled())
				++g_r5_hud_basis_resets;
			for (u8& f : m_static_caster_frames) f = 0;
			m_smap_sector_dirty = true;
			m_light_sectors_dirty = true;
			m_indirect_built = 0;
			m_hud_world_position = stored_position;
			m_hud_world_direction = stored_direction;
			m_hud_world_right = stored_right;
		}
		m_hud_xformed = true;
	}
	void hud_to_world_restore()
	{
		if (!m_hud_xformed)
			return;
		stored_position = m_hud_saved_position;
		stored_direction = m_hud_saved_direction;
		stored_right = m_hud_saved_right;
		m_hud_xformed = false;
	}
	virtual void set_is_playerlight(bool b) { m_is_playerlight = b; }
	virtual bool get_is_playerlight() { return m_is_playerlight; }
	virtual void set_ortho(bool b)
	{
		if (m_ortho == b)
			return;
		//	The shadow frustum changes shape, so cached static casters were gathered against the old one (as in set_cone).
		for (u8& f : m_static_caster_frames) f = 0;
		m_ortho = b;
	}
	virtual bool get_ortho() { return m_ortho; }
	virtual vis_data& get_homdata() { return m_hom; }
	virtual void set_occq_mode(bool b) { m_occq = b; }
	virtual bool get_occq_mode() { return m_occq; }
	virtual void set_ignore_object(CObject* O) { m_ignore = O; }
	virtual CObject* get_ignore_object() { return m_ignore; }
	virtual void set_decor_object(CObject* O, int index = 0) { m_decor[index] = O; }
	virtual CObject* get_decor_object(int index = 0) { return m_decor[index]; }
	virtual void destroy(bool = true);
};

//	R4's light basis, in the one place both the shadow projection and the light volume hull reach it: computing it
//	separately would frame the beam differently in each.
//	`right` non-degenerate means the owner supplied a roll reference: the basis is built from it and re-orthonormalized. A
//	zero `right` selects world up, biased onto Z when the light points nearly straight up or down. Returns the UP vector
//	build_camera_dir consumes; the right vector is recovered from the cross product and is not an output.
IC Fvector r5_light_basis_up(const Fvector& dir, const Fvector& right)
{
	Fvector up;
	if (right.square_magnitude() > EPS)
	{
		up.crossproduct(dir, right);
		//	A right vector parallel to the direction leaves nothing to cross: not a supplied roll, so it falls through to world up.
		if (up.square_magnitude() > EPS)
		{
			up.normalize();
			return up;
		}
	}
	up.set(0.f, 1.f, 0.f);
	if (_abs(up.dotproduct(dir)) > .99f)
		up.set(0.f, 0.f, 1.f);
	Fvector fallback_right;
	fallback_right.crossproduct(up, dir);
	fallback_right.normalize();
	up.crossproduct(dir, fallback_right);
	up.normalize();
	return up;
}

class CGlow_R5 : public IRender_Glow
{
	bool m_active = false;

public:
	virtual void set_active(bool b) { m_active = b; }
	virtual bool get_active() { return m_active; }
	virtual void set_position(const Fvector&, const float = EPS_L) {}
	virtual void set_direction(const Fvector&) {}
	virtual void set_radius(float) {}
	virtual void set_texture(LPCSTR) {}
	virtual void set_color(const Fcolor&) {}
	virtual void set_color(float, float, float) {}
};

	//	A `build.lights` chunk-1 record: R5's copy of the fields R4's LoadHemi pulls off R_Light into a shared `light`. Not a
	//	`light` and not a CLight_R5: the hemi set is read-only after level load, so it needs none of CLight_R5's mutable state,
	//	ISpatialOwner registration or `dcast_Light`. A free top-level struct (not nested in CRender) so xrRender/LightTrack.h can
	//	forward-declare it without including this header.
struct SHemiLight
{
	Fvector position;
	float range;
	Fcolor color;
	float attenuation0, attenuation1, attenuation2;
	float falloff;
};

	//	The R5-native record LoadStaticLights folds a non-directional fsL_LIGHT_DYNAMIC record into. R4's static-point branch
	//	sets only position/range/color for this case (no attenuation/falloff, unlike SHemiLight), which is all this carries.
	//	Not a CLight_R5 and not R4's `light`, the same boundary as SHemiLight: read-only level data, not a live,
	//	spatially-registered dynamic light. CRender::v_static_feed is the one place a record becomes a CLight_R5, and only
	//	while r2_allow_r1_lights is set.
struct SStaticLight
{
	Fvector position;
	float range;
	Fcolor color;
};

//	One square tile of the spot shadow atlas, in texels from the atlas's top-left corner.
struct R5SmapRect
{
	u32 x = 0, y = 0, size = 0;
};

//	R4's light::optimize_smap_size (r5_smap.cpp): the adaptive shadow-map edge for a spot light or one point face,
//	with R4's hysteresis against the size cached on the light. Mutates that cache, so call it once per light per
//	frame.
u32 r5_compute_smap_size(CLight_R5* L, const Fvector& sphere_P, float sphere_R,
                         const Fvector& direction, float cone, u32 slot);

class CRender : public IRender_interface, public IDSGraphManager, public pureFrame
{
public:
	// Shared blenders spell the A-test mode through this class; the values are R4's.
	enum
	{
		MSAA_ATEST_NONE = 0x0,
		MSAA_ATEST_DX10_0_ATOC = 0x1,
		MSAA_ATEST_DX10_1_NATIVE = 0x2,
		MSAA_ATEST_DX10_1_ATOC = 0x3,
	};

	R5_ShaderOptions o;

	//	Height-map source names Blender_BmmD publishes for terrain blenders; only R4's blur blender consumes them, R5 just
	//	provides the slot.
	LPCSTR MapTextures[4] = {};

	// Null until the model layer is created; the console dump commands null-check it.
	CModelPool* Models = nullptr;
	CPSLibrary PSLibrary;
	CRenderTarget* Target = nullptr;
	// Grass and small bushes. Owned here as in R4; the shared manager reads RImplementation.Details by name in MT_CALC.
	CDetailManager* Details = nullptr;
	//	True when a level.details is loaded. Details->Load() closes dtFS once the slots are copied out, so dtSlots is the
	//	loaded marker (as in R1-R4).
	bool has_details() const;
	//	Bullet holes, blood and decals: R4's Wallmarks. Created in CRender::create (not the constructor, which runs at
	//	static-init before the device and RCache exist, and the engine captures RCache's dynamic VB in its own ctor), replaced
	//	by level_Load and deleted by level_Unload (r5_loader.cpp): it is null after a level unloads, as in R4. The entry-point
	//	virtuals below forward here without a null check.
	CWallmarksEngine* m_wallmarks_engine = nullptr;

	// Level-wide geometry, filled by the level loader and indexed by the ids
	// stored in every OGF. The `x`-prefixed set is the alternative (fast-path,
	// shadow-only) geometry a visual asks for with _alt = TRUE.

	//	Every registered dynamic light, for the accumulation phase to walk. R5
	//	has no dsgraph to capture lights, so the list is raw and unfiltered.
	xr_vector<CLight_R5*> v_all_lights;

	//	Static-hemi set, loaded once per level in level_Load (build.lights chunk 1, mirroring R4's LoadHemi) and cleared in
	//	level_Unload. Its only reader is CROS_impl::prepare_lights' R5 arm, which narrows it through v_hemi_grid below, so this
	//	never touches g_SpatialSpaceLights or CLight_R5.
	//	INVARIANT: these records must never be pushed into v_all_lights or walked by CRenderTarget::phase_accumulate. They are R4's
	//	`bStatic` hemi lights (R4's bStatic skip in add_light is this rule); static lighting already lives in lightmaps, so
	//	accumulating them as dynamic lights would double-light the level. Observable: the '* VK light list: %u held' count (which
	//	walks v_all_lights only) must not change across a level load with a non-trivial hemi set.
	xr_vector<SHemiLight> v_hemi;

	//	Uniform XZ grid over v_hemi, built once after the set is loaded (the lights never move). A light is listed in every cell
	//	its range box touches, so a query for an object's box returns every light whose range sphere can reach the object, as
	//	v_hemi indices in ascending order without duplicates (the order a linear scan of v_hemi visits them in).
	struct HemiGrid
	{
		float ox = 0.f, oz = 0.f; // grid origin, XZ
		float cell = 0.f;         // cell edge in metres
		float inv = 0.f;          // 1 / cell
		u32 nx = 0, nz = 0;
		xr_vector<u32> start;     // nx * nz + 1 offsets into items (CSR)
		xr_vector<u32> items;     // v_hemi indices, ascending within a cell

		void build(const xr_vector<SHemiLight>& lights);
		void clear();
		//	Replaces `out` with the indices of the lights listed in any cell the box
		//	[p.xz - reach, p.xz + reach] touches.
		void query(const Fvector& p, float reach, xr_vector<u32>& out) const;
		u32 cell_count() const { return nx * nz; }

	private:
		u32 axis_cell(float v, float origin, u32 n) const;
	};
	HemiGrid v_hemi_grid;

	//	fsL_LIGHT_DYNAMIC's non-directional records (R4's static-point branch), loaded by LoadStaticLights from level_Load and
	//	cleared by UnloadStaticLights from level_Unload. Authoritative storage, never walked by CRenderTarget::phase_accumulate;
	//	v_static_feed is the only bridge into the light loop.
	xr_vector<SStaticLight> v_static;

	//	Whether fsL_LIGHT_DYNAMIC carried a directional record this level: R4's load-time invariant ("Where is sun?") as a live
	//	flag, so IsSun() has something to gate on. The record's direction/color are never read into
	//	GetSunDirection/GetSunColor: R5 recomputes those every frame from the environment with R4's adapted-direction formula.
	//	The flag only says a sun exists to recompute.
	bool m_has_sun_record = false;

	//	The live bridge from v_static into RImplementation.v_all_lights, the one vector CRenderTarget::phase_accumulate walks.
	//	Grown/shrunk by UpdateStaticLightFeed (CRender::Render, every frame) as r2_allow_r1_lights flips; empty whenever the
	//	flag is off, so v_all_lights and every counter phase_accumulate derives from it are absent rather than inactive.
	//	Entries are CLight_R5 instances (light_create()'s product, the only concrete type the accumulation loop accepts), one
	//	per live v_static record; the record itself never becomes one.
	xr_vector<CLight_R5*> v_static_feed;
	typedef svector<D3DVERTEXELEMENT9, MAXD3DDECLLENGTH + 1> VertexDeclarator;
	xr_vector<VertexDeclarator> nDC, xDC;
	xr_vector<ID3DVertexBuffer*> nVB, xVB;
	xr_vector<ID3DIndexBuffer*> nIB, xIB;
	xr_vector<FSlideWindowItem> SWIs;
	xr_vector<ref_shader> Shaders;
	xr_vector<dxRender_Visual*> Visuals;

	//	R5-owned sector/portal storage. Loaded by LoadSectors from level_Load, torn down by UnloadSectors from level_Unload;
	//	r5_sectors.h owns the element types. m_portals is sized once from fsL_PORTALS's byte count before any sector references
	//	a portal by ID and never grows for the level's lifetime, so pointers into it (CPortal_R5::front/back) stay valid without
	//	R4's per-portal xr_new/xr_delete. rmPortals keeps R4's name for direct comparison.
	xr_vector<CPortal_R5> m_portals;
	xr_vector<CSector_R5> m_sectors;
	CDB::MODEL* rmPortals = nullptr;
	//	Largest-root-box sector: R4's outdoor-sector heuristic (no on-disk flag says which sector is outdoors).
	CSector_R5* pOutdoorSector = nullptr;
	//	R4's detectSector result cache: CRender::Calculate's frame-to-frame sector-change memory. Reset by
	//	LoadSectors/UnloadSectors; Calculate() advances it once per frame the camera has moved.
	CSector_R5* pLastSector = nullptr;
	//	R4's vLastCameraPos: Calculate()'s motion gate for the cache above. It skips the detect ray on a frame the camera has
	//	not moved, which also keeps OnSectorChanged from firing while stationary. Reset on both level load and unload.
	Fvector vLastCameraPos = {0.f, 0.f, 0.f};
	//	Bumped by LoadSectors and UnloadSectors: CLight_R5::resolve_smap_sector's guard against a light surviving a level
	//	transition with a cached CSector_R5* into the old (freed or reused) m_sectors storage. See m_smap_sector_gen.
	u32 m_sectors_generation = 0;

	// The four accessors the shared visual layer loads geometry through (FVisual.cpp, FTreeVisual.cpp). Out of line in r5.cpp
	// because they range-check and report a bad id instead of reading past the vector (a level built against a different
	// engine version produces one, and a silent overread is unreadable in a crash log).
	D3DVERTEXELEMENT9* getVB_Format(int id, BOOL _alt = FALSE);
	ID3DVertexBuffer* getVB(int id, BOOL _alt = FALSE);
	ID3DIndexBuffer* getIB(int id, BOOL _alt = FALSE);
	FSlideWindowItem* getSWI(int id);
	//	R4's non-virtual accessor, same name and bounds-checked shape: CSector_R5::load resolves each fsP_Portals u16 ID to its
	//	pre-sized portal shell through it.
	IRender_Portal* getPortal(int id);
	//	The real sector count; IRender_interface's default is a hardcoded 0.
	virtual size_t SectorsCount() { return m_sectors.size(); }
	virtual ref_shader getShader(int id);

private:
	void LoadBuffers(CStreamReader* fs, BOOL _alternative);
	void LoadVisuals(IReader* fs);
	void LoadSWIs(CStreamReader* fs);
	//	Builds the VkPipelines the level's own geometry will ask for, at load instead of mid-frame. See r5_loader.cpp for what
	//	it can and cannot warm.
	void PrewarmPipelines();
	//	Sector storage load/unload (r5_sectors.cpp). sector_at is declared here, apart from the public virtual getSector(int), on
	//	purpose: it is the load-time lookup LoadSectors uses to wire CPortal_R5::front/back from a portal record's u16 sector
	//	IDs. The two-arg direction-probe detectSector overload sits beside it: R4 keeps it public, but only
	//	CRender::detectSector(P) calls it here.
	void LoadSectors(IReader* fs);
	void UnloadSectors();
	CSector_R5* sector_at(int id);
	IRender_Sector* detectSector(const Fvector& P, Fvector& dir);

	//	fsL_LIGHT_DYNAMIC load/unload, called only from level_Load/level_Unload, like LoadSectors/UnloadSectors above.
	void LoadStaticLights(IReader* fs);
	void UnloadStaticLights();
	//	Per-frame consumption gate (CRender::Render(), ahead of Target->phase_accumulate()): grows/shrinks v_static_feed against
	//	r2_allow_r1_lights and re-tests every live entry's fog_distance each frame, as R4's add_light static arm does.
	void UpdateStaticLightFeed();

public:

	// Per-shader extra defines (uber_deffer's tessellation options). R4 shape: blenders push options around a compile,
	// shader_compile appends them to the define set, then clearAllShaderOptions.
	// Thread-local: the whole add..compile..clear sequence runs on the thread compiling the blender, and compiles run on
	// several threads at once (the spawn prefetch thread, and the main thread's lazy _CreatePS, which holds no blender and must
	// never see a blender's options). One shared list would leak one thread's defines into another thread's shader, registered
	// under that shader's name, and be mutated while the other iterates it. Released rather than cleared so a worker's
	// thread-exit teardown has no buffer left to free.
	inline static thread_local xr_vector<std::pair<shared_str, shared_str>> m_ShaderOptions;
	void addShaderOption(const char* name, const char* value)
	{
		m_ShaderOptions.emplace_back(shared_str(name), shared_str(value));
	}
	void clearAllShaderOptions() { xr_vector<std::pair<shared_str, shared_str>>().swap(m_ShaderOptions); }

	// The CLSID switch from r2_blenders.cpp, reachable as RImplementation.blender_create as the shared palette code spells it.
	// Defined in r5_blenders.cpp; r2_blenders.cpp is not compiled because it defines these as members of R4's CRender.
	virtual IBlender* blender_create(CLASS_ID cls);
	virtual void blender_destroy(IBlender*& B);

	CRender()
	{
		HudLoadingSet(false);
		m_MSAASample = -1;
	}

	virtual GenerationLevel get_generation() { return GENERATION_R2; }
	virtual bool is_sun_static() { return o.sunstatic; }
	//	MUST report R4's own top DX-level value (0x000A0001), not an R5-only class: shipped scripts test
	//	`render_get_dx_level() == 655361` for equality to select the DX10.1+/DX11 lighting path, so any higher value silently
	//	drops those branches.
	virtual DWORD get_dx_level() { return 0x000A0001; }

	//	Sun values for the game-side Lua bindings (level.get_sun_*). R4 answers these from its adapted sun light; R5 has no light
	//	database, so the bodies recompute the same values from the same environment source. The direction half is not on the
	//	interface: it is shared with GetSunPosition and read by CROS_impl::calc_sun_value for the per-object sun-occlusion ray.
	Fvector GetSunDirection();
	virtual Fvector GetSunPosition();
	virtual Fcolor GetSunColor();
	virtual float GetSunIntensity();
	virtual bool IsSun();

	virtual void create();
	virtual void destroy();
	virtual void reset_begin();
	virtual void reset_end();

	virtual void level_Load(IReader*);
	virtual void level_Unload();

	// pureFrame: drains the model delete queue every frame, as R4 does.
	virtual void _BCL OnFrame();

	virtual HRESULT shader_compile(LPCSTR name, DWORD const* pSrcData, UINT SrcDataLen,
	                               LPCSTR pFunctionName, LPCSTR pTarget, DWORD Flags, void*& result);

	virtual LPCSTR getShaderPath() { return "r3\\"; }
	//	The public sector queries, filled from the private sector_at/detectSector(P,Fvector&) seams above (r5_sectors.cpp).
	//	translateSector sits with them because R4 declares all four together.
	virtual IRender_Sector* getSector(int id) { return sector_at(id); }
	virtual IRenderVisual* getVisual(int id);
	virtual IRender_Sector* detectSector(const Fvector& P);
	IRender_Sector* detectLastSector(const Fvector& P);
	//	Static-wallmark sector admission (WallmarksEngine.cpp's USE_VK branch): mirrors R4 CDSGraphManager::is_sector_visible
	//	(r__dsgraph_manager.h): true for the traversal's start sector (pLastSector, including both null) or a sector with a
	//	non-empty m_camera_sector_frustums entry, false otherwise. Defined in r5_sectors.cpp beside detectLastSector.
	bool is_sector_visible(const IRender_Sector* sector) const;
	int translateSector(IRender_Sector* pSector);
	//	Non-recursive volume-touch helpers, public like translateSector and detectSector above and like R4's
	//	detectSectors_sphere/frustum: the per-light shadow gather calls them directly. Defined beside TraverseSectors in
	//	r5_sectors.cpp; SectorVisitor/SectorTraverseStats are in r5_sectors.h.
	void detectSectorsBox(CSector_R5* sector, const Fvector& center, const Fvector& half_dim, const SectorVisitor& visit);
	void detectSectorsFrustum(CSector_R5* sector, const CFrustum& frustum, const SectorVisitor& visit);
	//	R5's port of light::has_light_visible_from_sectors (xrRender/light.cpp), backing phase_accumulate's per-light admission
	//	loop (r5_rendertarget_accum.cpp). The fail-open rules and the R4 citation are on the definition (r5_sectors.cpp).
	bool light_visible_from_sectors(CLight_R5* L);
	virtual IRender_Target* getTarget() { return &m_target; }

	virtual void flush() {}
	virtual void add_Occluder(Fbox2&) {}

	//	Wallmarks: R4's forwarding chain, inlined onto R5's engine instance. The two ref_shader overloads are R4 CRender
	//	members, not interface virtuals, but carry the suppress_wm and VERIFY2 gates every other entry point funnels through, so
	//	the interface virtuals route as R4's do.
	virtual void add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true)
	{
		add_StaticWallmark(S, P, s, T, V, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
	}
	virtual void add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl, bool ignore_opt, float rotation)
	{
		if (T->suppress_wm) return;
		VERIFY2(_valid(P) && _valid(s) && T && V && (s > EPS_L), "Invalid static wallmark params");
				m_wallmarks_engine->AddStaticWallmark(T, V, P, &*S, s, ttl, ignore_opt, rotation);
	}
	virtual void add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true)
	{
		add_StaticWallmark(pArray, P, s, T, V, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
	}
	virtual void add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl, bool ignore_opt, float rotation)
	{
		dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
		ref_shader* pShader = pWMA->dxGenerateWallmark();
		if (pShader) add_StaticWallmark(*pShader, P, s, T, V, ttl, ignore_opt, rotation);
			}
	virtual void add_StaticWallmark(const wm_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V)
	{
		dxUIShader* pShader = (dxUIShader*)&*S;
		add_StaticWallmark(pShader->hShader, P, s, T, V, 0.0f, false, true);
	}
	virtual void clear_static_wallmarks() { m_wallmarks_engine->clear(); }
	//	Bodies in r5.cpp, not inline: the IKinematics* -> CKinematics* downcast must see the complete type. CKinematics inherits
	//	FHierrarhyVisual first and IKinematics second, so the base pointer sits at a nonzero offset; with only a forward
	//	declaration a C-style cast degrades to reinterpret_cast, skips the adjustment, and every member read lands at the wrong
	//	offset. R4 makes the same cast where the skeleton header is included.
	virtual void add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray,
	                                  const Fvector& start, const Fvector& dir, float size, float ttl, bool ignore_opt);
	virtual void remove_SkeletonWallmarksFromObject(IKinematics* obj);
	virtual void update_Wallmarks() { m_wallmarks_engine->UpdateWallmarks(); }
	virtual IRender_Light* light_create()
	{
		CLight_R5* L = xr_new<CLight_R5>();
		v_all_lights.push_back(L);
		return L;
	}

	//	Out of line: CROS_impl is only known to r5.cpp, which includes xrRender/LightTrack.h. One definition site is also what
	//	makes apply_object's downcast sound (see there).
	virtual IRender_ObjectSpecific* ros_create(IRenderable*);
	virtual void ros_destroy(IRender_ObjectSpecific*& p) { xr_delete(p); }
	virtual IRender_Glow* glow_create() { return xr_new<CGlow_R5>(); }

	//	Per-object lighting for model shaders. Static geometry samples its hemi term from the level lightmap; a model has none,
	//	so with these unset its hemi reads zero and the object goes black wherever the sun does not reach. Filled by apply_object
	//	from the object's CROS_impl, as R4's apply_object fills its three.
	//	Initial values only (frame zero, and draws whose object carries no ROS): R4's open-sky ceiling at the default
	//	r2_dhemi_sky_scale (0.08): the per-face sums of LightTrack's 26-entry `hdir` table with every ray reaching the sky, times
	//	that scale, floored at CROS_impl::update's 1/255 (no hdir entry points below the horizon, hence the floor on the down
	//	face). Face order is CROS_impl's: +X +Y +Z then -X -Y -Z. A real traced object lands at or below these.
	float o_hemi = 0.75f * 0.08f;
	float o_sun = 0.75f;
	float o_hemi_cube[6] = {0.540f, 0.809f, 0.538f, 0.540f, 1.f / 255.f, 0.538f};

	//	Shader Bus: apply_object sets this when the object's own obj_hotness lane value (ShaderBus::object_hotness) replaced the
	//	engine hotness, so the draw right after it skips the per-material hot-texture test below. Consumed (cleared) by the next
	//	apply_lmaterial/apply_lmaterial_tracked, as R4's o_hotness_own.
	bool o_hotness_own = false;

	//	Out of line: IRenderable is only forward-declared here.
	void apply_object(IRenderable* O);

	//	Out of line: r5.cpp's cl_LOD binder owns the constant handle this writes through (see the set_LOD/calcLOD block there).
	void set_LOD(float LOD);

	//	By name rather than through RCache.hemi: that caches an R_constant* which the blender recorder only fills while a draw
	//	applies its table, so on the push-descriptor path the pointer would still belong to the previous shader. A name lookup
	//	resolves against the table now bound.
	//	The four constant names apply_lmaterial resolves are interned once as members so a call does table lookups only. Members,
	//	not function-local statics: the shared_str container is torn down before function-local statics at CRT atexit, so a
	//	static shared_str would dereference a dead container at shutdown (xrstring.h's note on str_container). Filled lazily on
	//	first use, released by CRender::destroy().
	shared_str m_lmat_k_base;
	shared_str m_lmat_k_pos;
	shared_str m_lmat_k_neg;
	shared_str m_lmat_k_mat;
	void lmat_keys_init()
	{
		m_lmat_k_base._set("s_base");
		m_lmat_k_pos._set("hemi_cube_pos_faces");
		m_lmat_k_neg._set("hemi_cube_neg_faces");
		m_lmat_k_mat._set("L_material");
	}
	void lmat_keys_release()
	{
		m_lmat_k_base = shared_str();
		m_lmat_k_pos = shared_str();
		m_lmat_k_neg = shared_str();
		m_lmat_k_mat = shared_str();
	}

	//	The texture bound at the CURRENT table's s_base sampler, or null.
	CTexture* lmat_base_texture()
	{
		if (!m_lmat_k_base)
			lmat_keys_init();
		if (R_constant* C = RCache.get_c(m_lmat_k_base))
			return RCache.get_ActiveTexture(u32(C->samp.index));
		return nullptr;
	}

	//	L_material.w carries the surface's material id, remapped as R4 does so the shader's lookup lands on the same row.
	static float lmat_mtl_w(float mtl) { return (mtl < 5.f) ? (mtl + .5f) / 4.f : mtl; }

	//	Counters for the 'VK lmat elide:' debug line (r5_scene.cpp): runs that applied vs runs apply_lmaterial_tracked skipped.
	//	Incremented only under RenderDebug::Enabled().
	u32 m_lmat_applied = 0;
	u32 m_lmat_elided = 0;

	//	What apply_lmaterial_tracked last wrote for the run loop that owns it.
	struct LmatTrack
	{
		const void* ctable = nullptr;
		float mtl_w = 0.f;
		bool hot = false;
		bool glow = false;
		bool valid = false;
	};

	//	apply_lmaterial's output is a function of exactly four inputs: the bound constant table (which constants exist and where
	//	the shadow is), L_material.w (s_base's texture m_material), and that texture's hot / glowing flags. o_hemi/o_sun/
	//	o_hemi_cube are constant across a draw loop (only apply_object moves them) and the writes land in the table's own
	//	persistent constant shadow, which only a table switch (set_Constants: handlers re-seat, hemi.unmap()) or a later write
	//	touches. So a run that keeps the same table with the same (mtl_w, hot, glow) would rewrite the bytes already there.
	void lmat_write(float mtl_w, bool hot, bool glow)
	{
		//	R4's per-material heat/glow mask (r4.h apply_lmaterial): only the mounted texture xrGame flagged hot/glowing carries
		//	L_hotness/L_glowing; every other material clears both, so apply_object's per-object value cannot bleed onto a draw
		//	whose surface was never marked hot or glowing.
		if (!hot)
			RCache.hemi.set_hotness(0.f, 0.f, 0.f, 0.f);
		if (!glow)
			RCache.hemi.set_glowing(0.f, 0.f, 0.f, 0.f);

		//	RCache.hemi MUST be fed, not just the by-name constants: R5 runs the standard constant handlers at set_Constants, and
		//	binder_material/binder_hemi_cube_* upload RCache.hemi, so leaving it unwritten lets any element (re)bind after this call
		//	stomp L_material back to zero, packing material 0 into the G-buffer. Writing hemi makes the handler and the by-name set
		//	agree in every order, and set_Element-only paths inherit the last value as R4's do.
		//	Face order is CROS_impl's: +X +Y +Z then -X -Y -Z.
		RCache.hemi.set_material(o_hemi, o_sun, 0.f, mtl_w);
		RCache.hemi.set_pos_faces(o_hemi_cube[0], o_hemi_cube[1], o_hemi_cube[2]);
		RCache.hemi.set_neg_faces(o_hemi_cube[3], o_hemi_cube[4], o_hemi_cube[5]);
		RCache.set_c(m_lmat_k_pos, o_hemi_cube[0], o_hemi_cube[1], o_hemi_cube[2], 0.f);
		RCache.set_c(m_lmat_k_neg, o_hemi_cube[3], o_hemi_cube[4], o_hemi_cube[5], 0.f);
		RCache.set_c(m_lmat_k_mat, o_hemi, o_sun, 0.f, mtl_w);
	}

	void apply_lmaterial()
	{
		//	Shader Bus obj_ lanes: a material step right after apply_object keeps that object's values, any other one restores the
		//	lanes' defaults (R_bus_object::apply_static; one branch when the table has no obj_ lane). First, like R4, ahead of
		//	every early-out.
		RCache.bus_object.apply_static();
		const bool hotness_own = o_hotness_own;
		o_hotness_own = false;
		CTexture* T = lmat_base_texture();
		const float mtl = T ? T->m_material : 0.f;
		lmat_write(lmat_mtl_w(mtl), hotness_own || (T && T->m_is_hot), T && T->m_is_glowing);
		if (RenderDebug::Enabled())
			lmat_note(T, mtl);
	}

	//	apply_lmaterial for a sorted run loop: skips the writes when the run keeps the previous run's table and resolves to the
	//	same (mtl_w, hot, glow). `ct` MUST be the table the run's set_Element just bound, and `last` MUST be fresh
	//	(valid == false) at loop start and be the only apply path used between its runs. The resolve itself (one s_base lookup
	//	plus the texture's three fields) still runs per run: it is the input. Returns TRUE if it wrote.
	bool apply_lmaterial_tracked(const void* ct, LmatTrack& last)
	{
		//	Shader Bus: not covered by the elision below. The bus write is per material step and depends on R_bus_object's own
		//	state (whether an object draw just ran, the lane set of the bound table), none of which is among the four inputs the
		//	elision keys on, so it runs on every call, before the test. One branch when the table declares no obj_ lane; with
		//	lanes it rewrites their defaults, which a run following an object draw or a table switch needs.
		RCache.bus_object.apply_static();
		const bool hotness_own = o_hotness_own;
		o_hotness_own = false;
		CTexture* T = lmat_base_texture();
		const float mtl = T ? T->m_material : 0.f;
		const float mtl_w = lmat_mtl_w(mtl);
		const bool hot = hotness_own || (T && T->m_is_hot);
		const bool glow = T && T->m_is_glowing;
		//	Float compare on purpose: a NaN material never matches and so always writes.
		if (last.valid && last.ctable == ct && last.mtl_w == mtl_w && last.hot == hot && last.glow == glow)
		{
			if (RenderDebug::Enabled())
				++m_lmat_elided;
			return false;
		}
		lmat_write(mtl_w, hot, glow);
		if (RenderDebug::Enabled())
		{
			++m_lmat_applied;
			lmat_note(T, mtl);
		}
		last.ctable = ct;
		last.mtl_w = mtl_w;
		last.hot = hot;
		last.glow = glow;
		last.valid = true;
		return true;
	}

	void lmat_note(CTexture* T, float mtl)
	{
		//	Debug material telemetry, wall-clock throttled: per frame, the apply count and the distinct (base texture -> mtl) pairs.
		//	Splits an angular material flicker into "the value for a texture moved" (input instability) versus "values are stable
		//	but some draw path inherited another surface's material" (a set_Element-only path).
		//	Gated on RenderDebug::Enabled(), never on a fresh command-line scan: this runs once per state run in the sorted draw
		//	loop and once per dynamic object, so the gate must cost a load and a branch.
		if (RenderDebug::Enabled())
		{
			static u32 s_frame = 0, s_applies = 0, s_seen_n = 0, s_over = 0, s_next = 0;
			//	s_tex holds raw pointers only for same-frame dedup and MUST NEVER be dereferenced: the print below fires on a later
			//	frame, and across a level reload these textures are already freed. The name is captured at insertion into s_name
			//	instead: shared_str is pool-refcounted, so the copy outlives the texture.
			static CTexture* s_tex[12];
			static shared_str s_name[12];
			static float s_mtl[12];
			if (Device.dwFrame != s_frame)
			{
				if (Device.dwTimeGlobal >= s_next && s_applies)
				{
					s_next = Device.dwTimeGlobal + 2000;
					RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK lmat: %u applies, %u distinct%s", s_applies, s_seen_n,
					    s_over ? " (+overflow)" : "");
					for (u32 k = 0; k < s_seen_n; ++k)
						RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK lmat:   '%s' mtl %.3f",
						    s_name[k].c_str() ? s_name[k].c_str() : "<none>", s_mtl[k]);
				}
				s_frame = Device.dwFrame;
				s_applies = 0; s_seen_n = 0; s_over = 0;
			}
			++s_applies;
			CTexture* T2 = T;
			bool found = false;
			for (u32 k = 0; k < s_seen_n; ++k)
				if (s_tex[k] == T2) { found = true; break; }
			if (!found)
			{
				if (s_seen_n < 12)
				{
					s_tex[s_seen_n] = T2;
					s_name[s_seen_n] = T2 ? T2->cName : shared_str("<none>");
					s_mtl[s_seen_n] = mtl;
					++s_seen_n;
				}
				else ++s_over;
			}
		}
	}
	IRenderVisual* model_CreatePE(LPCSTR name);
	virtual IRenderVisual* model_CreateParticles(LPCSTR name);
	//	R4's CRender::ExportParticles/ImportParticles (r4.cpp). The base IRender no-op (xrEngine/Render.h) would leave the
	//	console's "export/import particles" commands (xr_ioc_cmd.cpp) silent. PSLibrary is renderer-agnostic, so the bodies are
	//	R4's verbatim.
	virtual void ExportParticles();
	virtual void ImportParticles();
	virtual IRenderVisual* model_Create(LPCSTR name, IReader* data = 0);
	virtual IRenderVisual* model_CreateChild(LPCSTR name, IReader* data);
	virtual IRenderVisual* model_Duplicate(IRenderVisual* V);
	virtual void model_Delete(IRenderVisual*& V, BOOL bDiscard = FALSE);
	virtual void model_Delete_Deffered(IRenderVisual*& V);
	//	Detail models back the rain drop and the lightning bolt; both are CDetail geometry loaded straight from a reader, not
	//	scene visuals.
	virtual IRender_DetailModel* model_CreateDM(IReader* F);
	virtual void model_Delete(IRender_DetailModel*& F);
	virtual void model_Logging(BOOL bEnable);
	virtual void models_Prefetch();
	virtual void models_PrefetchOne(LPCSTR name, bool assert = true);
	virtual void models_Clear(BOOL b_complete);
	virtual bool models_Exists(LPCSTR name, bool no_prefetch = false);

	//	Lua level.take_screenshot. Implemented in r5_screenshot.cpp, out of line like Screenshot()/ScreenshotImpl() below.
	virtual void TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding = eDXE_A8R8G8B8);

	//	Distortion draws held back for the rt_Distort scope. Statics carry identity; dynamics carry their world transform; HUD
	//	entries also need the HUD projection re-applied at draw time (a lens sits centimetres from the camera and is clipped under
	//	the world near plane). R4's distort drain runs static, then dynamic, then HUD under its own CHudInitializer(true) bracket,
	//	as three independent DESCENDING-distSQ sorts (the direction of the strict-B2F Sorted bucket, opposite of Wmark/Emissive).
	//	`dynamic` and `distSQ` let render_scene_distort reproduce that three-phase drain from this one stash; both default to the
	//	static classification (FALSE/0.f).
	struct DistortEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		BOOL hud;
		//	R4 calls apply_object(item.pObject) before every draw in its sorted graph drain, so the object is captured here: the
		//	drain runs after set_Object() has moved on (SmapTshEntry carries this field for the same reason). nullptr for every
		//	static push site (R4's static items carry a null pObject too), val_pObject for every dynamic one.
		IRenderable* robj;
		BOOL dynamic = FALSE;
		float distSQ = 0.f;
		//	val_fCustomFOV at push time (R4's item.fov), 0 for every static push site. The drain re-applies it through
		//	CCustomFOVInitializer per entry, like R4's render_graph_sorted.
		float fov = 0.f;
	};
	//	Water surfaces held back for the forward pass into rt_Color. Collected during the static walk because drawing them into
	//	the G-buffer writes the distortion offset into position data, which the composite reads as a dark artifact. The
	//	forward pass draws them alpha-blended into rt_Color, depth test on and write off, like R4's combine-side water pass.
	//	distSQ is R4's water sort key, captured at push time as DistortEntry/WmarkEntry do: the SSR water pass needs R4's exact
	//	ascending order. Unused by render_scene_water's own unsorted drain.
	struct WaterEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		float distSQ = 0.f;
	};
	//	Forward-blended geometry held back from the G-buffer. Unlike water and distortion it draws after the composite, into
	//	the LDR image the composite wrote (the swapchain; phase_forward_begin binds it), so the tonemap cannot touch it.
	//	Dynamics carry their world transform; HUD entries also need the HUD projection re-applied at draw time, as in
	//	render_scene_distort.
	struct ForwardEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		BOOL hud;
		//	i_mask[fl_cam] at push time: TRUE only for eSA_CamAttached script attachments, which CActor::RenderCamAttached
		//	brackets with set_CamAttached(TRUE)/(FALSE) while its own set_HUD(TRUE) is still held, so hud is TRUE for these entries
		//	too. render_scene_forward treats cam as a third bucket instead of folding it into the hud pass, drawn after hud under
		//	CHudInitializer(2), R4's slot for the same entries.
		BOOL cam;
		//	See DistortEntry::robj.
		IRenderable* robj;
		//	The ssa add_Dynamic/render_scene_static computed for this visual, so the forward drain's demand touch reflects the
		//	genuine projected size instead of an assumed full-screen one. Every push site, static and dynamic, MUST set it from its
		//	own already-computed `ssa` local; none may default it to a fabricated value.
		float ssa;
		//	val_busTag and val_fCustomFOV at push time, for the shader bus object mask's redraw of this entry (r5_bus_mask.h).
		//	Every push site sets them; the static walk's have no object and pass 0.
		u32 bus_tag;
		float fov;
	};
	//	Self-illuminated elements (lamps, screens, anomaly glows), held back for the accumulator pass: the walk collects the
	//	E[4] element of every visual whose selected element is flagged emissive, and render_scene_emissive adds their colour
	//	into rt_Accumulator on top of the dynamic lights, as R4's DEFER_SELF_ILLUM block does. The composite consumes the
	//	accumulator in the same frame. HUD entries carry the flag for the reason DistortEntry does: the HUD projection is
	//	re-applied at draw time, as in R4's emissive drain for its HUD-sorted bucket.
	struct EmissiveEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		BOOL hud;
		//	i_mask[fl_cam] at push time. R4's cam-attached emissive bucket is filled but never drawn: its emissive drain covers only
		//	static, dynamic and HUD-sorted emissive. render_scene_emissive matches: the entry lands in this vector (and counts toward
		//	m_emissive_collected) but is excluded from every hud_pass draw, so it is never rendered.
		BOOL cam;
		//	See DistortEntry::robj.
		IRenderable* robj;
		//	See ForwardEntry::ssa; same contract, same push sites.
		float ssa;
		//	See DistortEntry::fov; the same R4 item.fov, 0 for static pushes.
		float fov = 0.f;
	};
	xr_vector<EmissiveEntry> m_emissive;
	//	Emissive draw counts, recorded by render_scene_emissive and printed by the scene report. A collected-but-not-drawn
	//	difference is the accumulator-less failure mode, and the emissive colour feeds the exposure meter, so the pair separates
	//	a brightness change caused by emissive from one caused by the exposure loop.
	u32 m_emissive_drawn = 0;
	u32 m_emissive_collected = 0;
	xr_vector<WaterEntry> m_water;
	xr_vector<DistortEntry> m_distort;
	xr_vector<ForwardEntry> m_forward;
	//	3DSS (3D Shader Scopes) queues. R4 switches on SH->flags.iScopeLense (1=back, 2=zwrite, 3=reticle) right after selecting the
	//	dynamic element and before distortion/emissive/wallmark/priority/strict-B2F routing, and every nonzero case returns
	//	immediately: a lens element never reaches R4's HUD/cam-attached containers the ordinary way and must never reach m_forward
	//	here. R5 has no dsgraph, so these three stand in for R4's mapHUD/mapScopeHUD/mapScopeHUDSorted. `key` is EPS for the back
	//	lens (R4 front-pins it) or distSQ for the other two (ascending / strict-descending back-to-front).
	//	No hud/cam flags: every lens shader lives on a weapon scope mesh, reached through add_Dynamic's switch (gated on m_in_hud
	//	there). render_scene_static carries the identical switch, ungated on m_in_hud, as a defensive counterpart R4 lacks.
	//	R4's mapHUD is also where ordinary (non-strict-B2F, non-wallmark, non-cam) HUD geometry lands, with the same EPS-vs-distSQ
	//	ascending sort and single drain as type 1. `is_lens` is the discriminator: add_Dynamic's plain-HUD arm collects into
	//	m_scope_back with is_lens=false and so drains alongside type 1. EPS is far below any real distSQ, so a type-1 entry sorts first.
	struct ScopeLenseEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		IRenderable* robj;
		float key;
		//	R4's item.ssa, threaded unchanged into its HUD/scope containers and read back at drain time as
		//	calcLOD(item.ssa, V->vis.sphere.R). Populated at routing time from the SSA the surrounding walk already computed;
		//	never recomputed here.
		float ssa;
		//	m_scope_back only: TRUE for a type-1 lens entry (the single-pass draw_scope shape, key=EPS), FALSE for an ordinary HUD
		//	entry deferred from add_Dynamic's plain `else` arm (the pass-loop shape, key=distSQ); see render_scope_hud(). Ignored by
		//	m_scope_zwrite/m_scope_reticle, which never mix entry shapes.
		bool is_lens;
		//	val_fCustomFOV at push time (R4's item.fov on mapHUD/mapScopeHUD/mapScopeHUDSorted); 0 for the static walk's entries.
		float fov = 0.f;
	};
	//	Type 1: back lens, and ordinary HUD geometry deferred from add_Dynamic's plain `else` arm. R4's mapHUD is one container
	//	for both (see ScopeLenseEntry and render_scope_hud() for how they share one sort and drain).
	xr_vector<ScopeLenseEntry> m_scope_back;
	//	Type 2: zwrite lens. R4's mapScopeHUD: drained under HUD projection with G-buffer colour slot 3 redirected to
	//	rt_ssfx_temp, gated on scope_3D_fake_enabled.
	xr_vector<ScopeLenseEntry> m_scope_zwrite;
	//	Type 3: reticle. R4's mapScopeHUDSorted, drained strict back-to-front by phase_3DSSReticle, between motion blur and the
	//	blur-pyramid rebuild.
	xr_vector<ScopeLenseEntry> m_scope_reticle;
	//	o.ssfx_core only. R4's HUDMask: the ordinary opaque HUD geometry add_Dynamic's final arm draws into the G-buffer (not
	//	cam-attached, not a custom-FOV attachment, not a lens), collected a second time so the post-TAA full-resolution HUD pass
	//	(CRenderTarget::phase_ssfx_hudfull) can redraw it without jitter into rt_ssfx_taa + rt_tempzb. Ascending key = distSQ, as
	//	R4's mapDSGraphItems sort; cleared by render_hudfull and with the other walk lists.
	xr_vector<ScopeLenseEntry> m_hud_mask;
	//	o.ssfx_core only. R4's RGraph.afterUpscaling: dynamic visuals whose selected element carries afterupscaling(true) (reflex
	//	reticles, PDA overlay). Not drawn by the G-buffer or forward passes; CRenderTarget::phase_ssfx_afterupscaling draws them
	//	after TAA, without jitter, into the scene with the HUD depth. key is EPS (R4 sorts them by it).
	xr_vector<ScopeLenseEntry> m_after_upscaling;
	//	Particles whose selected element is a single-output forward shader, collected by the G-buffer-section particle pass and
	//	drawn by render_scene_particles in the forward section. G-buffer-class particles (multi-output deffer shaders) are drawn
	//	immediately inside the G-buffer scope, as in R4, keyed on the shader's actual output count. Cleared with the other walk
	//	lists, so a frame that never reaches the forward pass cannot carry pointers into freed visuals.
	//	Per item, not per object: a particle group owns no shader, its items do, and a group can mix SET with forward blend modes,
	//	so each item must land in the scope its own element fits.
	struct ParticleForwardEntry
	{
		ISpatialShared ref;     // keeps the renderable alive until the drain
		dxRender_Visual* visual = nullptr;   // the item to draw
		Fmatrix xform;                       // the transform it draws with
	};
	xr_vector<ParticleForwardEntry> m_particles_forward;
	//	Wallmark-flagged geometry: materials whose selected element carries bWmark, the decal-like surfaces R4 defers past the base
	//	pass into their own priority phase. R4 routes static (identity transform) and non-HUD dynamic wallmark visuals here and never
	//	reaches the wallmark gate for HUD/cam-attached geometry, so this stash has no hud flag, unlike Distort/Emissive.
	//	R4 drains statics whole, then dynamics whole, each ascending by distSQ: a static wallmark always draws before every dynamic
	//	one. `dynamic` is that partition key; distSQ is captured at insert time (R4's sort key for this bucket).
	//	Default member initializers, unlike the sibling stashes: xform = identity (R4's static-Wmark transform), dynamic = FALSE,
	//	distSQ = 0.f, so a 2-field aggregate push stays correct for xform/dynamic and merely front-of-queue for distSQ.
	//	The physics wallmarks engine (m_wallmarks_engine) is R4's separate bullet-hole/blood-decal system, drawn in phase_wallmarks
	//	right after this list; it is not this stash.
	struct WmarkEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform = Fidentity;
		BOOL dynamic = FALSE;
		float distSQ = 0.f;
	};
	xr_vector<WmarkEntry> m_wmarks;
	//	MT_LOD billboard substitutes, R4's mapLOD. R4 sorts LOD parents by screen-space area and draws camera-facing impostors
	//	inside the scene phase with E[SE_R1_LMODELS], not NORMAL_LQ (R1's blended path). Entries keep the element resolved at
	//	walk time so a missing-element fault is visible there, and the ssa rides along for the sort and the crossfade alpha.
	struct LODEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		float ssa;
	};
	xr_vector<LODEntry> m_lods;

	//	The IGame_Level the walk tables below were built for. g_pGameLevel is a fresh object on every load, including a
	//	same-level reload, which keeps a table of freed visuals from surviving level_Unload. Nulled by level_Unload.
	void* m_walk_level = nullptr;

	//	Subset of Visuals[] indices that pass render_scene_smap's sun-cascade static gate (!V || MT_HIERRARHY==V->Type ||
	//	MT_LOD==V->Type || !V->shader || V->flags.test(eNoShadow)). The gate is a property of the visual, not of the frame or
	//	cascade, so it is tested once per level. Built in the same rebuild block as the walk tables below (same
	//	g_pGameLevel/size-mismatch gate), so it cannot go stale independently: Visuals[] has exactly three mutation sites
	//	(LoadVisuals' push_back, level_Unload's two clears), each of which invalidates this gate. The sun loop iterates this list
	//	and must not re-run the gate.
	xr_vector<u32> m_sun_castable;

	//	Hierarchical static walk tables, rebuilt in the same per-level block as m_sun_castable and read-only for the rest of the
	//	level, so concurrent shadow-cull workers share them without synchronisation. CSR child lists indexed by Visuals[] index:
	//	visual `vi`'s children (Visuals[] indices, null/foreign dropped) are
	//	m_walk_children[m_walk_child_begin[vi] .. m_walk_child_begin[vi+1]). Built from get_children() for every visual; the walks
	//	follow them only for MT_HIERRARHY/MT_LOD, as R4's add_Static does. m_walk_sector_root[sector id] is the Visuals[] index of
	//	that sector's root visual, or R5_NO_VISUAL. Sized Visuals.size()+1 / m_sectors.size() when valid and stamped with the live
	//	IGame_Level (m_walk_level, nulled by level_Unload, so a same-size reload cannot reuse them); any other state means
	//	"not built yet". Rebuilt in r5_scene.cpp (needs g_pGameLevel).
	xr_vector<u32> m_walk_child_begin;
	xr_vector<u32> m_walk_children;
	xr_vector<u32> m_walk_sector_root;
	bool walk_tables_ready() const;
	//	Camera walk scratch (render thread only) and the serial gather's scratch (gather_sector_casters called without a worker
	//	context).
	R5_WalkScratch m_camera_walk_scratch;
	xr_vector<u32> m_camera_walk_vis;
	R5_SectorFrustums m_gather_frustums;
	R5_WalkScratch m_gather_scratch;

	//	This frame's reached-sector -> accumulated-clipped-portal-frustum-list map: R4's dsgraph-manager m_sector_frustums as a
	//	plain member. Filled once per frame by render_scene_static's TraverseSectors call with R4's main-camera-walk option bits
	//	(R4's single camera traverse feeds both its static and dynamic captures); render_scene_dynamic/particles read this map
	//	instead of re-traversing.
	R5_SectorFrustums m_camera_sector_frustums;

	//	Per-item HOM cache for render_scene_dynamic and render_scene_particles_gbuffer. R4 re-probes every dynamic/particle candidate
	//	each frame against the raw spatial sphere (no cached vis_data), but the probe costs 8 corner transforms plus a raster rect
	//	test and a rain or splash burst can push thousands of particle spatials through q_frustum in one frame. R4's static geometry
	//	gets CHOM::visible(vis_data&)'s frame-delay cache from dxRender_Visual::vis; dynamic and particle spatials have no such slot.
	//	This table gives each an equivalent next-test frame keyed by ISpatial* identity, and hom_dynamic_visible() applies
	//	CHOM::visible(vis_data&)'s delay formula: visible -> skip re-test for Random.randI(10,25) frames, hidden -> re-test next
	//	frame. This departs from per-item fidelity on purpose: bounded (<=25 frames, ~0.4 s at 60 fps) visibility staleness on
	//	fast-moving objects in exchange for probing a long-lived visible splash system roughly one frame in fifteen.
	//	Fixed-size open-addressed table: a key hashes to a home slot and is searched along HOM_DYN_PROBES consecutive slots
	//	(wrapping). A slot whose next_test frame has passed is an absent entry and is reused first; when every slot in the window is
	//	live, the one expiring soonest is evicted. An evicted or never-seen key starts at next_test=0 and is tested on first lookup,
	//	so eviction can only cost an extra HOM probe, never a longer stale verdict. A pointer reused by an unrelated spatial inherits
	//	at worst the rest of the old delay window. Nothing allocates or is bulk-cleared per frame; hom_dyn_cache_reset() empties it
	//	on level unload.
	static constexpr u32 HOM_DYN_BITS = 12;
	static constexpr u32 HOM_DYN_SLOTS = 1u << HOM_DYN_BITS;
	static constexpr u32 HOM_DYN_PROBES = 8;
	struct HomDynSlot
	{
		ISpatial* key;
		u32 next_test;
	};
	HomDynSlot m_hom_dyn_cache[HOM_DYN_SLOTS] = {};
	void hom_dyn_cache_reset()
	{
		for (HomDynSlot& s : m_hom_dyn_cache)
			s = HomDynSlot{};
	}

	//	hom_dynamic_visible: cached counterpart of HOM.visible(Fsphere&) for render_scene_dynamic/render_scene_particles_gbuffer;
	//	see m_hom_dyn_cache for the algorithm. Always probes: R4's per-spatial HOM test in its normal-phase dynamic walk is
	//	unconditional. RFLAG_HOM_DYNAMIC gates only R4's separate world-box probe inside r_dsgraph_insert_dynamic, which this
	//	renderer does not have.
	//	`tests`/`rasters` are the caller's per-frame census counters: `tests` counts every call, `rasters` only the calls that
	//	reach CHOM::visible instead of returning the cached verdict.
	bool hom_dynamic_visible(ISpatial* key, Fsphere& sphere, u32& tests, u32& rasters);

	//	This frame's collected fading-portal list: R4's dsgraph-manager f_portals (a critical-section-guarded member) as a plain
	//	CRender member. No lock: render_scene_static's one TraverseSectors call passes &m_faded_portals as out_faded and fills it
	//	synchronously, unlike R4's set_object entry points, which can call fade_portal from several threads. Drained and cleared
	//	every frame by fade_portals_render(), so no pointer outlives the frame that filled it (as m_camera_sector_frustums).
	xr_vector<FadedPortal> m_faded_portals;

	//	R4 creates its shader/geometry pair when its dsgraph manager initializes. Here, as for every other ad-hoc R5
	//	shader/geometry pair, they are created lazily: fade_portals_render() creates both the first time m_faded_portals is
	//	non-empty.
	ref_shader m_fade_shader;
	ref_geom m_fade_geom;

	//	Base-pass draw list. render_scene_static's walk collects into this instead of drawing at visit time, then sorts it and
	//	draws the sorted runs (see the draw phase at the end of that function for why that is R4's design and legal here).
	//	Member, not a local: cleared per frame so the capacity survives; a per-frame xr_vector of ~10k entries on the hot path
	//	would trade the state saving back for allocator time. Drained inside render_scene_static, so no pointer outlives the
	//	frame that filled it.
	struct FlatDraw
	{
		ShaderElement* e;
		dxRender_Visual* v;
		//	The resolved e->passes[pass]. This, not (e, pass), is the sort key and the run boundary: CBackend::set_Element reads
		//	only this object, and CResourceManager::_CreatePass dedupes identical passes into one SPass, so two elements sharing a
		//	pass bind identical state and belong to the same run. Resolved once at collect time: the walk already dereferences it to
		//	skip null passes, and the comparator would otherwise chase two pointers per comparison.
		SPass* p;
		u16 pass;
		//	TRUE on the visual's lowest non-null pass, so exactly one entry per visual carries the per-visual accounting (drawn /
		//	by_type). The scene report's residual check sums dispositions per visual and must still close after the sort scatters a
		//	visual's passes across the array.
		bool first;
		//	R4's per-item screen-space area, captured at collect time from the distSQ the SSA-discard test already computed. The draw
		//	phase turns it into calcLOD(ssa, R) and feeds it to CRender::set_LOD + Visual::Render, as R4 does per item.
		float ssa;
		//	Sort-only keys, both computed once at collect time (not in the comparator) from fields the walk already has. They are
		//	pure functions of p (pipe_key) and of the visual's camera distance (depth_q), so placing them in the comparator ahead of
		//	or behind p cannot split a p-run.
		//	pipe_key: high 32 = hash of (p->vs, p->ps), low 32 = hash of p->state. A hash, not an ordering of the pointers: it only
		//	has to be equal for equal inputs. A collision at worst interleaves two groups' runs; it cannot break the strict weak order
		//	because p still follows it in the comparison.
		u64 pipe_key;
		//	Camera distance in 0.5 m bands, clamped to [0, 65535]; NaN/inf land in the last band. Front-to-back among draws of one
		//	pass.
		u16 depth_q;
		//	Cluster keys, also pure functions of p (p->constants / p->T), copied at collect time so the comparator reads them from the
		//	entry instead of chasing p twice per comparison. Raw pointers, compared by address only, never dereferenced after
		//	collect. They sit between pipe_key and p in the sort so distinct SPasses that share a constant table or a texture list
		//	land adjacent and set_Constants / set_Textures early-out between them.
		const void* ctable_key;
		const void* tex_key;
	};
	xr_vector<FlatDraw> m_flat_draws;

	//	The impostor pass: sort by ssa, batch-fill the dynamic VB with the two best-facing of each FLOD's eight prebuilt facets
	//	(crossfade factor in sun_af.w, SSA-band alpha in sun_af.z), draw grouped by element. Runs in the scene phase at R4's slot:
	//	after the HUD walk, before Details->Render().
	void render_scene_lods();
	//	TRUE while the HUD block in Render() draws, so add_Dynamic can tag the entries needing the HUD projection.
	BOOL m_in_hud = FALSE;
	//	TRUE while add_Dynamic meets an object the game does not draw, which goes to the shader bus object mask alone (R4's
	//	bus_mask_only): such an object takes no wallmarks. Raised by the hidden-object gather of the mask (r5_bus_mask.h).
	BOOL m_bus_mask_only = FALSE;
	//	TRUE only while render_scene_particles drains m_particles_forward through add_Dynamic: the distort/emissive stashes are
	//	already drained by then, so their push arms are suppressed (see the drain site).
	BOOL m_particles_draining = FALSE;
	//	Whether anything distortive drew this frame. The combine multiplies its offset by zero when nothing did, which is what
	//	makes skipping the rt_Distort clear safe.
	bool m_distort_active = false;
	u32 m_distort_count = 0;
	u32 m_forward_count = 0;
	//	Latched once per frame in CRender::Render(), where ViewBase is built off Device.mFullTransform (the transform
	//	CCameraManager::ApplyDevice rewrites on an SVP frame before Render() runs). CRenderDeviceRenderR5::End() reads it through
	//	RImplementation to decide the present-suppression diagnostic. It is a passthrough of
	//	Device.m_SecondViewport.IsSVPFrame(), never an independent decision.
	bool m_svp_frame = false;
	//	R4's first-frame-after-reset flag. CRender::reset_end() sets it after every vid_restart (resolution change, target
	//	recreation); the next CRender::Render() consumes it: it resets every light's m_static_caster_frames (R5's m_moving_frames
	//	slot) and returns before HOM or any scene work runs. The reason is data freshness, not device-object lifetime: a
	//	vid_restart runs outside CRender::Render(), so the resolution and camera state the next Render() reads may not be settled.
	bool m_bFirstFrameAfterReset = false;

	//	Previous-frame state the SSFX temporal/screen-space stack reprojects against: the raw VIEW / PROJECT / full VIEW*PROJECT and
	//	camera position of last frame. R4 stores an already-composed matrix instead: Matrix_previous = (previous full view*project)
	//	composed with this frame's inverse view, with Matrix_current = this frame's PROJECT alone. That compose needs this frame's
	//	invView, which exists only at the consumer's call time, so the consumer does it:
	//	Matrix_previous = m_prev_project.mul(m_prev_view, <that consumer's current invView>). Consumers use the pair as R4's do:
	//	transform this frame's view-space position by the previous matrix to find where it was last frame, by the current one for
	//	this frame's clip position, and diff. This is the base/static-pass arm only: the G-buffer PS writes no per-pixel static
	//	velocity target, rain's forward pass writes velocity/mask into its own motion-vector slot, and the dynamic/skinned arm is
	//	shader-side (see rt_MotionVectors).
	//	Distinct from the engine's Device.mView_prev/mProject_prev/mFullTransform_prev and RCache.xforms.m_v_prev/m_p_prev, which
	//	carry no SVP-frame guard that this capture needs.
	//	Captured at the end of CRender::Render() (CaptureFrameHistory) from this frame's Device.mView/mProject/mFullTransform/
	//	vCameraPosition. MUST be skipped on an SVP frame (m_svp_frame; R4 guards its capture with the same test) and whenever the
	//	scene block did not run (menu_only, or !b_loaded/!Target/!Target->Valid()): such a frame has nothing valid to remember.
	Fmatrix m_prev_view = Fidentity, m_prev_project = Fidentity, m_prev_full = Fidentity;
	//	R4's Matrix_Prev_to_Cur: this frame's view * inverse(the last main-camera frame's view), the transform taking a
	//	view-space point of the previous main frame into this frame's view space. Recomputed once per non-SVP frame, ahead of the
	//	SSFX AO/SSS/SSS-ext passes that upload it; identity while m_history_valid is false, so an unvalidated m_prev_view is never
	//	inverted. Every non-SVP frame rewrites it from m_history_valid, so it needs no reset site of its own. On an SVP frame it
	//	is left alone (those passes do not run), so it keeps pairing with the last main-camera m_prev_view, as R4's static pair does.
	Fmatrix m_prev_to_curr = Fidentity;
	//	R4's Position_previous: the camera position, not an object position, captured at the same site and frame as the matrices
	//	above. R4's consumers are the "cam_pos" shader constant and the blur/ssao passes' identical set_c calls.
	Fvector3 m_prev_cam_pos;
	//	False until CaptureFrameHistory() has run at least once with a real scene frame behind it; guards frame one and the frame
	//	after a level load/unload or vid_restart. Reset at reset_begin() (vid_restart), CRender::level_Load and
	//	CRender::level_Unload. A missed reset shows as a one-frame stale cross-level reprojection artifact.
	//	Also cleared by every Render() that returns before drawing a scene (main menu, no level/HUD, first frame after a reset)
	//	and by a frame that drew none (pause menu overlay, unloaded Target). An SVP (scope camera) frame leaves it alone: it
	//	captures no history, so the last main-camera capture stays the valid reference for the next main frame.
	bool m_history_valid = false;
	//	Set TRUE by CRenderTarget::phase_ssfx_taa when it has already refreshed rt_prev_color this frame from the pre-sharpen
	//	resolve (R4's position for that copy). Reset FALSE once per frame right before the phase_ssfx_taa call site, so
	//	CaptureFrameHistory, running later the same frame, can tell TAA did the job and must not overwrite rt_prev_color with
	//	this frame's sharpened composite source.
	bool m_taa_history_fresh = false;

#ifndef R5_SMAP_CASCADES
#define R5_SMAP_CASCADES 3
#endif
//	R4's SMAP_adapt_max literal (light.cpp): the ceiling r5_compute_smap_size (r5_smap.cpp) clamps a spot/point light's adaptive
//	shadow-map size to.
#ifndef R5_SMAP_ADAPT_MAX
#define R5_SMAP_ADAPT_MAX 1536u
#endif
	//	Sun shadow, three cascades near to far. The count and extents are R4's: its cascade init sets three cascades and takes
	//	each size from ps_ssfx_shadow_cascades, default {20, 40, 160}. That cvar lives in shared console code R5 also compiles, so
	//	it is read live and both renderers follow a change. Half-extents are cached here because the box is built as radius*2
	//	while R4's `size` is the full extent.
	Fmatrix m_sun_xform[R5_SMAP_CASCADES];
	//	The receiver-side remap R4 applies only to the compare/accumulate matrix, never to the one that rasterizes the shadow
	//	map: the texel adjust Z row/translation plus tsm bias, re-derived in build_sun_xform. m_sun_xform[c] above must stay the
	//	raw render/cull matrix (it rasterizes rt_smap; R4 never compares with the raw one). Derived from m_sun_map_xform, not
	//	m_sun_xform: a cascade that skips its redraw is compared against the map it still holds.
	Fmatrix m_sun_compare_xform[R5_SMAP_CASCADES];
	//	R4's m_sun_savematrix: the raw xform cascade c's map was last rendered with. Under ssfx_cascades_delay a cascade keeps
	//	its map for several frames, and every receiver (compare matrices, the accumulation shadow matrix, the volumetric sun) must
	//	sample it with this xform, never with m_sun_xform[c], which is this frame's fit and is read only by the hull, the cull and
	//	the draw itself. Equal to m_sun_xform[c] on every frame the cascade redraws; written by render_scene_smap when it does.
	Fmatrix m_sun_map_xform[R5_SMAP_CASCADES];
	//	R4's m_sun_frame: the first frame cascade c may redraw again (dwFrame + ssfx_cascades_delay[c] when it last drew). 0
	//	forces a redraw on the next frame; render_scene_smap zeroes it while the sun is off.
	u32 m_sun_frame[R5_SMAP_CASCADES] = {};
	//	Bit c set: cascade c redraws this frame. Decided by build_sun_xform (so the cull fan-out can skip a cascade), consumed by
	//	sun_cull_begin and render_scene_smap. Every bit is set unless o.ssfx_core throttles.
	u32 m_sun_redraw_mask = 0;
	CFrustum m_sun_frustum[R5_SMAP_CASCADES];
	float m_smap_radius[R5_SMAP_CASCADES] = {10.f, 20.f, 80.f};
	//	Ortho far = dist + full extent, R4's own near/far rather than a shared pullback (see build_sun_xform's banner).
	float m_smap_far[R5_SMAP_CASCADES] = {0.f, 0.f, 0.f};
	//	R4's per-cascade `cascade.rays`: the view-frustum-corner rays the fixed convex volume chains from one cascade to the next.
	//	Cascade 0 always reseeds fresh from the camera frustum (build_sun_xform's `reset_chain`); cascades 1/2 read what the
	//	previous cascade wrote this same frame, which holds because the walk is strictly 0,1,2 as in R4. Kept on CRender as R4
	//	keeps it on its cascade object, and reset on level unload like m_smap_center_prev.
	//	R4 also forces reset_chain true on the far cascade whenever sunshafts need rendering, so a shaft march reads a fresh
	//	full-frustum fit. build_sun_xform reproduces that: the far cascade takes cascade 0's reseed branch when the sunshaft mode
	//	is on and this frame's shaft intensity clears R4's floor. The predicate is recomputed every call, not stored per cascade,
	//	so no restore step is needed.
	xr_vector<sun::ray> m_sun_rays[R5_SMAP_CASCADES];
	//	build_sun_xform's per-cascade world-space anchor, sampled after every step that can move it (R4's alignment shift and the
	//	4-pixel viewport snap) by reading back which world point the final cull_xform's clip-space origin maps to, so the delta
	//	means "how far did the actual rendered box move", the question R4's snap exists to answer. Instrumentation only: nothing
	//	consumes it as an input. A steady non-zero delta while the camera holds still means a re-fit crawl is present; a delta that
	//	moves only with the camera, bounded to snap-residual scale under pure rotation, is the fit-stability condition.
	float m_smap_center_delta[R5_SMAP_CASCADES] = {};
	Fvector m_smap_center_prev[R5_SMAP_CASCADES];
	//	False until build_sun_xform has run at least once for that cascade this process; guards the first frame from reporting a
	//	bogus huge delta against default-constructed data. This array and m_smap_center_prev survive a level transition, so both
	//	MUST be reset on level unload, or the new level's first frame measures against the old level's stale centre.
	bool m_smap_center_prev_valid[R5_SMAP_CASCADES] = {};
	//	Per-cascade published mask: bit c is set only after render_scene_smap's static, dynamic, translucent and detail stages
	//	have completed and at least one stage drew. Every stage uses the ring's primary/spill path; a genuine allocation failure
	//	terminates before this bit is published. An empty cascade stays clear, so consumers never sample a map with no admitted
	//	caster. A cascade that skips its redraw keeps the bit it published when it last drew, because its map is unchanged.
	u32 m_smap_active_mask = 0;
	//	The frame's one sun enable decision, set once in Render() from IsSun() and read by both consumers, the cascade walk
	//	(render_scene_smap) and the composite's sun term (phase_composite), so neither sees a stale half of the decision.
	BOOL m_bSUN = FALSE;
	//	Dynamic draws that landed in the sun map this frame. Bumped inside add_Dynamic (the only place a dynamic visual is drawn),
	//	read by render_scene_smap's census line so the log proves the dynamic arm fired rather than only that it was called.
	u32 m_smap_dyn_draws = 0;
	//	Translucent/strict-B2F dynamic shadow casters, collected by add_Dynamic while m_smap_tsh_collect is armed, then sorted back
	//	to front and drawn into the depth map of the walk that collected them (R4's bForward_Shadows draw, whichever light class
	//	raised it). The sun arms it around its own dynamic walk and drains it inline per cascade; spot and point arm it around
	//	theirs and drain it through drain_smap_tsh. Always empty between walks (every drain clears it), so one light cannot inherit
	//	another's casters. Not m_forward: that list drains post-composite under the scene's matrices, not this capture's.
	struct SmapTshEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		//	Bounding-sphere-centre distance, squared (the measure render_scene_forward's strict-B2F sort uses), so the drain can sort
		//	back to front as R4's r_dsgraph_render_sorted does for this bucket.
		float distSQ;
		//	The object apply_object/apply_lmaterial need at draw time; captured because the drain runs after the caster walk that
		//	collected this entry has reset set_Object().
		IRenderable* robj;
	};
	xr_vector<SmapTshEntry> m_smap_tsh;
	bool m_smap_tsh_collect = false;
	//	R4 bForward_Shadows, dynamic half: render_spot_smap/render_point_smap reset this FALSE before their r5_render_smap_dynamic
	//	call and read it right after, to pick SE_L_TRANSLUENT over NORMAL/FULLSIZE at accumulation. add_Dynamic sets it TRUE (never
	//	clears it) for every caster it routes into the translucent bucket (bStrictB2F or forward-priority), whether or not
	//	collection was armed, so the accumulation element pick does not depend on the arming. The sun sets it too and never reads it.
	bool m_smap_dyn_forward_seen = false;
	void build_sun_xform(u32 cascade);
	void render_scene_smap();
	//	Sun-cascade cull fan-out. sun_cull_begin (render thread, called from render_scene_static once the per-level tables are
	//	current) runs build_sun_xform for all cascades serially (it chains m_sun_rays/m_smap_center_prev between cascades) and
	//	spawns one pure-CPU cull task per cascade on m_smap_tasks so the cull overlaps the camera walk. sun_cull_join (idempotent)
	//	waits for them; render_scene_smap calls it first. sun_cascade_collect is the cull itself: traverse + walk + SSA/element/LOD
	//	resolve into `W`, with no RCache/Vulkan call and no shared state written; the same function runs inline when no worker
	//	was spawned.
	void sun_prepare_xforms();
	void sun_cull_begin();
	void sun_cull_join();
	void sun_cascade_collect(u32 cascade, R5CascadeWork& W) const;
	R5CascadeWork m_sun_work[R5_SMAP_CASCADES];
	xr_task_group m_smap_tasks;
	Fvector m_sun_cull_cop = {0.f, 0.f, 0.f};
	bool m_sun_xforms_ready = false; // build_sun_xform(0..2) ran for this frame
	bool m_sun_cull_pending = false; // tasks spawned, not yet joined
	bool m_sun_cull_collected = false; // m_sun_work[] holds this frame's collect
	//	Local-light static-caster prefetch. smap_static_prefetch (render thread, inside Render()'s hud_to_world bracket, ahead of
	//	phase_accumulate) builds a job for every unfrozen spot/point-face static walk the accumulate loop is likely to request and
	//	spawns the pure-CPU gather+cull on m_lightpf_tasks; render_smap_static_cached claims a matching job (same
	//	light/slot/seed/xform this frame) instead of walking inline, joining the group first. A job nothing claims is dropped.
	void smap_static_prefetch();
	void smap_static_join();
	R5LightWalkJob* smap_static_claim(CLight_R5* L, u32 slot, CSector_R5* seed, const Fvector& vBase,
	                                  const Fmatrix& xform, ESmapSplitKind kind);
	//	The cull half of render_smap_static for an unbounded-budget local-light walk, without the draw: shared by the worker jobs
	//	and the inline path.
	void smap_static_collect(const xr_vector<dxRender_Visual*>& casters, const CFrustum& F,
	                         bool apply_ssa_discard, R5LightWalkJob& J) const;
	xr_vector<R5LightWalkJob> m_lightpf_jobs;
	u32 m_lightpf_count = 0;
	xr_task_group m_lightpf_tasks;
	bool m_lightpf_pending = false;
	R5LightWalkJob m_inline_job;
	//	Dynamic half of the sun walk; it uses the ring's primary/spill allocation path. render_scene_smap checks for genuine
	//	allocation failure before publishing the cascade's active bit.
	void render_smap_dynamic(u32 cascade, u32& considered);
	//	R4's translucent-shadow draw for a local light. Draws m_smap_tsh back to front into the bound depth target under the
	//	caller's matrices, folds its draws into `draws`, then clears the list. Local-light maps use the ring's primary/spill
	//	capacity; the caller's overflow gate handles genuine allocation failure. R4's colour-write state change has no
	//	counterpart here: local-light smap scopes bind no colour attachment, and set_ColorWriteEnable() would latch an override
	//	into following accumulation draws.
	void drain_smap_tsh(u32& draws);
	//	Retained scratch for render_smap_dynamic's q_frustum result. The helper clears it on every return, so only its capacity
	//	survives the call boundary, avoiding a query allocation per cascade.
	xr_vector<ISpatialShared> m_smap_dyn_casters;
	//	The render-scope-leak rebind (4x null RT + ZB + apply + 3x xform reset) every caster walk runs after a caster's
	//	renderable_Render unexpectedly switched the scope mid-walk. Callers keep their own throttled leak RendererLog() call just
	//	before it; the wording differs per walk (cascade N / decor / general).
	void smap_leak_rebind(ID3DDepthStencilView* zb, const Fmatrix& xform);

	//	Rain shelter map: R4 borrows a sun-smap sub-rect and re-renders the sun afterwards; R5 gives rain its own small target so
	//	the sun map is never clobbered mid-frame.
	Fmatrix m_rain_xform;
	BOOL m_rain_smap_active = FALSE;
	void render_rain_smap();

	//	Spot shadow maps are tiles of one atlas (Target->rt_spot_smap, o.smapsize square), packed as R4 packs its shared atlas:
	//	CRenderTarget::phase_accumulate sizes every shadowing spot, packs the tiles, then per pack clears the atlas, renders each
	//	member into its tile (see CRender::render_spot_smap) and accumulates the members.
	//	INVARIANT (R4 parity): every shadow-requesting spot renders fresh depth every frame it asks for one: no cap on concurrently
	//	shadowed spots, no rotation, no persistent-slot tracking, no reuse of a prior frame's depth. R4's smap generation loop keeps
	//	opening generations of its shared atlas until every shadow-requesting light is packed and depth-renders each in the same
	//	frame. A stale map pairs a new beam position with an old shadow and cannot represent a dynamic caster that entered a static
	//	light's cone since.
	//	gather_sector_casters makes the uncapped walk affordable: it bounds the walk to the sector-scoped union TraverseSectors
	//	reaches from `seed` through `F`/`vBase`/`mFullXFORM`, flattened into `out` (every node, container and leaf, reachable from
	//	each such sector's root visual, not pre-filtered). `out` is a smaller stand-in for Visuals[], fed to render_smap_static.
	//	Returns false (leaving `out` empty) when `seed` is null: the caller falls back to the Visuals[] walk, because a light outside
	//	the loaded sector graph still shadows on R4. `reach_target`/`out_reached` carry R4's is_sector_visible(pOutdoorSector) answer
	//	on the same walk; `*out_reached` stays false when `seed` is null.
	bool gather_sector_casters(CSector_R5* seed, const CFrustum& F, const Fvector& vBase,
	                            const Fmatrix& mFullXFORM, xr_vector<dxRender_Visual*>& out,
	                            SectorTraverseStats* stats = nullptr,
	                            CSector_R5* reach_target = nullptr, bool* out_reached = nullptr);
	//	The static-caster walk render_spot_smap and render_point_smap both need goes through this one entry point (see
	//	CLight_R5::m_static_caster_cache for the settle-window mechanism it ports, and the definition for the fresh-vs-frozen
	//	split). render_smap_static stays the shared cull/resolve/draw loop over a candidate list and feeds out_cache while walking
	//	fresh so the resolved draw list can be replayed without re-walking. Fresh walks complete against the caller's local-light
	//	unbounded boundary, then advance the settle counter. Frozen replay skips the candidate walk and reuses the resolved cache
	//	list. The rain shelter map does not use this walk: it culls with the same r5_smap_static_cull and replays grouped.
	//	`apply_ssa_discard` ports R4's static-insert leaf gate (hard SSA<r_ssaDISCARD reject plus the gradient/hash fade band every
	//	R4 static-shadow capture applies); the local-light callers enable it through render_smap_static_cached.
	//	`out_forward_seen`, when non-null, is set TRUE (never cleared) the moment a drawn caster's resolved element carries R4's
	//	forward-shadow markers: (E->flags.iPriority/2)!=0 or E->flags.bStrictB2F, the two tests r_dsgraph_insert_static
	//	(r__dsgraph_build.cpp) uses to route a static leaf into mapStaticPasses[1][0]/mapStaticSorted.Sorted, half of R4's
	//	bForward_Shadows (lights_render.cpp). Pure observation: it never gates a draw or changes the admitted set.
	bool render_smap_static(const xr_vector<dxRender_Visual*>& casters, const CFrustum& F,
	                         u32& considered, u32& draws,
	                         xr_vector<CachedStaticCasterDraw>* out_cache, bool apply_ssa_discard = false,
	                         u32* out_ssa_rejected = nullptr, bool* out_forward_seen = nullptr);
	//	Static-caster cache entry point, porting R4's m_moving_frames fresh-walk-then-freeze behaviour. `slot` is 0 for a spot
	//	light and 0..5 for a point-light face. A fresh walk gathers and resolves the caster list into the slot; after 32 completed
	//	walks, frozen replay uses that list without another sector traversal. `considered` is untouched by frozen replay (R4 has
	//	no candidate walk there). The local-light callers run uncapped. `apply_ssa_discard`, `out_ssa_rejected` and
	//	`out_forward_seen` forward to the shared walk and replay observation; `kind` selects the prefetch job this walk may claim.
	void render_smap_static_cached(CLight_R5* L, u32 slot, CSector_R5* seed, const CFrustum& F,
	                               const Fvector& vBase, const Fmatrix& mFullXFORM,
	                               u32& considered, u32& draws,
	                               bool apply_ssa_discard = false, u32* out_ssa_rejected = nullptr,
	                               ESmapSplitKind kind = SMAP_SPLIT_COUNT,
	                               bool* out_forward_seen = nullptr);
	void build_spot_xform(CLight_R5* L, Fmatrix& xform, CFrustum& frustum);
	//	`tile` is the light's rectangle in Target->rt_spot_smap; the walk rasterizes into exactly that rectangle of the atlas the
	//	caller already opened and cleared (CRenderTarget::phase_spot_atlas_begin), so the signature carries no slot.
	//	out_any_casters lets the caller (phase_accumulate) re-derive R4's admission rule instead of treating every shadow walk as
	//	admitted. Local-light stages use the ring's primary/spill capacity; a genuine allocation failure in this required map is
	//	unrecoverable and reaches the caller's Debug.do_exit overflow gate rather than publishing a partial shadow map.
	//	out_transluent mirrors R4's per-light X.S.transluent (lights_render.cpp bForward_Shadows): TRUE when this walk's admitted
	//	static or dynamic casters included one R4 would route into its forward-priority or strict-sorted shadow buckets (see
	//	render_smap_static's out_forward_seen and add_Dynamic's smap-drop branch in r5_scene.cpp). It selects SE_L_TRANSLUENT at
	//	accumulation instead of SE_L_FULLSIZE/SE_L_NORMAL; read-only classification, it never changes what the walk admits or draws.
	void render_spot_smap(CLight_R5* L, const R5SmapRect& tile, Fmatrix& out_xform, u32& considered, u32& draws,
	                       BOOL& out_any_casters, BOOL& out_transluent);

	//	One face of a point light's six-face shadow decomposition. R4's set_shadow(true) on a POINT allocates six child OMNIPART
	//	lights and builds each one's frustum through the same xform_calc a SPOT uses, with the OMNIPART tan_shift and a
	//	face-aligned direction/up. R5 ports the semantics (six perspective frustums covering 4pi steradians) without the
	//	child-object class. face is 0..5 in R4's cmDir order: +X,-X,+Y,-Y,+Z,-Z. out_center/out_radius is the light's own bounding
	//	sphere, reported by the census paths; it must not be used for a whole-light camera cull (see render_point_smap).
	void build_point_xform(CLight_R5* L, u32 face, Fmatrix& xform, CFrustum& frustum,
	                       Fvector& out_center, float& out_radius);

	//	TRUE if face `face`'s whole lit wedge lies outside `cam`, so neither its shadow map nor its wedge accumulate draw can
	//	reach the image. `cam` is the current frame's Device.mFullTransform frustum, LRTB + far and no near plane, built by the
	//	caller. This is the per-face cull: a single whole-light sphere test against a once-per-frame ViewBase would cull all six
	//	faces together. Callers must exempt volumetric and HUD lights themselves. The containment argument is in r5_smap.cpp,
	//	after build_point_xform.
	bool point_face_camera_culled(const CLight_R5* L, u32 face, const CFrustum& cam) const;

	//	Per-light, per-face occlusion verdicts from async VkQueryPool queries; light_occq_visible gates rendering on them.
	//	Pending table: m_occq_pending[slot][idx] describes query `idx` of frame slot `slot` (the slot/index pair
	//	VK_HW::OccqBegin returns and vkHW.h's pool layout uses), so a harvest result i of slot s maps to m_occq_pending[s][i]
	//	without a search. An entry is {light, face, the light's generation at issue, the timeline epoch at issue}; `light` is
	//	nulled by ~CLight_R5 (occq_forget_light) so a freed or address-reused light is never dereferenced. m_occq_pending_used[s]
	//	is the high-water mark of entries written for slot s since it was last cleared, bounding every sweep.
	//	All of it runs on the render thread: CRenderDeviceRenderR5::Begin() (harvest), CRenderTarget::phase_occq (issue) and
	//	~CLight_R5 (sweep) are the only users, and the engine main loop drives Begin, Render and End.
	struct OccqPending
	{
		CLight_R5* light;
		u32 face;
		u32 light_gen;
		u64 epoch;
	};
	OccqPending m_occq_pending[R5_FRAMES_IN_FLIGHT][R5_OCCQ_PER_SLOT] = {};
	u32 m_occq_pending_used[R5_FRAMES_IN_FLIGHT] = {};
	//	Flip probe (debug only). Every shadowed face turning Visible within a few frames of a static scene and camera cannot be
	//	explained by per-light state, so the harvest reports the frame a whole harvest changes verdict together with the
	//	process-global draw state the issuing frame's last hull ran under: the viewport depth range (rmNear/rmFar leave it behind,
	//	nothing in phase_occq resets it) and the depth format of the open scope (0 = no depth attachment, where the backend turns
	//	the depth test off and every hull reads as visible). One entry per frame slot, written by occq_record, read by
	//	occq_apply_harvest. m_occq_regime: 0 none yet, 1 last decisive harvest was all Visible, 2 all Hidden.
	struct OccqIssueProbe
	{
		u32 frame;
		float vp_zmin, vp_zmax;
		u32 depth_format;
		//	Whether the issuing frame's queries began with VK_QUERY_CONTROL_PRECISE_BIT.
		u8 precise;
	};
	OccqIssueProbe m_occq_probe[R5_FRAMES_IN_FLIGHT] = {};
	u8 m_occq_regime = 0;

	//	Root-cause diagnostics, written only under RenderDebug::Enabled() and read only by occq_apply_harvest's report; none of
	//	it feeds back into a decision.
	//	OccqScopeProbe: the draw state of the issuing frame's first hull, taken once per frame by phase_occq after it bound the
	//	G-buffer set. Separates a wrong depth (the hulls test against an image that is not the scene's, or one cleared since) and
	//	a wrong viewport/scissor from the per-query columns below.
	struct OccqScopeProbe
	{
		u32 frame;                 //	Device.dwFrame of the issuing frame
		u64 depth_view;            //	the open scope's depth attachment view (handle bits)
		u64 depth_image;           //	... and its VkImage
		u64 scene_depth_image;     //	VkImage of rt_Depth, what the hulls are meant to test against
		u32 extent_w, extent_h;    //	scope extent
		u32 opens;                 //	RenderScopeVK.Opens() at the first hull
		u32 depth_clear_frame;     //	frame of the last scope open that cleared depth
		u32 depth_clear_opens;     //	RenderScopeVK.Opens() at that open
		LPCSTR depth_clear_who;    //	ClearArmedBy() at that open (may name a later colour-clear armer)
		bool open_cleared_depth;   //	the scope the hulls drew in opened with a CLEAR depth/stencil load op
		bool scope_was_open;       //	a scope was already open when phase_occq entered (false = it had to reopen one)
		bool scissor_enabled;
		Irect scissor;             //	RCache.m_scissor as the hull draws saw it
		float vp_override_w, vp_override_h; //	CBackend::m_viewport_size_override (0,0 = full scope extent)
		u32 depth_format;
	};
	OccqScopeProbe m_occq_scope[R5_FRAMES_IN_FLIGHT] = {};
	//	Records the query `idx` (returned by HWVK.OccqBegin for the current frame slot) as testing `face` of `L`. R5_OCCQ_NONE /
	//	out of range is a no-op.
	void occq_record(u32 idx, CLight_R5* L, u32 face);
	//	Stores the issuing frame's first-hull draw state (see OccqScopeProbe).
	void occq_note_scope(const OccqScopeProbe& probe);
	//	Debug report of one harvest of `slot` (res/raw: HWVK.OccqHarvest/OccqRawSamples, n entries): the 'VK light occq flip:'
	//	line when `flip` (to_visible = the new regime is Visible), else the 10 s 'VK occq probe:' heartbeat, then the
	//	'VK occq scope:' line. Formats are in r5_smap.cpp.
	void occq_log_harvest(u32 slot, const EOccqResult* res, const u64* raw, u32 n, u32 applied_visible,
	                      u32 applied_hidden, bool flip, bool to_visible);
	//	Nulls every pending entry that names `L`. Called from ~CLight_R5, which also covers address reuse (a later light
	//	allocated at the same address).
	void occq_forget_light(const CLight_R5* L);
	//	Drops every pending entry. Called from reset_begin and from device teardown (before HWVK.DestroyDevice). level_Unload
	//	(r5_loader.cpp) does not: lights freed with the level sweep their own entries through ~CLight_R5, and entries of an older
	//	timeline epoch are dropped at harvest.
	void occq_clear_pending();
	//	Applies the harvest of the slot BeginFrame just acquired to the lights' state and clears that slot's table range. Called
	//	once per successful BeginFrame from CRenderDeviceRenderR5::Begin(); clearing the range is what makes a repeated call for the
	//	same slot a no-op (HWVK.OccqHarvest itself is idempotent and returns the same cached results twice).
	void occq_apply_harvest();
	//	The stored verdict regardless of mode: TRUE for a face with no state yet and for a face whose hidden verdict is stale (no
	//	result for more than R5_OCCQ_STALE_FRAMES frames; see CRenderTarget::phase_occq). `face` is the point face 0..5, or 0 for
	//	a spot. Read-only. The census's W counter reads this, so it keeps working in mode 2 and does not see exemptions.
	bool light_occq_state_visible(const CLight_R5* L, u32 face) const;
	//	The gate: TRUE = this face/light must be rendered. FALSE only in mode 1, for a face whose stored verdict is not visible,
	//	on a light that is not exempt (volumetric, HUD, player torch, get_occq_mode() cleared) and not on an SVP frame. Read in
	//	phase_accumulate's spot branch and six-face point loop (a gated face is treated as camera-culled) and in
	//	smap_static_prefetch. Read-only.
	bool light_occq_visible(const CLight_R5* L, u32 face) const;

	//	Renders one face's casters into Target->rt_point_smap[face]: the per-caster CFrustum::testSphere_dirty against the face's
	//	own shadow frustum, through the shared dynamic-caster walk plus an inline static walk mirroring render_spot_smap's. There
	//	must be no whole-light camera cull: a sphere test shared by all six faces culls them together during camera motion and the
	//	light's whole accumulation vanishes. R4 has no such gate (its OMNIPARTs are captured per part against the current frame's
	//	frustum).
	//	Grass/detail arm: the shared detail-manager shadow reject is radius-only, not frustum-aware, so six per-face calls would
	//	redraw the same instances six times (R4 pays that). R5 instead tests each face's offset representative sphere (centred half
	//	a range along the face's axis) against ViewBase, so a face pointing away from the view volume skips its detail draw.
	//	`rendered`: TRUE once the face proceeds (the depth clear is consumed), whether or not the caster walk finds anything; FALSE
	//	only for invalid input or a missing target. It never by itself means "this face's wedge gets zero light".
	//	out_any_casters carries the admission decision, as R4 admits each OMNIPART sub-light independently: a shadowed sub-light whose
	//	capture found no caster is dropped that frame unless the parent is volumetric, never drawn unshadowed. A genuine allocation
	//	failure reaches the point-face Debug.do_exit overflow gate rather than degrading to an unshadowed face. out_transluent: see
	//	render_spot_smap; reset at this face's own walk, not shared across faces.
	void render_point_smap(CLight_R5* L, u32 face, Fmatrix& out_xform, u32& considered, u32& draws, BOOL& rendered,
	                        BOOL& out_any_casters, BOOL& out_transluent);

	void render_scene_distort();
	//	ice: R4's Winter pack path (o.ssfx_ice): the collected water surfaces drawn with s_ssfx_ice inside the G-buffer scope at
	//	the end of Part 0 and dropped from the queue, so the forward water slot, the water SSR blur and the waves pass have
	//	nothing left to draw. Default: the ordinary post-composite water slot.
	void render_scene_water(bool ice = false);
	//	o.ssfx_ice and the s_ssfx_ice material actually resolved. The Winter path is only taken when both hold, so a pack whose
	//	ssfx_ice.ps is present but whose ssfx_ice.s failed to load keeps drawing water the ordinary way instead of losing it.
	bool ssfx_ice_on() const;
	void render_scene_emissive();
	void render_scene_forward();
	//	3DSS types 1/2 (back/zwrite lens), drained at the R5P_hud call site right after g_hud->Render_Last() returns: R4's HUD
	//	dsgraph drain slot.
	void render_scope_hud();
	//	3DSS type 3 (reticle), strict back-to-front under HUD projection: R4's render_Reticle()/scope-sorted drain. Called from
	//	CRenderTarget::phase_3DSSReticle(), as in R4.
	void render_ScopeSorted();
	//	R4's r_dsgraph_render_hudfull: m_hud_mask under HUD projection with ssfx_jitter zeroed, then (scope_fix) the 3DSS
	//	mask-only draw of the reticle entries. The caller has bound rt_ssfx_taa + rt_tempzb.
	void render_hudfull(bool scope_fix);
	//	R4's r_dsgraph_render_ScopeSorted_fix: the queued reticle entries redrawn with the SSFX 3DSS mask shader (phase 0,
	//	depth-tested scope silhouette) or the border shader (phase 1, the same mesh scaled 1.1x about its box centre).
	void render_scope_fix(int phase);
	//	R4's r_dsgraph_render_afterupscaling: m_after_upscaling under HUD projection with ssfx_jitter zeroed. The caller has
	//	bound the scene and a depth buffer.
	void render_afterupscaling();
	//	Hierarchical occlusion map. Self-contained: it reads level.hom into its own CDB tree and software-rasterizes the
	//	occluders, with no dependency on the sector/portal data R5 does not load. Frustum rejection alone keeps everything the
	//	camera points at, occluded or not; this is what rejects what is behind a wall.
	CHOM HOM;

	virtual BOOL occ_visible(vis_data& V) { return HOM.visible(V); }
	virtual BOOL occ_visible(Fbox& B) { return HOM.visible(B); }
	virtual BOOL occ_visible(sPoly& P) { return HOM.visible(P); }

	virtual void Calculate();
	virtual void Render();
	// the level walk behind Render(); see the note on the definition
	void render_scene_static();
	//	Drains m_faded_portals (filled by render_scene_static's TraverseSectors call) into one back-to-front triangle-fan draw,
	//	R4's fade_render (see the definition in r5_sectors.cpp). Called from render_scene_forward() at R4's slot: after the
	//	priority-1 dynamic draw, before the strict-sorted draw.
	void fade_portals_render();
	// Dynamic-object walk; see the note on the definition.
	void render_scene_dynamic();
	//	Retained scratch for render_scene_dynamic's q_frustum result, with the same empty-outside-the-call contract as
	//	m_smap_dyn_casters: cleared before every return that follows its population.
	xr_vector<ISpatialShared> m_scene_dyn_renderables;
	//	G-buffer-section particle pass: draws multi-output (G-buffer class) particles immediately in the G-buffer scope and
	//	stashes the single-output forward class for render_scene_particles. Called inside the scene phase right after the dynamic
	//	walk, where R4 renders its equivalent priority bucket.
	void render_scene_particles_gbuffer();
	//	Retained scratch for render_scene_particles_gbuffer's q_frustum result (not m_particles_forward, which is a cross-call
	//	stash drained by render_scene_particles). Same empty-outside-the-call contract as m_smap_dyn_casters.
	xr_vector<ISpatialShared> m_scene_particles_scratch;
	//	Forward-section particle pass: drains m_particles_forward.
	void render_scene_particles();
	//	Classifies one particle visual (or one group item) by its element's PS
	//	output count; G-buffer class draws now, forward class is stashed.
	void r5_route_particle_item(dxRender_Visual* V, const Fmatrix& xform, const ISpatialShared& ref);
	// IDSGraphManager stubs for the immediate-mode draw path the dynamic walk uses instead of the dsgraph. add_Dynamic draws now
	// rather than enqueuing; add_Static is a no-op because the flat walk handles statics.
	virtual void add_Static(IRenderVisual*, CFrustum&, u32) {}
	virtual void add_Dynamic(IRenderVisual* piVisual, Fmatrix* xform);
	virtual void set_Object(IRenderable* O = nullptr);

	//	3D UI icons (xrGame's CUI3dStatic). There is no separate icon graph: the renderer is its own UI3D graph, and add_Dynamic
	//	diverts into m_ui3d_queue while get_UI3D() is set, so nothing reaches the bound target under the world camera.
	//	RenderUI3DDirect draws and empties it.
	struct Ui3dIcon
	{
		dxRender_Visual* visual;
		//	Copied: the caller's matrix does not outlive its add_Dynamic call.
		Fmatrix xform;
		float distSQ;
		//	Non-null for a strict back-to-front material, drawn with its own element instead of the ui_icons shader (R4's
		//	mapUI3DSorted).
		ShaderElement* material;
	};
	xr_vector<Ui3dIcon> m_ui3d_queue;
	virtual IDSGraphManager* GetUI3DGraph() override { return this; }
	virtual void RenderUI3DDirect() override;
	//	RENDER_SCOPE (xrEngine/Render.h): a capture-tool label on the frame command buffer under the same -gpu-markers gate as the
	//	phase markers, a free-form-named GPU timestamp scope on the phase timer (vkGpuPhaseTimer.h) while the gpu_timeline window
	//	records, and a scope on the profiler's GPU timeline (vkGpuProfiler.h). Pairing rules: r5.cpp.
	virtual u32 ScopeBegin(LPCWSTR name) override;
	virtual void ScopeEnd(u32 scope) override;
	//	rs_stats screen: lights, shadow maps, occlusion queries, culling and the sector walk.
	virtual void Statistics(CGameFont* F) override;
	R5FrameStats frame_stats;
	//	R4's icon atlas (r5_ui3d_atlas.h). Begin only decides; the icons fill m_ui3d_queue as for the direct path and End draws
	//	them into the atlas.
	virtual bool GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution) override;
	virtual bool BeginUI3DIconAtlas() override;
	virtual void BeginUI3DIconAtlasItem() override {}
	virtual void EndUI3DIconAtlas() override;
	void queue_ui3d_icon(dxRender_Visual* visual, const Fmatrix& xform, float distSQ);
	void draw_ui3d_icon(const Ui3dIcon& icon);

	//	World-attached script UI (script_attachment::RenderUI), queued while the scene walk runs and drawn in the forward block,
	//	where R4 drains renderable_ui in r_dsgraph_render_sorted.
	xr_vector<IRenderable*> m_renderable_ui;
	virtual void add_RenderableUI(IRenderable* object) override;
	void render_renderable_ui();
	//	Both queues hold raw visual/renderable/element pointers that die with the level (or the renderer), so every teardown path
	//	drops them unrendered.
	void drop_ui_queues();
	// Which of a visual's shader elements to draw with, by distance and phase. The shared dsgraph calls these by name, so the
	// spelling matches R4's.
	ShaderElement* rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq);
	ShaderElement* rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq);
	// First frames of each level get a scene report; reset by level_Load, or the first level spends every print and later ones
	// say nothing.
	u32 m_scene_reports = 0;
	// Per-draw CPU cost, split between applying the shader element and recording the draw. Averaged over 600 frames, so a
	// load-adjacent frame cannot dominate the figure.
	float m_prof_element = 0.f, m_prof_render = 0.f, m_prof_walk = 0.f;
	u32 m_prof_frames = 0, m_prof_draws = 0;
	// Flat-walk pass-count mix, accumulated between scene-report ticks and reset when the report prints.
	u32 m_pass1_visuals = 0, m_pass2_visuals = 0, m_pass_max = 0;
	// Visuals skipped for no shader versus no element.
	u32 m_skip_no_shader = 0, m_skip_no_element = 0;
	// By-visual-type draw mix, accumulated for the profiling report.
	u32 m_prof_type[16] = {};
	//	add_Dynamic's "nothing drawn" population, attributed. Cumulative since level load, like the shared report table's own
	//	occurrence count for that key (never printed), so the two reasons account for the unlogged remainder past the 8-line print
	//	budget. Type histogram indexed by MT_* (Fmesh.h), sized like m_prof_type. Reset in level_Load beside r5_report_reset,
	//	never at print time.
	u32 m_dyn_gap_no_shader = 0, m_dyn_gap_no_element = 0;
	u32 m_dyn_gap_type[16] = {};
	//	The census line's throttle stamp. A member, not a function-local static, because the counters it prints reset in
	//	level_Load: a process-lifetime stamp would suppress the first census of a freshly loaded level for the whole period.
	u32 m_dyn_gap_last = 0;

	//	R4 reads the D3D backbuffer synchronously from wherever the caller stands (input handling, CMainMenu::OnFrame,
	//	TakeScreenshot, ScreenshotAsyncEnd); a Vulkan swapchain image can only be transferred inside a command buffer and none of
	//	those callers record one. R5 keeps a persistent mirror of the last presented frame, refreshed every
	//	CRenderDeviceRenderR5::End() and read synchronously through a standalone one-shot command buffer
	//	(r5_screenshot_mirror_update_pregrade / r5_screenshot_read_mirror in r5_screenshot.cpp, where all four entry points below
	//	are implemented).
	virtual void Screenshot(ScreenshotMode = SM_NORMAL, LPCSTR = 0);
	virtual void Screenshot(ScreenshotMode, CMemoryWriter&);
	virtual void ScreenshotAsyncBegin();
	virtual void ScreenshotAsyncEnd(CMemoryWriter& memory_writer);

	//	Viewport depth-range modes, R4's fixed-viewport job done through the dynamic viewport (r5_vp_depth_* is read at every
	//	draw). Near compresses the HUD into the front slice so the weapon cannot clip into world geometry; far pushes the skybox
	//	behind everything.
	virtual void rmNear();
	virtual void rmFar();
	virtual void rmNormal();
	virtual u32 active_phase() { return phase; }
	//	Captures the backbuffer into a named $user$ target. rtPDA is honoured unconditionally (the 3D PDA screen: CLevel::OnRender
	//	draws it onto the backbuffer before the scene and samples it back as "$user$ui"). rtSVP is honoured because
	//	CCameraManager::ApplyDevice overwrites Device.mProject/mFullTransform on an SVP frame before CRender::Render() builds its
	//	scene frustum, so the active frame target at CLevel::OnRender's RenderToTarget(rtSVP) call holds the second-camera view.
	//	Presentation is suppressed for the whole SVP frame before Begin() records it (CRenderDeviceRenderR5::Begin), so the scope
	//	view is captured but never displayed and no restore blit is needed. Defined in r5_rendertarget.cpp.
	virtual void RenderToTarget(RRT target);
	//	Captures m_prev_view/m_prev_project/m_prev_full/m_prev_cam_pos and blits rt_scene into rt_prev_color (timing contract:
	//	see m_prev_view). Called from CRender::Render(), only when the scene block rendered and this is not an SVP frame.
	//	Defined in r5_rendertarget.cpp: the colour blit needs the same transfer-blit helper RenderToTarget does.
	void CaptureFrameHistory();

protected:
	virtual void ScreenshotImpl(ScreenshotMode, LPCSTR, CMemoryWriter*);

private:
	//	render_scene_static's phases, in call order (r5_scene.cpp).
	void render_static_reset();
	void render_static_level_tables();
	void render_static_camera_sectors(R5StaticFrame& ctx);
	void render_static_camera_walk(R5StaticFrame& ctx);
	void render_static_admit(R5StaticFrame& ctx);
	void render_static_draw(R5StaticFrame& ctx);
	void render_static_report_profile(R5StaticFrame& ctx);
	void render_static_report_accounting(R5StaticFrame& ctx);
	void render_static_report_census(R5StaticFrame& ctx);
	//	Render's phases, in call order (r5_scene.cpp).
	bool render_frame_gate(R5RenderFrame& ctx);
	void render_frame_prepare(const R5RenderFrame& ctx);
	void render_frame_start();
	void render_sky_motion_vectors();
	void render_gbuffer_geometry();
	void render_gbuffer_hud_lods(R5RenderFrame& ctx);
	void render_gbuffer_finish(const R5RenderFrame& ctx);
	void render_ssfx_sss();
	void render_sun_shadows();
	void render_distort_no_bloom();
	void render_lighting();
	void render_ambient_occlusion(R5RenderFrame& ctx);
	void render_composite(R5RenderFrame& ctx);
	void render_forward_section(R5RenderFrame& ctx);
	void render_volumetrics_bloom();
	void render_post_chain(const R5RenderFrame& ctx);
	void render_combine_final();
	void render_frame_end(const R5RenderFrame& ctx);
	void render_phase_census();

	CRenderTargetR5 m_target;
};

extern CRender RImplementation;
extern R5_ShaderOptions& r5_o; // alias of RImplementation.o
// Sets r5_o.dx11_hdr10 from HWVK.hdr10_active() (the negotiated swapchain, never the raw ps_r4_hdr10_on).
// r5_setup_shader_options calls it; CRender::reset_end calls it again after a full reset bracket rebuilt the swapchain and
// before the new CRenderTarget reads the field.
void r5_refresh_hdr10_option();
