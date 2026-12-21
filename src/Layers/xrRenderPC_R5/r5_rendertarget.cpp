//	r5_rendertarget.cpp - CRenderTarget: every render target the frame uses, and every full-screen
//	pass that is not a disk blender (composite, luminance, light accumulation, AO, rain, bloom, sun
//	shafts, combine_2, post-process). These mount R4's own r3 bodies through the shader VFS
//	(r5_corpus_vs for the vertex half, r5_pp_corpus_compile for the pixel half), and so do SMAA and
//	the min/max shadow reduction. Every formula stays owned by the mounted file; this file owns only
//	geometry, constants, resources, samplers and state. The only engine-authored HLSL left is
//	infrastructure no mounted body covers: the SV_VertexID fullscreen-triangle VS
//	(r5_pass_util.cpp), the dxdebug G-buffer visualiser PS, and three copy/resize blits. Anything
//	added keeps that split: if R4 loads a body for it, mount the same name; never re-derive the
//	formula in a C-string. Declarations are in r5_rendertarget.h.
//
//	The pass families live in sibling files: r5_rendertarget_accum.cpp (light accumulation,
//	shadows, AO, volumetrics, rain), r5_rendertarget_ssfx.cpp (every SSFX pass) and
//	r5_rendertarget_pp.cpp (final combine and the post-process chain). This file keeps target
//	creation/teardown, the scene composite, metering and the helpers they share, declared in
//	r5_rendertarget_internal.h.
//
//	Rules for anything added here:
//
//	1. SCOPE DISCIPLINE. set_RT/set_ZB only stage a binding; the scope opens at the first draw. A
//	   clear armed with ClearNextOpen therefore only happens if a draw follows: a pass that draws
//	   nothing keeps the previous frame's content and leaves the clear flags armed for whatever
//	   opens next. When a target must be cleared regardless, call RCache.set_RT_apply() to open the
//	   scope with no draw (phase_frame_begin's exposure-pool prime, phase_accumulate, and
//	   CRender::render_scene_smap after phase_smap_begin armed the cascade's clears do this).
//	2. Every pass binds ONE colour target and nulls slots 1..3 via r5_set_single_RT. The attachment
//	   count is part of the pipeline key, so a slot left over from the previous phase builds a
//	   pipeline that disagrees with the scope (a validation error, not a dim frame).
//	3. Bind textures and samplers at REFLECTED indices, never guessed registers, and program
//	   samplers at the SAMPLER constant's index (the draw path looks them up that way), not the
//	   texture constant's.
//
//	Every subsystem latches its init failure and degrades to an identity (absent AO reads 1.0,
//	absent bloom adds 0, absent metering falls back to middlegray): a failed pass must cost its own
//	effect, never the frame.

#include "stdafx.h"

#include "../xrRender/dxEnvironmentRender.h" // dxEnvDescriptorMixerRender
#include "r5.h"
#include "../xrRender/FBasicVisual.h"
#include "r5_rendertarget.h"
#include "r5_rt_ops.h"
#include "r5_bus_passes.h" // r5_bus_post_needs_image
#include "r5_hdr10.h" // r5_hdr10_create_targets/_destroy_targets - HDR10 bloom/flare targets
#include "r5_ssfx_scope.h"
#include "r5_ssfx_special_pos.h"
#include "r5_ssfx_terrain.h"
#include "r5_ssfx_water_data.h"
#include "r5_ui3d_atlas.h"
#include "r5_upscaler.h" // r5_upscaler_active - the output-size targets Create() adds
#include "../xrRender/FVF.h" // FVF::TL / FVF::F_TL
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV (r5_resources())
//	CLight_R5::gi_generate static-collision raycast (g_pGameLevel->ObjectSpace, xrXRC)
#include "../../xrEngine/xrLevel.h"
#include "../../xrCDB/xrCDB.h"
#include "../xrRender/tss.h" // XRDX10SAMP_COMPARISONFILTER/COMPARISONFUNC
#include "../xrRenderVK/vkShaderCompiler.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h" // DrawStatsVK.draws, phase_occq's skipped-draw check
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderPC_R4/r2_types.h"
#include "r5_fluid.h" // r5_fluid_sim_shutdown (CRenderTarget::Destroy)
#include "r5_engine_interface.h" // r5_build_shader_defines
#include "r5_corpus_shader.h"
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe scale clamps (AO / IL / SSR build)
#include "r5_console.h" // r__vkdebug_gbuffer
#include "r5_pass_util.h" // r5_fullscreen_vs_hlsl, r5_pass_transfer
//	R4's light-volume mesh tables (draw_volume)
#include "../xrRender/du_sphere.h"
#include "../xrRender/du_cone.h"
#include "../xrRender/du_sphere_part.h"
#include "../xrRenderDX10/dx10BufferUtils.h"
#include "r5_rendertarget_internal.h"

//	Per-walk census counters the shadow passes publish (r5_smap.cpp); declared here because this
//	translation unit only reads them.
extern u32 g_spot_smap_static_considered;
extern u32 g_spot_smap_static_draws;
extern u32 g_spot_smap_static_ssa_rejected;
extern u32 g_spot_smap_dynamic_considered;
extern u32 g_spot_smap_dynamic_draws;
extern bool g_spot_smap_detail_ran;
extern u32 g_point_smap_static_considered;
extern u32 g_point_smap_static_draws;
extern u32 g_point_smap_static_ssa_rejected;
extern bool g_point_smap_detail_ran;
//	The five-branch sector admission census, defined and incremented in
//	CRender::light_visible_from_sectors (r5_sectors.cpp); printed by phase_accumulate beside the
//	admitted/rejected line and reset each frame in its admission walk, so a stale count from a
//	frame the gate never ran cannot leak into the next print.
extern u32 g_sector_admission_trivial;
extern u32 g_sector_admission_seed_unresolved;
extern u32 g_sector_admission_walk_empty;
extern u32 g_sector_admission_visible;
extern u32 g_sector_admission_not_visible;
//	Defined beside the passes they retire, far below; Destroy() is written ahead of them.
static void r5_composite_shutdown();
static void r5_scene_combine_shutdown();
extern Fvector4 ps_ssfx_ao_setup1;
extern Fvector4 ps_ssfx_fog;

//	Every pass in this file binds ONE colour target (or none, for the depth-only shadow passes) and
//	nulls slots 1..3. The PSO key carries the scope's attachment count, so a slot left over from
//	the previous phase would bake a pipeline that disagrees with the scope vkCmdBeginRendering
//	opens (a validation error, not a degraded frame). One helper so the ladder is written
//	correctly in one place.
void r5_set_single_RT(ID3DRenderTargetView* rt, ID3DDepthStencilView* zb, bool depth_read)
{
	RCache.set_RT(rt, 0);
	RCache.set_RT(nullptr, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	if (depth_read)
		RCache.set_ZB_Read(zb);
	else
		RCache.set_ZB(zb);
}

//	Same shape, two colour targets: R4's phase_combine_volumetric MRT (rt_Generic_0 +
//	rt_Generic_1, low+high). rt1 may be null (bloom set unavailable, m_bloom_ok false). The
//	volumetric-SUN pass owns an embedded body and compiles a matching R5_NO_BLOOM single-output
//	variant; the volumetric-SPOT combine draws the mounted r3\combine_volumetric.ps, which is
//	MRT-only, so its `high` output has no attachment to land in (see vol_spot_init).
void r5_set_dual_RT(ID3DRenderTargetView* rt0, ID3DRenderTargetView* rt1, ID3DDepthStencilView* zb,
                    bool depth_read)
{
	RCache.set_RT(rt0, 0);
	RCache.set_RT(rt1, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	if (depth_read)
		RCache.set_ZB_Read(zb);
	else
		RCache.set_ZB(zb);
}

//	R4's single screen-space quad stream: POSITIONT plus colour plus one coordinate pair, over the
//	shared dynamic vertex buffer and quad indices. One object, as in R4: a second declaration of
//	the same layout would only give two things to keep in step.
static ref_geom g_screen_geom;
//	The sunshafts stream: the same positions with no vertex colour, because
//	that family's mounted vertex body declares none.
static ref_geom g_screen_geom_kd;
static BOOL g_screen_geom_ready = FALSE;
static BOOL g_screen_geom_tried = FALSE;

//	The sunshafts stream's vertex, declared beside its geometry so the stride check below has
//	something to measure.
struct R5ScreenVertexKD
{
	Fvector4 p;
	Fvector2 uv0;
};

BOOL r5_screen_geom_ensure()
{
	if (g_screen_geom_tried)
		return g_screen_geom_ready;
	g_screen_geom_tried = TRUE;
	g_screen_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	const u32 fvf_kd = D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE2(0);
	g_screen_geom_kd.create(fvf_kd, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_screen_geom || !g_screen_geom_kd)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK screen quad: geometry creation failed");
		return FALSE;
	}
	//	A stride disagreement between the declaration and the struct the fill
	//	writes shifts every vertex past the first, which reads as geometry in
	//	the wrong place rather than as an error.
	if (g_screen_geom->vb_stride != sizeof(FVF::TL) ||
	    g_screen_geom_kd->vb_stride != sizeof(R5ScreenVertexKD))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK screen quad: declaration stride disagrees with the vertex it is filled from");
		return FALSE;
	}
	g_screen_geom_ready = TRUE;
	return TRUE;
}

//	Screen_res as the mounted stubs consume it: the extent the CALLER authored
//	its quad positions in. The stub maps position to clip space through this
//	value, so the two must agree or the quad lands at the wrong scale.
static void r5_stub_screen_res(float w, float h)
{
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
}

//	R4's four corners in R4's order, which the shared quad index buffer's
//	winding assumes. Positions are pixels in the authoring extent; the
//	coordinates are R4's own and are never derived here.
void r5_screen_quad_draw(float w, float h, const Fvector2& p0, const Fvector2& p1,
                                u32 C, float z)
{
	u32 off = 0;
	const u32 stride = g_screen_geom.stride();
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, stride, off);
	pv->set(0.f, h, z, 1.f, C, p0.x, p1.y); ++pv;
	pv->set(0.f, 0.f, z, 1.f, C, p0.x, p0.y); ++pv;
	pv->set(w, h, z, 1.f, C, p1.x, p1.y); ++pv;
	pv->set(w, 0.f, z, 1.f, C, p1.x, p0.y);
	RCache.Vertex.Unlock(4, stride);
	r5_stub_screen_res(w, h);
	RCache.set_Geometry(g_screen_geom);
	RCache.Render(D3DPT_TRIANGLELIST, off, 0, 4, 0, 2);
}

//	The sunshafts variant. Its mounted body applies its own half-pixel offset,
//	so these corner positions are R4's literal values and stay unshifted here.
void r5_screen_quad_draw_kd(float w, float h, const Fvector2& p0, const Fvector2& p1)
{
	u32 off = 0;
	const u32 stride = g_screen_geom_kd.stride();
	R5ScreenVertexKD* pv = (R5ScreenVertexKD*)RCache.Vertex.Lock(4, stride, off);
	pv->p.set(EPS, h + EPS, EPS, 1.f); pv->uv0.set(p0.x, p1.y); ++pv;
	pv->p.set(EPS, EPS, EPS, 1.f); pv->uv0.set(p0.x, p0.y); ++pv;
	pv->p.set(w + EPS, h + EPS, EPS, 1.f); pv->uv0.set(p1.x, p1.y); ++pv;
	pv->p.set(w + EPS, EPS, EPS, 1.f); pv->uv0.set(p1.x, p0.y);
	RCache.Vertex.Unlock(4, stride);
	r5_stub_screen_res(w, h);
	RCache.set_Geometry(g_screen_geom_kd);
	RCache.Render(D3DPT_TRIANGLELIST, off, 0, 4, 0, 2);
}

static void r5_screen_geom_destroy()
{
	g_screen_geom.destroy();
	g_screen_geom_kd.destroy();
	g_screen_geom_ready = FALSE;
	g_screen_geom_tried = FALSE;
}

//	The bind sequence every full-screen pass here issues before its draw, in the order the backend
//	wants it: blend/depth state, the module, the constant table that module reflected, then the
//	texture list whose slots came out of that same reflection. Per-draw constants are set after
//	this and before Render.
void r5_set_pass(ID3DState* state, VkShaderModule ps, LPCSTR name,
                        R_constant_table* table, STextureList* tex)
{
	RCache.set_States(state);
	RCache.set_PS((ID3DPixelShader*)ps, name);
	RCache.set_Constants(table);
	RCache.set_Textures(tex);
}

//	The c_combine constants every accumulation pass reads, uploaded per pass because they are
//	table-relative: RCache.set_c(LPCSTR,...) resolves the name against whichever ctable is
//	currently bound and either silently no-ops or lands in a foreign table when the consuming
//	pass's set_Constants has not run yet. Call this immediately after the r5_set_pass that binds
//	the accumulation table the caller is about to Render with, never once ahead of a loop that
//	rebinds tables per light (R4's order: set_Element binds the table first, then per-light
//	constants follow).
//	c_proj/m_inv_view reconstruct view- and world-space position from the G-buffer. The other
//	three are read by the shared BRDF helpers of the mounted lighting closure:
//	 - ssfx_lightsetup_1: pbr_brdf_character.h's _ls, used by Lit_BRDF for the specular intensity
//	   and the light-hue preservation weight. All-zero is not neutral: _ls reads it as "unset" and
//	   falls back to (1, 1), unlike the shipped (0.35, 0.5).
//	 - ssfx_florafixes_2: common_brdf.h's SSS scatter strength and sun-tint weight, for the flora
//	   arm of compute_lighting.
//	 - L_sun_color: the same SSS reads the SUN colour even inside a local light's accumulation
//	   pass (common_brdf.h tints the scatter by SRGBToLinear(L_sun_color.rgb)). R4 parity: the
//	   shared binder (Blender_Recorder_StandartBinding.cpp cl_sun0_color) hands every R2+ shader
//	   the raw descriptor colour; the ps_r2_sun_lumscale adaptation lives only in Ldynamic_color
//	   (Light_DB's sun_adapted). The adapted colour is ~2.2x too bright here, which SRGBToLinear
//	   turns into ~5.5x on flora. The .w is 0: no accumulation shader reads it.
void r5_set_accum_recon_constants(const Fmatrix& inv_view)
{
	RCache.set_c("c_proj", 1.f / Device.mProject._11, 1.f / Device.mProject._22, 0.f, 0.f);
	RCache.set_c("m_inv_view", inv_view);
	extern Fvector4 ps_ssfx_lightsetup_1;
	extern Fvector4 ps_ssfx_florafixes_2;
	RCache.set_c("ssfx_lightsetup_1", ps_ssfx_lightsetup_1);
	RCache.set_c("ssfx_florafixes_2", ps_ssfx_florafixes_2);
	//	Always set: a skipped set_c leaves the previous pass's block live in the constant ring, so a
	//	frame with no CurrentEnv would tint flora SSS with whatever colour the last pass left there.
	//	Black by default, filled from the mixer when it exists.
	Fvector3 sun_c = {0.f, 0.f, 0.f};
	if (RImplementation.m_bSUN && g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	{
		const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
		sun_c.set(E.sun_color.x, E.sun_color.y, E.sun_color.z);
	}
	RCache.set_c("L_sun_color", sun_c.x, sun_c.y, sun_c.z, 0.f);
}

//	Destroy-and-null, the shape every retire path in this file repeats. The null matters: a stale
//	handle outlives the device and the next Create would hand it to a pipeline.
void r5_destroy_module(VkShaderModule& m)
{
	if (m)
	{
		HWVK.DestroyShaderModule(m);
		m = VK_NULL_HANDLE;
	}
}

//	Release-and-null for the pass states this file builds with vkState::Create (directly or through
//	r5_pp_fixed_function_state/r5_ssfx_ao_il_state). Each is solely owned by its g_* holder (never
//	handed to an SState or copied to a second holder), so the holder's retire path is where it
//	dies; nulling alone would leak the vkState and its s_sampler_registry record on every device
//	recreate. The pipeline cache keys on the state's monotonic uid, so pipelines built from a
//	released state just become unreachable. UniqueVkState releases (vkState::Release) when the
//	temporary goes out of scope.
void r5_release_state(vkState*& s)
{
	UniqueVkState owner(s);
	s = nullptr;
}

//	The sampler recipe every full-screen pass here programs, always by REFLECTED index: one filter
//	on min and mag, no mip chain (these are 1:1 render-target fetches), and the same address mode
//	on U and V. Sites that also need W add that line themselves: a defaulted ADDRESSW is a known
//	trap, so it stays visible at the call site.
void r5_set_sampler(SimulatorStates& code, u32 slot, u32 filter,
                           u32 addr)
{
	code.set_SAMP(slot, D3DSAMP_MINFILTER, filter);
	code.set_SAMP(slot, D3DSAMP_MAGFILTER, filter);
	code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	code.set_SAMP(slot, D3DSAMP_ADDRESSU, addr);
	code.set_SAMP(slot, D3DSAMP_ADDRESSV, addr);
}

/// Engine diagnostic pass (G-buffer visualiser). Embedded source rather than a gamedata shader on
/// purpose: a debug view that needs a file installed silently stops working. It reports buffer
/// contents and nothing else. Every packed quantity is decoded by the MOUNTED include closure, so
/// a modpack that repacks the G-buffer also owns how this pass reads it back; nothing here
/// reproduces a lighting, fog, shadow or material response, and a value with no mode draws a hatch
/// instead of a plausible picture. Compiled only on a visualiser frame.
static LPCSTR g_SceneDebugPS =
	//	The G-buffer authority: the position/albedo/accumulator samplers, the
	//	point sampler, the decompression parameters, the written-by-geometry
	//	flag and the whole decode all arrive through this one line.
	"#include \"common.h\"\n"
	//	Targets with no corpus alias. The prefix keeps them outside every name
	//	an arbitrary mounted header may already declare.
	"Texture2D dbg_distort;\n"
	"Texture2D dbg_scene_depth;\n"
	"Texture2D dbg_smap_spot;\n"
	"Texture2D dbg_vol_spot;\n"
	"Texture2D dbg_occ;\n"
	"Texture2D dbg_ssfx_ao;\n"
	//	X = selected mode, y = 1 when the screen-space occlusion producers are
	//	the live arm this frame. Engine-owned names: no corpus constant is read
	//	or re-purposed by this pass.
	"cbuffer c_scene_debug\n"
	"{\n"
	"    float4 dbg_params;\n"
	"};\n"
	"struct DbgVSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	//	Deliberately not a plausible buffer value: a coarse magenta hatch
	//	cannot be mistaken for data, so a value with no mode reads as such even
	//	in a screenshot with no log beside it.
	"float4 dbg_no_mode(float2 pos2d)\n"
	"{\n"
	"    float2 cell = floor(pos2d * (1.0 / 16.0));\n"
	"    float k = (frac((cell.x + cell.y) * 0.5) < 0.25) ? 0.0 : 1.0;\n"
	"    return float4(k, 0.0, k, 1.0);\n"
	"}\n"
	//	The MRT shape pairs with the offscreen scene-plus-high scope; the
	//	single-target shape with the direct-swapchain fallback. The high output
	//	is always zero so a visualiser frame never seeds bloom.
	"#ifdef R5_NO_BLOOM\n"
	"#define DBG_RET(c) return (c)\n"
	"#else\n"
	"struct DbgOut { float4 low : SV_Target0; float4 high : SV_Target1; };\n"
	"#define DBG_RET(c) { DbgOut o_; o_.low = (c); o_.high = float4(0.0, 0.0, 0.0, 0.0); return o_; }\n"
	"#endif\n"
	"#ifdef R5_NO_BLOOM\n"
	"float4 main(DbgVSOut i) : SV_Target\n"
	"#else\n"
	"DbgOut main(DbgVSOut i)\n"
	"#endif\n"
	"{\n"
	"    int mode = int(dbg_params.x + 0.5);\n"
	"    //  One mounted decode call covers every packed quantity reported\n"
	"    //  below - position, normal, hemi, material, albedo.\n"
	"    gbuffer_data gbd = gbuffer_load_data(i.uv, i.pos.xy);\n"
	"    switch (mode)\n"
	"    {\n"
	"    case 1:\n"
	"    {\n"
	"        //  Eye depth on a /100 ramp: near dark, far bright.\n"
	"        float d = saturate(gbd.P.z * 0.01);\n"
	"        DBG_RET(float4(d, d, d, 1.0));\n"
	"    }\n"
	"    case 2:\n"
	"        //  View-space normal, decoded by the mounted unpack.\n"
	"        DBG_RET(float4(gbd.N * 0.5 + 0.5, 1.0));\n"
	"    case 3:\n"
	"        DBG_RET(float4(gbd.C, 1.0));\n"
	"    case 4:\n"
	"    {\n"
	"        //  The corpus' own written-by-geometry flag: the sky leaves the\n"
	"        //  position target at its clear value and never sets it. GREEN\n"
	"        //  geometry, RED sky or unwritten.\n"
	"        float4 P = s_position.Sample(smp_nofilter, i.uv);\n"
	"        DBG_RET(((asuint(P.w) & MUST_BE_SET) == 0) ? float4(1.0, 0.0, 0.0, 1.0)\n"
	"                                                   : float4(0.0, 1.0, 0.0, 1.0));\n"
	"    }\n"
	"    case 5:\n"
	"    {\n"
	"        //  Whichever occlusion producer is live this frame, reported RAW.\n"
	"        //  No no-occlusion fallback: the lit path substitutes 1.0 for an\n"
	"        //  empty target to avoid a black frame, and an instrument that did\n"
	"        //  the same would hide exactly the case worth seeing.\n"
	"        float occ = (dbg_params.y > 0.5) ? dbg_ssfx_ao.Sample(smp_nofilter, i.uv).w\n"
	"                                         : dbg_occ.Sample(smp_nofilter, i.uv).r;\n"
	"        DBG_RET(float4(occ, occ, occ, 1.0));\n"
	"    }\n"
	"    case 6:\n"
	"    {\n"
	"        //  Three packed or derived scalars, all from the mounted decode:\n"
	"        //  R = hemi as stored, with no HUD lift, because that lift is a\n"
	"        //  lighting decision and not a buffer value; G = material word\n"
	"        //  renormalised off its own span; B = nDotV. The dot is rotation\n"
	"        //  invariant, so view space needs no inverse-view matrix to be\n"
	"        //  the same number a world-space consumer would compute.\n"
	"        float3 V = -normalize(gbd.P);\n"
	"        DBG_RET(float4(gbd.hemi, gbd.mtl * 0.75,\n"
	"                       max(1e-5, saturate(abs(dot(normalize(gbd.N), V)))), 1.0));\n"
	"    }\n"
	"    case 7:\n"
	"        DBG_RET(float4(s_accumulator.Sample(smp_nofilter, i.uv).rgb, 1.0));\n"
	"    case 8:\n"
	"    {\n"
	"        //  R/G = magnitude of the offset off the target's own neutral,\n"
	"        //  scaled so a small displacement reads. B stays 0: that channel\n"
	"        //  has no producer here and any colour there would be a claim\n"
	"        //  this pass cannot support.\n"
	"        float4 dd = dbg_distort.Sample(smp_nofilter, i.uv);\n"
	"        DBG_RET(float4(abs(dd.xy - (127.0 / 255.0)) * 10.0, 0.0, 1.0));\n"
	"    }\n"
	"    case 9:\n"
	"    {\n"
	"        //  BLUE = far-clear, else RED with green ramping how near.\n"
	"        float d = dbg_scene_depth.Sample(smp_nofilter, i.uv).r;\n"
	"        if (d >= 1.0)\n"
	"            DBG_RET(float4(0.0, 0.0, 1.0, 1.0));\n"
	"        DBG_RET(float4(1.0, saturate((1.0 - d) * 50.0), 0.0, 1.0));\n"
	"    }\n"
	"    case 10:\n"
	"    {\n"
	"        //  Screen coordinate maps straight onto the spot shadow map. Same\n"
	"        //  colour key as the scene depth mode.\n"
	"        float sd = dbg_smap_spot.Sample(smp_nofilter, i.uv).r;\n"
	"        if (sd >= 1.0)\n"
	"            DBG_RET(float4(0.0, 0.0, 1.0, 1.0));\n"
	"        DBG_RET(float4(1.0, saturate((1.0 - sd) * 50.0), 0.0, 1.0));\n"
	"    }\n"
	"    case 11:\n"
	"    {\n"
	"        //  The volumetric sum before its own tonemap, scaled so a low but\n"
	"        //  present cone is still visible.\n"
	"        float3 vs = dbg_vol_spot.Sample(smp_nofilter, i.uv).rgb;\n"
	"        DBG_RET(float4(saturate(vs * 20.0), 1.0));\n"
	"    }\n"
	"    }\n"
	"    //  Modes are 1-11; the cvar range excludes anything else, so this\n"
	"    //  hatch only gives the switch a return path.\n"
	"    DBG_RET(dbg_no_mode(i.pos.xy));\n"
	"}\n";

//////////////////////////////////////////////////////////////////////////
//	Composite pass state.
//////////////////////////////////////////////////////////////////////////

static R_constant_table g_comp_table;
static vkState* g_scene_debug_state = nullptr;
//	Placement-new storage: an SVS is normally destroyed through the resource manager (~SVS calls
//	DEV->_DeleteVS), and this unregistered object must outlive every pass that binds it. One
//	instance for the process; r5_composite_shutdown runs ~SVS explicitly.
alignas(SVS) static char g_comp_vs_storage[sizeof(SVS)];
SVS* g_comp_vs = nullptr;
static VkShaderModule g_scene_debug_ps = VK_NULL_HANDLE;

//	One list: this pass reads no exposure entry, so there is no pool parity
//	left to alternate between.
static STextureList* g_scene_debug_tex = nullptr;
//	The two environment cubes. Repointed every frame by the weather mixer, which
//	is safe only because the draw path reads the surface per draw instead of
//	caching it at bind time.
static ref_texture g_env0, g_env1;

//	One metering stage. Each carries its own reflection because the stages'
//	resource sets differ, its own state because each mounted body declares its
//	own samplers by name, its own mounted vertex module because that module's
//	reflection must resolve inside THIS stage's table, and two texture lists
//	because a list is rebound only when its POINTER changes.
struct R5_LumPass
{
	VkShaderModule ps = VK_NULL_HANDLE;
	SVS* vs = nullptr;
	vkState* state = nullptr;
	R_constant_table table;
	STextureList* tex[2] = {};
};
static R5_LumPass g_lum_build;
//	The middle reduction. Three stages are required, not two: no affordable tap
//	budget covers the source in two, and an incomplete average is one that
//	changes with what is on screen.
static R5_LumPass g_lum_mid;
static R5_LumPass g_lum_final;

//////////////////////////////////////////////////////////////////////////
//	Compiles one EMBEDDED body - a pass with no mounted counterpart to defer
//	to. Reflection is merged into `table`, so a vertex and pixel stage that
//	share a constant name must be compiled into the same table.
VkShaderModule r5_comp_compile(LPCSTR src, LPCSTR target, u32 stage,
                                      VK_StageReflection& out, R_constant_table& table,
                                      LPCSTR debug_name,
                                      const xr_vector<std::pair<shared_str, shared_str>>* defines)
{
	//	A body that reaches the mounted include closure must see the engine's
	//	own option and quality set; a body with no includes needs none.
	xr_vector<std::pair<shared_str, shared_str>> none;
	const xr_vector<std::pair<shared_str, shared_str>>& use = defines ? *defines : none;
	void* spv = nullptr;
	u32 spvSize = 0;
	xr_string errors;

	const HRESULT hr = ShaderCompilerVK.Compile(debug_name, src, u32(xr_strlen(src)),
	                                            "main", target, use, &spv, &spvSize, &errors);
	if (FAILED(hr) || !spv)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK composite: %s %s compile failed: %s", debug_name, target,
		    errors.empty() ? "?" : errors.c_str());
		return VK_NULL_HANDLE;
	}

	VkShaderModule m = HWVK.CreateShaderModule(spv, spvSize, debug_name);
	//	A refused reflection is a refused module: `out` and `table` describe
	//	nothing, so every caller's VK_NULL_HANDLE check has to be what fires
	//	rather than a pass wired up from empty reflection. parse_vk leaves the
	//	shared table as it found it, so the stages already in it stay usable.
	if (m != VK_NULL_HANDLE && !table.parse_vk(spv, spvSize, stage, &out))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK composite: %s %s reflection refused", debug_name, target);
		HWVK.DestroyShaderModule(m);
		m = VK_NULL_HANDLE;
	}
	xr_free(spv);
	return m;
}

//	The vertex-id triangle every remaining full-screen pass draws. Owned here
//	rather than by whichever phase initialises first, because metering runs
//	BEFORE the composite in the frame and so the composite cannot be what
//	creates it. Idempotent: either caller may be first.
//
//	Its reflection lands in the composite's table because this shader declares
//	no cbuffer and no textures, so there is nothing for another pass's table to
//	miss.
SVS* r5_fullscreen_vs()
{
	if (g_comp_vs)
		return g_comp_vs;
	VK_StageReflection vs_stage;
	VkShaderModule vs = r5_comp_compile(r5_fullscreen_vs_hlsl, "vs_5_0", RC_dest_vertex, vs_stage,
	                                    g_comp_table, "r5_fullscreen");
	if (VK_NULL_HANDLE == vs)
		return nullptr;
	g_comp_vs = new(g_comp_vs_storage) SVS();
	g_comp_vs->unmanaged = true;
	g_comp_vs->vs = (ID3DVertexShader*)vs;
	g_comp_vs->signature = std::move(vs_stage.inputs);
	g_comp_vs->set_name("r5_fullscreen");
	return g_comp_vs;
}

//	A 1x1 opaque white stand-in for a resource a mounted body samples unconditionally but which
//	this frame has no real content for (an unresident spot cookie, or an alias an override reflects
//	that this renderer has no target for). White makes a multiplicative term exactly 1, where the
//	transparent-black fallback a missing binding reaches would multiply the term to zero and leave
//	a hard-edged black patch no bias can lift. Lazily created under a $user$ name and released by
//	r5_composite_shutdown.
static ref_texture s_white;
const ref_texture& r5_white_texture()
{
	if (!s_white)
	{
		const u32 texel = 0xffffffffu;
		const void* mips[1] = { &texel };
		VkImage img = TexturesVK.Create2D("$user$r5_white", 1, 1,
		                                  VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
		if (VK_NULL_HANDLE != img)
		{
			s_white.create("$user$r5_white");
			s_white->surface_set((ID3DBaseTexture*)img);
			//	surface_set took its own reference; this drops the creation one.
			TexturesVK.Release(img);
		}
		else
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: white stand-in creation failed, unresident cookies darken their beam");
	}
	return s_white;
}

//	A 1x1 transparent-black stand-in, the additive counterpart to r5_white_texture(): for a
//	resource a mounted body reads as a subtrahend or an addend (a dither term, a masked additive
//	contribution), zero is the content that makes the term a no-op. Byte-identical to
//	VK_TextureRegistry::Init's "$fallback$" stand-in (vkTexture.cpp), so binding it explicitly into
//	a pass's texture list changes no sampled value versus the implicit per-draw fallback; it turns
//	a reflected slot the blender left empty (the "declared by the shader but the blender bound no
//	texture there" report) into a bound, named, logged resource for a slot whose real corpus asset
//	is absent from the VFS. Lazily created under a $user$ name and released by
//	r5_composite_shutdown, like r5_white_texture().
static ref_texture s_black;
const ref_texture& r5_black_texture()
{
	if (!s_black)
	{
		const u32 texel = 0x00000000u;
		const void* mips[1] = { &texel };
		VkImage img = TexturesVK.Create2D("$user$r5_black", 1, 1,
		                                  VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
		if (VK_NULL_HANDLE != img)
		{
			s_black.create("$user$r5_black");
			s_black->surface_set((ID3DBaseTexture*)img);
			//	surface_set took its own reference; this drops the creation one.
			TexturesVK.Release(img);
		}
		else
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK stand-in: black 1x1 creation failed, an absent-asset slot falls back to the generic per-draw stand-in instead");
	}
	return s_black;
}

// The barrier/blit/barrier sequence shared by rtPDA's capture and rtSVP's capture into
// rt_secondVP: one blit implementation called with different images (r5_blit_side describes each
// side).
void r5_transfer_blit(VkCommandBuffer cmd, const r5_blit_side& src, const r5_blit_side& dst)
{
	//	r5_blit_side and r5_transfer_side share one field order.
	const auto side = [](const r5_blit_side& s) -> r5_transfer_side
	{
		return {s.image, s.w, s.h, s.layout_before, s.layout_after, s.stage_before, s.stage_after, s.access_before,
		        s.access_after};
	};
	r5_pass_transfer(cmd, side(src), side(dst), false);
}

//	R4 caches the resolved mode once at options-derive time, so a console change to r3_minmax_sm
//	needs a vid_restart. It is recomputed live here, but its only observable consumer is the
//	target creation gate in Create(), which runs at the same vid_restart-only cadence, so the
//	observable behaviour (mode changes need a restart) is the same.
u32 r5_minmax_sm_mode()
{
	u32 mode = ps_r3_minmax_sm;
	if (mode != CRender::MMSM_AUTODETECT)
		return mode;
	mode = CRender::MMSM_OFF;
	const u32 vendor = HWVK.physical_device_props.vendorID;
	if (0x1002 == vendor) // AMD
	{
		if (ps_r_sun_quality >= 3)
			mode = CRender::MMSM_AUTO;
		else if (ps_r_sun_shafts >= 2)
			mode = CRender::MMSM_AUTODETECT;
	}
	else if (0x10DE == vendor) // NVIDIA
	{
		if (ps_r_sun_shafts >= 2)
			mode = CRender::MMSM_AUTODETECT;
	}
	return mode;
}

//	Fingerprints the mounted corpus files several mods can override and file names alone cannot
//	disambiguate (the SSFX-family ones): size+crc32 of the mounted payload, matched offline against
//	each candidate mod's copy, pins the winner per file. DedicatedOnly; about a dozen small reads
//	at Create() time, never per frame.
static void r5_log_corpus_pin()
{
	//	Debug runs only (RenderDebug::Enabled()). Checked before the latch so a later debug run after a
	//	device reset still fingerprints once. FS.exist/r_open resolve through the same $game_shaders$
	//	registry the corpus compiles use (r5_pp_corpus_compile), so the fingerprint is byte-true to
	//	what the loader sees.
	if (!RenderDebug::Enabled())
		return;
	static bool logged = false;
	if (logged)
		return;
	logged = true;
	static LPCSTR const contested[] = {
		"combine_1.ps", "accum_base.ps", "lmodel.h", "common_brdf.h",
		"pbr_brdf.h", "depth_of_field.ps", "screenspace_dof.h",
		"effects_rain.ps", "ssfx_taa.ps", "screenspace_fog.h",
		"check_screenspace.h", "night_vision.h",
	};
	for (LPCSTR name : contested)
	{
		string_path rel, full;
		xr_strcpy(rel, "r3\\");
		xr_strcat(rel, name);
		if (!FS.exist(full, "$game_shaders$", rel))
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK shader corpus: r3\\%s ABSENT", name);
			continue;
		}
		IReader* file = FS.r_open(full);
		if (!file)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK shader corpus: r3\\%s unreadable", name);
			continue;
		}
		const u32 crc = crc32(file->pointer(), file->length());
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK shader corpus: r3\\%s %u bytes crc %08x", name, u32(file->length()), crc);
		FS.r_close(file);
	}
}

//	The targets an upscaler adds, all output-sized (r5_rendertarget.h): what the adapter writes, the frame after
//	the sharpen pass, and the depth the output-size HUD pass draws with. Without an upscaler nothing is created
//	and the HUD depth is rt_tempzb itself.
static void r5_create_upscale_targets(CRenderTarget& t, u32 out_w, u32 out_h, D3DFORMAT scene_fmt, bool hdr10)
{
	if (!r5_upscaler_active())
	{
		t.rt_hud_zb = t.rt_tempzb;
		return;
	}
	//	The adapter writes this as a storage image. SDR takes RGBA8 (D3DFMT_A8B8G8R8 maps to
	//	R8G8B8A8_UNORM, a core storage format, unlike B8G8R8A8) where the device allows it; HDR10 and
	//	devices without RGBA8 storage keep FP16.
	const D3DFORMAT upscale_fmt =
	    hdr10 ? D3DFMT_A16B16G16R16F
	          : (HWVK.FormatSupportsStorageImage(VK_FORMAT_R8G8B8A8_UNORM) ? D3DFMT_A8B8G8R8 : D3DFMT_A16B16G16R16F);
	t.rt_upscale_out.create("$user$upscale_out", out_w, out_h, upscale_fmt, 1, true);
	t.rt_sceneAA.create(r2_RT_sceneAA, out_w, out_h, scene_fmt);
	t.rt_hud_zb.create("$user$hud_zb", out_w, out_h, D3DFMT_D24S8);
}

/// R4's two SMAA scratch targets plus the blend destination, all full-screen at the output size:
/// A8R8G8B8 as r4_rendertarget.cpp creates the pair, and the scene chain's format for the
/// destination. Reached from Create() when r2_smaa is on at target creation, and from phase_smaa
/// on the first frame it runs with r2_smaa on. Allocating mid-frame is legal: VK_RenderTargets::
/// Create records its initial layout through the upload batch, which the frame submit orders after
/// (as ensure_point_smap_size does). m_bloom_ok is part of the answer because phase_combine_final,
/// which consumes rt_smaa_out, only runs when the composite renders offscreen. Runs at most once
/// per Create, so a failure is logged once and phase_smaa does not retry every frame.
void CRenderTarget::smaa_targets_create()
{
	m_smaa_targets_made = TRUE;
	rt_smaa_edge.create(r2_RT_smaa_edgetex, m_out_width, m_out_height, D3DFMT_A8R8G8B8);
	rt_smaa_blend.create(r2_RT_smaa_blendtex, m_out_width, m_out_height, D3DFMT_A8R8G8B8);
	rt_smaa_out.create("$user$smaa_out", m_out_width, m_out_height, m_hdr_f16_fmt);
	m_smaa_ok = m_bloom_ok && r5_rt_has_image(rt_smaa_edge) && r5_rt_has_image(rt_smaa_blend) &&
	            r5_rt_has_image(rt_smaa_out);
	if (!m_smaa_ok)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SMAA targets unavailable, antialiasing disabled");
}

BOOL CRenderTarget::Create()
{
	//	Before the size early-out below, so the names are valid for any phase
	//	that can run against this target. Released in Destroy().
	m_const_names.init();
	//	Every conditional-producer target below is created with undefined contents, so each latch
	//	starts dirty and the first frame without a producer clears it.
	m_emissive_bloom_dirty = TRUE;
	m_distort_dirty = TRUE;
	m_water_ssr_dirty = TRUE;
	m_vol_blur_dirty = TRUE;
	m_vol_sun_written_this_frame = FALSE;
	//	The scene is drawn at the render size and everything from the resolve on at the output size. They are
	//	equal unless an upscaler is active, and Device.dwWidth names whichever phase is running, so neither is
	//	read from it here.
	m_width = Device.Real_Width;
	m_height = Device.Real_Height;
	m_out_width = Device.Target_Width;
	m_out_height = Device.Target_Height;
	if (0 == m_width || 0 == m_height || 0 == m_out_width || 0 == m_out_height)
		return FALSE;

	//	One-shot mounted-corpus fingerprint (r5_log_corpus_pin).
	r5_log_corpus_pin();

	//	HDR10 widening (R4's r4_rendertarget.cpp, keyed on o.dx11_hdr10 there too). The one key is
	//	o.dx11_hdr10, which r5_refresh_hdr10_option sets from HWVK.hdr10_active() alone: with it 0
	//	every format below is the SDR one, whatever r4_hdr10_on says.
	//	  fmt_hdr_f16: the unclamped extended-gamma scene chain (R4: rt_Generic_0/1/_temp, rt_dof,
	//	               rt_ssfx_taa_pv_frame; rt_Color stays 8-bit, see its create).
	//	  fmt_hdr_ui : R4's D3DFMT_A2R10G10B10 hack for DXGI R10G10B10A2_UNORM (VK_FORMAT_
	//	               A2B10G10R10_UNORM_PACK32, vkSH_RT.cpp), the swapchain's own format, for the
	//	               targets that hold PQ-coded output that is later blitted onto the swapchain
	//	               (R4: rt_ui_pda, rt_secondVP; R5-only: rt_menu_color).
	//	Not widened, as in R4: rt_pp_bloom, rt_blur_*, rt_Accumulator, rt_Position (already FP16).
	const bool hdr10 = RImplementation.o.dx11_hdr10 != 0;
	const D3DFORMAT fmt_hdr_f16 = hdr10 ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
	const D3DFORMAT fmt_hdr_ui = hdr10 ? D3DFMT_A2R10G10B10 : D3DFMT_A8R8G8B8;

	rt_Position.create(r2_RT_P, m_width, m_height, D3DFMT_A16B16G16R16F);
	//	R4's mrtmixdepth/"NV50" branch (r4_rendertarget.cpp), the one every Vulkan-capable GPU takes
	//	since mixed-depth MRT is baseline. Stays 8-bit under HDR10: R5 writes combine_2 to rt_pp, never
	//	to rt_Color, and rt_Color has no FP16 copy partner (unlike R4, whose rt_Color feeds
	//	rt_Generic_0).
	rt_Color.create(r2_RT_albedo, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_Heat.create(r2_RT_heat, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_MotionVectors.create(r2_RT_ssfx_motion_vectors, m_width, m_height, D3DFMT_A16B16G16R16F);
	rt_Depth.create(r2_RT_depth, m_width, m_height, D3DFMT_D24S8);
	//	r__vk_depth_ro is latched here for the life of the targets: 1 rests the scene depth in a read-only depth
	//	layout between scopes, 2 only audits which scopes would need a write.
	RenderScopeVK.SetDepthRoMode(r__vk_depth_ro);
	if (1 == r__vk_depth_ro && rt_Depth)
		RenderTargetsVK.EnableDepthReadRest((VkImageView)rt_Depth->pZRT);
	//	3DSS: R4's own literal - no r2_RT_constant exists for it
	//	(r4_rendertarget.cpp uses the string directly too).
	rt_tempzb.create("$user$temp_zb", m_width, m_height, D3DFMT_D24S8);
	//	R4's "$user$3dssmask" (r4_rendertarget.cpp). Only the SSS 3DSS gap fix reads it, so it exists
	//	only when the install ships both fix shaders. Created here, outside BeginFrame, like every
	//	other target.
	if (RImplementation.o.ssfx_core)
	{
		string_path fn;
		if (FS.exist(fn, "$game_shaders$", "r3\\ssfx_3dss_mask", ".s") &&
		    FS.exist(fn, "$game_shaders$", "r3\\ssfx_3dss_border", ".s"))
			rt_ssfx_3dssmask.create("$user$3dssmask", m_out_width, m_out_height, D3DFMT_L8);
	}
	//	R4's registry aliases/size/format, see rt_ssfx_taa in r5_rendertarget.h. rt_ssfx_taa carries
	//	R4's TAA data role (r2_RT_ssfx_taa_data), which R4 creates only under o.ssfx_core;
	//	rt_ssfx_accum is unconditional there too, like rt_ssfx_volumetric/rt_ssfx_rain.
	if (RImplementation.o.ssfx_core)
		rt_ssfx_taa.create(r2_RT_ssfx_taa_data, m_out_width, m_out_height, D3DFMT_A16B16G16R16F);
	rt_ssfx_accum.create(r2_RT_ssfx_accum, m_width, m_height, D3DFMT_A16B16G16R16F);
	if ((RImplementation.o.ssfx_core && !rt_ssfx_taa) || !rt_ssfx_accum)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX TAA history/scratch unavailable, phase_ssfx_taa will stay idle");
	//	A8R8G8B8 is enough: the shaders store offset*0.5+0.5, so the range is 0..1 and eight bits per
	//	axis is what R4 ships.
	//
	//	Its own registry NAME, not R4's r2_RT_generic1. _CreateRT and _CreateTexture are name-keyed
	//	maps that return the existing entry for a duplicate name (ResourceManager_Resources.cpp), and
	//	rt_bloom_src below also asks for r2_RT_generic1, so sharing the name would resolve both ref_rt
	//	to ONE CRT and one VkImage. R4 can share it because it reuses rt_Generic_1 sequentially:
	//	combine_1 writes the high image, bloom consumes it, and only then is it cleared and redrawn as
	//	the distortion mask (r4_rendertarget_phase_combine.cpp). R5 needs both at once:
	//	render_scene_distort writes the mask before the composite, which then writes the high image to
	//	the same slot, so one image would be bound as colour attachment 1 and as s_distort in the same
	//	draw (a feedback loop; the descriptor's SHADER_READ_ONLY layout disagrees with the attachment
	//	transition). Nothing in the R5 build resolves "$user$generic1" by name (blender_combine.cpp is
	//	not in xrRender_R5.vcxproj and every consumer binds through the ref_rt), so the name is free to
	//	change.
	rt_Distort.create("$user$distort", m_width, m_height, D3DFMT_A8R8G8B8);

	//	R4's rt_fakescope (r4_rendertarget.cpp: create(r2_RT_scopert, w, h, A8R8G8B8),
	//	"$user$scopeRT"). Nothing in the engine writes it; it exists so by-name consumers
	//	(nightvision/fakescope "s_scope", scripted scope blenders) resolve a real full-size target
	//	instead of a name-keyed texture with no surface. fakescope_init's ref_texture
	//	create(r2_RT_scopert) shares this entry by name. A failure is logged and non-fatal: the 1x1
	//	stand-in path still covers it.
	rt_ScopeRT.create(r2_RT_scopert, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_ScopeRT)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated, "VK targets: scope RT (%ux%u) unavailable, s_scope reads the stand-in", m_width, m_height);

	//	Sun shadow map. Unconditional, as R4's (r4_rendertarget.cpp creates it with no gate; HW_smap is
	//	always TRUE on DX10+): no R5-only switch may select non-R4 behaviour by default, so there is no
	//	gate or cvar. Sized from o.smapsize, as R4: the SMAP_size shader define follows o.smapsize, so
	//	a hardcoded size would let -smap1536/2560/3072/4096 move the define and not the target, and
	//	every texel offset the shader computed would be against the wrong resolution.
	m_smap_size = RImplementation.o.smapsize;
	//	One map per cascade at o.smapsize. R4 reuses a single map, re-rendering it per cascade and
	//	accumulating the sun between renders (R_sun.cpp render_sun_cascade -> accum_direct_cascade).
	//	R5 cannot: every cascade map is rendered up front (render_scene_smap), and the sun is then
	//	accumulated by ONE sun_accum() call inside phase_accumulate's accumulator scope (after its
	//	colour clear, with a no-blend mounted element that replaces what it finds), so there is no
	//	per-cascade accumulate to interleave with a single reused map. Each cascade is its own hull
	//	draw reading its own map, and a finer cascade retires the stencil marker of every pixel it
	//	lights, so each pixel is lit by exactly the finest cascade containing it (what R4's prev-xform
	//	exclusion achieves), at the cost of two extra depth targets.
	//	The depth format is a request token, not the device format. R4 branches on vendor
	//	(D3DFMT_D32F_LOCKABLE on AMD, D24X8 elsewhere) because D3D hands the token straight to the API;
	//	r5_d3dfmt_to_vk maps D3DFMT_D32F_LOCKABLE to the depth-only VK_FORMAT_D32_SFLOAT (32-bit float
	//	depth, 4 B/texel) wherever the device can attach, sample and linearly filter it, and every
	//	shadow map asks for that token: nothing samples a shadow map's stencil, so the S8 plane of a
	//	D24S8 request (8 B/texel) is waste. Scene depth keeps D24S8 (HWVK.depth_stencil_format) because
	//	the light-mask stencil needs it. A vendor branch here would be a no-op; do not add one.
	//	Under o.ssfx_core each cascade has its own edge length, the console's ssfx_cascades_resolution
	//	clamped to 512..4096 (R4's rt_sun_smap_depth[i]); a zero entry keeps the base size. Without it
	//	all cascades share the base.
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
	{
		string256 nm;
		if (0 == c)
			xr_strcpy(nm, sizeof(nm), r2_RT_smap_depth);
		else
			xr_sprintf(nm, sizeof(nm), "%s_%u", r2_RT_smap_depth, c);
		u32 size = m_smap_size;
		if (RImplementation.o.ssfx_core && c < 3 && ps_ssfx_sun_resolution[c] > 0)
			size = u32(_min(4096, _max(512, int(ps_ssfx_sun_resolution[c]))));
		rt_smap[c].create(nm, size, size, D3DFMT_D32F_LOCKABLE);
		if (!rt_smap[c])
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: shadow cascade %u (%ux%u) failed", c, size, size);
			if (0 == c)
				m_smap_size = 0;
		}
	}

	//	Quarter-res R32F reduction of the near cascade's raw depth, R4's rt_smap_depth_minmax
	//	(r4_rendertarget.cpp: created only if o.dx10_minmax_sm, size/4 x size/4, D3DFMT_R32F). Gated
	//	the same way, r5_minmax_sm_mode() != MMSM_OFF, so a GPU/settings combination that resolves the
	//	mode off never allocates it; as in R4, flipping the mode needs a target rebuild (vid_restart)
	//	to take effect.
	if (rt_smap[0] && CRender::MMSM_OFF != r5_minmax_sm_mode())
	{
		const u32 mm_size = _max(SmapCascadeSize(0) / 4, 1u);
		//	R4's own registry name (r2_RT_smap_depth_minmax), not a private
		//	"$user$smap_minmax": anything that resolves the min/max map by
		//	name - mounted shaders, scripted blenders - looks up R4's alias.
		rt_smap_minmax.create(r2_RT_smap_depth_minmax, mm_size, mm_size, D3DFMT_R32F);
		if (!rt_smap_minmax)
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: minmax shadow map (%ux%u) failed, near cascade stays on the fixed 4-tap path", mm_size, mm_size);
	}

	//	The rain shelter map: small and unconditional (wet-surface shelter needs it even with sun
	//	shadows off, and R4's sub-rect economy of sharing the sun map has nothing to buy here). R4's
	//	exact cap: `_min(o.smapsize, ps_r3_dyn_wet_surf_sm_res)`, so it never exceeds the configured
	//	sun/spot shadow-map size however high the console cvar (range 64-2048) goes, and a small -smap
	//	run is not floored above it.
	m_rain_smap_size = _min(RImplementation.o.smapsize, u32(ps_r3_dyn_wet_surf_sm_res));
	rt_rain_smap.create("$user$rain_smap", m_rain_smap_size, m_rain_smap_size, D3DFMT_D32F_LOCKABLE);
	if (!rt_rain_smap)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: rain shelter map %ux%u failed, shelter disabled",
		    m_rain_smap_size, m_rain_smap_size);
		m_rain_smap_size = 0;
	}

	//	Spot shadow atlas, unconditional like the rain map: R4's shared atlas edge (o.smapsize, 2048
	//	unless a -smap flag forces another) holding every shadowing spot's tile (see rt_spot_smap in
	//	the header). Its edge is also the SMAP_size the spot shadow bodies compile with.
	rt_spot_smap.create("$user$spot_smap", RImplementation.o.smapsize, RImplementation.o.smapsize,
	                    D3DFMT_D32F_LOCKABLE);
	if (!rt_spot_smap)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: spot shadow map creation failed; required shadow-map rendering cannot proceed");

	//	One point light's worth of six face maps at a time (see rt_point_smap in the header for why six
	//	flat targets rather than a cube image, and how every shadowing point light reuses the set
	//	serially). Created unconditionally at 1024x1024 with the same depth-format selection: each
	//	face has its own four-bucket cache (rt_point_smap_bucket[face][]).
	for (u32 f = 0; f < 6; ++f)
	{
		string64 nm;
		xr_sprintf(nm, "$user$point_smap_%u_1024", f);
		rt_point_smap_bucket[f][1].create(nm, 1024, 1024, D3DFMT_D32F_LOCKABLE);
		rt_point_smap[f] = rt_point_smap_bucket[f][1];
	}
	if (!rt_point_smap[0])
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: point shadow map creation failed; required shadow-map rendering cannot proceed");

	//	Dynamic light accumulation, additive. Same format R4 uses
	//	(r4_rendertarget.cpp): four 16-bit floats, additive blend.
	rt_Accumulator.create(r2_RT_accum, m_width, m_height, D3DFMT_A16B16G16R16F);

	//	Volumetric spot accumulation: R4's rt_Generic_2 (r2_types.h: "Igor: for volumetric lights"),
	//	same registry name so shader resolution matches R4's, same format as rt_Accumulator (additive,
	//	needs headroom past 1.0 before the combine pass tonemaps).
	rt_vol_spot.create(r2_RT_generic2, m_width, m_height, D3DFMT_A16B16G16R16F);

	//	Exposure metering. Formats follow r4_rendertarget.cpp: half float for the reduction, full float
	//	for the scale. R4 clears its pool here; nothing in this function can (no frame command buffer,
	//	and the targets carry no TRANSFER_DST usage), so the equivalent prime to 127/255 runs at the
	//	first phase_frame_begin. Registry names are R4's, since the name is the key shader resolution
	//	goes through.
	rt_LUM_64.create(r2_RT_luminance_t64, 64, 64, D3DFMT_A16B16G16R16F);
	rt_LUM_8.create(r2_RT_luminance_t8, 8, 8, D3DFMT_A16B16G16R16F);
	for (u32 it = 0; it < 2; ++it)
	{
		string256 name;
		xr_sprintf(name, sizeof(name), "%s_%d", r2_RT_luminance_pool, it);
		rt_LUM_pool[it].create(name, 1, 1, D3DFMT_R32F);
	}
	//	R4 creates this alias beside the pool (r4_rendertarget.cpp t_LUM_dest) and surface-sets it to
	//	the live pool every frame, so its sky VS samples the adapted scale. Pinning it to a 1x1 white
	//	(dxEnvironmentRender's default) would leave the sky unexposed, because the composite does not
	//	scale sky pixels.
	t_LUM_dest.create(r2_RT_luminance_cur);
	//	The AO target, one R16F channel under R4's registry name. Created only for the two paths that
	//	write it: the mounted graphics ssao family, and HDAO at ultra, a mounted compute kernel writing
	//	it as a storage image. HDAO below ultra and HBAO write nothing here (the scene composite
	//	computes that term in place). Uncreated, s_occ stays unbound, the stand-in reads 0 and the
	//	composite's guard makes absent AO the identity: the designed degrade path. (An
	//	unwritten-but-bound target would be undefined image memory, which the guard cannot catch.)
	//
	//	This block runs again on every Create() (boot and vid_restart), so ps_r_ssao's on/off split and
	//	the ultra threshold are vid_restart-live. The o.ssao_hdao / o.ssao_hbao options are not: their
	//	only writer runs once at boot, which is R4 parity (see m_ssao_mode in the header and
	//	phase_ssao()'s live-cvar check).
	if (ps_r_ssao == 0)
		m_ssao_mode = 0;
	else if (RImplementation.o.ssao_hdao)
		m_ssao_mode = 2;
	else if (RImplementation.o.ssao_hbao)
		m_ssao_mode = 0;
	//	R4 reaches its classic ssao-calc element through one gate only: the downsample-only arm wins
	//	whenever opt-data is on, and with blur off no AO pass runs at all. Both configurations leave
	//	this renderer without an AO target too: an AO target that exists is one the composite samples,
	//	so producing occlusion where R4 produces none would be a visible difference.
	else if (RImplementation.o.ssao_blur_on && !RImplementation.o.ssao_opt_data)
		m_ssao_mode = 1;
	else
		m_ssao_mode = 0;
	//	Ultra latches here with m_ssao_mode: rt_ssao's storage-image usage bit is baked in at
	//	creation, so a later console change to ps_r_ssao cannot add it without a target rebuild.
	m_ssao_ultra = (m_ssao_mode == 2) && (ps_r_ssao > 3);
	//	Two independent device facts: one makes R16F legal as a storage image at all, the other makes
	//	a storage image with no declared format legal to write, which is what a mounted kernel
	//	produces (HLSL declares an element type and leaves the format to the engine). The HDAO kernel
	//	only stores (its module declares StorageImageWriteWithoutFormat and no read capability), so the
	//	read half is not needed. Missing either caps AO at high rather than failing it.
	if (m_ssao_ultra)
	{
		const BOOL ultra_ok = HWVK.has_storage_ext_formats && HWVK.has_storage_image_write_without_format;
		RendererLog(ELogCategory::Resource, ultra_ok ? ELogSeverity::Info : ELogSeverity::Warning,
		    ERendererLogVisibility::MainAndDedicated,
		    "VK AO: ultra requested, %s (shaderStorageImageExtendedFormats %s, "
		    "shaderStorageImageWriteWithoutFormat %s)",
		    ultra_ok ? "granted" : "capping at high",
		    HWVK.has_storage_ext_formats ? "yes" : "no",
		    HWVK.has_storage_image_write_without_format ? "yes" : "no");
#if XR_PROFILER_ENABLED
		PROF_MSG_C(ultra_ok ? "VK AO: HDAO ultra granted" : "VK AO: HDAO ultra capped at high", 0x00FFFF);
#endif
		if (!ultra_ok)
			m_ssao_ultra = FALSE;
	}
	//	The mounted AO family rasterises at half the screen on each axis while reading full-screen
	//	G-buffer constants, and this backend takes the raster extent from the bound attachment rather
	//	than a separate viewport call, so the target itself carries that halving. HDAO writes full
	//	screen, and only its compute form writes at all: below ultra the composite computes the term in
	//	place, so there is no target, which is what leaves the composite's occlusion input at its
	//	identity.
	const u32 ao_w = (m_ssao_mode == 1) ? _max(m_width / 2, 1u) : m_width;
	const u32 ao_h = (m_ssao_mode == 1) ? _max(m_height / 2, 1u) : m_height;
	if (m_ssao_mode == 1 || m_ssao_ultra)
		rt_ssao.create(r2_RT_ssao_temp, ao_w, ao_h, D3DFMT_R16F, 1, m_ssao_ultra);
	else
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK targets: AO idle (%s)",
		    ps_r_ssao == 0                    ? "ssao off"
		    : (m_ssao_mode == 2)              ? "hdao below ultra - composite-owned"
		    : RImplementation.o.ssao_hbao     ? "hbao - composite-owned"
		    : RImplementation.o.ssao_opt_data ? "opt-data on - downsample only, R4 runs no AO pass"
		                                      : "ssao blur off - R4 runs no AO pass");

	//	R4's downsampled-depth target for its opt-data AO family: its own gate, extent rule (half the
	//	device extent per axis only when the half-data option is on) and format rule (a wider float on
	//	NVIDIA, as R4), none shared with the AO target above. A failure is not fatal to the frame: the
	//	filling pass stays idle and every reader falls to the unbound-slot stand-in, the value R4
	//	produces when the option is off.
	if (RImplementation.o.ssao_opt_data)
	{
		const u32 hd_w = RImplementation.o.ssao_half_data ? _max(m_width / 2, 1u) : m_width;
		const u32 hd_h = RImplementation.o.ssao_half_data ? _max(m_height / 2, 1u) : m_height;
		rt_half_depth.create(r2_RT_half_depth, hd_w, hd_h,
		                     RImplementation.o.vendor_nvidia ? D3DFMT_R32F : D3DFMT_R16F);
		if (!rt_half_depth)
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK targets: half-depth (%ux%u) failed, the downsample pass stays idle and "
			    "s_half_depth reads the stand-in", hd_w, hd_h);
	}

	//	R4's shared scratch trio and prev-position history, unconditional as in R4 (see
	//	rt_ssfx_ao/rt_ssfx_prevPos in r5_rendertarget.h; unlike rt_ssfx_bloom1 below, they are not
	//	gated on o.ssfx_ao/o.ssfx_il).
	rt_ssfx_temp.create(r2_RT_ssfx_temp, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_temp3.create(r2_RT_ssfx_temp3, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_ao.create(r2_RT_ssfx_ao, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_prevPos.create(r2_RT_ssfx_prevPos, m_width, m_height, D3DFMT_A16B16G16R16F);
	if (!rt_ssfx_temp || !rt_ssfx_temp3 || !rt_ssfx_ao || !rt_ssfx_prevPos)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX AO/IL scratch unavailable, phase_ssfx_ao/phase_ssfx_il will stay idle");
	rt_ssfx_temp2.create(r2_RT_ssfx_temp2, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_il.create(r2_RT_ssfx_il, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_ssfx_temp2 || !rt_ssfx_il)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX IL scratch unavailable, phase_ssfx_il will stay idle");
	//	R4's build scratch, persistent reflection history and same-frame composite copy, unconditional
	//	as R4 creates rt_ssfx/rt_ssfx_ssr (see r5_rendertarget.h). rt_ssfx_generic_temp is R4's
	//	rt_Generic_temp, which R4 creates earlier beside rt_Generic_0/1 (r4_rendertarget.cpp); same
	//	full-res shape, created here next to its first R5 consumer.
	rt_ssfx.create(r2_RT_ssfx, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_ssr.create(r2_RT_ssfx_ssr, m_width, m_height, D3DFMT_A8R8G8B8);
	//	Copy partner of rt_scene (rt_scene -> generic_temp, r5_ssfx_copy_direct; the sunshaft and
	//	SSR scratch borrows go the other way): same format class or the vkCmdCopyImage declines.
	rt_ssfx_generic_temp.create("$user$generic_temp", m_width, m_height, fmt_hdr_f16);
	if (!rt_ssfx || !rt_ssfx_ssr || !rt_ssfx_generic_temp)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX SSR scratch unavailable, phase_ssfx_ssr will stay idle");
	//	R4's screen-space shadow targets, gated at create time on o.ssfx_sss as in R4 (see rt_ssfx_sss
	//	in r5_rendertarget.h).
	if (RImplementation.o.ssfx_sss)
	{
		rt_ssfx_sss.create(r2_RT_ssfx_sss, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_sss_ext.create(r2_RT_ssfx_sss_ext, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_sss_ext2.create(r2_RT_ssfx_sss_ext2, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_sss_tmp.create(r2_RT_ssfx_sss_tmp, m_width, m_height, D3DFMT_A8R8G8B8);
		if (!rt_ssfx_sss || !rt_ssfx_sss_ext || !rt_ssfx_sss_ext2 || !rt_ssfx_sss_tmp)
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX SSS scratch unavailable, phase_ssfx_sss will stay idle");
	}
	//	R4's water-SSR reflection save and wave height map, unconditional as in r4_rendertarget.cpp
	//	(see rt_ssfx_water in r5_rendertarget.h).
	rt_ssfx_water.create(r2_RT_ssfx_water, m_width, m_height, D3DFMT_A8R8G8B8);
	//	SSS24 water data module (rain ripples, two-pass waves), created before the waves target: when
	//	it owns $user$ssfx_water_waves (the SSS24 waves build shader is present) this class must not
	//	register its own 512x512 under the same name, or the resource manager hands the
	//	first-registered CRT to both. Without the build shader (SSS23) the module owns nothing and the
	//	single-pass path below applies.
	r5_ssfx_water_data_create(m_width, m_height);
	const bool waves_owned = r5_ssfx_water_waves_owned();
	if (!waves_owned)
		rt_ssfx_water_waves.create(r2_RT_ssfx_water_waves, 512, 512, D3DFMT_A8R8G8B8);
	if (!rt_ssfx_water || (!waves_owned && !rt_ssfx_water_waves))
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX water scratch unavailable, phase_ssfx_water_blur/waves will stay idle");
	if (RImplementation.o.ssfx_bloom)
	{
		rt_ssfx_bloom1.create(r2_RT_ssfx_bloom1, _max(m_width / 2, 1u), _max(m_height / 2, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_emissive.create(r2_RT_ssfx_bloom_emissive, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_bloom_lens.create(r2_RT_ssfx_bloom_lens, _max(m_width / 4, 1u), _max(m_height / 4, 1u), D3DFMT_A8R8G8B8);
		rt_ssfx_bloom_tmp2.create(r2_RT_ssfx_bloom_tmp2, _max(m_width / 2, 1u), _max(m_height / 2, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp4.create(r2_RT_ssfx_bloom_tmp4, _max(m_width / 4, 1u), _max(m_height / 4, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp8.create(r2_RT_ssfx_bloom_tmp8, _max(m_width / 8, 1u), _max(m_height / 8, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp16.create(r2_RT_ssfx_bloom_tmp16, _max(m_width / 16, 1u), _max(m_height / 16, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp32.create(r2_RT_ssfx_bloom_tmp32, _max(m_width / 32, 1u), _max(m_height / 32, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp64.create(r2_RT_ssfx_bloom_tmp64, _max(m_width / 64, 1u), _max(m_height / 64, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp32_2.create(r2_RT_ssfx_bloom_tmp32_2, _max(m_width / 32, 1u), _max(m_height / 32, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp16_2.create(r2_RT_ssfx_bloom_tmp16_2, _max(m_width / 16, 1u), _max(m_height / 16, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp8_2.create(r2_RT_ssfx_bloom_tmp8_2, _max(m_width / 8, 1u), _max(m_height / 8, 1u), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp4_2.create(r2_RT_ssfx_bloom_tmp4_2, _max(m_width / 4, 1u), _max(m_height / 4, 1u), D3DFMT_A16B16G16R16F);
		if (!rt_ssfx_bloom1 || !rt_ssfx_bloom_emissive || !rt_ssfx_bloom_lens || !rt_ssfx_bloom_tmp2 ||
		    !rt_ssfx_bloom_tmp4 || !rt_ssfx_bloom_tmp8 || !rt_ssfx_bloom_tmp16 || !rt_ssfx_bloom_tmp32 ||
		    !rt_ssfx_bloom_tmp64 || !rt_ssfx_bloom_tmp32_2 || !rt_ssfx_bloom_tmp16_2 || !rt_ssfx_bloom_tmp8_2 ||
		    !rt_ssfx_bloom_tmp4_2)
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX bloom set unavailable, phase_ssfx_bloom will stay idle");
	}
	//	R4's registry aliases/format, unconditional (see rt_ssfx_volumetric in r5_rendertarget.h). Size
	//	is m_width/m_height divided by o.volsize (the volumetric extent divisor: R4's -volumetric1/2/4
	//	switches, derived in r5_setup_shader_options), default 8.
	rt_ssfx_volumetric.create(r2_RT_ssfx_volumetric, _max(m_width / RImplementation.o.volsize, 1u),
	                          _max(m_height / RImplementation.o.volsize, 1u), D3DFMT_A16B16G16R16F);
	rt_ssfx_volumetric_tmp.create(r2_RT_ssfx_volumetric_tmp, _max(m_width / RImplementation.o.volsize, 1u),
	                              _max(m_height / RImplementation.o.volsize, 1u), D3DFMT_A16B16G16R16F);
	if (!rt_ssfx_volumetric || !rt_ssfx_volumetric_tmp)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX volumetric blur scratch unavailable, phase_ssfx_volumetric_blur will stay idle");

	//	R4's registry alias/size/format, unconditional like rt_ssfx_volumetric (see rt_ssfx_rain in
	//	r5_rendertarget.h).
	rt_ssfx_rain.create(r2_RT_ssfx_rain, _max(m_width / 8, 1u), _max(m_height / 8, 1u), D3DFMT_A8R8G8B8);
	if (!rt_ssfx_rain)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: SSFX rain refraction buffer unavailable, phase_ssfx_rain will stay idle");

	//	Rain patch scratch; dedicated, not rt_Accumulator (see rt_rain_patch in the header).
	rt_rain_patch.create("$user$rain_patch", m_width, m_height, D3DFMT_A16B16G16R16F);

	//	The bloom set, R4's shapes: rt_Generic_0/rt_Generic_1 full-screen
	//	A8R8G8B8 (r4_rendertarget.cpp) and the 256x256 chain pair
	//	(BLOOM_size_X/Y, r2_types.h). All four or none: the composite's MRT
	//	shape, the forward retarget and the final combine key on m_bloom_ok
	//	together, and a half-created set would leave an MRT frame nobody
	//	copies to the swapchain.
	rt_scene.create(r2_RT_generic0, m_width, m_height, fmt_hdr_f16);
	rt_bloom_src.create(r2_RT_generic1, m_width, m_height, fmt_hdr_f16);
	rt_bloom_1.create(r2_RT_bloom1, BLOOM_size_X, BLOOM_size_Y, D3DFMT_A8R8G8B8);
	rt_bloom_2.create(r2_RT_bloom2, BLOOM_size_X, BLOOM_size_Y, D3DFMT_A8R8G8B8);
	m_bloom_ok = r5_rt_has_image(rt_scene) && r5_rt_has_image(rt_bloom_src) && r5_rt_has_image(rt_bloom_1) &&
	             r5_rt_has_image(rt_bloom_2);
	if (!m_bloom_ok)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: bloom set unavailable, composite writes the swapchain directly");
	r5_create_upscale_targets(*this, m_out_width, m_out_height, fmt_hdr_f16, hdr10);
	//	Same size/format as rt_scene, since it is a same-resolution copy of it (see rt_prev_color in
	//	r5_rendertarget.h for why the source is rt_scene and not rt_Color). The registry name is R4's
	//	r2_RT_ssfx_taa_pv_frame ("$user$ssfx_taa_pv_frame", r2_types.h), so a corpus shader ported
	//	from R4 that samples "s_previous" resolves against this target (blender_smaa.cpp's
	//	s_previous_depth is a different target, r2_RT_ssfx_prevPos). R4 creates its twin only under
	//	o.ssfx_core, so the colour history exists only there; the matrices CaptureFrameHistory records
	//	do not depend on it. Created independently of m_bloom_ok: if rt_scene never comes to exist,
	//	CaptureFrameHistory refuses to blit (SceneComposited() gate), so the target is simply never
	//	written.
	if (RImplementation.o.ssfx_core)
		rt_prev_color.create(r2_RT_ssfx_taa_pv_frame, m_width, m_height, fmt_hdr_f16);
	if (RImplementation.o.ssfx_core && !rt_prev_color)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: $user$ssfx_taa_pv_frame unavailable, SSFX TAA history consumers will read stale/black previous-frame colour");

	//	Sun shafts: R4's pair, full resolution and A8R8G8B8 exactly as
	//	r4_rendertarget.cpp creates them. Their absence costs shafts alone.
	rt_sunshafts_0.create(r2_RT_sunshafts0, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_sunshafts_1.create(r2_RT_sunshafts1, m_width, m_height, D3DFMT_A8R8G8B8);
	m_sunshafts_ok = r5_rt_has_image(rt_scene) && r5_rt_has_image(rt_Position) && r5_rt_has_image(rt_sunshafts_0) &&
	                 r5_rt_has_image(rt_sunshafts_1);
	if (!m_sunshafts_ok)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: sunshafts pair unavailable, sun shafts disabled");

	//	SMAA: R4's two scratch targets plus the blend destination. Allocated
	//	here only when r2_smaa is already on; otherwise phase_smaa allocates
	//	them on the first frame it runs with r2_smaa on (smaa_targets_create),
	//	so a console toggle still works without a vid_restart while a session
	//	that never uses SMAA does not hold them. Once allocated they stay until
	//	the next Destroy.
	m_hdr_f16_fmt = fmt_hdr_f16;
	if (ps_smaa_quality)
		smaa_targets_create();

	//	The post-process hand-off buffer. Same shape as rt_scene, because it
	//	holds the same thing - the graded LDR frame - one pass later. Created
	//	unconditionally: which frames use it is an effector's decision, made
	//	per frame in pp_begin, and a target allocated on demand mid-frame is
	//	not something the VK layer supports. Its absence costs the actor
	//	post-process alone; combine_2 keeps the swapchain.
	rt_pp.create("$user$pp", m_out_width, m_out_height, fmt_hdr_f16);
	if (!rt_pp)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: post-process buffer unavailable, actor post-process disabled");
	//	HDR10 half-res bloom/flare pair and the scratch copy of rt_pp (r5_hdr10.h). After rt_pp,
	//	whose extent and format the scratch follows; only with o.dx11_hdr10, so the SDR path
	//	allocates nothing extra. Torn down in Destroy(): a vid_restart / resize / surface loss
	//	deletes the old CRenderTarget in CRender::reset_begin, then reset_end re-derives
	//	o.dx11_hdr10 and runs this Create() again, so the set follows the new decision.
	if (hdr10)
		r5_hdr10_create_targets(*this);
	if (!rt_LUM_8 || !rt_LUM_pool[0] || !rt_LUM_pool[1])
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: exposure metering unavailable, falling back to fixed middlegray");

	//	The 3D PDA screen capture. R4's shape exactly (r4_rendertarget.cpp):
	//	full-screen, LDR, and registered under r2_RT_ui so pda_overlay.s can
	//	resolve it by name. Created unconditionally, as R4 does - g_3d_pda is a
	//	runtime flag, not a vid_restart one.
	rt_ui_pda.create(r2_RT_ui, m_out_width, m_out_height, fmt_hdr_ui);
	if (!rt_ui_pda)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: $user$ui unavailable, the 3D PDA screen will read black");

	//	The blur octave chain and the pp-bloom source, R4's exact registry
	//	names and sizes. All eight or none: phase_pp_chain's blur/pp_bloom
	//	stages key m_ppchain_ok off every target below, the same all-or-nothing
	//	shape m_bloom_ok already uses for its own set.
	rt_blur_h_2.create(r2_RT_blur_h_2, _max(m_width / 2, 1u), _max(m_height / 2, 1u), D3DFMT_A8R8G8B8);
	rt_blur_2.create(r2_RT_blur_2, _max(m_width / 2, 1u), _max(m_height / 2, 1u), D3DFMT_A8R8G8B8);
	rt_blur_h_4.create(r2_RT_blur_h_4, _max(m_width / 4, 1u), _max(m_height / 4, 1u), D3DFMT_A8R8G8B8);
	rt_blur_4.create(r2_RT_blur_4, _max(m_width / 4, 1u), _max(m_height / 4, 1u), D3DFMT_A8R8G8B8);
	rt_blur_h_8.create(r2_RT_blur_h_8, _max(m_width / 8, 1u), _max(m_height / 8, 1u), D3DFMT_A8R8G8B8);
	rt_blur_8.create(r2_RT_blur_8, _max(m_width / 8, 1u), _max(m_height / 8, 1u), D3DFMT_A8R8G8B8);
	rt_pp_bloom.create(r2_RT_pp_bloom, m_width, m_height, D3DFMT_A8R8G8B8);
	//	rt_scene's format-matched ping-pong partner in phase_pp_chain: always rt_scene's format.
	rt_pp_scratch.create("$user$pp_chain", m_out_width, m_out_height, fmt_hdr_f16);
	m_ppchain_ok = r5_rt_has_image(rt_blur_h_2) && r5_rt_has_image(rt_blur_2) && r5_rt_has_image(rt_blur_h_4) &&
	               r5_rt_has_image(rt_blur_4) && r5_rt_has_image(rt_blur_h_8) && r5_rt_has_image(rt_blur_8) &&
	               r5_rt_has_image(rt_pp_bloom) && r5_rt_has_image(rt_pp_scratch);
	if (!m_ppchain_ok)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: blur/pp-bloom chain unavailable, blur-dependent postprocess disabled");

	//	Own latch, not folded into m_ppchain_ok: rt_dof serves DoF alone, and a DoF failure must cost
	//	DoF alone (same independent-degrade reasoning as the separate latches above).
	rt_dof.create(r2_RT_dof, m_out_width, m_out_height, fmt_hdr_f16);
	if (!rt_dof)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: $user$dof unavailable, depth of field disabled");

	//	Unconditional like rt_ui_pda: which frames use it is a gameplay decision (weapon zoom), not a
	//	vid_restart one. Primed at the first phase_frame_begin (see m_secondvp_primed).
	rt_secondVP.create(r2_RT_secondVP, m_width, m_height, fmt_hdr_ui);
	if (!rt_secondVP)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: $user$viewport2 unavailable, the scope lens will read black");

	//	The offscreen final-frame target (see rt_frame in r5_rendertarget.h). It MUST match the actual
	//	swapchain extent/format: a wrong-sized offscreen frame is a silently-scaled scope-camera
	//	capture, so this never falls back to m_width/m_height like the screen-sized G-buffer targets.
	//	Both Create() call sites (boot and vid_restart) run after swapchain setup, so a zero extent or
	//	undefined format here means CreateSwapchain itself failed; rt_frame stays VK_NULL_HANDLE (its
	//	member default and Destroy()'s reset) and presentation-suppressed frames are skipped rather
	//	than allocated at the wrong resolution.
	if (HWVK.swapchain_extent.width && HWVK.swapchain_extent.height &&
	    VK_FORMAT_UNDEFINED != HWVK.swapchain_format)
		rt_frame = RenderTargetsVK.Create("r5_frame_target", HWVK.swapchain_extent.width,
		                                  HWVK.swapchain_extent.height, HWVK.swapchain_format, FALSE, FALSE);
	if (VK_NULL_HANDLE == rt_frame)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: offscreen frame target unavailable, presentation-suppressed frames will be skipped rather than shown");

	//	Unconditional like rt_ui_pda/rt_secondVP: which frames use the menu compositor is a UI decision
	//	(menu up or not), not a vid_restart one. Own registry names, not r2_RT_generic0/1 or rt_Distort
	//	(see rt_menu_color in the header). No R4 analogue (R4 draws its menu straight onto the
	//	backbuffer). rt_menu_color holds the menu UI's HDR10_ToDisplay_UI output, so it takes the
	//	swapchain's own 10-bit format when HDR10 is on: 8-bit would band the PQ codes, and the degrade
	//	path blits it onto the swapchain.
	rt_menu_color.create("$user$menu_color", m_out_width, m_out_height, fmt_hdr_ui);
	rt_menu_mask.create("$user$menu_mask", m_out_width, m_out_height, D3DFMT_A8R8G8B8);
	if (!rt_menu_color || !rt_menu_mask)
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: menu compositor targets unavailable, PP UI falls back to the ungraded direct path");

	//	SSS24 / 3DSS modules. Each owns its targets and gates itself (ssfx_core plus its own
	//	shader files), so a stock install creates nothing here. After rt_scene so the scope
	//	module's scene copy takes its format. Nothing may be recorded here (outside
	//	BeginFrame); the targets are zero-filled by the prime hooks in phase_frame_begin.
	r5_ssfx_scope_create(m_out_width, m_out_height, post_scene() ? post_scene()->fmt : D3DFMT_A8R8G8B8);
	r5_ssfx_special_pos_create(m_width, m_height);
	r5_ssfx_terrain_create();
	//	The UI3D icon atlas (r4_atlas): off, nothing is created. Its targets are
	//	sampled by name by the UI, so a vid_restart rebuilds them here.
	r5_ui3d_atlas_create();

	if (!Valid())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK targets: G-buffer creation failed at %ux%u", m_width, m_height);
		return FALSE;
	}
	//	Upscaler fallback. The sizes were settled for the upscaler, so a frame without its targets has
	//	nowhere to go: the post chain needs the output-size image and the composite has to go through
	//	the bloom set to reach it. Refusing the mode makes the render size equal the output size, so
	//	everything built above is released and built again for the plain frame; the mode is off by
	//	then, which ends the recursion after one level. Destroy() only queues the images for release;
	//	they are freed before the second set is allocated, because the first set may be what left no
	//	room for the upscaler's targets. Both callers (CRender::create and CRender::reset_end) run with
	//	no frame open and no worker submitting, which the forced collect needs: it drains uploads and
	//	may wait for the device to go idle.
	if (r5_upscaler_active() &&
	    !(m_bloom_ok && r5_rt_has_image(rt_upscale_out) && r5_rt_has_image(rt_sceneAA) && r5_rt_has_image(rt_hud_zb)))
	{
		string512 reason;
		xr_sprintf(reason, sizeof(reason),
		    "the upscaler targets could not be created (render %ux%u, output %ux%u, bloom set %s, upscale %s, scene AA %s, hud depth %s)",
		    m_width, m_height, m_out_width, m_out_height, m_bloom_ok ? "ok" : "missing",
		    r5_rt_has_image(rt_upscale_out) ? "ok" : "missing", r5_rt_has_image(rt_sceneAA) ? "ok" : "missing",
		    r5_rt_has_image(rt_hud_zb) ? "ok" : "missing");
		r5_upscaler_refuse(reason);
		Destroy();
		RenderTargetsVK.CollectGarbage(TRUE);
		return Create();
	}
	//	Shader-read barriers default to the fragment stage; these targets are also read by a vertex
	//	shader or a compute kernel, so the stage mask names that consumer too. Registered once here,
	//	after the last possible rebuild of the set (the upscaler refusal above recurses and registers
	//	in its own pass).
	{
		const auto add_stage = [](const ref_rt& rt, VkPipelineStageFlags2 stage, bool depth = false)
		{
			if (!rt)
				return;
			const VkImageView view = depth ? (VkImageView)rt->pZRT : (VkImageView)rt->pRT;
			if (view)
				RenderTargetsVK.AddReadStages(view, stage);
		};
		//	sky2.vs and combine_1.vs fetch the adapted exposure in the vertex stage.
		add_stage(rt_LUM_pool[0], VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT);
		add_stage(rt_LUM_pool[1], VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT);
		//	The upscaler adapters (FSR, Streamline) take colour, depth and motion as compute inputs and read
		//	their output target back in compute.
		add_stage(rt_scene, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
		add_stage(rt_MotionVectors, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
		add_stage(rt_upscale_out, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
		add_stage(rt_Depth, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, true);
		//	The HDAO kernel (ssao_hdao.cs) samples the position buffer and writes the AO target.
		if (m_ssao_ultra)
		{
			add_stage(rt_ssao, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
			add_stage(rt_Position, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
		}
	}
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK targets: G-buffer %ux%u", m_width, m_height);
	return TRUE;
}

//	Takes the once-per-frame depth snapshot the type-2 scope-lens shaders sample, so they read a
//	static reference while the live base depth keeps changing. It runs between the scene draws (the
//	dynamic and particle G-buffer passes, then the details) and the HUD block. A layout transition
//	is illegal inside an open vkCmdBeginRendering scope, so this closes the scope, takes both
//	copies in one RenderTargetsVK.SnapshotGbuffer batch (the sources stay in their attachment
//	layouts, so the reopen does no layout bounce), then reopens the identical G-buffer attachment
//	set with LOAD (not CLEAR) so the HUD draws that follow see the untouched G-buffer.
//
//	It also takes the pre-HUD Position snapshot R4 makes in r4_R_render.cpp
//	(CopyResource(rt_Accumulator <- rt_Position) before the HUD draw), the "no HUD" depth that
//	$user$ssfx_pos_special packs (r5_ssfx_special_pos.h). Both snapshots share the one scope break.
//	rt_Accumulator is only scratch here: phase_accumulate clears it again once per frame before any
//	lighting writes it.
//
//	do_depth: the 3DSS depth snapshot (scope_3D_fake_enabled at the call site). The Position
//	snapshot runs when the special-position module owns a target; the return value is TRUE only
//	when the colour copy was recorded (a declined copy leaves last frame's lighting in
//	rt_Accumulator, so the special-position draw must not run on that frame).
BOOL CRenderTarget::gbuffer_prehud_snapshot(BOOL do_depth)
{
	if (!Valid() || !rt_Depth)
		return FALSE;
	if (!FrameLoopVK.m_frame_valid)
		return FALSE;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return FALSE;

	VkImage src_img = VK_NULL_HANDLE;
	VkImage dst_img = VK_NULL_HANDLE;
	if (do_depth && rt_tempzb)
	{
		src_img = RenderTargetsVK.ImageOf((VkImageView)rt_Depth->pZRT);
		dst_img = RenderTargetsVK.ImageOf((VkImageView)rt_tempzb->pZRT);
	}
	do_depth = VK_NULL_HANDLE != src_img && VK_NULL_HANDLE != dst_img;
	const BOOL do_pos = r5_ssfx_special_pos_active() && rt_Position && rt_Accumulator &&
	    rt_Position->pRT && rt_Accumulator->pRT;
	if (!do_depth && !do_pos)
		return FALSE;

	//	The scope close is legal mid-G-buffer (the reopen below LOADs). SnapshotGbuffer declines a
	//	pair it cannot copy (samples, format or extent mismatch) with nothing recorded; a declined
	//	position pair makes the caller skip the special-position draw, so say so once.
	RenderScopeVK.End(cmd);

	BOOL pos_copied = FALSE;
	RenderTargetsVK.SnapshotGbuffer(cmd, do_pos ? (VkImageView)rt_Position->pRT : VK_NULL_HANDLE,
	                                do_pos ? (VkImageView)rt_Accumulator->pRT : VK_NULL_HANDLE,
	                                do_depth ? (VkImageView)rt_Depth->pZRT : VK_NULL_HANDLE,
	                                do_depth ? (VkImageView)rt_tempzb->pZRT : VK_NULL_HANDLE, &pos_copied);
	static bool s_pos_copy_declined_logged = false;
	if (do_pos && !pos_copied && !s_pos_copy_declined_logged)
	{
		s_pos_copy_declined_logged = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx pos_special: Position->Accumulator pre-HUD copy declined, special-position draw skipped");
	}

	//	Reopen the same G-buffer set phase_scene_begin established, with LOAD rather than CLEAR, so the
	//	content this closed scope held (this frame's Position/Color/Heat/MotionVectors/Depth so far)
	//	survives into the HUD draws that follow. invalidate_RT() is load-bearing: the raw
	//	RenderScopeVK.End(cmd) above bypassed RCache, so the staged pRT/pZB bindings are unchanged by
	//	the set_RT/set_ZB calls below and ApplyRTandZB()'s m_bChangedRTorZB early-out would make
	//	set_RT_apply() a no-op: no scope reopens, and every later G-buffer draw (the HUD weapon, first
	//	in line) is skipped as draws_no_scope (gun models vanish with r__3Dfakescope enabled). Arming
	//	the dirty flag forces ApplyRTandZB through to VK_RenderScope::Set, whose same-set no-op
	//	requires m_open (Set() in vkRenderTarget.cpp); the scope is closed, so it performs the real
	//	reopen with LOAD. Same cache-bust idea as set_RT_present's drop-bindings-first
	//	(vkR_Backend_Runtime.h).
	RCache.invalidate_RT();
	RCache.set_RT(rt_Position->pRT, 0);
	RCache.set_RT(rt_Color->pRT, 1);
	RCache.set_RT(rt_Heat->pRT, 2);
	RCache.set_RT(rt_MotionVectors->pRT, 3);
	RCache.set_ZB(rt_Depth->pZRT);
	RCache.set_RT_apply();
	return pos_copied;
}


void CRenderTarget::Destroy()
{
	m_emissive_bloom_dirty = TRUE;
	m_distort_dirty = TRUE;
	m_water_ssr_dirty = TRUE;
	m_vol_blur_dirty = TRUE;
	m_vol_sun_written_this_frame = FALSE;
	//	First: the hdr10 shaders hold their targets' textures by name, and the scratch copy of
	//	rt_pp must go before rt_pp itself. A no-op when HDR10 never created anything.
	r5_hdr10_destroy_targets(*this);
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		rt_smap[c].destroy();
	rt_smap_minmax.destroy();
	rt_rain_smap.destroy();
	rt_spot_smap.destroy();
	for (u32 f = 0; f < 6; ++f)
	{
		rt_point_smap[f].destroy();
		for (u32 b = 0; b < 4; ++b)
			rt_point_smap_bucket[f][b].destroy();
	}
	rt_ssfx_bloom1.destroy();
	rt_ssfx_bloom_emissive.destroy();
	rt_ssfx_bloom_lens.destroy();
	rt_ssfx_bloom_tmp2.destroy();
	rt_ssfx_bloom_tmp4.destroy();
	rt_ssfx_bloom_tmp8.destroy();
	rt_ssfx_bloom_tmp16.destroy();
	rt_ssfx_bloom_tmp32.destroy();
	rt_ssfx_bloom_tmp64.destroy();
	rt_ssfx_bloom_tmp32_2.destroy();
	rt_ssfx_bloom_tmp16_2.destroy();
	rt_ssfx_bloom_tmp8_2.destroy();
	rt_ssfx_bloom_tmp4_2.destroy();
	rt_ssfx_volumetric.destroy();
	rt_ssfx_volumetric_tmp.destroy();
	rt_ssfx_rain.destroy();
	//	rt_Accumulator/rt_vol_spot are name-keyed resource-manager entries created in Create(); they
	//	are torn down here too, or a Create() after vid_restart / a resolution change would resolve the
	//	stale-extent target by name.
	rt_Accumulator.destroy();
	rt_vol_spot.destroy();
	rt_ui_pda.destroy();
	rt_menu_mask.destroy();
	rt_menu_color.destroy();
	//	Retired through the registry, not ref_rt::destroy() (see rt_frame in r5_rendertarget.h). This
	//	runs inside ~CRenderTarget()/Destroy(), which CRenderDeviceRenderR5::RecreateSwapchainBracket
	//	reaches through reset_begin() (xr_delete(Target)) BEFORE its forced
	//	RenderTargetsVK.CollectGarbage(TRUE): the ordering this target's lifecycle depends on.
	//	VK_FrameLoop teardown never touches this view; it owns only command/sync objects.
	RenderTargetsVK.Destroy(rt_frame);
	rt_frame = VK_NULL_HANDLE;
	rt_secondVP.destroy();
	rt_pp_scratch.destroy();
	rt_dof.destroy();
	rt_pp_bloom.destroy();
	rt_blur_8.destroy();
	rt_blur_h_8.destroy();
	rt_blur_4.destroy();
	rt_blur_h_4.destroy();
	rt_blur_2.destroy();
	rt_blur_h_2.destroy();
	rt_ssao.destroy();
	rt_half_depth.destroy();
	rt_ssfx_temp.destroy();
	rt_ssfx_temp3.destroy();
	rt_ssfx_ao.destroy();
	rt_ssfx_prevPos.destroy();
	rt_ssfx_temp2.destroy();
	rt_ssfx_il.destroy();
	rt_ssfx.destroy();
	rt_ssfx_ssr.destroy();
	rt_ssfx_generic_temp.destroy();
	rt_ssfx_sss.destroy();
	rt_ssfx_sss_ext.destroy();
	rt_ssfx_sss_ext2.destroy();
	rt_ssfx_sss_tmp.destroy();
	rt_ssfx_water.destroy();
	rt_ssfx_water_waves.destroy();
	rt_rain_patch.destroy();
	rt_pp.destroy();
	rt_smaa_out.destroy();
	rt_smaa_blend.destroy();
	rt_smaa_edge.destroy();
	m_smaa_targets_made = FALSE;
	rt_sunshafts_1.destroy();
	rt_sunshafts_0.destroy();
	rt_bloom_2.destroy();
	rt_bloom_1.destroy();
	rt_bloom_src.destroy();
	rt_scene.destroy();
	rt_sceneAA.destroy();
	rt_upscale_out.destroy();
	rt_prev_color.destroy();
	//	Drop the borrowed surface before the pool goes away, or it is released
	//	twice. R4 does the same at teardown (r4_rendertarget.cpp).
	if (t_LUM_dest)
		t_LUM_dest->surface_set(nullptr);
	t_LUM_dest = 0;
	rt_LUM_pool[1].destroy();
	rt_LUM_pool[0].destroy();
	rt_LUM_8.destroy();
	rt_LUM_64.destroy();
	rt_ScopeRT.destroy();
	rt_Distort.destroy();
	rt_Depth.destroy();
	//	The fix shaders bind the mask target by name: they go first.
	s_ssfx_3dss_mask.destroy();
	s_ssfx_3dss_edge.destroy();
	m_ssfx_3dss_fix_tried = FALSE;
	m_ssfx_3dss_fix_ready = FALSE;
	rt_ssfx_3dssmask.destroy();
	//	An alias of rt_tempzb when no upscaler is active, so it goes first and the last reference frees the image.
	rt_hud_zb.destroy();
	rt_tempzb.destroy();
	rt_MotionVectors.destroy();
	rt_ssfx_taa.destroy();
	rt_ssfx_accum.destroy();
	rt_Heat.destroy();
	rt_Color.destroy();
	rt_Position.destroy();

	//	The composite's shader modules are process-lifetime on the CPU side, but a surviving
	//	VkShaderModule is a validation error at vkDestroyDevice, so they retire here.
	r5_composite_shutdown();
	//	Same reason, same device-target lifecycle: the fluid sim's 12 kernel modules.
	r5_fluid_sim_shutdown();

	//	Release the docked constant names here, while the string container is
	//	still alive (Destroy() runs from ~CRenderTarget() via xr_delete(Target),
	//	long before Core._destroy() -> Memory._destroy()).
	m_const_names.clear();

	m_composite_ready = FALSE;
	m_composite_failed = FALSE;
	//	The diagnostic pass retires with it: its module and lists are freed by
	//	the same shutdown, so a surviving latch would draw with a null module.
	m_scene_debug_ready = FALSE;
	m_scene_debug_failed = FALSE;
	//	Metering has to retire with the targets its texture lists name, or the
	//	next Create leaves them pointing at freed images.
	m_lum_ready = FALSE;
	m_lum_failed = FALSE;
	m_lum_cur = 0;
	m_lum_adapt = 0.5f;
	//	AO retires the same way: r5_composite_shutdown freed the shader, state
	//	and texture list, so the flags must not survive into the next Create or
	//	phase_ssao would draw with a null module.
	m_ssao_ready = FALSE;
	m_ssao_failed = FALSE;
	m_halfdepth_ready = FALSE;
	m_halfdepth_failed = FALSE;
	m_minmax_ready = FALSE;
	m_minmax_failed = FALSE;
	m_smap_minmax_generated = FALSE;
	m_rain_ready = FALSE;
	m_rain_failed = FALSE;
	//	Accumulation retires the same way; without this reset the flags
	//	survive into the next Create and phase_accumulate draws stale.
	m_accum_ready = FALSE;
	m_accum_failed = FALSE;
	m_spot_smap_ok = FALSE;
	m_point_smap_ok = FALSE;
	//	The sun producer retires with the accumulation it writes into.
	r5_sun_accum_shutdown();
	m_sun_accum_ready = FALSE;
	m_sun_accum_failed = FALSE;
	//	Volumetric spot retires like accum above; see r5_vol_spot_shutdown for the shader modules it
	//	frees.
	r5_vol_spot_shutdown();
	m_vol_spot_ready = FALSE;
	m_vol_spot_failed = FALSE;
	r5_vol_lv_shutdown();
	m_vol_lv_ready = FALSE;
	m_vol_lv_failed = FALSE;
	//	The bloom chain and the final combine retire like the rest;
	//	m_bloom_ok is recomputed by the next Create from its targets.
	m_bloom_ok = FALSE;
	m_bloomchain_ready = FALSE;
	m_bloomchain_failed = FALSE;
	m_final_ready = FALSE;
	m_final_failed = FALSE;
	m_final_aa_ready = FALSE;
	m_final_aa_failed = FALSE;
	//	SMAA the same way; m_smaa_ok is recomputed whenever the next Create or
	//	phase_smaa allocates its targets, and m_smaa_drew must not survive into
	//	a frame that has not run phase_smaa or combine_final would sample a
	//	freed rt_smaa_out.
	m_smaa_ok = FALSE;
	m_smaa_ready = FALSE;
	m_smaa_failed = FALSE;
	m_smaa_quality = 0;
	m_smaa_drew = FALSE;
	//	The volumetric shaft pass retires like the rest: its texture lists name
	//	rt_Position, rt_smap[2] and the exposure pool, all three of which the
	//	next Create replaces. Without this the lists survive pointing at freed
	//	images and volumetric_sun_init never re-runs to rebuild them.
	r5_volsun_shutdown();
	m_volsun_ready = FALSE;
	m_volsun_failed = FALSE;
	//	The screen-space sunshafts set, same contract: see r5_sunshafts_shutdown for the modules and
	//	appended lists it frees.
	r5_sunshafts_shutdown();
	m_sunshafts_ok = FALSE;
	m_sunshafts_ready = FALSE;
	m_sunshafts_failed = FALSE;
	f_bloom_factor = 0.5f;
	//	SSFX bloom's corpus stage: own targets/latches, retired like every independent stage above.
	r5_ssfxbloom_shutdown();
	m_ssfxbloom_ready = FALSE;
	m_ssfxbloom_failed = FALSE;
	r5_ssfxvolblur_shutdown();
	m_ssfxvolblur_ready = FALSE;
	m_ssfxvolblur_failed = FALSE;
	m_ssfxvolcombine_ready = FALSE;
	m_ssfxvolcombine_failed = FALSE;
	m_ssfxvol_active_frame = u32(-1);
	r5_ssfxssr_shutdown();
	m_ssfxssr_ready = FALSE;
	m_ssfxssr_failed = FALSE;
	r5_ssfxsss_shutdown();
	m_ssfxsss_ready = FALSE;
	m_ssfxsss_failed = FALSE;
	r5_ssfxsssext_shutdown();
	m_ssfxsssext_ready = FALSE;
	m_ssfxsssext_failed = FALSE;
	r5_ssfxwater_shutdown();
	m_ssfxwater_ready = FALSE;
	m_ssfxwater_failed = FALSE;
	s_ssfx_water_ssr.destroy();
	m_ssfxwaterssr_ready = FALSE;
	m_ssfxwaterssr_failed = FALSE;
	//	Both water overrides retire with their latches. Destroy() runs from
	//	~CRenderTarget and from Create() when it rebuilds the targets for the
	//	plain frame after the upscaler was refused, so a latch cleared without
	//	its reference, or the reverse, would re-arm the resolve against
	//	destroyed targets. Null is the state the drains read as "keep each
	//	visual's own element".
	s_ssfx_water.destroy();
	m_ssfxwater_final_tried = FALSE;
	s_ssfx_ice.destroy();
	m_ssfx_ice_tried = FALSE;
	for (ref_shader& variant : s_ui_icons)
		variant.destroy();
	m_ui_icons_tried = FALSE;
	m_ui_icons_ready = FALSE;
	r5_ssfxfog_shutdown();
	m_ssfxfog_ready = FALSE;
	m_ssfxfog_failed = FALSE;
	r5_ssfxmblur_shutdown();
	m_ssfxmblur_ready = FALSE;
	m_ssfxmblur_failed = FALSE;
	r5_ssfxrain_shutdown();
	m_ssfxrain_ready = FALSE;
	m_ssfxrain_failed = FALSE;
	r5_ssfxtaa_shutdown();
	m_ssfxtaa_ready = FALSE;
	m_ssfxtaa_failed = FALSE;
	//	The chain retires like accum/bloom/SMAA above: its texture lists name
	//	rt_scene/rt_blur_*/rt_pp_bloom, which the next Create replaces, and m_pp_chain must not survive
	//	into a frame that has not run phase_pp_chain, or phase_smaa/combine_final would pick a freed
	//	rt_pp_scratch. The independent blur/bloom latches (see ppblur_init) retire here too: a failure
	//	earlier in the session must not survive a target rebuild that might fix it.
	r5_ppchain_shutdown();
	m_ppchain_ok = FALSE;
	m_ppblur_ready = FALSE;
	m_ppblur_failed = FALSE;
	m_ppbloom_ready = FALSE;
	m_ppbloom_failed = FALSE;
	m_ppdof_ready = FALSE;
	m_ppdof_failed = FALSE;
	r5_ssfxao_shutdown();
	m_ssfxao_ready = FALSE;
	m_ssfxao_failed = FALSE;
	m_ssfx_copy_ready = FALSE;
	m_ssfx_copy_failed = FALSE;
	r5_ssfxil_shutdown();
	m_ssfxil_ready = FALSE;
	m_ssfxil_failed = FALSE;
	m_ppgasmask_dudv_ready = FALSE;
	m_ppgasmask_dudv_failed = FALSE;
	m_ppgasmask_drops_ready = FALSE;
	m_ppgasmask_drops_failed = FALSE;
	//	Compositor retires the same way: its texture list names
	//	rt_menu_color/rt_menu_mask, which the next Create replaces.
	r5_menu_distort_shutdown();
	m_menu_distort_ready = FALSE;
	m_menu_distort_failed = FALSE;
	m_pp_chain = 0;
	//	SSS24 module targets go last: the texture lists above (ssfxsss/ssfxao/... build
	//	lists, the pp lists) bind them and are freed by the shutdowns, so no list outlives
	//	a target. Device reset reaches here through Target destroy/create, so no
	//	separate release hook exists.
	r5_ssfx_water_data_destroy();
	r5_ssfx_terrain_destroy();
	r5_ssfx_special_pos_destroy();
	r5_ssfx_scope_destroy();
	r5_ui3d_atlas_destroy();
	//	Prime latch, same reset reason as m_lum_primed above: vid_restart
	//	deletes and re-Creates the object, so the next phase_frame_begin must
	//	re-arm the clear against the fresh target.
	m_secondvp_primed = FALSE;
}


//////////////////////////////////////////////////////////////////////////
//	The engine diagnostic pass. It owns the buffer visualiser modes and nothing else: no normal
//	frame reaches it, and the mounted scene combine below neither shares its table nor carries a
//	debug branch. Compiled lazily on the first frame a visualiser mode is selected. It decodes the
//	G-buffer through the MOUNTED include closure, so the packing authority stays with whatever
//	provider the VFS resolved; modes that would need a lighting, fog, shadow or material response
//	report unavailable instead.
BOOL CRenderTarget::scene_debug_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	VK_StageReflection ps_stage;
	if (!r5_fullscreen_vs())
		return FALSE;
	//	One source, two shapes: the MRT output pairs with the offscreen
	//	scene-plus-high scope, the single-target shape with the direct-swapchain
	//	fallback. A pipeline whose attachment count disagrees with its scope is
	//	a device-lost validation error, not a degraded frame, so the choice is
	//	made here, from the same latch the scope binds by.
	xr_string src;
	if (!m_bloom_ok)
		src = "#define R5_NO_BLOOM\n";
	src += g_SceneDebugPS;
	//	With the engine define set, not bare: this body reaches the mounted
	//	include closure, and a closure compiled under a different configuration
	//	is a different closure.
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);
	g_scene_debug_ps = r5_comp_compile(src.c_str(), "ps_5_0", RC_dest_pixel, ps_stage,
	                                   g_comp_table, "r5_scene_debug", &defines);
	if (VK_NULL_HANDLE == g_scene_debug_ps)
		return FALSE;

	//	No depth attachment in this pass's scope (phase_composite detaches it for
	//	the visualiser, which samples rt_Depth), so depth test and write both
	//	have to be off. Culling off: a vertex-id triangle has no winding worth
	//	reasoning about.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	Every read is a 1 texel fetch of a value being reported verbatim.
	//	Filtering any of them would report a number no texel holds, and the
	//	position target's w is a bit-packed word that must not be interpolated
	//	at all. One sampler, resolved by its reflected index because the draw
	//	path binds samplers by sampler constant.
	const R_constant* point_smp = g_comp_table.get("smp_nofilter");
	if (!point_smp)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK scene debug: 'smp_nofilter' missing from reflection");
		return FALSE;
	}
	r5_set_sampler(code, u32(point_smp->samp.index), D3DTEXF_POINT);
	g_scene_debug_state = vkState::Create(code);
	if (!g_scene_debug_state)
		return FALSE;

	//	By reflected index, never a guessed slot: the compiler assigns registers
	//	in its own order.
	xr_delete(g_scene_debug_tex);
	g_scene_debug_tex = xr_new<STextureList>();
	auto bind_if = [&](LPCSTR name, ref_rt& rt)
	{
		R_constant* C = g_comp_table.get(name);
		if (!C || !rt)
			return;
		g_scene_debug_tex->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
	};
	//	The two hard requirements: every decoded mode reads the G-buffer pair
	//	through the mounted closure, and a visualiser that cannot see them has
	//	nothing to report.
	if (!rt_Position || !rt_Color ||
	    !g_comp_table.get("s_position") || !g_comp_table.get("s_diffuse"))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK scene debug: G-buffer inputs unavailable");
		return FALSE;
	}
	bind_if("s_position", rt_Position);
	bind_if("s_diffuse", rt_Color);
	//	Everything below is per-mode. An absent target leaves the slot on the
	//	descriptor stand-in, which its mode reports as the empty buffer it is.
	bind_if("s_accumulator", rt_Accumulator);
	bind_if("dbg_distort", rt_Distort);
	bind_if("dbg_scene_depth", rt_Depth);
	bind_if("dbg_smap_spot", rt_spot_smap);
	bind_if("dbg_vol_spot", rt_vol_spot);
	bind_if("dbg_occ", rt_ssao);
	bind_if("dbg_ssfx_ao", rt_ssfx_temp);

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK scene debug: ready");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	The mounted scene combine: R4's element 0, the pass that turns the G-buffer plus the
//	accumulated light into the LDR frame and the bloom source. Mounted vertex and pixel bodies over
//	R4's own dynamic quad; every formula belongs to the resolved closure. Its destination pair is
//	cleared and its sky drawn by the staging phase, and the scene depth-stencil is attached so the
//	stencil test keeps the sky pixels the geometry mask never marked. The accumulated sun must
//	already be in the accumulator when this draws.
struct R5SceneCombinePass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	//	One list per exposure-pool parity: only the tonemap entry differs.
	STextureList* tex[2] = {};
	ref_geom geom;
};
static R5SceneCombinePass g_scene_combine;
//	The environment cubes under this pass's own aliases, repointed per frame
//	from the weather mixer. Pass-local so no other consumer's binding moves
//	when this one is repointed.
static ref_texture g_scene_env0;
static ref_texture g_scene_env1;
//	combine_1's sky cube pair (R4 blender_combine registers sky_s0/sky_s1 beside
//	env_s0/env_s1). Same registry names the ssfx_ssr gloss/build binders use.
static ref_texture g_scene_sky0;
static ref_texture g_scene_sky1;

BOOL CRenderTarget::composite_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!rt_scene || !rt_Position || !rt_Color || !rt_Depth)
		return FALSE;

	//	Both stages share ONE table: the vertex body reads the exposure texture
	//	and the screen size the pixel body also reads, and a merged table is
	//	what lets a single texture list carry both stages' bindings.
	g_scene_combine.vs = r5_corpus_vs("combine_1", "r5_scene_combine_vs",
	                                  g_scene_combine.table, g_scene_combine.vs);
	if (!g_scene_combine.vs)
		return FALSE;
	g_scene_combine.ps = r5_pp_corpus_compile("combine_1_nomsaa", g_scene_combine.table,
	                                          "r5_scene_combine");
	if (VK_NULL_HANDLE == g_scene_combine.ps)
		return FALSE;
	//	Both stages have merged, so this is the table the pass publishes. One
	//	check here, not one per stage: the mounted scene combine is the pass the
	//	standard binders matter most to - m_inv_V, screen_res, the fog and eye
	//	set - and an unbound name in it is invisible except as a wrong frame.
	r5_verify_standard_binders(g_scene_combine.table, "combine_1 scene combine");
	g_scene_combine.geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_scene_combine.geom)
		return FALSE;

	//	R4's element-0 state. No depth test or write; the stencil test admits
	//	only pixels the geometry mask marked, which is what leaves the sky the
	//	staging phase drew untouched. The blend converges a fully fogged pixel
	//	onto that sky by the body's own output alpha.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, TRUE);
	code.set_RS(D3DRS_STENCILFUNC, D3DCMP_LESSEQUAL);
	code.set_RS(D3DRS_STENCILREF, 0x01);
	code.set_RS(D3DRS_STENCILMASK, 0xff);
	code.set_RS(D3DRS_STENCILWRITEMASK, 0x00);
	code.set_RS(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
	code.set_RS(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
	code.set_RS(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_INVSRCALPHA);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
	//	D3D9's D3DRS_SEPARATEALPHABLENDENABLE defaults FALSE: the driver blends the ALPHA channel with
	//	the same SRCBLEND/DESTBLEND factors as RGB, and this pass never toggles the flag, so R4 blends
	//	alpha like RGB. Vulkan has no such implicit fallback (see r5_blend_factor_alpha, vkPipeline.h):
	//	srcAlphaBlendFactor/dstAlphaBlendFactor default to vkState's ONE/ZERO (vkState.cpp ctor) unless
	//	a SRCBLENDALPHA/DESTBLENDALPHA token is recorded, so they are mirrored explicitly. The alpha is
	//	not inert: the mounted combine_2_naa/combine_2_NAA.ps reads rt_bloom_src's alpha as `bloom.w`
	//	and multiplies it into the bloom contribution (`blend_soft(img, bloom.xyz*bloom.w)`), so a
	//	wrong alpha blend changes how strongly fog-blended geometry blooms.
	code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_INVSRCALPHA);
	code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_SRCALPHA);

	//	The corpus sampler semantics for the names R4's element registers, set
	//	directly rather than through the point/no-mip helper, because one of
	//	them wants a mip filter the helper always clears.
	struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
	static const SampSpec scene_samplers[] = {
		{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
	};
	for (const SampSpec& s : scene_samplers)
	{
		const R_constant* c = g_scene_combine.table.get(s.name);
		if (!c)
			continue;
		const u32 slot = u32(c->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
	}
	r5_prog_smp_material(g_scene_combine.table, code);
	if (const R_constant* c = g_scene_combine.table.get("smp_jitter"))
		r5_set_sampler(code, u32(c->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	smp_base is deliberately NOT programmed. R4's element registers no such sampler, so a closure
	//	that samples through it runs on the state block's default; forcing the point/clamp recipe would
	//	point-filter environment-cube fetches along a per-pixel normal and band the ambient.
	g_scene_combine.state = vkState::Create(code);
	if (!g_scene_combine.state)
		return FALSE;

	//	The material table only when this closure declares it - and if it does
	//	declare it, the image is required. A pass that samples the table and
	//	gets the black stand-in instead reads (diffuse 0, specular 0) for the
	//	whole material term with nothing in the log tying the result to the
	//	cause, so the demand fails the pass rather than degrading it silently.
	if (g_scene_combine.table.get("s_material") && !r5_material_lut_ensure())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK scene combine: material LUT unavailable");
		return FALSE;
	}
	if (!g_scene_env0)
		g_scene_env0.create(r2_T_envs0);
	if (!g_scene_env1)
		g_scene_env1.create(r2_T_envs1);
	if (!g_scene_sky0)
		g_scene_sky0.create(r2_T_sky0);
	if (!g_scene_sky1)
		g_scene_sky1.create(r2_T_sky1);
	r5_sun_jitter_ensure();
	r5_ssao_jitter_ensure();

	//	R4's element-0 registration list, bound BY REFLECTION. A name this
	//	closure does not declare is a VFS variant that does not consume that
	//	resource, never an error; a declared name whose engine source is
	//	missing is a real failure, except where R4 itself has no producer.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		xr_delete(g_scene_combine.tex[parity]);
		g_scene_combine.tex[parity] = xr_new<STextureList>();
		STextureList* list = g_scene_combine.tex[parity];
		auto bind_req = [&](LPCSTR name, const ref_texture& tex) -> BOOL
		{
			R_constant* C = g_scene_combine.table.get(name);
			if (!C)
				return TRUE;
			if (!tex)
			{
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK scene combine: '%s' declared but its source is unavailable", name);
				return FALSE;
			}
			list->push_back(std::make_pair(u32(C->samp.index), tex));
			return TRUE;
		};
		auto bind_opt = [&](LPCSTR name, const ref_texture& tex)
		{
			R_constant* C = g_scene_combine.table.get(name);
			if (!C || !tex)
				return;
			list->push_back(std::make_pair(u32(C->samp.index), tex));
		};
		if (!bind_req("s_position", rt_Position->pTexture) ||
		    !bind_req("s_diffuse", rt_Color->pTexture))
			return FALSE;
		bind_opt("s_accumulator", rt_Accumulator ? rt_Accumulator->pTexture : ref_texture());
		bind_opt("s_depth", rt_Depth->pTexture);
		//	The FINISHED exposure entry, which is the same one the mounted
		//	vertex body reads - it routes to the vertex stage through its own
		//	reflected index inside this one list.
		bind_opt("s_tonemap", rt_LUM_pool[parity] ? rt_LUM_pool[parity]->pTexture : ref_texture());
		//	Occlusion is optional in both directions: below the ultra arm R4
		//	computes it inside this body and creates no target at all, so an
		//	absent target must leave the input unbound and the closure on its
		//	own no-occlusion identity.
		bind_opt("s_occ", rt_ssao ? rt_ssao->pTexture : ref_texture());
		bind_opt("s_half_depth", rt_half_depth ? rt_half_depth->pTexture : ref_texture());
		bind_opt("ssfx_ao", rt_ssfx_temp ? rt_ssfx_temp->pTexture : ref_texture());
		bind_opt("ssfx_il", rt_ssfx_temp2 ? rt_ssfx_temp2->pTexture : ref_texture());
		bind_opt("s_motion_vectors", rt_MotionVectors ? rt_MotionVectors->pTexture : ref_texture());
		bind_opt("s_ssfx_sss", rt_ssfx_sss ? rt_ssfx_sss->pTexture : ref_texture());
		bind_opt("env_s0", g_scene_env0);
		bind_opt("env_s1", g_scene_env1);
		bind_opt("sky_s0", g_scene_sky0);
		bind_opt("sky_s1", g_scene_sky1);
		bind_opt("s_lmap", r5_shared_sunmask());
		//	Declared means required, the same rule the rain family's own alias
		//	loop applies: the demand above already created the table for this
		//	closure, so an image missing HERE is a real failure and never a
		//	slot to leave resolving to the black stand-in.
		if (!bind_req("s_material", r5_shared_material_lut()))
			return FALSE;
		bind_opt("jitter0", r5_shared_sun_jitter());
		for (u32 j = 1; j < TEX_jitter_count; ++j)
		{
			string32 nm;
			xr_sprintf(nm, sizeof(nm), "jitter%u", j);
			bind_opt(nm, r5_shared_ssao_jitter(j));
		}
		bind_opt("jitterMipped", r5_shared_ssao_jitter_mipped());
	}

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK scene combine: ready (mounted combine_1 pair)");
	return TRUE;
}

//	Retires the mounted combine. The vertex handle is borrowed from the pool
//	its own shutdown drains first, so only the pointer is cleared here.
static void r5_scene_combine_shutdown()
{
	r5_destroy_module(g_scene_combine.ps);
	g_scene_combine.table.clear();
	for (STextureList*& list : g_scene_combine.tex)
		xr_delete(list);
	r5_release_state(g_scene_combine.state);
	g_scene_combine.vs = nullptr;
	g_scene_combine.geom.destroy();
	g_scene_env0 = 0;
	g_scene_env1 = 0;
	g_scene_sky0 = 0;
	g_scene_sky1 = 0;
}

//	SVS storage pool for every MOUNTED vertex module this file compiles. An SVS is normally owned
//	by CResourceManager and ~SVS routes through DEV to _DeleteVS, which has no registry entry for
//	these, so they are placement-new'd into static storage with SVS::unmanaged set and retired by
//	an explicit destructor call. One slot per consumer, and every consumer is a pass rather than a
//	shader: r5_corpus_shader_load reflects as it compiles and the vertex reflection has to land in
//	THAT pass's constant table, because R_constants::set dispatches on RC_dest_vertex
//	(vkR_constants_cache.h); two passes sharing one module would leave the second table without its
//	vertex constants. The SPIR-V is identical across a family, so VK_ShaderCache serves every
//	compile after the first.
//	`reuse` keeps the count a consumer count rather than a compile count. Most families are torn
//	down only by r5_composite_shutdown, which drains the pool and nulls their per-pass handles, so
//	they always ask for a fresh slot. A family that re-initialises on its own mid-session (SMAA on
//	an r2_smaa change: new quality define, new pixel shader, a cleared table its vertex reflection
//	must be re-merged into) hands its existing SVS back and gets the module replaced in place,
//	spending no new slot. The capacity is a compile-time ceiling because the storage is static:
//	exhausting it must refuse a pass cleanly, never reallocate under live handles. It holds one
//	slot for every R4 pass element this file mounts plus room for the per-pass variants an
//	arbitrary VFS closure can reflect.
enum { R5_RING_VS_MAX = 96 };
alignas(SVS) static char g_ring_vs_storage[R5_RING_VS_MAX][sizeof(SVS)];
static SVS* g_ring_vs[R5_RING_VS_MAX] = {};
static u32 g_ring_vs_used = 0;

//	Compiles the MOUNTED r3\<vs_name>.vs off $game_shaders$ through the one shared corpus path and
//	wraps it in an SVS so RCache.set_VS can bind it; the vertex twin of r5_pp_corpus_compile.
//
//	`signature` is not empty: a real corpus VS declares real inputs (stub_notransform_build.vs
//	takes v_build's POSITIONT + four TEXCOORDs) and VK_PipelineManager::Build pairs it with
//	whatever vertex declaration the bound geometry carries. Every draw site using one of these must
//	therefore call set_Geometry BEFORE the draw, or the pipeline reports a declaration gap and
//	rasterizes a degenerate mesh.
SVS* r5_corpus_vs(LPCSTR vs_name, LPCSTR debug_name, R_constant_table& table,
                         SVS* reuse)
{
	if (!reuse && g_ring_vs_used >= R5_RING_VS_MAX)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK corpus VS: pool exhausted (%u) requesting '%s'", u32(R5_RING_VS_MAX), vs_name);
		return nullptr;
	}

	//	The normal R5 option/quality define set, as CRender::shader_compile hands every other shader: a
	//	corpus .vs is not exempt, and the define set is part of the cache key.
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	VkShaderModule module = VK_NULL_HANDLE;
	VK_StageReflection vs_stage;
	if (!r5_corpus_shader_load(vs_name, ".vs", "vs_5_0", RC_dest_vertex, defines, module, table,
	                           vs_stage))
	{
		//	On failure r5_corpus_shader_load leaves `module` null (a module
		//	that reflected badly is destroyed inside the call).
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK corpus VS: %s.vs unavailable for %s", vs_name, debug_name);
		return nullptr;
	}

	//	Re-init: replace the module in place and keep the slot. Only reached after a successful
	//	compile, so a failed re-init leaves the caller's working SVS untouched rather than stranding
	//	its slot.
	if (reuse)
	{
		if (reuse->vs)
			HWVK.DestroyShaderModule((VkShaderModule)reuse->vs);
		reuse->vs = (ID3DVertexShader*)module;
		reuse->signature = std::move(vs_stage.inputs);
		reuse->set_name(debug_name);
		return reuse;
	}

	SVS* vs = new(g_ring_vs_storage[g_ring_vs_used]) SVS();
	vs->unmanaged = true;
	vs->vs = (ID3DVertexShader*)module;
	vs->signature = std::move(vs_stage.inputs);
	vs->set_name(debug_name);
	g_ring_vs[g_ring_vs_used++] = vs;
	return vs;
}

//	Drains the whole pool. Called from r5_composite_shutdown, which then
//	nulls every per-pass handle into it - the modules are device objects and
//	must not outlive the device, and the SVS wrappers must not survive into
//	the next Create's reinit. Each slot was placement-new'd with `unmanaged`
//	set, so the explicit destructor returns the module through HWVK and frees
//	the signature vector, constant table and name, without reaching for a
//	resource manager the SVS was never registered with.
static void r5_adapter_vs_shutdown()
{
	for (u32 i = 0; i < g_ring_vs_used; ++i)
	{
		if (g_ring_vs[i])
			g_ring_vs[i]->~SVS();
		g_ring_vs[i] = nullptr;
	}
	g_ring_vs_used = 0;
}

//////////////////////////////////////////////////////////////////////////
//	R4's bloom/luminance vertex streams. The six mounted bloom/luminance pixel shaders take p_build
//	or p_filter, interpolants no fullscreen VS writes. R4 supplies them by compiling
//	r3\stub_notransform_build.vs / r3\stub_notransform_filter.vs and feeding them a hand-built
//	POSITIONT quad; R5 does the same: R4's shader over R4's stream (an engine-written adapter VS
//	that merely reproduced the interpolants is not equivalent). The two streams are R4's own:
//	r4_rendertarget_phase_luminance.cpp declares both structs (r4_rendertarget_phase_bloom.cpp
//	repeats them) and r4_rendertarget.cpp builds the two geoms from raw FVF codes over
//	RCache.Vertex.Buffer + RCache.QuadIB. They port unchanged: r5_decl_from_fvf maps D3DFVF_XYZRHW
//	to POSITIONT and D3DFVF_TEXCOORDSIZE2/4 to FLOAT2/FLOAT4 (vkResourceManager_Resources.cpp),
//	VK_VertexLayout accepts POSITIONT as a vertex input, and QuadIB exists under USE_VK with the
//	same 0,1,2 / 3,2,1 winding, so R4's Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2) is the draw
//	here too.
//
//	POSITIONT does not mean "no transform" here: both mounted stubs do the pixel-to-clip map
//	themselves in HLSL, and POSITIONT is just the semantic name of a float4 vertex input
//	(I.P.xy += 0.5; HPos.x = I.P.x * screen_res.z * 2 - 1; HPos.y = -(I.P.y * screen_res.w * 2 - 1);
//	HPos.zw = I.P.zw;). The vertex buffer therefore carries R4's raw destination-pixel positions
//	and the mounted shader performs the transform.
//
//	One adaptation, forced by R5's viewport rule: that transform reads screen_res, whose R4 binder
//	is the SCREEN. That is correct in R4 only because R4's u_setrt does not touch the viewport (its
//	rmNormal call is commented out in r4_rendertarget.cpp), so a 64x64 target rasterizes through a
//	still-screen-sized viewport and a quad spanning pixels 0..64 covers exactly its 64 pixels. R5
//	derives the viewport from the bound attachment (vkDraw.cpp, RenderScopeVK.Extent), so the quad
//	must be told the DESTINATION extent: r5_bloom_stream_res uploads (dst_w, dst_h, 1/dst_w,
//	1/dst_h), placing the quad at NDC [-1 + 1/dst, 1 + 1/dst], the identical span, covered pixels
//	and interpolants R4 produces, in the destination's units. The half-pixel in `I.P.xy += 0.5` is
//	R4's own ("Bugs with rasterizer??? Possible float-pixel shift") and is load-bearing: it makes
//	destination pixel i interpolate the tap ring at uv = i/dst (texel corner aligned) rather than
//	(i + 0.5)/dst, the alignment every `a_k` R4 computes is measured from. It stays in the mounted
//	shader, untouched.
#pragma pack(push, 4)
//	R4's v_build vertex (r4_rendertarget_phase_luminance.cpp); matches the fvf_build code below.
struct R5_v_build
{
	Fvector4 p;
	Fvector2 uv0;
	Fvector2 uv1;
	Fvector2 uv2;
	Fvector2 uv3;
};

//	R4's v_filter vertex (r4_rendertarget_phase_luminance.cpp); matches the fvf_filter code below.
//	R4's phase_bloom spells the eight out as uv0..uv7 rather than an array; same bytes, and the
//	array indexes better at the fill sites here.
struct R5_v_filter
{
	Fvector4 p;
	Fvector4 uv[8];
};
#pragma pack(pop)

static ref_geom g_bloom_build_geom;
static ref_geom g_bloom_filter_geom;
static BOOL g_bloom_geom_tried = FALSE, g_bloom_geom_ready = FALSE;

//	R4's two FVF codes verbatim, over the dynamic vertex stream and the shared quad index buffer as
//	R4 creates them. Lazy because Create runs before the dynamic streams and the shader compiler
//	are guaranteed up, and a failure here must degrade the pass, not the device.
static BOOL r5_bloom_geom_ensure()
{
	if (g_bloom_geom_tried)
		return g_bloom_geom_ready;
	g_bloom_geom_tried = TRUE;

	const u32 fvf_build = D3DFVF_XYZRHW | D3DFVF_TEX4 | D3DFVF_TEXCOORDSIZE2(0) |
		D3DFVF_TEXCOORDSIZE2(1) | D3DFVF_TEXCOORDSIZE2(2) | D3DFVF_TEXCOORDSIZE2(3);
	const u32 fvf_filter = u32(D3DFVF_XYZRHW) | D3DFVF_TEX8 | D3DFVF_TEXCOORDSIZE4(0) |
		D3DFVF_TEXCOORDSIZE4(1) | D3DFVF_TEXCOORDSIZE4(2) | D3DFVF_TEXCOORDSIZE4(3) |
		D3DFVF_TEXCOORDSIZE4(4) | D3DFVF_TEXCOORDSIZE4(5) | D3DFVF_TEXCOORDSIZE4(6) |
		D3DFVF_TEXCOORDSIZE4(7);

	g_bloom_build_geom.create(fvf_build, RCache.Vertex.Buffer(), RCache.QuadIB);
	g_bloom_filter_geom.create(fvf_filter, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_bloom_build_geom || !g_bloom_filter_geom)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK bloom: v_build/v_filter geometry creation failed");
		return FALSE;
	}
	//	The declared stride and what the fill sites write must agree, or every vertex past the first
	//	reads shifted, which surfaces as a flat or degenerate quad rather than an error
	//	(r5_decl_from_fvf carries the same warning about its TEXTUREFORMAT ordering). Checked once: it
	//	is all that stands between an FVF typo and a silently black bloom chain.
	if (g_bloom_build_geom.stride() != u32(sizeof(R5_v_build)) ||
	    g_bloom_filter_geom.stride() != u32(sizeof(R5_v_filter)))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK bloom: stream stride mismatch (build %u vs %u, filter %u vs %u)",
		    g_bloom_build_geom.stride(), u32(sizeof(R5_v_build)),
		    g_bloom_filter_geom.stride(), u32(sizeof(R5_v_filter)));
		return FALSE;
	}
	g_bloom_geom_ready = TRUE;
	return TRUE;
}

//	The VB and IB are the backend's shared dynamic stream and QuadIB - not
//	ours to release - so this drops only the two SGeometry/declaration
//	references.
static void r5_bloom_geom_destroy()
{
	g_bloom_build_geom.destroy();
	g_bloom_filter_geom.destroy();
	g_bloom_geom_ready = FALSE;
	g_bloom_geom_tried = FALSE;
}

//	The screen_res the two mounted stubs transform through; it carries the DESTINATION extent, not
//	R4's screen (see the vertex-streams block above). Uploaded per draw, after the pass's own
//	binds, like every table-relative upload in this file.
//
//	CAVEAT for whoever changes a mounted body here: screen_res is ONE name in the pass table, and
//	R_constants::set writes every stage the reflection marked (vkR_constants_cache.h), so a
//	bloom/luminance PIXEL shader that starts reading screen_res receives this destination extent
//	instead of the device extent R4's binder would give it. None of the six mounted bodies this
//	feeds reads screen_res (bloom_build.ps, bloom_filter.ps, bloom_filter_f.ps,
//	bloom_luminance_1/2/3.ps), so the two meanings cannot collide yet. If one does, the fix is a
//	separate vertex-only name, not a different value here: the stubs' transform is only correct
//	against the destination.
static void r5_bloom_stream_res(float dst_w, float dst_h)
{
	RCache.set_c("screen_res", dst_w, dst_h, 1.f / dst_w, 1.f / dst_h);
}

//	R4's vertex ORDER for both streams, which the shared QuadIB's 0,1,2 / 3,2,1 winding depends on:
//	LB, LT, RB, RT. `fx` is 1 on the right pair, `fy` is 1 on the bottom pair; R4's four corners
//	differ from its `a` ring by exactly +1 per axis, so those two flags are the whole per-corner
//	rule at both fill sites.
static const float s_quad_fx[4] = {0.f, 0.f, 1.f, 1.f};
static const float s_quad_fy[4] = {1.f, 0.f, 1.f, 0.f};

//	V_build fill, term for term from r4_rendertarget_phase_luminance.cpp and
//	r4_rendertarget_phase_bloom.cpp. `eps` is the corner epsilon those two sites disagree about (0
//	in phase_luminance, EPS in phase_bloom) and which R4 also writes into z; a parameter so each
//	call site stays literal.
static void r5_fill_build_quad(float dst_w, float dst_h, float eps, const Fvector2& a0,
                               const Fvector2& a1, const Fvector2& a2, const Fvector2& a3,
                               u32& out_offset)
{
	const Fvector2* a[4] = {&a0, &a1, &a2, &a3};
	const u32 stride = g_bloom_build_geom.stride();
	R5_v_build* pv = (R5_v_build*)RCache.Vertex.Lock(4, stride, out_offset);
	for (u32 c = 0; c < 4; ++c, ++pv)
	{
		pv->p.set(s_quad_fx[c] * dst_w + eps, s_quad_fy[c] * dst_h + eps, eps, 1.f);
		Fvector2* uv[4] = {&pv->uv0, &pv->uv1, &pv->uv2, &pv->uv3};
		for (u32 t = 0; t < 4; ++t)
			uv[t]->set(a[t]->x + s_quad_fx[c], a[t]->y + s_quad_fy[c]);
	}
	RCache.Vertex.Unlock(4, stride);
}

//	V_filter fill. One routine covers both consumers because their per-corner rule is identical
//	once the ring is packed as a float4: a.x + fx, a.y + fy, a.z + fy, a.w + fx (checked term for
//	term against r4_rendertarget_phase_luminance.cpp, whose ring pairs tap t with tap t+8, see
//	r5_lum_filter_ring, and r4_rendertarget_phase_bloom.cpp). `zero_uv0_zw` is R4's bloom-only
//	quirk: its two filter passes write uv0.zw as literal (0,0) at all four corners, while its
//	luminance stages carry real values there and bloom_luminance_2/3 read them back as I.Tex0.wz.
//	Writing the vertex buffer instead of deriving it in a shader makes that exact rather than
//	merely unread.
static void r5_fill_filter_quad(float dst_w, float dst_h, float eps, const Fvector4 (&a)[8],
                                bool zero_uv0_zw, u32& out_offset)
{
	const u32 stride = g_bloom_filter_geom.stride();
	R5_v_filter* pv = (R5_v_filter*)RCache.Vertex.Lock(4, stride, out_offset);
	for (u32 c = 0; c < 4; ++c, ++pv)
	{
		const float fx = s_quad_fx[c], fy = s_quad_fy[c];
		pv->p.set(fx * dst_w + eps, fy * dst_h + eps, eps, 1.f);
		for (u32 t = 0; t < 8; ++t)
			pv->uv[t].set(a[t].x + fx, a[t].y + fy, a[t].z + fy, a[t].w + fx);
		if (zero_uv0_zw)
		{
			pv->uv[0].z = 0.f;
			pv->uv[0].w = 0.f;
		}
	}
	RCache.Vertex.Unlock(4, stride);
}

//	R4's luminance filter kernel, shared by stage 2 (src 64) and stage 3 (src
//	8) - the only difference between them is `src`. a[k] = ((k*2+1) % 8,
//	(k/4)*2+1) / src, and the p_filter packing pairs tap t with tap t+8.
static void r5_lum_filter_ring(float src, Fvector4 (&out)[8])
{
	Fvector2 a[16];
	for (int k = 0; k < 16; ++k)
	{
		const float x = float((k * 2 + 1) % 8);
		const float y = float((k / 4) * 2 + 1);
		a[k].set(x, y).div(src);
	}
	for (int t = 0; t < 8; ++t)
		out[t].set(a[t].x, a[t].y, a[t + 8].y, a[t + 8].x);
}

//	The bloom chain's three passes. Each carries its own pixel module, its own
//	mounted vertex module, its own reflection and its own pipeline state,
//	because the three shaders declare different resources and their sampler
//	slots are assigned independently by reflection.
static VkShaderModule g_bloom_build_ps = VK_NULL_HANDLE;
static VkShaderModule g_bloom_filter_ps = VK_NULL_HANDLE;
static VkShaderModule g_bloom_fast_ps = VK_NULL_HANDLE;

//	The mounted vertex module each pass pairs with. One per pass rather than
//	one per distinct shader: the vertex reflection has to land in that pass's
//	own constant table, so a shared module would leave the other tables
//	without their vertex constants.
static SVS* g_bloom_build_vs = nullptr;
static SVS* g_bloom_filter_vs = nullptr;
static SVS* g_bloom_fast_vs = nullptr;

static R_constant_table g_bloom_build_table;
static R_constant_table g_bloom_filter_table;
static R_constant_table g_bloom_fast_table;

static vkState* g_bloom_build_state = nullptr;
static vkState* g_bloom_filter_state = nullptr;
static vkState* g_bloom_fast_state = nullptr;

//	One immutable list per pass SOURCE, never mutated in place: the texture
//	bind compares list pointers and early-outs on equality, so reusing one
//	list object across two draws whose source differs would leave the second
//	draw sampling the first draw's texture. The build reads one fixed image;
//	the two filters ping-pong the chain, so each needs its own pair.
static STextureList* g_bloom_build_tex = nullptr;
static STextureList* g_bloom_filter_tex[2] = {};
static STextureList* g_bloom_fast_tex[2] = {};


//	Symmetric 15-tap gaussian, emitted as the two float4 halves the filter
//	shader indexes: w0 carries taps 1..4, w1 carries taps 5..7 with the centre
//	in its w. Weights are normalised over the full symmetric sum so the kernel
//	preserves energy, then scaled by the caller's magnitude.
static void r5_CalcGauss_k7(Fvector4& w0, Fvector4& w1, float r, float s_out)
{
	float W[8];
	float mag = 0.f;
	for (int i = -7; i <= 0; ++i)
		W[-i] = expf(-float(i * i) / (2.f * r * r));
	for (int i = 0; i < 8; ++i)
		mag += i ? 2.f * W[i] : W[i];
	for (int i = 0; i < 8; ++i)
		W[i] = s_out * W[i] / mag;
	w0.set(W[1], W[2], W[3], W[4]);
	w1.set(W[5], W[6], W[7], W[0]);
}

//	Two gaussians summed - a wide base plus a narrow detail lobe - which is
//	what gives the bloom a bright core inside a soft halo rather than one
//	uniformly soft blur. Both lobes carry the same magnitude, so the sum is
//	deliberately hotter than either alone.
static void r5_CalcGauss_wave(Fvector4& w0, Fvector4& w1, float r_base, float r_detail,
                              float s_out)
{
	Fvector4 t0, t1;
	r5_CalcGauss_k7(w0, w1, r_base, s_out);
	r5_CalcGauss_k7(t0, t1, r_detail, s_out);
	w0.add(t0);
	w1.add(t1);
}

//////////////////////////////////////////////////////////////////////////
BOOL CRenderTarget::luminance_init()
{
	//	rt_bloom_1 (the chain head built from rt_bloom_src) is the metered image, so no bloom set means
	//	no meter: the caller latches m_lum_failed, c_tonemap.z stays 0 and the composite runs its fixed
	//	middlegray. Losing the exposure costs adaptation, not the frame.
	if (!rt_LUM_8 || !rt_LUM_64 || !rt_LUM_pool[0] || !rt_LUM_pool[1] || !rt_bloom_1)
		return FALSE;

	//	R4's own two vertex streams, over R4's own dynamic VB + QuadIB.
	if (!r5_bloom_geom_ensure())
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Three MOUNTED pixel shaders, each paired with the mounted vertex shader R4's blender names for
	//	it (blender_luminance.cpp): stub_notransform_build for bloom_luminance_1 (p_build) and
	//	stub_notransform_filter for _2/_3 (p_filter). One compile of the stub PER PASS rather than one
	//	shared module, because the vertex reflection (screen_res here) has to land in that pass's
	//	constant table (R_constants::set dispatches on RC_dest_vertex; see r5_corpus_vs). The SPIR-V is
	//	byte-identical across the three, so VK_ShaderCache serves the second and third from disk. The
	//	handles are passed by reference so a re-init recycles their pool slots.
	//	Per-stage state instead of one shared vkState: the corpus bodies name their samplers
	//	(smp_rtlinear everywhere, plus smp_nofilter for _3's previous-scale read) and
	//	r5_pp_prog_samplers programs each reflected name at its own slot; a blanket
	//	r5_set_sampler(code, 0, LINEAR) would only work for bodies declaring exactly one sampler.
	struct LumStage { R5_LumPass* pass; LPCSTR vs; LPCSTR ps; LPCSTR dbg; };
	const LumStage stages[3] = {
		{&g_lum_build, "stub_notransform_build", "bloom_luminance_1", "r5_lum_build"},
		{&g_lum_mid, "stub_notransform_filter", "bloom_luminance_2", "r5_lum_mid"},
		{&g_lum_final, "stub_notransform_filter", "bloom_luminance_3", "r5_lum_final"},
	};
	for (const LumStage& s : stages)
	{
		s.pass->vs = r5_corpus_vs(s.vs, s.dbg, s.pass->table, s.pass->vs);
		if (!s.pass->vs)
			return FALSE;
		s.pass->ps = r5_pp_corpus_compile(s.ps, s.pass->table, s.dbg);
		if (VK_NULL_HANDLE == s.pass->ps)
			return FALSE;
	}

	//	One state per pass, all three the same fixed-function recipe R4's
	//	blender_luminance.cpp asks for (no z, no stencil, no cull, no blend)
	//	with every reflected bank sampler programmed to its R4 semantics.
	if (!r5_pp_fixed_function_state(g_lum_build.table, "smp_rtlinear", g_lum_build.state) ||
	    !r5_pp_fixed_function_state(g_lum_mid.table, "smp_rtlinear", g_lum_mid.state) ||
	    !r5_pp_fixed_function_state(g_lum_final.table, "smp_rtlinear", g_lum_final.state))
		return FALSE;

	auto bind = [](R5_LumPass& pass, u32 it, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK exposure: '%s' missing from reflection", name);
			return FALSE;
		}
		//	A pass whose list was never allocated is a wiring bug, not a runtime condition, and a null
		//	dereference here would hit the level-load path. Report and fail the init instead: losing the
		//	meter costs adaptation, not the frame.
		if (!pass.tex[it])
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK exposure: '%s' has no texture list - pass not initialised", name);
			return FALSE;
		}
		pass.tex[it]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	for (u32 it = 0; it < 2; ++it)
	{
		g_lum_build.tex[it] = xr_new<STextureList>();
		g_lum_mid.tex[it] = xr_new<STextureList>();
		g_lum_final.tex[it] = xr_new<STextureList>();
		//	R4 meters the CHAIN HEAD, not the full-resolution image (blender_luminance.cpp case 0:
		//	s_image = r2_RT_bloom1). The head is already a complete box downsample of the whole frame,
		//	which is what makes full coverage reachable in three stages. The list is parity-independent
		//	(only the final pass's pool entries alternate) but is built per parity so all three passes
		//	index alike.
		if (!bind(g_lum_build, it, "s_image", rt_bloom_1))
			return FALSE;
		if (!bind(g_lum_mid, it, "s_image", rt_LUM_64))
			return FALSE;
		//	Reflected corpus names: bloom_luminance_3.ps reads the 8x8 through s_image like its two
		//	siblings and last frame's scale through s_tonemap (blender_luminance.cpp case 2 binds exactly
		//	those two). The final pass smooths against the OTHER pool entry, the one holding last frame's
		//	scale, and writes the one this parity names.
		if (!bind(g_lum_final, it, "s_image", rt_LUM_8) ||
		    !bind(g_lum_final, it, "s_tonemap", rt_LUM_pool[1 - it]))
			return FALSE;
	}

	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_scene_begin()
{
	if (!Valid())
		return;

	//	New frame: nobody has cleared rt_Accumulator yet (R4's dwAccumulatorClearMark reset point; see
	//	m_accum_cleared_frame).
	m_accum_cleared_frame = FALSE;

	//	R4 splits this into two functions: one called once per real frame that unconditionally clears
	//	the position, heat and depth-stencil targets, and the real G-buffer bind with no clear at all.
	//	The colour target is never cleared: R4 relies on full-coverage opaque overdraw to cover every
	//	pixel of it.
	//
	//	The motion-vector slot matches R4 on frames the sky producer ran and deliberately diverges on
	//	frames it did not. R4 gates that sky-velocity producer on o.ssfx_motionvectors ahead of its
	//	G-buffer pass (CRender::Render, r4_R_render.cpp): the producer binds the target alone, clears
	//	it, then draws the sky, so the only clear R4 performs is the producer's own, on producer frames
	//	only. Neither of R4's scene functions adds one (phase_scene_prepare clears position, heat and
	//	the depth-stencil; phase_scene_begin's four-target rebind carries no clear), so the sky
	//	velocity survives into the pass and a non-producer frame keeps whatever the target held. The
	//	buffer has real consumers: CBlender_ssfx_taa (defined in blender_smaa.cpp) binds it as s_mv on
	//	its TAA element and as s_motion_vectors on its prepare and sharpen elements, and R5's TAA arm
	//	samples it. R5's producer is the same block in CRender::Render: it clears its own slot before
	//	drawing and reports itself through m_sky_mv_drawn. On a frame it ran, slot 3 drops out of the
	//	mask below and the velocity survives, as in R4. On a frame it did not, slot 3 CLEARS here (the
	//	one divergence: R4 leaves the stale content), so a consumer reads a reliable zero.
	//
	//	One scope open, per-slot load ops: position/heat (0,2) always CLEAR, colour (1) LOAD, motion
	//	vectors (3) per the producer. Forced open (ClearColorSlotsNextOpen bypasses
	//	VK_RenderScope::Set's same-attachment early-out) so the clear runs even if nothing draws this
	//	frame and the scope this phase's draws land in is deterministic rather than left to the first
	//	geometry draw.
	RCache.set_RT(rt_Position->pRT, 0);
	RCache.set_RT(rt_Color->pRT, 1);
	RCache.set_RT(rt_Heat->pRT, 2);
	RCache.set_RT(rt_MotionVectors->pRT, 3);
	RCache.set_ZB(rt_Depth->pZRT);
	u32 clear_slots = (1u << 0) | (1u << 2);
	if (!m_sky_mv_drawn)
		clear_slots |= (1u << 3);
	RenderScopeVK.ClearColorSlotsNextOpen("scene begin", clear_slots);
	RenderScopeVK.ClearDepthNextOpen("scene begin");
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	Wallmarks draw into rt_Color with the scene depth still attached, R4's target set
//	(u_setrt(rt_Color, NULL, NULL, ZB) in r4_rendertarget_phase_combine.cpp). The depth test on /
//	write off half is the wallmark elements' own state (their blenders disable ZWRITEENABLE), so
//	the phase only carries R4's override state: stencil LE 0x01, CCW cull and RGB-only colour
//	write. The scope switch itself happens at the first draw, as phase_forward_begin describes.
//
//	TRAP: the set_Stencil below does not survive to the draws. Every wallmark element carries its
//	own SState and set_Element applies it, clobbering the stencil state programmed here, so the
//	draws run ALWAYS/KEEP and are gated by depth alone. That reproduces R4's picture only
//	incidentally: stencil is live under VK and the G-buffer blenders write 0x01, so 0x01 is
//	exactly where depth passes anyway. Do not rely on the stencil test here excluding anything.
void CRenderTarget::phase_wallmarks()
{
	if (!Valid())
		return;

	r5_set_single_RT(rt_Color->pRT, rt_Depth->pZRT, true);

	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
}

//////////////////////////////////////////////////////////////////////////
//	R4 draws the level wallmarks at the end of CWallmarksEngine::Render, after the bullet and blood
//	marks and inside the same WallmarkSHIFT projection and view shift, so they depth-bias like
//	those marks and cannot z-fight the surface they lie on. The engine calls this at that point.
//	The level wallmarks are R5's m_wmarks (collected by the flat walk's static wmark arm and
//	add_Dynamic's dynamic wmark gate); R4 draws the same visuals out of mapStaticSorted.Wmark then
//	mapDynamicSorted.Wmark via r_dsgraph_render_wmarks: same elements, same per-visual draw, no
//	dsgraph to dispatch through. R4 sorts each of the two pools ascending by distSQ independently
//	and drains statics THEN dynamics (two back-to-back std::sort calls, never merged), so a static
//	wallmark always draws before every dynamic one regardless of distance; WmarkEntry::dynamic is
//	the partition key that reproduces that split out of R5's single stash.
void CRenderTarget::phase_wallmarks_level()
{
	if (!Valid())
		return;

	//	One draw per collected visual, the shape render_scene_water uses for its per-visual list.
	//	m_wmarks is partitioned into static/dynamic pointer scratch lists (the shape
	//	render_scene_forward's s_cam_plain uses) rather than reordered itself; each half is sorted
	//	ascending by distSQ and drawn in R4's static-first order.
	static xr_vector<const CRender::WmarkEntry*> s_static_wmarks;
	static xr_vector<const CRender::WmarkEntry*> s_dynamic_wmarks;
	s_static_wmarks.clear();
	s_dynamic_wmarks.clear();
	for (const CRender::WmarkEntry& w : RImplementation.m_wmarks)
		(w.dynamic ? s_dynamic_wmarks : s_static_wmarks).push_back(&w);

	const auto by_distSQ_asc = [](const CRender::WmarkEntry* a, const CRender::WmarkEntry* b)
	{ return a->distSQ < b->distSQ; };
	std::sort(s_static_wmarks.begin(), s_static_wmarks.end(), by_distSQ_asc);
	std::sort(s_dynamic_wmarks.begin(), s_dynamic_wmarks.end(), by_distSQ_asc);

	for (const xr_vector<const CRender::WmarkEntry*>* pool : {&s_static_wmarks, &s_dynamic_wmarks})
	{
		for (const CRender::WmarkEntry* w : *pool)
		{
			RCache.set_xform_world(w->xform);
			RCache.set_Element(w->e);
			w->v->Render(1.f);
		}
	}
	RCache.set_xform_world(Fidentity);
}

//////////////////////////////////////////////////////////////////////////
//	Offers every built-in lighting, SSFX and post pass to CRender::PrewarmPipelines so its
//	pipeline compiles at level load, not inside the first frame that needs it. Each pass file
//	describes its own passes (shaders, states and constant tables are file-local there); a
//	collector emits only what the live draw path would also draw with the current feature
//	flags, so a missing optional shader set is simply absent from the list. The screen quad
//	geometry is created here first because the collectors read its declaration, which
//	otherwise exists only after the first full-screen draw.
void CRenderTarget::CollectPrewarmPasses(R5PrewarmEmitFn emit, void* ctx)
{
	if (!emit || !Valid())
		return;
	r5_screen_geom_ensure();
	r5_accum_collect_prewarm(*this, emit, ctx);
	r5_ssfx_collect_prewarm(*this, emit, ctx);
	r5_pp_collect_prewarm(*this, emit, ctx);
	r5_ssfx_water_data_collect_prewarm(emit, ctx);
}

//////////////////////////////////////////////////////////////////////////
//	Frame-start plumbing, ahead of every phase that reads the exposure pool or
//	the second viewport. Owns no render target of its own.
void CRenderTarget::phase_frame_begin()
{
	if (!Valid())
		return;

	//	New frame: the sky-velocity producer has not run yet, so
	//	phase_scene_begin below must clear the motion-vector slot unless it
	//	does (see the member's own comment, r5_rendertarget.h).
	m_sky_mv_drawn = FALSE;

	//	Prime the pool before anything reads it. R4 clears both entries to 127/255 in its constructor
	//	(r4_rendertarget.cpp, TONEMAP block); Create() here cannot, because it runs outside the frame
	//	loop and the only clear the VK layer offers is an attachment load op needing the frame's
	//	command buffer (vkCmdClearColorImage is not available: VK_RenderTargets::Create allocates
	//	targets with SAMPLED|COLOR_ATTACHMENT usage and no TRANSFER_DST). This is the first phase
	//	CRender::Render runs, so it is the earliest in-frame point. It matters for one consumer: the
	//	surface_set below hands the pool entry to sky2.vs, which multiplies the sky cube by it with no
	//	finite/range guard (unlike g_LumBuildPS and g_LumFinalPS, which both reseed); undefined image
	//	memory there is one arbitrarily exposed sky frame at frame 0 and after every vid_restart.
	//	rt_LUM_8 is deliberately not primed: phase_luminance writes it and reads it back within the
	//	same phase. m_frame_valid is checked because set_RT_apply silently no-ops without a live
	//	frame; latching m_lum_primed on such a frame would skip the clear for good.
	if (!m_lum_primed && FrameLoopVK.m_frame_valid && rt_LUM_pool[0] && rt_LUM_pool[1])
	{
		m_lum_primed = TRUE;
		for (u32 it = 0; it < 2; ++it)
		{
			r5_set_single_RT(rt_LUM_pool[it]->pRT, nullptr);
			//	R4's clear colour verbatim. Inside g_LumFinalPS's [0.05, 20]
			//	guard, and the middlegray the disabled-tonemap path settles at.
			RenderScopeVK.ClearNextOpen("lum pool prime", 127.0f / 255.0f);
			//	Apply without a draw - the load op is what does the work.
			RCache.set_RT_apply();
		}
	}

	//	rt_secondVP is primed here for the same reason and by the same idiom as rt_LUM_pool above (the
	//	earliest in-frame point): a scope-lens element could sample s_vp2 before the second-viewport
	//	wiring's RenderToTarget(rtSVP) ever writes it (first frame with the weapon equipped, or before
	//	the first scheduled SVP frame at frameDelay's cadence). Clears to transparent black, this
	//	file's stand-in for an as-yet-unwritten target.
	if (!m_secondvp_primed && FrameLoopVK.m_frame_valid && rt_secondVP)
	{
		m_secondvp_primed = TRUE;
		r5_set_single_RT(rt_secondVP->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("secondVP prime", 0.f);
		RCache.set_RT_apply();
	}

	//	SSS24 / 3DSS module targets: one-time zero fill so no shader samples them in
	//	UNDEFINED layout (dry-weather frames, before the first scope-in, before the first
	//	terrain build). Create() runs outside BeginFrame and cannot clear. Each hook is a
	//	cheap no-op once primed or when its module is gated off.
	if (FrameLoopVK.m_frame_valid)
	{
		r5_ssfx_scope_prime();
		r5_ssfx_special_pos_prime();
		r5_ssfx_terrain_prime();
		r5_ssfx_water_data_prime();
	}

	//	Expose the sky the way R4 does: point s_tonemap at the completed luminance pool before the sky
	//	draws, so sky2.vs scales the cube BEFORE sky2.ps curves it. m_lum_cur flips at the end of
	//	phase_luminance, so at the top of the frame the finished scale is the OTHER slot. Exactly once
	//	per frame and before the sky draws: the sky and the mounted combine both read this one named
	//	texture, so re-pointing it between them would leave them holding differently exposed skies and
	//	the fog blend would converge geometry onto a destination that no longer matches the visible
	//	sky.
	const u32 lum_done = m_lum_cur ^ 1;
	if (t_LUM_dest && rt_LUM_pool[lum_done] && rt_LUM_pool[lum_done]->pTexture)
		t_LUM_dest->surface_set(rt_LUM_pool[lum_done]->pTexture->surface_get_raw());
}

//////////////////////////////////////////////////////////////////////////
//	The attachment record for the sky and cloud draws: what those draws write into, answerable
//	from a log alone. Colour attachment count, then which target occupies each of the scope's four
//	colour slots. Read back from the OPEN SCOPE, never from the values just requested, so a bind
//	the frame loop refused is not recorded as bound. Slot indices are the scope's own and never
//	compacted, so slotN is fragment-shader Location N, and `colour` is the highest occupied slot
//	plus one rather than a population count: an interior hole still reads null. Targets are named
//	by their registry name because a VkImageView handle names nothing a reader can act on; only the
//	targets this destination can legally be built from are recognised, anything else is reported
//	foreign. Emitted at the scope open because that is where the draws observe it:
//	CEnvironment::RenderSky/RenderClouds and the lens flare they run rebind no attachment between
//	the open and the draws.
static void r5_sky_attach_record(const ref_rt& scene, const ref_rt& bloom_src)
{
	static u32 s_sky_attach_last = 0;
	if (!RenderDebug::Enabled() || !FrameLoopVK.m_frame_valid || !RenderDebug::Throttled(s_sky_attach_last, 5000))
		return;

	const VkImageView active_view = FrameLoopVK.ActiveColorView();
	//	"swapchain" only when this frame acquired one: presentation-suppressed frames record into the
	//	offscreen final-frame target (FrameLoopVK.m_offscreen_active), and calling that view
	//	"swapchain" would misreport an SVP/scope-camera frame as reaching the screen.
	LPCSTR active_label = FrameLoopVK.m_offscreen_active ? "offscreen" : "swapchain";
	auto slot = [&](u32 i) -> LPCSTR
	{
		const VkImageView v = RenderScopeVK.ColorView(i);
		if (VK_NULL_HANDLE == v)
			return "null";
		if (scene && v == (VkImageView)scene->pRT)
			return scene->cName.c_str();
		if (bloom_src && v == (VkImageView)bloom_src->pRT)
			return bloom_src->cName.c_str();
		if (v == active_view)
			return active_label;
		return "foreign";
	};

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK sky attach: colour=%u | slot0=%s slot1=%s slot2=%s slot3=%s",
	    RenderScopeVK.ColorCount(), slot(0), slot(1), slot(2), slot(3));
}

//////////////////////////////////////////////////////////////////////////
//	The mounted scene combine's destination, staged and cleared before the sky draws into it: R4's
//	dual LDR pair is the sky's own target, and the combine blends over what the sky left by source
//	alpha, so a fully fogged pixel converges onto the sky rather than onto a fog colour. Both
//	attachments are cleared, because a mounted body that declares one output must leave the high
//	image at zero. The scene depth-stencil is attached for the combine's stencil mask alone. No
//	depth clear is armed: the geometry stencil this pass tests against is written during the
//	G-buffer phase and MUST survive to the combine draw.
void CRenderTarget::phase_scene_combine_begin()
{
	if (!Valid())
		return;

	//	No bloom set: the composite writes the presented image directly through its else arm, so the
	//	sky has to be staged there too; otherwise it draws into whichever target the preceding AO phase
	//	left bound and the combine blends over a stale intermediate. No clear is armed on purpose:
	//	SetFrameTarget takes its clear as a parameter and drops an armed ClearNextOpen latch, so one
	//	armed here would never land. The frame loop already cleared the swapchain when it began, and
	//	this reopen loads over that.
	if (!m_bloom_ok)
	{
		RCache.set_RT_present();
		//	R4's pre-sky backend state, the same pair the bloom path sets
		//	below; the swapchain scope carries no depth-stencil, so the
		//	stencil disable is state hygiene rather than a live test.
		RCache.set_CullMode(CULL_NONE);
		RCache.set_Stencil(FALSE);
		r5_sky_attach_record(rt_scene, rt_bloom_src);
		return;
	}

	RCache.set_RT(rt_scene->pRT, 0);
	RCache.set_RT(rt_bloom_src->pRT, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB_Read(rt_Depth->pZRT);
	//	Forced open with no draw: the load op is the clear, and a latch armed
	//	but never consumed would leak into whichever scope opens next.
	RenderScopeVK.ClearNextOpen("scene combine begin", 0.f);
	RCache.set_RT_apply();

	//	Both attachments stay bound across the sky and cloud draws. The mounted sky2.ps declares
	//	`low : SV_Target0` AND `high : SV_Target1`; slot 1 carries the sky's high image, which R4
	//	captures into rt_Generic_1 and the composite blends over by source alpha, which is what makes a
	//	fully fogged pixel bloom like the sky behind it. clouds.ps declares a single SV_Target and
	//	stores nothing into slot 1; the scope's clear stands there, which is R4's result
	//	(u_setrt(rt_Generic_0, rt_Generic_1, rt_Heat, ...) is live across both of R4's draws too).
	//	rt_Heat needs no R5 counterpart in this phase: no sky or cloud body declares SV_Target2.

	//	R4's pre-sky backend state. The sky and cloud elements re-seed stencil
	//	from their own blocks, so the geometry mask is read-only across them
	//	either way.
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	r5_sky_attach_record(rt_scene, rt_bloom_src);
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_distort_begin(BOOL with_depth)
{
	if (!Valid())
		return;

	//	rt_Distort with the scene depth still bound: the distortion elements are world geometry and
	//	have to be occluded by whatever stands in front of them. Safe because the clear below is
	//	colour-only, so the scene depth the post-composite forward pass tests against survives this
	//	phase. A clear with nothing to draw (with_depth FALSE) leaves the depth out of the scope:
	//	nothing tests against it, and attaching it would only move it through its attachment layout
	//	for no draw.
	r5_set_single_RT(rt_Distort->pRT, with_depth ? rt_Depth->pZRT : nullptr, with_depth);

	//	R4's clear verbatim (r4_rendertarget_phase_combine.cpp): 127/255 is the xy neutral, matching
	//	what water and glass write as offset*0.5+0.5, but BLUE clears to 0.0: the z channel is the haze
	//	weight combine_2 lerps toward bloom*def_hdr by; waterd.ps writes it 0 explicitly while
	//	particle_distort.ps carries a real value. A 0.498 blue clear would lerp the entire frame
	//	halfway to bloom once the haze term applies.
	RenderScopeVK.ClearNextOpen("distort begin", 127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f);

	//	Forced open, not left for the first distortive draw: render_scene_distort() has its own
	//	empty-m_distort early return that calls this function with no draw following it, so that mode
	//	8's raw-rt_Distort debug decode never samples driver-undefined memory on a session with
	//	-nodistort (R4 skips this whole clear+bind when its bDistort folds to FALSE,
	//	r4_rendertarget_phase_combine.cpp; only R5's mode-8 debug instrument exposes that gap). Without
	//	RCache.set_RT_apply() the ClearNextOpen arm above would sit latched but unconsumed: the file's
	//	no-draw-clear idiom (phase_accumulate/render_scene_smap/phase_scene_begin) applies so the
	//	neutral lands in rt_Distort every time this function runs.
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_luminance()
{
	//	R__vkdebug_gbuffer gates this the way it gates phase_bloom: with the
	//	visualiser on, the composite writes raw buffer values into the high
	//	target, and metering those would walk the exposure somewhere arbitrary
	//	and hand it back on the frame the visualiser is switched off.
	if (m_lum_failed || !Valid() || r__vkdebug_gbuffer)
		return;
	if (!m_lum_ready)
	{
		m_lum_ready = luminance_init();
		if (!m_lum_ready)
		{
			m_lum_failed = TRUE;
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK exposure: metering setup failed, using fixed middlegray");
			return;
		}
	}

	//	R4's blend weight (r4_rendertarget_phase_luminance.cpp): a weight, not an adapted luminance. It
	//	carries the frame time, so the curve is frame-rate independent but the value tracks dt.
	m_lum_adapt = 0.9f * m_lum_adapt + 0.1f * Device.fTimeDelta * ps_r2_tonemap_adaptation;

	//	And R4's amount lerp: with tonemapping off this becomes (1, 0, 1), which
	//	makes the shader's scale exactly 1 and the whole feature a no-op.
	const float amount = ps_r2_ls_flags.test(R2FLAG_TONEMAP) ? ps_r2_tonemap_amount : 0.f;
	Fvector3 none, full, result;
	none.set(1.f, 0.f, 1.f);
	full.set(ps_r2_tonemap_middlegray, 1.f, ps_r2_tonemap_low_lum);
	result.lerp(none, full, amount);

	if (!g_lum_build.vs || !g_lum_mid.vs || !g_lum_final.vs || !g_bloom_geom_ready)
		return;

	//	R4 uses eps = 0 here, not EPS - phase_luminance.cpp sets `float eps =
	//	0;` with the EPS_S version commented out right above it.
	const float eps = 0.f;
	u32 Offset = 0;

	//	Stage 1, R4 case 0: the 256x256 chain head down to 64x64. Mounted bloom_luminance_1.ps over
	//	mounted stub_notransform_build.vs over R4's v_build quad. Called from phase_bloom right after
	//	the chain-head build draw, as in R4 (r4_rendertarget_phase_bloom.cpp). The ring is
	//	r4_rendertarget_phase_luminance.cpp verbatim. R4's own comments on those two names: `one` is
	//	TWO source texels and `half` is ONE, so the four taps sit at (1,1), (3,1), (1,3), (3,3) source
	//	texels from the footprint corner, each one bilinear fetch straddling a 2x2 quadrant of the 4x4
	//	footprint, which is what makes the three-stage chain cover every source texel exactly once.
	//	set_Geometry BEFORE set_VS: a mounted VS has a non-empty input signature and
	//	VK_PipelineManager::Build pairs it with the declaration the bound geometry carries (see
	//	r5_corpus_vs).
	{
		const float sw = float(BLOOM_size_X), sh = float(BLOOM_size_Y);
		const Fvector2 one = {2.f / sw, 2.f / sh};
		const Fvector2 half = {1.f / sw, 1.f / sh};
		const Fvector2 a0 = {half.x, half.y};
		const Fvector2 a1 = {half.x + one.x, half.y};
		const Fvector2 a2 = {half.x, half.y + one.y};
		const Fvector2 a3 = {half.x + one.x, half.y + one.y};
		//	R4's quad size is its `ts`, the DESTINATION extent (64).
		r5_fill_build_quad(64.f, 64.f, eps, a0, a1, a2, a3, Offset);

		r5_set_single_RT(rt_LUM_64->pRT, nullptr);
		RCache.set_States(g_lum_build.state);
		RCache.set_Geometry(g_bloom_build_geom);
		RCache.set_VS(g_lum_build.vs);
		RCache.set_PS((ID3DPixelShader*)g_lum_build.ps, "r5_lum_build");
		RCache.set_Constants(&g_lum_build.table);
		RCache.set_Textures(g_lum_build.tex[m_lum_cur]);
		r5_bloom_stream_res(64.f, 64.f);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	Stage 2, R4 case 1: 64x64 down to 8x8. Mounted bloom_luminance_2.ps
	//	over mounted stub_notransform_filter.vs over R4's v_filter quad, kernel
	//	source 64.
	{
		Fvector4 ring[8];
		r5_lum_filter_ring(64.f, ring);
		r5_fill_filter_quad(8.f, 8.f, eps, ring, false, Offset);

		r5_set_single_RT(rt_LUM_8->pRT, nullptr);
		RCache.set_States(g_lum_mid.state);
		RCache.set_Geometry(g_bloom_filter_geom);
		RCache.set_VS(g_lum_mid.vs);
		RCache.set_PS((ID3DPixelShader*)g_lum_mid.ps, "r5_lum_mid");
		RCache.set_Constants(&g_lum_mid.table);
		RCache.set_Textures(g_lum_mid.tex[m_lum_cur]);
		r5_bloom_stream_res(8.f, 8.f);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	Stage 3, R4 case 2: the 8x8 down to the single scale, smoothed against last frame. Kernel
	//	source 8, quad size 1 (R4's one-pixel quad). MiddleGray keeps R4's packing (middlegray, enable,
	//	low_lum, adapt); R4's quirks live in the MOUNTED body: the divisor is unfloored and the
	//	trailing clamp's result is discarded (bloom_luminance_3.ps: `clamp(rvalue,...)` with no
	//	assignment), so the value ships unclamped, as on DX.
	{
		Fvector4 ring[8];
		r5_lum_filter_ring(8.f, ring);
		r5_fill_filter_quad(1.f, 1.f, eps, ring, false, Offset);

		r5_set_single_RT(rt_LUM_pool[m_lum_cur]->pRT, nullptr);
		RCache.set_States(g_lum_final.state);
		RCache.set_Geometry(g_bloom_filter_geom);
		RCache.set_VS(g_lum_final.vs);
		RCache.set_PS((ID3DPixelShader*)g_lum_final.ps, "r5_lum_final");
		RCache.set_Constants(&g_lum_final.table);
		RCache.set_Textures(g_lum_final.tex[m_lum_cur]);
		r5_bloom_stream_res(1.f, 1.f);
		RCache.set_c("MiddleGray", result.x, result.y, result.z, m_lum_adapt);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	The pool ping-pong flips HERE, not at the end of phase_composite: this pass is the last
	//	consumer of the parity, and it must write the entry the NEXT frame's phase_frame_begin and
	//	phase_composite will read (both take [m_lum_cur ^ 1]). Flipping in the composite, which runs
	//	before this, would leave every frame reading a scale two frames old and half the writes never
	//	read.
	m_lum_cur ^= 1;
}

void CRenderTarget::phase_composite()
{
	if (!Valid())
		return;

	//	Ends the scene scope, which moves the G-buffer targets to shader-read. With the bloom set alive
	//	the composite writes its dual output offscreen (the LDR frame and the pre-curve high image) and
	//	phase_combine_final owns the swapchain; without it the composite reopens on the swapchain image
	//	directly. Reopened on LOAD over the pair the combine staging already cleared: the sky this pass
	//	blends against sits in slot 0, and the scene depth-stencil is attached because the pass tests
	//	the geometry stencil written during the G-buffer phase. Nothing is cleared and no depth clear
	//	is armed: either would discard what the pass reads.
	if (m_bloom_ok)
	{
		RCache.set_RT(rt_scene->pRT, 0);
		RCache.set_RT(rt_bloom_src->pRT, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
		RCache.set_ZB_Read(rt_Depth->pZRT);
	}
	else
		RCache.set_RT_present();

	//	TWO ARMS, and only one of them is a mounted pass. A visualiser frame
	//	goes to the engine diagnostic pass, which owns every mode; every normal
	//	frame goes to the mounted combine, which carries no debug branch.
	const BOOL scene_dbg = r__vkdebug_gbuffer ? TRUE : FALSE;
	if (scene_dbg)
	{
		if (m_scene_debug_failed)
			return;
		if (!m_scene_debug_ready)
		{
			m_scene_debug_ready = scene_debug_init();
			if (!m_scene_debug_ready)
			{
				m_scene_debug_failed = TRUE;
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK scene debug: setup failed, visualiser unavailable");
				return;
			}
		}
	}
	else
	{
		if (m_composite_failed)
			return;
		if (!m_composite_ready)
		{
			m_composite_ready = composite_init();
			if (!m_composite_ready)
			{
				m_composite_failed = TRUE;
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK scene combine: setup failed, scene will not reach the screen");
				return;
			}
		}
	}

	//	R4's own dynamic quad for this element: clip-space corners with the
	//	noise tiling factor on the second coordinate set.
	const float comb_scale_X = float(Device.dwWidth) / float(TEX_jitter);
	const float comb_scale_Y = float(Device.dwHeight) / float(TEX_jitter);
	u32 comb_offset = 0;
	if (!scene_dbg)
	{
		FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_scene_combine.geom.stride(), comb_offset);
		pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, comb_scale_Y); pv++;
		pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
		pv->set(1.f, 1.f, 1.f, 1.f, 0u, comb_scale_X, comb_scale_Y); pv++;
		pv->set(1.f, -1.f, 1.f, 0.f, 0u, comb_scale_X, 0.f); pv++;
		RCache.Vertex.Unlock(4, g_scene_combine.geom.stride());
	}

	if (scene_dbg)
	{
		//	The visualiser's dbg_scene_depth mode SAMPLES rt_Depth (see
		//	scene_debug_init), while the staging above attached it to this scope
		//	as the depth-stencil. The backend has no read-only depth layout, so
		//	one image was both DEPTH_STENCIL_ATTACHMENT_OPTIMAL (attachment) and
		//	SHADER_READ_ONLY_OPTIMAL (descriptor) in the same pass, which
		//	validation reports as VUID-vkCmdDraw-imageLayout-00344. The pass
		//	neither tests nor writes depth/stencil (scene_debug_init's state
		//	disables all three), so drop the attachment: the image then rests in
		//	shader-read for this pass and the pipeline is keyed on no depth
		//	format. Visualiser frames only; the mounted combine below keeps
		//	rt_Depth attached for its stencil test.
		RCache.set_ZB(nullptr);
		RCache.set_States(g_scene_debug_state);
		RCache.set_VS(g_comp_vs);
		RCache.set_PS((ID3DPixelShader*)g_scene_debug_ps, "r5_scene_debug");
		RCache.set_Constants(&g_comp_table);
	}
	else
	{
		//	Geometry before the vertex body: the mounted entry declares a real
		//	input signature and the pipeline is built against the bound
		//	declaration.
		RCache.set_States(g_scene_combine.state);
		RCache.set_Geometry(g_scene_combine.geom);
		RCache.set_VS(g_scene_combine.vs);
		RCache.set_PS((ID3DPixelShader*)g_scene_combine.ps, "r5_scene_combine");
		RCache.set_Constants(&g_scene_combine.table);
	}


	//	The lighting terms, set by name AFTER set_Constants so they override
	//	whatever the generic standard binders resolved: the values below are
	//	this pass's own, and the debug arm's embedded table carries no binders
	//	at all. Every name here is a declaration in the resolved combine
	//	closure; a missed one leaves the previous pass's value live in the ring.
	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	//	Sun_dir is the direction the light travels, and the G-buffer normal is
	//	view-space, so negate into "towards the sun" and rotate into view.
	Fvector sun_v;
	Device.mView.transform_dir(sun_v, RImplementation.GetSunDirection());
	sun_v.invert();
	sun_v.normalize_safe();
	RCache.set_c("L_sun_dir_v", sun_v.x, sun_v.y, sun_v.z, 0.f);
	//	.w is 0: R4's separate sun-specular term (L_spec = u_diffuse2s of the colour) does not exist here: the
	//	winning corpus shades the sun through compute_lighting/Lit_BRDF, which produces one finished
	//	radiance with the specular lobe summed in, so nothing reads L_sun_color.w and it is uploaded as
	//	0 rather than left looking live. The roughpow input that still needs u_diffuse2s of the adapted
	//	sun colour rides in rain_params.z, ungated (see the DEVIATION note below). R4 parity: the
	//	combine's L_sun_color comes from the shared binder (Blender_Recorder_StandartBinding.cpp
	//	cl_sun0_color), which on R2+ uploads the RAW descriptor colour; the r2_sun_lumscale adaptation
	//	belongs to the adapted light (Light_DB.cpp) and reaches shaders only as Ldynamic_color. Scaling
	//	this constant too would make L_sun_color ~2.2x too bright. Raw here, matching the binder. The
	//	m_bSUN zero stays (R4's binder is ungated; a residual divergence only when the sun is off):
	//	zeroing the colour zeroes the whole sun term, so L_sun_dir_v above is left set. set_c is still
	//	called on the disabled path: skipping it leaves the previous pass's block live in the ring (a
	//	stale-ring bug, see r5_set_scene_shadow_constants).
	const float sun_x = RImplementation.m_bSUN ? E.sun_color.x : 0.f;
	const float sun_y = RImplementation.m_bSUN ? E.sun_color.y : 0.f;
	const float sun_z = RImplementation.m_bSUN ? E.sun_color.z : 0.f;
	RCache.set_c("L_sun_color", sun_x, sun_y, sun_z, 0.f);
	//	The moving cloud projection the sun term is modulated by. Shared with
	//	the sun accumulation, which needs the same matrix in the same frame.
	RCache.set_c("m_sunmask", r5_sun_clouds_xform(false));
	RCache.set_c("L_hemi_color", E.hemi_color.x, E.hemi_color.y, E.hemi_color.z, 0.f);
	//	R4's ambclr, verbatim: ambient is DOUBLED and floored at
	//	0.001 before the (lumscale_amb + nv lum_factor) multiplier
	//	(r4_rendertarget_phase_combine.cpp). Without the doubling ambient runs at
	//	HALF R4's.
	const float amb_k = ps_r2_sun_lumscale_amb + g_pGamePersistent->nv_shader_data.lum_factor;
	RCache.set_c("L_ambient",
	             _max(E.ambient.x * 2.f, 0.001f) * amb_k,
	             _max(E.ambient.y * 2.f, 0.001f) * amb_k,
	             _max(E.ambient.z * 2.f, 0.001f) * amb_k, 0.f);

	//	The sun AS A LIGHT, which is a different constant pair from the
	//	L_sun_color/L_sun_dir_v terms above: the resolved combine closure feeds
	//	Ldynamic_dir straight into plight_infinity, which negates it itself, so
	//	this is the direction the light TRAVELS - rotated into view space and
	//	normalized, never inverted. Inverting here lights the scene from below.
	//	Ldynamic_color carries the adapted sun colour with its u_diffuse2s
	//	specular in w, and is deliberately NOT gated on m_bSUN: w drives the
	//	BRDF's roughness exponent, which must hold its value on a sunless frame.
	const Fcolor sun_clr = RImplementation.GetSunColor();
	Fvector sun_dir_v;
	Device.mView.transform_dir(sun_dir_v, RImplementation.GetSunDirection());
	sun_dir_v.normalize();
	RCache.set_c("Ldynamic_dir", sun_dir_v.x, sun_dir_v.y, sun_dir_v.z, 0.f);
	RCache.set_c("Ldynamic_color", sun_clr.r, sun_clr.g, sun_clr.b,
	             u_diffuse2s(sun_clr.r, sun_clr.g, sun_clr.b));

	RCache.set_c("fog_color", E.fog_color.x, E.fog_color.y, E.fog_color.z, 0.f);
	//	R4's rain_params constant, set by name like the other lighting terms (x = rain density,
	//	y = accumulated wetness). The shared binder reaches the mounted table too, but this upload
	//	overrides it because x and z below are not what that binder computes, and a missing set here is
	//	the stale-ring failure class. x carries ps_ssfx_gloss_method's selection, not always raw
	//	density, and y carries wetness_factor. Neither has a shader consumer: the winning lmodel.h and
	//	hmodel.h never call calc_rain or terrain_apply_rain, so wetness reaches neither the direct nor
	//	the ambient response. They stay set as R4 declares them because .z shares the register and a
	//	partially uploaded float4 is the stale-ring bug.
	//	z is a deliberate C++ DEVIATION from R4: ES pbr_brdf.h's calc_rough builds its exponent as
	//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w), and in r3's combine_1.ps that channel is
	//	u_diffuse2s of the ADAPTED sun colour, uploaded with no sun-presence test
	//	(r4_rendertarget_phase_combine.cpp: L_clr from Lights.sun_adapted, L_spec = u_diffuse2s(L_clr),
	//	straight into sunclr.w). L_sun_color.w cannot serve as that input: it is zeroed when !m_bSUN
	//	because the same channel drives this shader's sun specular and must die with the sun, and
	//	reusing it would collapse roughpow to 0.5 on every sunless frame while DX11 holds its value
	//	(under the live SSFX gloss method u_diffuse2s does not read the colour at all, r2_types.h being
	//	a pure ps_ssfx_gloss_minmax / ps_ssfx_gloss_factor expression, so DX11's roughpow is identical
	//	day and night). So .z carries the ungated scalar: the same adapted-colour chain
	//	sun_x/sun_y/sun_z use above (E.sun_color * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color,
	//	Light_DB's adaptation) minus the m_bSUN ternary, fed through the same u_diffuse2s R4 calls. It
	//	is a separate channel rather than an edit to L_sun_color.w so the sun terms keep their gate. w
	//	remains free.
	const float rain_params_x = (ps_ssfx_gloss_method == 0)
	                                 ? E.rain_density
	                                 : g_pGamePersistent->Environment().wetness_factor;
	const float gloss_ungated = u_diffuse2s(
	    E.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	    E.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	    E.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z);
	RCache.set_c("rain_params", rain_params_x,
	             g_pGamePersistent->Environment().wetness_factor, gloss_ungated, 0.f);

	//	Same shape cl_fog_params records: (-n*r, n, f, r) with r = 1/(f-n), so
	//	the shader's saturate(depth*r - n*r) matches what the r3 shaders see.
	const float n = E.fog_near, f = E.fog_far;
	const float r = (f > n) ? 1.f / (f - n) : 0.f;
	RCache.set_c("fog_params", -n * r, n, f, r);

	//	These names are declarations in the resolved combine closure; their
	//	sources are console globals registered by xrRender_console.cpp. The
	//	standard binders supply them on the mounted arm, and this block still
	//	sets them so the debug arm's embedded table - which has no binders at
	//	all - sees the same values.
	extern Fvector4 ps_ssfx_il_setup1;
	extern float ps_ssfx_hud_hemi;
	RCache.set_c("ssfx_il_setup", ps_ssfx_il);
	RCache.set_c("ssfx_il_setup2", ps_ssfx_il_setup1);
	RCache.set_c("ssfx_hud_hemi", ps_ssfx_hud_hemi, 0.f, 0.f, 0.f);
	RCache.set_c("ssfx_fog", ps_ssfx_fog);
	//	The two SSFX vectors the winning BRDF itself reads: ssfx_lightsetup_1 is
	//	pbr_brdf_character.h's _ls (specular intensity / light-hue preservation, consumed by Lit_BRDF)
	//	and ssfx_florafixes_2 is common_brdf.h's SSS (scatter strength / sun-tint weight). Both are
	//	console globals with R4 standard binders that this blenderless pass never receives, so they are
	//	set by name here and by r5_set_accum_recon_constants for the accumulation passes (same
	//	helpers). Not optional: _ls treats an all-zero ssfx_lightsetup_1 as "unset" and falls back to
	//	(1, 1), a visibly different specular response from the shipped (0.35, 0.5).
	extern Fvector4 ps_ssfx_lightsetup_1;
	extern Fvector4 ps_ssfx_florafixes_2;
	RCache.set_c("ssfx_lightsetup_1", ps_ssfx_lightsetup_1);
	RCache.set_c("ssfx_florafixes_2", ps_ssfx_florafixes_2);
	//	One spare-channel runtime twin for the pinned combine arms. Both same-frame
	//	producer completions, their final targets, the HudMask target, and the
	//	live fog constant are required; otherwise the shader selects its exact
	//	legacy s_occ/radial-fog arm and never samples an absent descriptor.
	const bool winner_arms_active = !Device.m_SecondViewport.IsSVPFrame() &&
	                                RImplementation.o.ssfx_ao && ps_ssfx_ao.y > 0.f &&
	                                m_ssfxao_ready && rt_ssfx_temp &&
	                                RImplementation.o.ssfx_il && ps_ssfx_il.x > 0.f && ps_ssfx_il.y > 0.f &&
	                                m_ssfxil_ready && rt_ssfx_temp2 &&
	                                rt_MotionVectors && ps_ssfx_fog.x > 0.f;

	//	Checks an assumption the fog fixes rest on: if fog_far is far beyond the objects that turn
	//	white, they are only half-fogged and the fault is `lit` being too bright, not the fog blend
	//	target. Periodic, not one-shot: fog and sky colour track the weather, so a value printed at
	//	startup says nothing about a frame captured minutes later.
	static u32 fog_logged = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(fog_logged, 1000))
	{
		//	Wall-clock throttle, not a frame count, so the cadence does not depend on the framerate.
		auto fog_at = [&](float z) { return (z * r - n * r < 0.f) ? 0.f : ((z * r - n * r > 1.f) ? 1.f : z * r - n * r); };
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK fog: near %.1f far %.1f density %.3f | f(300m) %.2f f(575m) %.2f f(900m) %.2f",
		    n, f, E.fog_density, fog_at(300.f), fog_at(575.f), fog_at(900.f));
		//	Same fields the R4 -dxdebug line carries, so one grep compares the two renderers.
		//	'cubes-prerepoint' on purpose: this runs before the g_env0/g_env1 repoint further down, so it
		//	reads what the previous frame's repoint left, not this frame's. The authoritative signal is the
		//	'VK composite: env=... mixer_env=...' line below the repoint, which also splits mixer-source
		//	from renderer-repoint state; this one exists to correlate against the ambient colour pushed
		//	this same tick.
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK ambient: env_color %.3f %.3f %.3f w %.3f | cubes-prerepoint %s %s | lumscale_hemi %.2f",
		    (E.hemi_color.x * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
		    (E.hemi_color.y * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
		    (E.hemi_color.z * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi, E.weight,
		    (g_env0 && g_env0->surface_get_raw()) ? "bound" : "MISSING",
		    (g_env1 && g_env1->surface_get_raw()) ? "bound" : "MISSING",
		    ps_r2_sun_lumscale_hemi);
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK fog: fog_color %.3f %.3f %.3f, sun %.3f %.3f %.3f, hemi %.3f %.3f %.3f, exposure %.2f",
		    E.fog_color.x, E.fog_color.y, E.fog_color.z,
		    E.sun_color.x, E.sun_color.y, E.sun_color.z,
		    E.hemi_color.x, E.hemi_color.y, E.hemi_color.z, ps_r2_tonemap_middlegray);
		//	The two ambient inputs the lines above do not cover: L_ambient AFTER amb_k (the value the
		//	shader reads; the 'VK water-env:' line below prints E.ambient raw for R4-record parity) and
		//	Ldynamic_color/dir as THIS pass uploads them. Ldynamic_color's stand-in test is "all-zero":
		//	GetSunColor() returns Fcolor(0,0,0,0) when Environment().CurrentEnv is null or records no sun
		//	colour, the same zero a genuinely absent/occluded sun produces, so a zero is reported as 'zero
		//	(no sun or environment gap - ambiguous)'. combine_1.ps uses Ldynamic_color/Ldynamic_dir only
		//	inside `#ifdef USE_R2_STATIC_SUN`, which the resolved combine variant does not define, so this
		//	upload is dead for the pixel that reaches the screen (accum_sun.ps's own Ldynamic_color/dir
		//	upload, in r5_set_scene_shadow_constants and the sun-accumulation call sites, lights the sun
		//	term). It is printed so a reader comparing against R4's identical dead upload
		//	(r4_rendertarget_phase_combine.cpp's sunclr/sundir) sees the same zero-or-not verdict on both
		//	sides.
		const bool ldyn_stand_in = sun_clr.r <= 0.f && sun_clr.g <= 0.f && sun_clr.b <= 0.f;
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK ambient2: L_ambient(resolved) %.3f %.3f %.3f amb_k %.3f | Ldynamic_color %.3f %.3f %.3f w %.3f (%s) | "
		    "Ldynamic_dir %.3f %.3f %.3f | combine_1.ps consumer: dead (USE_R2_STATIC_SUN not defined)",
		    _max(E.ambient.x * 2.f, 0.001f) * amb_k, _max(E.ambient.y * 2.f, 0.001f) * amb_k,
		    _max(E.ambient.z * 2.f, 0.001f) * amb_k, amb_k,
		    sun_clr.r, sun_clr.g, sun_clr.b, u_diffuse2s(sun_clr.r, sun_clr.g, sun_clr.b),
		    ldyn_stand_in ? "zero (no sun or environment gap - ambiguous)" : "real",
		    sun_dir_v.x, sun_dir_v.y, sun_dir_v.z);
	}

	//	R4 pair: CRender::render_forward's "R4 water-env:" record (r4_R_render.cpp): same fields,
	//	order, units and 1 Hz cadence, so one grep lines the two renderers up. The RAW mixer values,
	//	pre-lumscale, as R4 prints them: the record compares the weather each renderer was handed, not
	//	each renderer's scaling chain. `n`/`f` are this pass's fog_near/fog_far, R4's
	//	mixer->fog_near/fog_far. `fog_plane n/a` is literal in both. Unconditional once per second
	//	rather than change-filtered: a suppressed R5 line beside a printed R4 one reads as "the pass
	//	did not run", which this record exists to rule out.
	static u32 water_env_logged = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(water_env_logged, 1000))
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK water-env: wi %.4f | L_amb (%.3f %.3f %.3f) | L_sun (%.3f %.3f %.3f) | sundir (%.3f %.3f %.3f) | fog_c (%.3f %.3f %.3f) | fog_p (%.3f %.3f %.3f %.3f) | L_hemi (%.3f %.3f %.3f) | fog_plane n/a",
		    E.m_fWaterIntensity,
		    E.ambient.x, E.ambient.y, E.ambient.z,
		    E.sun_color.x, E.sun_color.y, E.sun_color.z,
		    E.sun_dir.x, E.sun_dir.y, E.sun_dir.z,
		    E.fog_color.x, E.fog_color.y, E.fog_color.z,
		    n, f, E.fog_density, 0.f,
		    E.hemi_color.x, E.hemi_color.y, E.hemi_color.z);


	//	The cube tint, verbatim from r4_rendertarget_phase_combine.cpp:
	//	hemi_color doubled, then doubled again by the hemi lumscale, with the
	//	weather blend weight in w. The shader squares the product, which is
	//	why these factors look large on their own.
	RCache.set_c("env_color",
	    (E.hemi_color.x * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
	    (E.hemi_color.y * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
	    (E.hemi_color.z * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
	    E.weight);
	//	Distortion strength in UV, zero when nothing distortive drew. 0.05 is the shipped
	//	r3/common_defines.h def_distort. Read only by the composite's R5_NO_BLOOM arm: the normal path
	//	applies distortion in the mounted final element, which compiles the distortion define in. This
	//	arm is the fallback when the bloom set fails.
	RCache.set_c("c_distort", RImplementation.m_distort_active ? 0.05f : 0.f, 0.f, 0.f, 0.f);

	//	The diagnostic's own selector and the engine-owned globals any mounted
	//	G-buffer consumer needs. This pass has no blender, so no standard binder
	//	ever fires for it, and the resolved decode reads all three: an unset name
	//	leaves the previous pass's block live in the ring rather than reading
	//	zero. Uploaded by name and unconditionally - a name the resolved closure
	//	does not declare costs nothing, and which names it declares is the
	//	closure's decision, not this call site's.
	if (scene_dbg)
	{
		//	X is the mode; y tells the occlusion mode which producer is live,
		//	the same condition the mounted combine's own arm selection uses.
		RCache.set_c("dbg_params", float(r__vkdebug_gbuffer),
		             winner_arms_active ? 1.f : 0.f, 0.f, 0.f);
		const float dbg_sw = float(Device.dwWidth), dbg_sh = float(Device.dwHeight);
		RCache.set_c("screen_res", dbg_sw, dbg_sh, 1.f / dbg_sw, 1.f / dbg_sh);
		//	R4's binder_pos_decompress_params formula (r4.cpp/r5.cpp
		//	cl_pos_decompress_params), NOT 1.f/mProject._22: build_projection_HAT
		//	(_matrix.h) sets _22 = +cot(fovY/2), the exact negation of R4's
		//	VertTan = -tan(fovY/2), and the positive sign would mirror gbd.P.xy for
		//	every read. This copy feeds only the visualiser, not the mounted
		//	combine.
		const float dbg_vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
		const float dbg_horz_tan = -dbg_vert_tan / Device.fASPECT;
		RCache.set_c("pos_decompression_params", dbg_horz_tan, dbg_vert_tan,
		             (2.f * dbg_horz_tan) / dbg_sw, (2.f * dbg_vert_tan) / dbg_sh);
		//	This renderer never jitters the render projection, so the offset is
		//	zero and only the trailing control channels carry a value.
		RCache.set_c("ssfx_jitter", 0.f, 0.f, ps_ssfx_taa.x, ps_ssfx_taa.w);
	}

	r5_set_scene_shadow_constants(SmapCascadeSize(0), rt_smap, m_smap_minmax_generated);
	//	The cube aliases own no surface of their own. The weather mixer holds the blended sky cubes and
	//	swaps them as the weather moves, so the surfaces are re-pointed every frame, as R4 does with
	//	t_envmap_0/1 in its combine; a surface captured at init goes stale on the next blend. Left
	//	unset, both slots resolve to the 1x1 black fallback, every ambient sample reads zero, and all
	//	lit geometry turns black while the sky (a separate layer) still looks correct: a whole-frame
	//	failure that presents as a lighting bug.
	//	Diagnostics split mixer-source from renderer-repoint state: only the 'VK ambient...
	//	cubes-prerepoint' line far above reads g_env0/g_env1 before this repoint (labelled,
	//	non-authoritative). The envcube self-check block below runs AFTER the repoint, so its
	//	img/view/DIFFERS-vs-same fields reflect this frame. dbg_mixer_e0/e1 (and their AND,
	//	dbg_env_bound) are the mixer's own sky_r_textures_env surfaces, read fresh before surface_set:
	//	the 'mixer_env' of the composite log below; the post-repoint g_env0/g_env1 state is read inline
	//	at that log call and labelled 'env'. Together they discriminate: mixer bound with g_env MISSING
	//	pins the renderer-side repoint (surface_set below) as broken; mixer MISSING pins the weather
	//	mixer (CEnvDescriptor::sky_texture_env / dxEnvDescriptorMixerRender::lerp,
	//	dxEnvironmentRender.cpp) as never having had a real cube to hand over.
	bool dbg_env_bound = false;
	bool dbg_mixer_e0 = false, dbg_mixer_e1 = false;
	if (E.m_pDescriptorMixer)
	{
		dxEnvDescriptorMixerRender& mixer =
		    *(dxEnvDescriptorMixerRender*)(&*E.m_pDescriptorMixer);
		//	Owned here: the aliases outlive any other creator, and the
		//	reflection pass that reads them takes whatever this repoint leaves.
		if (!g_env0)
			g_env0.create(r2_T_envs0);
		if (!g_env1)
			g_env1.create(r2_T_envs1);
		ID3DBaseTexture* e0 = mixer.sky_r_textures_env[0].second->surface_get();
		ID3DBaseTexture* e1 = mixer.sky_r_textures_env[1].second->surface_get();
		dbg_mixer_e0 = (e0 != nullptr);
		dbg_mixer_e1 = (e1 != nullptr);
		dbg_env_bound = dbg_mixer_e0 && dbg_mixer_e1;
		g_env0->surface_set(e0);
		g_env1->surface_set(e1);
		//	surface_get AddRefs on R5 as on D3D, so the caller owes a release. Spelled through the registry
		//	rather than _RELEASE because a Vulkan image is an opaque handle with no Release method.
		//	Omitting it leaks two image references per composited frame, so the sky cubes never reach zero
		//	on unload.
		TexturesVK.Release(e0);
		TexturesVK.Release(e1);
	}
	//	The env-cube state both consumer paths bind, dumped together so a defect report pins the blame
	//	in one place. The composite samples env_s0/env_s1 along the world normal (upper hemisphere
	//	only); water.ps samples the same cubes along the reflection vector, which at grazing incidence
	//	lands in the cube's lower hemisphere. The sampler and the view are what this renderer
	//	controls; the cube content is the loader's. Wall-clock throttled like the lines above. After
	//	the g_env0/g_env1 repoint, so 'img'/'view' are this frame's state; the identity check against
	//	the mixer's own textures is the self-check, and DIFFERS means the slot is not reading the
	//	weather cube at all.
	static u32 envcube_logged = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(envcube_logged, 1000))
	{
		auto addr_name = [](u32 mode) -> LPCSTR
		{
			switch (mode)
			{
			case 1: return "wrap";
			case 2: return "mirror";
			case 3: return "clamp";
			case 4: return "border";
			case 5: return "mirror_once";
			default: return "?";
			}
		};
		//	Each row resolves its own sampler slot from its own constants. The slot that filters a texture
		//	is the SAMPLER constant's reflected index (the draw path looks samplers up by sampler constant,
		//	vkDraw.cpp find_sampler, never by texture constant), so the state printed is the one the draw
		//	path binds. The texture constant's index rides along as provenance, and a row whose constant is
		//	missing prints slot-unknown rather than a number belonging to a different constant.
		auto dump_slot = [&](LPCSTR row, const ref_texture& tex, const ref_texture& mixer_tex,
		                     const vkState* st, R_constant_table* ct,
		                     LPCSTR sampler_name, LPCSTR tex_name)
		{
			CTexture* t = tex._get();
			CTexture* m = mixer_tex._get();
			const VkImage img = t ? (VkImage)t->surface_get_raw() : VK_NULL_HANDLE;
			const VkImage mimg = m ? (VkImage)m->surface_get_raw() : VK_NULL_HANDLE;
			u32 w = 0, h = 0, mips = 0;
			const BOOL known = TexturesVK.DescOf(img, w, h, mips);
			u32 sampler_slot = u32(-1);
			u32 tex_slot = u32(-1);
			if (ct)
			{
				if (const R_constant* S = ct->get(sampler_name))
					sampler_slot = u32(S->samp.index);
				if (const R_constant* T = ct->get(tex_name))
					tex_slot = u32(T->samp.index);
			}
			VK_SamplerDesc sd;
			char sdesc[128];
			if (u32(-1) == sampler_slot)
				xr_strcpy(sdesc, "slot-unknown");
			else if (!st)
				xr_strcpy(sdesc, "no-state");
			else if (sampler_slot >= R5_MAX_SAMPLER_SLOTS ||
			         !SamplerCacheVK.Find(st->samplers[R5_SS_PIXEL][sampler_slot], sd))
				xr_strcpy(sdesc, "no-sampler");
			else
				xr_sprintf(sdesc, sizeof(sdesc), "filter 0x%02X aniso %u lod %g..%g addr %s/%s/%s",
				           sd.filter, sd.maxAnisotropy, sd.minLod, sd.maxLod,
				           addr_name(sd.addressU), addr_name(sd.addressV), addr_name(sd.addressW));
			char ts[16], ss[16];
			if (u32(-1) == tex_slot)
				xr_strcpy(ts, "?");
			else
				xr_sprintf(ts, sizeof(ts), "%u", tex_slot);
			if (u32(-1) == sampler_slot)
				xr_strcpy(ss, "?");
			else
				xr_sprintf(ss, sizeof(ss), "%u", sampler_slot);
			RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK envcube: %s '%s' img %p %ux%u mips %u %s view %p | mixer %p %s | "
			    "tex '%s' t%s smp '%s' t%s %s",
			    row, t ? t->cName.c_str() : "?", (void*)img, w, h, mips,
			    known ? "reg" : "unknown", (void*)TexturesVK.View(img),
			    (void*)mimg, (img == mimg) ? "same" : "DIFFERS",
			    tex_name, ts, sampler_name, ss, sdesc);
		};
		//	What the pass actually bound at a constant's slot, so a row can
		//	compare the bound cube against the mixer's own texture.
		auto bound_tex = [](const SPass* P, u32 slot) -> ref_texture
		{
			if (P && P->T._get())
				for (const auto& pr : *P->T)
					if (pr.first == slot)
						return pr.second;
			return ref_texture();
		};
		//	The mounted combine's env_s0/env_s1 fetches use smp_base; the state at the SAMPLER constant's
		//	slot is what filters them at draw time.
		//	The water pass samples its cubes through the same env_s0/env_s1 texture objects the composite
		//	does (screenspace_common.h's calc_envmap, water.ps's only env read) with its own smp_base
		//	sampler; there is no separate "s_env0"/"s_env1" declaration in the shader corpus, so a lookup
		//	under that name always misses. The first live surface's element carries both. m_water is still
		//	populated at this point in the frame (the walk clears it next frame); when it is empty
		//	water_ct stays null, which dump_slot's `if (ct)` guard reports as 'slot-unknown' (both slots
		//	stay u32(-1)), distinct from dump_slot's own 'no-state' case (a resolved sampler slot with no
		//	vkState to look it up in). The census line below makes explicit which happened.
		const SPass* water_pass = nullptr;
		R_constant_table* water_ct = nullptr;
		const vkState* water_state = nullptr;
		if (!RImplementation.m_water.empty())
		{
			const ShaderElement* e = RImplementation.m_water[0].e;
			if (e && !e->passes.empty())
			{
				water_pass = e->passes[0]._get();
				water_ct = water_pass->constants._get();
				//	SPass::state is the shared SState wrapper; the vkState
				//	inside is what the draw path keys the sampler slots on.
				const SState* ss = water_pass->state._get();
				if (ss)
					water_state = (const vkState*)ss->state;
			}
		}
		//	Direct census of the water gate itself: the two rows below only resolve a slot when water_ct is
		//	non-null, which depends on m_water being non-empty. m_water is filled exclusively by
		//	CRender::render_scene_static's flat walk, gated on `E->flags.isWater && o.ssfx_water`, and
		//	o.ssfx_water is an install-time detection of whether the winning shader corpus ships
		//	r3/ssfx_water.ps, not a runtime toggle. With that module absent (or no water in view this
		//	throttled tick) water draws through the ordinary forward list and m_water stays empty, which
		//	without this line is indistinguishable from a lookup failure: both rows would print '?' /
		//	slot-unknown either way.
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK envcube: water gate m_water=%u pass=%s ct=%s state=%s",
		    u32(RImplementation.m_water.size()), water_pass ? "yes" : "no",
		    water_ct ? "yes" : "no", water_state ? "yes" : "no");
		if (E.m_pDescriptorMixer)
		{
			dxEnvDescriptorMixerRender& mixer =
			    *(dxEnvDescriptorMixerRender*)(&*E.m_pDescriptorMixer);
			//	The pass that actually samples the cubes is the mounted combine,
			//	through its own sampler and its own aliases - the diagnostic table
			//	declares neither, so reading it here would print unknown forever.
			dump_slot("env_s0", g_scene_env0, mixer.sky_r_textures_env[0].second,
			          g_scene_combine.state, &g_scene_combine.table, "smp_base", "env_s0");
			dump_slot("env_s1", g_scene_env1, mixer.sky_r_textures_env[1].second,
			          g_scene_combine.state, &g_scene_combine.table, "smp_base", "env_s1");
			//	The water rows check the cubes the water pass actually bound, not $user$sky0. With the mounted
			//	ssfx_water.ps the reflection carries no env_s0/env_s1 (it reflects via
			//	s_water_ssr/s_water_ssr_noblur), a designed absence whose rows would print all-'?'. Rows are
			//	emitted only when the water table reflects env_s0 (legacy water.ps corpora); otherwise a
			//	one-time note replaces the per-tick noise.
			const R_constant* wc0 = water_ct ? water_ct->get("env_s0") : nullptr;
			const R_constant* wc1 = water_ct ? water_ct->get("env_s1") : nullptr;
			if (wc0 || wc1)
			{
				ref_texture we0, we1;
				if (wc0) we0 = bound_tex(water_pass, u32(wc0->samp.index));
				if (wc1) we1 = bound_tex(water_pass, u32(wc1->samp.index));
				dump_slot("water env_s0", we0, mixer.sky_r_textures_env[0].second,
				          water_state, water_ct, "smp_base", "env_s0");
				dump_slot("water env_s1", we1, mixer.sky_r_textures_env[1].second,
				          water_state, water_ct, "smp_base", "env_s1");
			}
			else if (water_ct)
			{
				static bool s_water_env_na_logged = false;
				if (!s_water_env_na_logged)
				{
					s_water_env_na_logged = true;
					RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
					    "VK envcube: water env rows n/a - mounted water shader reflects no env_s0/env_s1 (SSFX water uses SSR reflections)");
				}
			}
		}
	}

	//	[m_lum_cur ^ 1], NOT [m_lum_cur]: the slot phase_frame_begin pointed t_LUM_dest at, so the sky
	//	and the geometry are exposed by the same scale. Reading the other entry would leave the sky one
	//	adaptation step behind the geometry it fogs into, and the fog blend would converge geometry
	//	onto a differently exposed destination: a horizon seam that breathes with the adaptation.
	//	phase_luminance writes [m_lum_cur] later this frame (it runs from phase_bloom, after this pass,
	//	because it meters this pass's own output) and flips the parity as its last act, so next frame
	//	both readers land on what it just wrote. R4's arrangement: sky2.vs and combine_1 read one
	//	scale, and the luminance chain that produces the next one runs downstream of both.
	//	Debug runs only (RenderDebug::Enabled()), throttled to ~1/s. It separates the independent ways
	//	this pass can emit a black lit frame while forward-drawn layers survive: env=0 both cube
	//	aliases (g_env0/g_env1, what the composite and water shaders sample) fell back to the 1x1 black
	//	texture AFTER this frame's repoint, so every ambient sample reads zero. mixer_env=0 the weather
	//	mixer had no real cube to hand over this frame (content/load order, not this renderer).
	//	mixer_env=1 with env=0 pins the repoint (surface_set above) as the failure. lum=0 the metered
	//	scale is dead and the shader is on the fallback exposure (adaptation lost, not blackness by
	//	itself). smask=0 no sun cascade drew, so scene_shadow shadows everything. One dark frame is
	//	consistent with any of them and each has a different fix.
	if (RenderDebug::Enabled())
	{
		static u32 last_composite_probe = 0;
		if (RenderDebug::Throttled(last_composite_probe, 1000))
			RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK composite: env=%d (g_env0=%s g_env1=%s) mixer_env=%d (e0=%s e1=%s) | lum=%d | mid=%.3f | smask=0x%x | gbuf=%d",
			    ((g_env0 && g_env0->surface_get_raw()) && (g_env1 && g_env1->surface_get_raw())) ? 1 : 0,
			    (g_env0 && g_env0->surface_get_raw()) ? "bound" : "MISSING",
			    (g_env1 && g_env1->surface_get_raw()) ? "bound" : "MISSING",
			    dbg_env_bound ? 1 : 0,
			    dbg_mixer_e0 ? "bound" : "MISSING", dbg_mixer_e1 ? "bound" : "MISSING",
			    m_lum_ready ? 1 : 0, ps_r2_tonemap_middlegray,
			    RImplementation.m_smap_active_mask, r__vkdebug_gbuffer);
	}

	//	The exposure entry the mounted arm reads; the diagnostic has its own
	//	single list and no parity to pick.
	if (scene_dbg)
	{
		RCache.set_Textures(g_scene_debug_tex);
		//	The diagnostic body draws the vertex-id fullscreen triangle it was
		//	written for; it declares no vertex input.
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	}
	else
	{
		RCache.set_Textures(g_scene_combine.tex[m_lum_cur ^ 1]);
		//	R4's own indexed call over the quad locked above.
		RCache.Render(D3DPT_TRIANGLELIST, comb_offset, 0, 4, 0, 2);
	}
}

//////////////////////////////////////////////////////////////////////////
//	The forward pass draws AFTER the composite, into the image the composite just tonemapped:
//	rt_scene while the bloom set is alive, the swapchain otherwise (R4's forward block binds
//	rt_Generic_0, r4_rendertarget_phase_combine.cpp). rt_Depth stays attached so the scene still
//	occludes the blended geometry: the base pass wrote it, nothing has cleared or rewritten it
//	since, and the scope switch re-attaches it with a LOAD op. The scope change happens at the
//	first forward draw, not here: set_RT and set_ZB only stage the bindings, and
//	RenderScopeVK::Set is what ends the swapchain scope, moves rt_Depth back to an attachment and
//	reopens on the swapchain with the depth attached.
void CRenderTarget::phase_forward_begin(BOOL with_heat)
{
	if (!Valid())
		return;
	//	The LDR image the composite just wrote: rt_scene when the bloom set is alive (R4 binds
	//	rt_Generic_0 here and its bloom source never sees render_forward), this frame's active target
	//	otherwise. FrameLoopVK.ActiveColorView() rather than a raw HWVK.swapchain_views[image_index],
	//	so a presentation-suppressed frame (m_bloom_ok false, e.g. the SVP/PDA scope-camera path)
	//	forwards into the offscreen final-frame target it opened its scope on, not into a swapchain
	//	image it never acquired.
	ID3DRenderTargetView* const rt0 = m_bloom_ok
	                     ? rt_scene->pRT
	                     : (ID3DRenderTargetView*)FrameLoopVK.ActiveColorView();
	//	Slot 2, not r5_set_single_RT: R4's forward/rain bind is u_setrt(rt_Generic_0, 0,
	//	rt_ssfx_motion_vectors, HW.pBaseZB), a 3-attachment forward set with slot 1 unused, not the
	//	4-attachment G-buffer layout phase_scene_begin uses (rt_MotionVectors at slot 3 there). The
	//	rain draw's pixel shader (effects_rain.ps) writes velocity/mask into SV_Target2 (N0.w); this is
	//	that destination. LOAD, not CLEAR (no ClearNextOpen), so phase_scene_begin's motion vectors
	//	survive into this scope. VK_RenderScope::Set preserves slot indices, which keeps SV_Target2
	//	landing at index 2. With with_heat FALSE (the water draw) the null slot-1 hole is core-legal
	//	without VK_EXT_dynamic_rendering_unused_attachments only because NULL-ness and pipeline
	//	formats stay paired: the hole keeps VK_FORMAT_UNDEFINED in the scope's format array, the PSO
	//	key carries all four per-index formats, and vkPipeline zeroes the hole's blend write mask (see
	//	VK_RenderScope::Set for the VUID-family rationale).
	//	Slot 1: rt_Heat for the forward set (R4 u_setrt(rt_Generic_0, rt_Heat, rt_ssfx_motion_vectors,
	//	HW.pBaseZB)), LOAD like the others so the G-buffer's heat mask survives; a hot emitter's
	//	SV_Target1 lands in it.
	RCache.set_RT(rt0, 0);
	RCache.set_RT(with_heat ? rt_Heat->pRT : nullptr, 1);
	RCache.set_RT(rt_MotionVectors->pRT, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB_Read(rt_Depth->pZRT);

	static bool motion_attachment_logged = false;
	if (!motion_attachment_logged)
	{
		motion_attachment_logged = true;
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK forward: motion-vectors bound as colour attachment 2 (LOAD, slot indices preserved)");
	}
}

//////////////////////////////////////////////////////////////////////////
//	The bloom chain init: three MOUNTED pixel shaders, their ring streams, states and lists. Fails
//	as a unit (a half-ready chain would blur one axis only) and the failure costs bloom alone:
//	phase_combine_final's no-bloom list keeps the frame.
//
//	Mounted bodies: r3\bloom_build.ps, r3\bloom_filter.ps and r3\bloom_filter_f.ps, with both
//	VERTEX halves mounted too: blender_bloom_build.cpp names stub_notransform_build for cases 0/3/4
//	(build and the two fast filters) and stub_notransform_filter for cases 1/2 (the separable
//	gauss), fed by R4's own v_build/v_filter dynamic quads. An engine-written ring adapter VS is
//	not an acceptable stand-in even when its arithmetic matches; see the R4 bloom/luminance
//	vertex-streams block above.
BOOL CRenderTarget::composite_bloom_init()
{
	if (!r5_bloom_geom_ensure())
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	One compile of each stub PER PASS, handles passed by reference so a re-init recycles pool slots
	//	(the vertex reflection, screen_res here, must land in THIS pass's table because
	//	R_constants::set dispatches on RC_dest_vertex; see r5_corpus_vs).
	struct BloomStage { SVS** vs; VkShaderModule* ps; R_constant_table* table;
	                    LPCSTR vs_name; LPCSTR ps_name; LPCSTR dbg; };
	const BloomStage stages[3] = {
		{&g_bloom_build_vs, &g_bloom_build_ps, &g_bloom_build_table,
		 "stub_notransform_build", "bloom_build", "r5_bloom_build"},
		{&g_bloom_filter_vs, &g_bloom_filter_ps, &g_bloom_filter_table,
		 "stub_notransform_filter", "bloom_filter", "r5_bloom_filter"},
		{&g_bloom_fast_vs, &g_bloom_fast_ps, &g_bloom_fast_table,
		 "stub_notransform_build", "bloom_filter_f", "r5_bloom_fast"},
	};
	for (const BloomStage& s : stages)
	{
		*s.vs = r5_corpus_vs(s.vs_name, s.dbg, *s.table, *s.vs);
		if (!*s.vs)
			return FALSE;
		*s.ps = r5_pp_corpus_compile(s.ps_name, *s.table, s.dbg);
		if (VK_NULL_HANDLE == *s.ps)
			return FALSE;
	}

	//	BUILD DOES NOT BLEND. blender_bloom_build.cpp case 0 reads r_Pass(... FALSE /*fog*/,
	//	FALSE /*ztest*/, FALSE /*zwrite*/, FALSE /*ABlend*/, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA):
	//	the sixth positional is the blend enable and it is FALSE, which leaves those two factors inert.
	//	Blending here would accumulate the chain head over its own previous contents and make bloom
	//	hotter and laggier than DX11's. f_bloom_factor still rides b_params.w as R4 sends it. All
	//	three are the plain no-blend fixed-function recipe, and r5_pp_prog_samplers programs each
	//	reflected bank sampler at its own slot with R4's semantics (smp_rtlinear = LINEAR/CLAMP).
	if (!r5_pp_fixed_function_state(g_bloom_build_table, "smp_rtlinear", g_bloom_build_state) ||
	    !r5_pp_fixed_function_state(g_bloom_filter_table, "smp_rtlinear", g_bloom_filter_state) ||
	    !r5_pp_fixed_function_state(g_bloom_fast_table, "smp_rtlinear", g_bloom_fast_state))
		return FALSE;
	if (!g_bloom_build_state || !g_bloom_filter_state || !g_bloom_fast_state)
		return FALSE;

	auto bind_rt = [](R_constant_table& table, STextureList*& list, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = table.get(name);
		if (!C)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK bloom: '%s' missing from reflection", name);
			return FALSE;
		}
		if (!list)
			list = xr_new<STextureList>();
		list->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	//	Build reads the high image; the filters ping-pong the chain. The fast pair names its chain read
	//	s_image (R4's name).
	if (!bind_rt(g_bloom_build_table, g_bloom_build_tex, "s_image", rt_bloom_src))
		return FALSE;
	if (!bind_rt(g_bloom_filter_table, g_bloom_filter_tex[0], "s_bloom", rt_bloom_1) ||
	    !bind_rt(g_bloom_filter_table, g_bloom_filter_tex[1], "s_bloom", rt_bloom_2))
		return FALSE;
	if (!bind_rt(g_bloom_fast_table, g_bloom_fast_tex[0], "s_image", rt_bloom_1) ||
	    !bind_rt(g_bloom_fast_table, g_bloom_fast_tex[1], "s_image", rt_bloom_2))
		return FALSE;

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK bloom: chain ready");
	return TRUE;
}


//	R4's phase_bloom, pass for pass. Skipped in the visualiser so a debug
//	frame neither blooms nor leaves residue in the chain the next real frame
//	would blend against.
void CRenderTarget::phase_bloom()
{
	if (!Valid() || !m_bloom_ok || r__vkdebug_gbuffer)
		return;
	if (!m_bloomchain_ready)
	{
		if (m_bloomchain_failed)
			return;
		m_bloomchain_ready = composite_bloom_init();
		if (!m_bloomchain_ready)
		{
			m_bloomchain_failed = TRUE;
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK bloom: setup failed, bloom disabled");
			return;
		}
	}

	//	R4's temporal weight, updated exactly as r4_rendertarget_phase_bloom.cpp
	//	does before the build (the shader consumes it through the blend factor
	//	the alpha carries, not through b_params.w - also exactly R4).
	f_bloom_factor = .9f * f_bloom_factor + .1f * ps_r2_ls_bloom_speed * Device.fTimeDelta;
	const float s = ps_r2_ls_bloom_threshold;

	if (!g_bloom_build_vs || !g_bloom_filter_vs || !g_bloom_fast_vs || !g_bloom_geom_ready)
		return;

	//	R4 uses EPS here, not 0 - r4_rendertarget_phase_bloom.cpp writes
	//	`pv->p.set(EPS, float(th + EPS), EPS, 1.f)`. phase_luminance uses 0.
	//	Both are carried literally rather than normalised.
	u32 Offset = 0;

	//	Build: the high image bright-passed into the chain head, mounted
	//	bloom_build.ps over mounted stub_notransform_build.vs over R4's v_build
	//	quad. Ring is r4_rendertarget_phase_bloom.cpp verbatim - a 2x2 ring
	//	whose radius is one SOURCE texel scaled per axis by the half-
	//	resolution-to-bloom-target ratio, centred half a source texel in. Note
	//	the ring is in SOURCE (screen) units while the quad is in DESTINATION
	//	(bloom target) pixels; that asymmetry is R4's, and it is why
	//	r5_bloom_stream_res takes the destination extent while the ring divides
	//	by the device extent.
	{
		const float dw = float(Device.dwWidth), dh = float(Device.dwHeight);
		const float tw = float(BLOOM_size_X), th = float(BLOOM_size_Y);
		const Fvector2 one = {(1.f / dw) * ((dw * 0.5f) / tw), (1.f / dh) * ((dh * 0.5f) / th)};
		const Fvector2 half = {0.5f / dw, 0.5f / dh};
		const Fvector2 a0 = {half.x, half.y};
		const Fvector2 a1 = {half.x + one.x, half.y};
		const Fvector2 a2 = {half.x, half.y + one.y};
		const Fvector2 a3 = {half.x + one.x, half.y + one.y};
		r5_fill_build_quad(tw, th, EPS, a0, a1, a2, a3, Offset);

		r5_set_single_RT(rt_bloom_1->pRT, nullptr);
		RCache.set_States(g_bloom_build_state);
		RCache.set_Geometry(g_bloom_build_geom);
		RCache.set_VS(g_bloom_build_vs);
		RCache.set_PS((ID3DPixelShader*)g_bloom_build_ps, "r5_bloom_build");
		RCache.set_Constants(&g_bloom_build_table);
		RCache.set_Textures(g_bloom_build_tex);
		RCache.set_c("b_params", s, s, s, f_bloom_factor);
		r5_bloom_stream_res(tw, th);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	R4's slot (r4_rendertarget_phase_bloom.cpp, "// Capture luminance values"): immediately after
	//	the build draw, ahead of the filters. It must be HERE: the meter reads rt_bloom_1, and the
	//	filter passes below overwrite that target with the blurred chain; metering the blur would meter
	//	a low-passed frame, close on the average but wrong on the small bright highlights adaptation
	//	exists to react to.
	//
	//	Its own census slot (R5P_lum in r5.h), not folded into bloom's: it is three more full pipeline
	//	setups plus a 256x256 -> 64 -> 8 -> 1 reduction that runs every frame whatever the scene
	//	holds, which is the cost shape the census exists to name. R5_PHASE nests, so bloom's slot has
	//	this subtracted out.
	{
		R5_PHASE(R5P_lum);
		phase_luminance();
	}

	//	R4's SSFX early return (`phase_luminance(); if (o.ssfx_bloom) return;`): the legacy
	//	FASTBLOOM/slow-gauss filters below never run when SSFX bloom owns the effect. R5's final
	//	combine still samples rt_bloom_1 (g_final_naa tex/tex_nb), so the return is required: the
	//	legacy filter's blurred result would overwrite rt_bloom_1 AFTER the ssfxbloom build/combine
	//	chain produced its pyramid, and the final composite would pick up the legacy output instead of
	//	SSFX's.
	if (RImplementation.o.ssfx_bloom)
		return;

	const float bw = float(BLOOM_size_X), bh = float(BLOOM_size_Y);

	if (ps_r2_ls_flags.test(R2FLAG_FASTBLOOM))
	{
		//	FAST FILTER, mounted bloom_filter_f.ps over mounted
		//	stub_notransform_build.vs: a four-corner box at +-kernel_b texels
		//	around the half-texel centre. Ring is
		//	r4_rendertarget_phase_bloom.cpp verbatim - note R4 scales the
		//	VERTICAL radius by 1/_h, i.e. by the bloom target's own aspect, NOT
		//	by the screen's (a Device-aspect scale would be a different kernel on
		//	any non-square target).
		//	R4 fills the quad ONCE and draws it twice - the ring does not
		//	depend on the pass - so the fill sits outside the loop here too and
		//	both draws share one Offset.
		const float ddw = (1.f / bw) * ps_r2_ls_bloom_kernel_b;
		const float ddh = (1.f / bh) * ps_r2_ls_bloom_kernel_b;
		const Fvector2 p0 = {0.5f / bw, 0.5f / bh};
		const Fvector2 a0 = {p0.x - ddw, p0.y - ddh};
		const Fvector2 a1 = {p0.x + ddw, p0.y + ddh};
		const Fvector2 a2 = {p0.x + ddw, p0.y - ddh};
		const Fvector2 a3 = {p0.x - ddw, p0.y + ddh};
		r5_fill_build_quad(bw, bh, EPS, a0, a1, a2, a3, Offset);

		for (u32 pass = 0; pass < 2; ++pass)
		{
			r5_set_single_RT((pass ? rt_bloom_1 : rt_bloom_2)->pRT, nullptr);
			RCache.set_States(g_bloom_fast_state);
			RCache.set_Geometry(g_bloom_build_geom);
			RCache.set_VS(g_bloom_fast_vs);
			RCache.set_PS((ID3DPixelShader*)g_bloom_fast_ps, "r5_bloom_fast");
			RCache.set_Constants(&g_bloom_fast_table);
			RCache.set_Textures(g_bloom_fast_tex[pass]);
			r5_bloom_stream_res(bw, bh);
			RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
		}
		return;
	}

	//	SLOW FILTER, mounted bloom_filter.ps: the separable gauss, X into bloom_2 then Y back into
	//	bloom_1, weights from CalcGauss_wave on the console kernel exactly as R4. The weights are ONE
	//	ARRAY, `float4 weight[2]`, not two scalars named weight0/weight1; set_ca is R4's own upload for
	//	it. There is no f_dir: the axis IS the ring (the horizontal pass walks its taps along .x and
	//	the vertical along .y), which is why the two rings below are separate expressions rather than
	//	one plus a direction constant. R4's vertical kernel additionally narrows by dwHeight/dwWidth.
	//	Both rings are r4_rendertarget_phase_bloom.cpp's horizontal and vertical rings verbatim:
	//	centre plus taps at -1, -3, -5,... -13 texels, a one-sided sparse kernel whose centre sits half
	//	a texel in. The .zw halves carry R4's mirrored +i taps, which bloom_filter.ps does not read (it
	//	samples .xy only); they stay because the ring is R4's data. uv0.zw is R4's literal (0,0) here,
	//	which the vertex-buffer fill honours (r5_fill_filter_quad's `zero_uv0_zw`).
	const Fvector2 two = {2.f / bw, 2.f / bh};
	const Fvector2 one = {1.f / bw, 1.f / bh};
	const Fvector2 half = {0.5f / bw, 0.5f / bh};
	for (u32 pass = 0; pass < 2; ++pass)
	{
		Fvector4 w0, w1;
		//	Horizontal takes the console kernel; vertical narrows it by the
		//	screen aspect, R4's own asymmetry.
		const float kernel = pass
			? ps_r2_ls_bloom_kernel_g * float(Device.dwHeight) / float(Device.dwWidth)
			: ps_r2_ls_bloom_kernel_g;
		r5_CalcGauss_wave(w0, w1, kernel, kernel / 3.f, ps_r2_ls_bloom_kernel_scale);

		Fvector4 ring[8];
		ring[0].set(half.x, half.y, half.y, half.x);
		if (pass)
		{
			ring[1].set(half.x, ring[0].y - one.y - half.y, half.y + one.y + ring[0].z, half.x);
			for (u32 k = 2; k < 8; ++k)
				ring[k].set(half.x, ring[k - 1].y - two.y, two.y + ring[k - 1].z, half.x);
		}
		else
		{
			ring[1].set(ring[0].x - one.x - half.x, half.y, half.y, ring[0].w + one.x + half.x);
			for (u32 k = 2; k < 8; ++k)
				ring[k].set(ring[k - 1].x - two.x, half.y, half.y, ring[k - 1].w + two.x);
		}
		r5_fill_filter_quad(bw, bh, EPS, ring, true, Offset);

		r5_set_single_RT((pass ? rt_bloom_1 : rt_bloom_2)->pRT, nullptr);
		RCache.set_States(g_bloom_filter_state);
		RCache.set_Geometry(g_bloom_filter_geom);
		RCache.set_VS(g_bloom_filter_vs);
		RCache.set_PS((ID3DPixelShader*)g_bloom_filter_ps, "r5_bloom_filter");
		RCache.set_Constants(&g_bloom_filter_table);
		RCache.set_Textures(g_bloom_filter_tex[pass]);
		r5_bloom_stream_res(bw, bh);
		RCache.set_ca("weight", 0, w0);
		RCache.set_ca("weight", 1, w1);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}
}


//	Retires everything the composite family and the post chain own: shader
//	modules, reflected tables, texture lists, geometry references and registry
//	textures. Every module here is a device object and must not outlive the
//	device; every list names a target the next create replaces.
//
//	ORDER REQUIREMENT: the shared vertex-module pool is drained first. After
//	that drain each pass's own vertex handle is a dangling pointer and may only
//	be cleared, never released a second time.
static void r5_composite_shutdown()
{
	//	The mounted scene combine retires with the composite family it
	//	replaced; its vertex handle is only nulled, the pool owns the module.
	r5_scene_combine_shutdown();

	if (g_comp_vs)
		g_comp_vs->~SVS();	//	unmanaged: module back through HWVK, members freed
	g_comp_vs = nullptr;
	r5_destroy_module(g_scene_debug_ps);
	xr_delete(g_scene_debug_tex);
	r5_release_state(g_scene_debug_state);
	g_env0 = 0;
	g_env1 = 0;
	r5_accum_release_textures();

	//	Drains the shared vertex-module pool. Must precede every per-pass handle
	//	clear below.
	r5_adapter_vs_shutdown();
	//	The shared screen-space, metering and bloom vertex streams. Only the
	//	geometry references are dropped: the vertex and index buffers are the
	//	backend's shared dynamic stream and quad index buffer, not this file's to
	//	release. The screen quad is shared by every mounted full-screen pass, so
	//	it retires here and never in a single family's own shutdown.
	r5_screen_geom_destroy();
	r5_bloom_geom_destroy();

	//	Metering. The pixel module is this arm's to destroy; the vertex handle
	//	points into the pool already drained, and the state is released here
	//	(vkState is heap-allocated by vkState::Create, not placement-new'd).
	for (R5_LumPass* pass : {&g_lum_build, &g_lum_mid, &g_lum_final})
	{
		r5_destroy_module(pass->ps);
		pass->vs = nullptr;
		r5_release_state(pass->state);
		pass->table.clear();
		for (STextureList*& list : pass->tex)
			xr_delete(list);
	}

	r5_accum_release_lights();
	//	After the accumulation lists above, which hold references to both.
	s_white.destroy();
	s_black.destroy();
	for (VkShaderModule* m : {&g_bloom_build_ps, &g_bloom_filter_ps, &g_bloom_fast_ps})
		r5_destroy_module(*m);
	g_bloom_build_table.clear();
	g_bloom_filter_table.clear();
	g_bloom_fast_table.clear();
	xr_delete(g_bloom_build_tex);
	for (STextureList*& list : g_bloom_filter_tex)
		xr_delete(list);
	for (STextureList*& list : g_bloom_fast_tex)
		xr_delete(list);
	r5_release_state(g_bloom_build_state);
	r5_release_state(g_bloom_filter_state);
	r5_release_state(g_bloom_fast_state);
	g_bloom_build_vs = nullptr;
	g_bloom_filter_vs = nullptr;
	g_bloom_fast_vs = nullptr;

	r5_pp_release_final();

	r5_accum_release_rain();

	//	Reflection shared by the fullscreen vertex shader and the composite
	//	pixel bodies; release before the device does.
	g_comp_table.clear();
}

//////////////////////////////////////////////////////////////////////////
//	CRender's three frame-boundary transfers. They live in this file, not in CRender's frame code,
//	because all three are r5_transfer_blit calls against targets this file creates and owns; r5.h
//	declares them and states each one's cadence contract, which stays at the call site
//	(CRender::Render, CLevel::OnRender) and never moves into these bodies.

//	The resting description of any target this registry created: fresh targets are put in the
//	shader-read layout at creation, the scope switcher's transition-out lands there, and
//	r5_transfer_blit's tail restores it. Every one of those barriers ends on
//	FRAGMENT_SHADER/SHADER_SAMPLED_READ, so stating that pair as the "before" side forms a
//	dependency chain with whichever of them touched the image last: an earlier attachment write,
//	sample or transfer is ordered against this one through that chain, without each caller having
//	to know which. Naming the same layout on the way out keeps the VK_RenderTargets record truthful
//	without these calls updating it, the same contract gbuffer_prehud_snapshot's destination side
//	relies on.
static r5_blit_side r5_rest_side(VkImage image, u32 w, u32 h)
{
	return {image, w, h,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
}

//	The active frame target between VK_FrameLoop::BeginFrame's scope open and End()'s close: the
//	acquired swapchain image in presentation mode, or the offscreen final-frame target on a
//	presentation-suppressed (SVP) frame (CRenderDeviceRenderR5::Begin's latch).
//	COLOR_ATTACHMENT_OPTIMAL in both cases, last written by a draw: SetFrameTarget's Transition()
//	(vkRenderTarget.cpp) puts the offscreen target there on entry, and neither mode leaves it any
//	other way while the frame is recording. MUST be handed back in that layout: the UI/console
//	draws that inherit the reopened scope, r5_output_grade_apply() (which skips itself on an
//	offscreen frame) and the present barrier (presentation mode only) all assume it. The same side
//	description menu_distort_composite's degrade path uses.
static r5_blit_side r5_active_frame_side()
{
	const VkImageView view = FrameLoopVK.ActiveColorView();
	const VkExtent2D extent = RenderTargetsVK.ExtentOf(view);
	return {FrameLoopVK.ActiveColorImage(),
		extent.width, extent.height,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
}

//	A transfer is illegal inside an open rendering scope, and every caller below returns the active
//	frame scope to draws that inherit it (the PDA/SVP captures to the rest of CLevel::OnRender, the
//	end-of-frame capture to the console/stats/dialog path). Reopens with LOAD, never CLEAR:
//	everything already drawn this frame has to survive. The raw End+SetFrameTarget pair bypasses
//	RCache, so its staged bindings still name the active target and stay consistent; the scope
//	generation bump is what makes the draw path re-record.
static void r5_reopen_frame_scope(VkCommandBuffer cmd)
{
	const VkImageView view = FrameLoopVK.ActiveColorView();
	RenderScopeVK.SetFrameTarget(cmd, view, RenderTargetsVK.ExtentOf(view), 0.f, 0.f, 0.f, FALSE);
}

//	Declared in r5_rt_ops.h. The layouts come from the render-target registry, which also gets them back at rest.
BOOL r5_rt_copy_scaled(const CRT& src, const CRT& dst, VkFilter filter)
{
	const VkCommandBuffer cmd = FrameLoopVK.m_frame_valid ? FrameLoopVK.current().cmd : VK_NULL_HANDLE;
	if (VK_NULL_HANDLE == cmd || !src.pRT || !dst.pRT)
		return FALSE;
	return RenderTargetsVK.BlitColor(cmd, (VkImageView)src.pRT, (VkImageView)dst.pRT, filter);
}

void CRender::RenderToTarget(RRT target)
{
	//	R4's selection (r4_R_render.cpp), including the fatal: an unknown RRT is a caller bug on either
	//	renderer, never a degrade. Checked before the device-state guards below so a minimized frame
	//	cannot hide it.
	if (rtPDA != target && rtSVP != target)
		Debug.fatal(DEBUG_INFO, "None or wrong Target specified: %i", target);

	if (!FrameLoopVK.m_frame_valid || !Target)
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	//	Lazy frame open: a frame that has drawn nothing to the frame target yet
	//	(e.g. no bloom set) still has it UNDEFINED; open and close it so the
	//	blit's COLOR_ATTACHMENT_OPTIMAL source layout is true.
	if (FrameLoopVK.OpenPendingFrameScope())
		RenderScopeVK.End(cmd);
	const VkImage active = FrameLoopVK.ActiveColorImage();
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == active)
		return;

	//	R4 copies the whole backbuffer into the selected $user$ target; the two targets differ in name
	//	and consumer only, so one blit serves both. rtSVP needs no reversed restore blit: an SVP
	//	frame's presentation is suppressed at Begin() (CRenderDeviceRenderR5::Begin) and recorded into
	//	the offscreen final-frame target instead of an acquired swapchain image, so the scope camera's
	//	view never reaches anything a player could see.
	ref_rt& RT = (rtPDA == target) ? Target->rt_ui_pda : Target->rt_secondVP;
	const VkImage capture_dst = (RT && RT->pRT)
		? RenderTargetsVK.ImageOf((VkImageView)RT->pRT) : VK_NULL_HANDLE;
	if (VK_NULL_HANDLE == capture_dst)
		return;

	RenderScopeVK.End(cmd);
	r5_transfer_blit(cmd, r5_active_frame_side(), r5_rest_side(capture_dst, RT->dwWidth, RT->dwHeight));
	r5_reopen_frame_scope(cmd);
}

void CRender::CaptureFrameHistory()
{
	//	Cleared first, restored only after both halves are recorded, so a
	//	consumer can never observe this frame's matrices paired with an older
	//	frame's colour - the pair is what makes a reprojection meaningful.
	m_history_valid = false;

	if (!Target)
		return;
	//	Only the SSFX TAA reads rt_prev_color, and an upscaler runs instead of it. The source here is the
	//	output-sized post-chain image and rt_prev_color is render-sized, so the blit would rescale for nothing.
	const bool colour_history = RImplementation.o.ssfx_core != 0 && !Target->upscaling();
	if (colour_history && (!Target->rt_prev_color || !Target->rt_prev_color->pRT))
		return;
	//	Without a real composite this frame there is no frame to remember, and
	//	FinalCompositeSource() would hand back a target holding an intermediate
	//	or nothing at all. rt_prev_color then keeps whatever it last held rather
	//	than carrying garbage forward.
	if (!Target->SceneComposited())
		return;

	//	phase_ssfx_taa already refreshed rt_prev_color this frame from the
	//	PRE-sharpen resolve, which is R4's own position for that copy; blitting
	//	the composite source now would replace next frame's resolve input with
	//	the SHARPENED image. The matrices below belong to this frame either way.
	if (colour_history && !m_taa_history_fresh)
	{
		if (!FrameLoopVK.m_frame_valid)
			return;

		//	Whatever phase_combine_final actually read this frame - SMAA output,
		//	else the live end of the pp chain - not a fixed rt_scene.
		ref_rt& src = Target->FinalCompositeSource();
		VkCommandBuffer cmd = FrameLoopVK.current().cmd;
		const VkImage src_img = (src && src->pRT)
			? RenderTargetsVK.ImageOf((VkImageView)src->pRT) : VK_NULL_HANDLE;
		const VkImage dst_img = RenderTargetsVK.ImageOf((VkImageView)Target->rt_prev_color->pRT);
		if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == src_img || VK_NULL_HANDLE == dst_img)
			return;

		RenderScopeVK.End(cmd);
		r5_transfer_blit(cmd, r5_rest_side(src_img, src->dwWidth, src->dwHeight),
			r5_rest_side(dst_img, Target->rt_prev_color->dwWidth, Target->rt_prev_color->dwHeight));
		r5_reopen_frame_scope(cmd);
	}

	//	This frame's raw values, one frame lagged by the time anything reads
	//	them. Composing R4's Matrix_previous needs the consumer's own current
	//	inverse view, so that step stays with the consumer.
	m_prev_view = Device.mView;
	m_prev_project = Device.mProject;
	m_prev_full = Device.mFullTransform;
	m_prev_cam_pos = Device.vCameraPosition;
	m_history_valid = true;
}

ref_geom& r5_shared_screen_geom()
{
	return g_screen_geom;
}

ref_texture& r5_shared_env0()
{
	return g_env0;
}

ref_texture& r5_shared_env1()
{
	return g_env1;
}
