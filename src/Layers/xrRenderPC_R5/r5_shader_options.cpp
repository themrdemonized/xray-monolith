// r5_shader_options.cpp - the shader option probes (r5_setup_shader_options)
// and the #define set / variant id they feed (r5_build_shader_defines).
//
// Two things to preserve when editing:
//
// 1. r5_setup_shader_options must stay re-runnable, and IS re-run from
//    CRender::create. The first call happens before the game's archives are
//    mounted, so every FS.exist() probe there answers FALSE and the whole SSFX
//    family reports unavailable. It resets its struct first for that reason.
// 2. sh_name, the per-variant id r5_build_shader_defines produces, is a shader
//    CACHE KEY input. Two configurations compiling the same source into
//    different shaders are told apart by it alone - drop a character and every
//    variant collapses onto one cached .spv.

#include "stdafx.h"
#include "r5_stubs.h"
#include "r5_stubs_internal.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "r5_create_shader.h"
#include "r5_corpus_shader.h"
#include "r5_rendertarget.h"
#include "r5_hdr10_screenshot.h" // r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra - HDR10 screenshots
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe quality/scale clamps
#include "r5_bus_buffers.h"
#include "r5_bus_readback.h"
#include "r5_bus_textures.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_bus_passes.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkVertexLayout.h"
#include "../xrRenderVK/vkConstantRing.h"
#include "../xrRenderVK/vkIndirectRing.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkPipeline.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_tasks_resume/_stop_and_wait
#include "../xrRenderVK/vkResidency.h" // r5_vk_residency_resume/_stop_and_wait/_tick
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRender/FVF.h"
// DEV: the one CResourceManager accessor the shared layer reaches through, so
// the standard-binder attach below consults the SAME per-renderer setup list
// CBlender_Compile::SetMapping walks.
#include "../xrRender/dxRenderDeviceRender.h"
#include "r5_debug_render.h"
#include "r5_output_grade.h"
#include "../xrRender/xrRender_console.h"
//	CDetailManager is a complete type here because the frame heartbeat reports
//	its live batch size and visible slot count.
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"

// engine-owned (xr_ioc_cmd.cpp), set from the renderer_r* token name
extern ENGINE_API BOOL r2_sun_static;

//////////////////////////////////////////////////////////////////////////
// Shader options and the #define engine. Port of R4's own `o` struct setup
// plus its shader_compile define block.
//
// sh_name is R4's per-variant id: one character per option, in a fixed order.
// It is what makes two configurations of the same source different shaders, so
// it is also the cache key input (see VK_ShaderCache::ComputeKey). Drop it and
// every variant of a source collapses onto one cached .spv.

enum
{
	R5_MSAA_ATEST_NONE = 0x0,
	R5_MSAA_ATEST_DX10_0_ATOC = 0x1,
	R5_MSAA_ATEST_DX10_1_NATIVE = 0x2,
	R5_MSAA_ATEST_DX10_1_ATOC = 0x3,
};

//	Definition of the extern declared in r5.h. Command-line derived, so this
//	default (false, matching neither flag ever set) is exactly R4's own
//	default - nothing reads it before r5_setup_shader_options() below runs
//	once at boot.
bool g_r5_noshadows = false;
bool r5_texture_ram_first_enabled()
{
	return !r5_o.no_ram_textures;
}


//	Derives o.dx11_hdr10 from the live swapchain and reports a change. Called by
//	r5_setup_shader_options and by CRender::reset_end (after the swapchain of a
//	full reset bracket exists, before the new CRenderTarget reads the field).
//	Logs when the (requested, active) pair changes, so a request the display
//	could not honour is visible once per state instead of silent.
void r5_refresh_hdr10_option()
{
	const u32 active = HWVK.hdr10_active() ? 1u : 0u;
	r5_o.dx11_hdr10 = active;

	static int s_last_state = -1;
	const int state = (ps_r4_hdr10_on ? 2 : 0) | int(active);
	if (state == s_last_state)
		return;
	s_last_state = state;
	if (active)
		VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "VK: HDR10 output active - o.dx11_hdr10 = 1 (swapchain format %d, color space %d): FP16 scene chain, "
		    "PQ output shaders, 16-bit PNG screenshots",
		    int(HWVK.swapchain_format), int(HWVK.swapchain_color_space));
	else if (ps_r4_hdr10_on)
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "r4_hdr10_on requested but the swapchain did not negotiate HDR10 (needs an HDR display with Windows "
		    "HDR enabled) - o.dx11_hdr10 = 0, rendering stays SDR");
}

void r5_setup_shader_options()
{
	R5_ShaderOptions& o = r5_o;
	o = R5_ShaderOptions();
	o.no_ram_textures = ps_r__common_flags.test(RFLAG_NO_RAM_TEXTURES) ||
		Core.ParamsData.test(ECoreParams::noramtex);

	// SMAP / DST, as R4 derives them: the DX10+ path hardcodes all of these,
	// there is nothing to query. Same on Vulkan.
	o.HW_smap = TRUE;
	o.HW_smap_PCF = TRUE;
	o.HW_smap_FETCH4 = FALSE;
	o.fp16_filter = TRUE;
	o.fp16_blend = TRUE;

	o.smapsize = 2048; // R4's default
	if (Core.ParamsData.test(ECoreParams::smap1536)) o.smapsize = 1536;
	if (Core.ParamsData.test(ECoreParams::smap2048)) o.smapsize = 2048;
	if (Core.ParamsData.test(ECoreParams::smap2560)) o.smapsize = 2560;
	if (Core.ParamsData.test(ECoreParams::smap3072)) o.smapsize = 3072;
	if (Core.ParamsData.test(ECoreParams::smap4096)) o.smapsize = 4096;

	// R4's -volumetric1/-volumetric2/-volumetric4 launch switches, verbatim -
	// same tokens, same last-one-wins order: 4 is checked last so it wins over
	// 1/2 when more than one switch is passed, matching R4's own fall-through
	// if-chain. Consumed by rt_ssfx_volumetric/_tmp's create-time size and
	// phase_ssfx_volumetric_blur's blur_setup dims.
	o.volsize = 8;
	if (Core.ParamsData.test(ECoreParams::volumetric1)) o.volsize = 1;
	if (Core.ParamsData.test(ECoreParams::volumetric2)) o.volsize = 2;
	if (Core.ParamsData.test(ECoreParams::volumetric4)) o.volsize = 4;

	o.sunfilter = Core.ParamsData.test(ECoreParams::sunfilter);
	o.sjitter = Core.ParamsData.test(ECoreParams::sjitter);
	o.Tshadows = Core.ParamsData.test(ECoreParams::tsh);
	o.forceskinw = Core.ParamsData.test(ECoreParams::skinw);
	o.distortion_enabled = !Core.ParamsData.test(ECoreParams::nodistort); // R4 parity

	// R4's o.noshadows, verbatim: -noshadows OR -r4_dev suppresses
	// local/static shadow-casting. CLight_R5::is_shadowing() is the consumer.
	g_r5_noshadows = Core.ParamsData.test(ECoreParams::noshadows) ||
	                 Core.ParamsData.test(ECoreParams::r4_dev);

	// Both are derived from the renderer_r* token name at console time: CreateRendererList pushes renderer_r5 and CCC_r2 counts
	// it as R4-class, so the engine globals resolve the R4 way (sun_static FALSE, advanced_pp TRUE) whenever a renderer_* line
	// executes. The pins below equal that resolution and stay pinned rather than reading the globals, so the values hold even on a
	// boot where no renderer token ever runs.
	//
	// The two pins are a PARITY ASSERTION. R4 does not pin: r4.cpp:367-368 reads these same two globals directly, so if a boot
	// leaves either global at a value the pin disagrees with, R4 and R5 compile DIFFERENT SHADER PERMUTATIONS from the same scene.
	// o.sunstatic feeds USE_R2_STATIC_SUN (see the define engine below), which decides whether the mounted common.h resolves
	// `xmaterial` to the constant 1/4 or to L_material.w, and so whether the combine reads the G-buffer's P.w as sun-occlusion or
	// as the material word; a silent disagreement would mis-light exactly the geometry that has no baked lightmap to fall back on.
	// So the globals are reported next to the pins, once, at init, gated behind -dxdebug and routed to the dedicated VK log; a run
	// where pinned and global agree prints "match".
	if (RenderDebug::Enabled())
	{
		extern ENGINE_API BOOL r2_advanced_pp;
		const BOOL pinned_sun = FALSE, pinned_pp = TRUE;
		const bool sun_ok = (!!r2_sun_static == !!pinned_sun);
		const bool pp_ok = (!!r2_advanced_pp == !!pinned_pp);
		VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "%s VK permutation: sunstatic pinned %d vs engine global %d (%s) | "
		    "advancedpp pinned %d vs engine global %d (%s) | USE_R2_STATIC_SUN %s, "
		    "so xmaterial resolves to %s",
		    (sun_ok && pp_ok) ? "*" : "!",
		    int(!!pinned_sun), int(!!r2_sun_static), sun_ok ? "match" : "MISMATCH - R4 would differ",
		    int(!!pinned_pp), int(!!r2_advanced_pp), pp_ok ? "match" : "MISMATCH - R4 would differ",
		    pinned_sun ? "defined" : "NOT defined",
		    pinned_sun ? "the constant 1/4" : "L_material.w");
	}
	o.sunstatic = FALSE;
	o.advancedpp = TRUE;

	// R4's o.volumetricfog gate, verbatim - same flag test, and
	// R3FLAG_VOLUMETRIC_SMOKE defaults ON. Consumed by r5_fluid_load(), not by
	// the define engine below.
	o.volumetricfog = ps_r2_ls_flags.test(R3FLAG_VOLUMETRIC_SMOKE);

	// caps, as R4 derives them. The DX10+ path pins both to TRUE; every
	// Vulkan 1.3 device satisfies them too.
	o.use_branching = TRUE;
	o.use_vtf = TRUE;
	// R4 asserts FL >= 11_0, so SM_5 is unconditional. SM_4_1 follows the
	// registered, user.ltx-persisted "r3_use_dx10_1" mask (R3FLAG_USE_DX10_1,
	// default clear) exactly as r4.cpp derives it; R4's extra
	// FeatureLevel >= 10_1 term is always true here. No engine-side code reads
	// o.dx10_sm4_1; the define selects shader arms only. In the stock r3 tree
	// those are gather.ps (sm_gather / sm_minmax_gather: a real Texture2D.Gather
	// instead of the four-SampleLevel emulation, reached from create_minmax_sm.ps
	// and shadow.h's cheap_reject) and ssao_hdao.ps's gather-coordinate snap.
	// Every Gather there has literal offsets or none, and SMAA already takes its
	// 4_1 arm under SM_5. R5 enables shaderImageGatherExtended when the device
	// has it (vkHW.cpp), so a non-literal offset would still compile.
	// It is NOT pinned TRUE: that would diverge from R4's default (a cleared
	// flag) and retarget every cached permutation name. The DX10.1 MSAA side of
	// the same flag (dx10_msaa_hybrid) stays off with MSAA off, below.
	o.sm_5 = TRUE;
	o.dx10_sm4_1 = ps_r2_ls_flags.test((u32)R3FLAG_USE_DX10_1) ? TRUE : FALSE;

	const u32 vendor = HWVK.physical_device_props.vendorID;
	o.vendor_amd = (vendor == 0x1002);
	o.vendor_nvidia = (vendor == 0x10DE);

	// SSAO, as R4 derives it
	o.ssao_blur_on = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR) && (ps_r_ssao != 0);
	o.ssao_opt_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA) && (ps_r_ssao != 0);
	o.ssao_half_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HALF_DATA) && o.ssao_opt_data && (ps_r_ssao != 0);
	o.ssao_hdao = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HDAO) && (ps_r_ssao != 0);
	//	HDAO and the downsampled-depth family are mutually exclusive: the HDAO
	//	body carries its own depth handling, so leaving the gate open would
	//	allocate and fill a target nothing reads.
	if (o.ssao_hdao)
		o.ssao_opt_data = FALSE;
	//	HBAO, as r4.cpp derives it. The AO is computed in place by the mounted
	//	scene combine (combine_1.ps -> ssao_hbao.ps's calc_hbao, selected by
	//	USE_HBAO), reading the downsampled depth through s_half_depth and the
	//	jitter4 ray table; there is no AO target and no separate AO pass, so
	//	m_ssao_mode stays 0 and rt_ssao is never created (r5_rendertarget.cpp).
	//	R4's side effect is kept verbatim: HBAO forces opt-data on, which is what
	//	makes rt_half_depth exist and phase_downsamp fill it. "hbao_vectorized"
	//	is R4's AMD-only per-direction path.
	o.ssao_hbao = !o.ssao_hdao && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO) && (ps_r_ssao != 0);
	o.hbao_vectorized = FALSE;
	if (o.ssao_hbao)
	{
		if (o.vendor_amd)
			o.hbao_vectorized = TRUE;
		o.ssao_opt_data = TRUE;
	}

	// OPEN parity gap: R4 derives o.dx10_msaa live from the ps_r3_msaa console
	// var (dx10_msaa = ps_r3_msaa && !hdr10, samples = 1<<ps_r3_msaa, plus the
	// ps_r3_msaa_atest ATOC/native alpha-test modes). R5 pins every one of
	// those derivations OFF/1/NONE unconditionally: the render-target layer and
	// vkDraw pipeline creation have no multisample attachment and no
	// per-sample-count pipeline variants, so MSAA is missing, not intentionally
	// out of scope.
	o.dx10_msaa = FALSE;
	o.dx10_msaa_samples = 1;
	o.dx10_msaa_opt = FALSE;
	o.dx10_msaa_alphatest = R5_MSAA_ATEST_NONE;

	//	R4 derives this from the shared console var (o.dx11_hdr10 =
	//	!!ps_r4_hdr10_on). R5 derives it from the swapchain instead: it is set
	//	ONLY when VK_HW::CreateSwapchain actually negotiated
	//	A2B10G10R10_UNORM_PACK32 + HDR10_ST2084_EXT (HWVK.hdr10_active()), never
	//	from the raw cvar, so a request the display cannot honour leaves every
	//	target, pass and output path exactly as it is with the cvar off. The
	//	swapchain exists before this runs (boot: CreateDevice precedes both
	//	calls); a vid_restart / resize / surface loss rebuilds it and re-derives
	//	the field in CRender::reset_end, before the new CRenderTarget is made.
	r5_refresh_hdr10_option();

	//	r3_msaa is a live, settable console var on this build (xrRender_console.cpp
	//	registers it unconditionally) and persists by name in user.ltx, so a user
	//	can be running with it set and get silence. Unlike the HBAO case above
	//	this must NOT normalize it away: it is the same shared var R4 reads, so
	//	clearing it here would rewrite the config the DX renderer boots from.
	//	Report instead.
	//	Once per launch, not once per call: this function is deliberately
	//	re-runnable and IS re-run from CRender::create, and the guard is the only
	//	thing that keeps the count at one. Boot-path only, single-threaded, so a
	//	plain function-local static is the right guard here.
	static bool s_unsupported_reported = false;
	if (!s_unsupported_reported)
	{
		s_unsupported_reported = true;
		if (ps_r3_msaa)
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "r3_msaa is %u (%ux, alphatest mode %u) - MSAA is unsupported on R5: no multisample "
			    "attachment and no per-sample pipeline variants exist, so rendering stays at 1 sample. "
			    "Use r2_smaa for antialiasing instead",
			    ps_r3_msaa, 1u << ps_r3_msaa, ps_r3_msaa_atest);
	}

	// min/max shadow map: derived from the cvar exactly like R4. The sun-shadow
	// cheap-reject consumer in r5_rendertarget.cpp reads the same cvar through
	// its own r5_minmax_sm_mode(), which this assignment must stay in lockstep
	// with - same cvar, same vendor split. This field's own remaining effect
	// here is the USE_MINMAX_SM shader define plus its sh_name cache-key digit
	// below: with it derived, deployed corpus shaders compile the same minmax
	// arms they compile on R4.
	// OPEN caveat: a corpus shader taking a USE_MINMAX_SM arm outside the
	// composite pass finds s_smap_minmax unbound there and reads the
	// transparent-black stand-in - the same reflection-gated degrade every
	// other optional slot takes.
	o.dx10_minmax_sm = ps_r3_minmax_sm;
	if (o.dx10_minmax_sm == CRender::MMSM_AUTODETECT)
	{
		o.dx10_minmax_sm = CRender::MMSM_OFF;
		const u32 vendor = HWVK.physical_device_props.vendorID;
		if (0x1002 == vendor) // AMD
		{
			if (ps_r_sun_quality >= 3)
				o.dx10_minmax_sm = CRender::MMSM_AUTO;
			else if (ps_r_sun_shafts >= 2)
				o.dx10_minmax_sm = CRender::MMSM_AUTODETECT;
		}
		else if (0x10DE == vendor) // NVIDIA
		{
			if (ps_r_sun_shafts >= 2)
				o.dx10_minmax_sm = CRender::MMSM_AUTODETECT;
		}
		//	R4 also sets o.dx10_minmax_sm_screenarea_threshold here; R5's
		//	frame gate (r5_use_minmax_sm_this_frame, r5_rendertarget.cpp)
		//	resolves the same per-vendor threshold locally instead.
	}

	//	R4's o.dx11_enable_tessellation pattern verbatim (feature level >= 11_0
	//	&& ps_r2_ls_flags_ext.test(R2FLAGEXT_ENABLE_TESSELLATION)) - VK has no
	//	feature-level ladder, so the capability check substitutes
	//	HWVK.has_tessellation, probed via vkGetPhysicalDeviceFeatures at device
	//	create and enabled in VkPhysicalDeviceFeatures2 only when the physical
	//	device actually reports tessellationShader.
	//	R2FLAGEXT_ENABLE_TESSELLATION defaults ON, same as R4, so this is live
	//	out of the box on capable hardware, not opt-in - and it is what keeps
	//	uber_deffer's USE_VK tessellation arm reachable rather than dead.
	o.dx11_enable_tessellation = HWVK.has_tessellation
	    && ps_r2_ls_flags_ext.test(R2FLAGEXT_ENABLE_TESSELLATION);

	// SSFX feature probes: file existence, exactly as R4 probes. These gate
	// engine-side passes; none of them is emitted as a preprocessor define.
	string_path fn;
	o.ssfx_core = FS.exist(fn, "$game_shaders$", "r3\\screenspace_common", ".h") ? 1 : 0;
	//	Every other probe is only meaningful on top of the SSFX core, as in R4: a
	//	stray pack file without the core leaves all of them 0.
	if (o.ssfx_core)
	{
		o.ssfx_rain = FS.exist(fn, "$game_shaders$", "r3\\effects_rain_splash", ".ps") ? 1 : 0;
		o.ssfx_blood = FS.exist(fn, "$game_shaders$", "r3\\effects_wallmark_blood", ".ps") ? 1 : 0;
		o.ssfx_branches = FS.exist(fn, "$game_shaders$", "r3\\deffer_tree_branch_aref_bump-hq", ".ps") ? 1 : 0;
		o.ssfx_hud_raindrops = FS.exist(fn, "$game_shaders$", "r3\\deffer_base_hud_bump", ".ps") ? 1 : 0;
		o.ssfx_ssr = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ssr", ".ps") ? 1 : 0;
		o.ssfx_terrain = FS.exist(fn, "$game_shaders$", "r3\\deffer_terrain_high_flat_d", ".ps") ? 1 : 0;
		o.ssfx_volumetric = FS.exist(fn, "$game_shaders$", "r3\\ssfx_volumetric_blur", ".ps") ? 1 : 0;
		o.ssfx_water = FS.exist(fn, "$game_shaders$", "r3\\ssfx_water", ".ps") ? 1 : 0;
		//	The Winter pack's ice water (r4.cpp: same probe). Absent from stock SSS and
		//	from every pack in the deployed GAMMA set; 0 changes nothing.
		o.ssfx_ice = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ice", ".ps") ? 1 : 0;
		o.ssfx_ao = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ao", ".ps") ? 1 : 0;
		o.ssfx_il = FS.exist(fn, "$game_shaders$", "r3\\ssfx_il", ".ps") ? 1 : 0;
		o.ssfx_sss = FS.exist(fn, "$game_shaders$", "r3\\ssfx_sss", ".ps") ? 1 : 0;
		o.ssfx_bloom = FS.exist(fn, "$game_shaders$", "r3\\ssfx_bloom", ".ps") ? 1 : 0;
		o.ssfx_taa = FS.exist(fn, "$game_shaders$", "r3\\ssfx_taa", ".ps") ? 1 : 0;
		o.ssfx_fog = FS.exist(fn, "$game_shaders$", "r3\\ssfx_fog_scattering", ".ps") ? 1 : 0;
		o.ssfx_motionblur = FS.exist(fn, "$game_shaders$", "r3\\ssfx_motion_blur", ".ps") ? 1 : 0;
		o.ssfx_motionvectors = FS.exist(fn, "$game_shaders$", "r3\\screenspace_mvectors", ".h") ? 1 : 0;
		o.ssfx_glass = FS.exist(fn, "$game_shaders$", "r3\\ssfx_glass", ".ps") ? 1 : 0;
	}

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: shader options: smap %u, msaa %u, ssao %u (hbao %u hdao %u), minmax_sm %u, tess %u, vendor %04X, "
	    "dx11_hdr10 = %u",
	    o.smapsize, o.dx10_msaa ? o.dx10_msaa_samples : 0, ps_r_ssao,
	    o.ssao_hbao, o.ssao_hdao, o.dx10_minmax_sm, o.dx11_enable_tessellation, vendor, o.dx11_hdr10);
	//	`branches` and `blood` are part of this census because `branches` is NOT cosmetic: it is the capability gate in the SHARED
	//	Blender_tree.cpp:230 (`oBlend.value && RImplementation.o.ssfx_branches`) that swaps a tree's shader to the `tree_branch`
	//	variant. That variant's pixel shader writes the flora G-buffer sentinel as a hardcoded constant, where the plain variant
	//	writes `ms = xmaterial` - a renderer-supplied value that can miss hmodel.h's flora window and land a tree in the character or
	//	HUD branch instead. R4 prints its own at r4.cpp:526 ("SSS BRANCHES SHADER INSTALLED %i"); a silent 1-vs-0 disagreement
	//	between R4 and R5 would change tree shading without changing any shader file.
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: SSFX core %u rain %u ssr %u water %u ice %u ao %u il %u sss %u bloom %u taa %u fog %u glass %u mvec %u "
	    "branches %u blood %u",
	    o.ssfx_core, o.ssfx_rain, o.ssfx_ssr, o.ssfx_water, o.ssfx_ice, o.ssfx_ao, o.ssfx_il,
	    o.ssfx_sss, o.ssfx_bloom, o.ssfx_taa, o.ssfx_fog, o.ssfx_glass, o.ssfx_motionvectors,
	    o.ssfx_branches, o.ssfx_blood);
	//	VendorPolicy capture gate, R5's half. The line above dumps the resolved values; this one says WHY the vendor-driven ones
	//	resolved that way, so a capture on an Intel part is distinguishable from an AMD part whose console settings sat below the
	//	threshold. Effective decisions only - no raw VkPhysicalDeviceFeatures dump; the device identity rides on the "VK context:"
	//	record (vkLog.cpp).
	//
	//	Named "vendor", NOT "caps": "caps" is already the device/swapchain lane on BOTH sides - "VK caps:" in
	//	VK_HW::CreateSwapchain (xrRenderVK/vkHW.cpp) and "R4 caps:"/"R3 caps:" in CHW::CreateDevice (xrRenderDX10/dx10HW.cpp),
	//	reporting vram, hdr, vsync, tearing and swapchain format. This record is strictly the vendor-id-driven SHADER-OPTION policy.
	//
	//	The first four fields are the paired set: same names, same order as R4's "R4 vendor:" line behind -dxdebug. The depth field
	//	after them is renderer-specific: R4 picks a SHADOW-MAP format per vendor (D32F on AMD), R5 picks ONE device-verified
	//	depth-stencil format for the whole renderer so it does not behave differently per vendor - see HWVK.depth_stencil_format's
	//	comment.
	{
		//	Resolved value first, unconditionally: r3_minmax_sm set to anything
		//	other than AUTODETECT is copied straight into o.dx10_minmax_sm above
		//	and the vendor block never runs, so deriving the NAME inside a
		//	vendor branch would report "off" for a forced ON. Same ladder, same
		//	wording, same order as R4's.
		LPCSTR minmax_name = (CRender::MMSM_AUTO == o.dx10_minmax_sm)         ? "auto"
		                     : (CRender::MMSM_AUTODETECT == o.dx10_minmax_sm) ? "autodetect"
		                     : (CRender::MMSM_ON == o.dx10_minmax_sm)         ? "on"
		                                                                      : "off";
		LPCSTR minmax_why;
		if (CRender::MMSM_AUTODETECT != ps_r3_minmax_sm)
			minmax_why = "forced by r3_minmax_sm, no vendor arm consulted";
		else if (!o.vendor_amd && !o.vendor_nvidia)
			minmax_why = "no vendor arm - neither AMD nor NVIDIA";
		else if (CRender::MMSM_AUTO == o.dx10_minmax_sm)
			minmax_why = "amd, r2_sun_quality>=3";
		else if (CRender::MMSM_AUTODETECT == o.dx10_minmax_sm)
			minmax_why = "r2_sunshafts_quality>=2, screen-area gated per frame";
		else
			minmax_why = "vendor arm present but console settings below threshold";

		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK vendor: vendor=%04X class=%s | minmax_sm=%s (%s) | hbao_vectorized=%d (%s)"
		    " | vendor_define=%s | vk_depth_stencil=%s (%s)",
		    vendor,
		    o.vendor_amd ? "amd" : o.vendor_nvidia ? "nvidia" : (0x8086 == vendor) ? "intel" : "other",
		    minmax_name, minmax_why,
		    o.hbao_vectorized ? 1 : 0,
		    o.ssao_hbao ? "hbao on" : "hbao not requested",
		    o.vendor_amd ? "INT_RENDER_AMD" : o.vendor_nvidia ? "INT_RENDER_NVIDIA" : "none",
		    (VK_FORMAT_D32_SFLOAT_S8_UINT == HWVK.depth_stencil_format) ? "D32_SFLOAT_S8_UINT"
		                                                               : "D24_UNORM_S8_UINT",
		    (VK_FORMAT_D32_SFLOAT_S8_UINT == HWVK.depth_stencil_format)
		        ? "one format for every vendor - d24s8 is not an attachment on amd/intel"
		        : "d32_sfloat_s8_uint refused by this device");
	}
}

u32 g_r5_smap_size_override = 0;

#if defined(USE_VK)
extern int r__vk_skin_bone_ubo; // xrRender_console.cpp: startup latch
#endif	//	USE_VK

void r5_build_shader_defines(xr_vector<std::pair<shared_str, shared_str>>& defines, string_path& sh_name)
{
	const R5_ShaderOptions& o = r5_o;

	sh_name[0] = 0;
	u32 len = 0;
	auto put = [&](char c) { sh_name[len++] = c; };
	auto puts_ = [&](LPCSTR s) { while (*s) sh_name[len++] = *s++; };

	string32 tmp;
	auto add = [&](LPCSTR name, LPCSTR value)
	{
		defines.push_back(std::make_pair(shared_str(name), shared_str(value)));
	};

	// --- SMAP_size. The define is plain "%d": "%04d" emits 0768 (invalid octal
	// to DXC) and 0256/0512 (valid octal, silently a different size). The
	// sh_name digits keep their 4-digit shape, as they always have.
	const u32 smap_size = g_r5_smap_size_override ? g_r5_smap_size_override : o.smapsize;
	xr_sprintf(tmp, sizeof(tmp), "%d", smap_size);
	add("SMAP_size", tmp);
	xr_sprintf(tmp, sizeof(tmp), "%04d", smap_size);
	puts_(tmp);

	// --- one flag, one sh_name digit, R4's shape
	auto flag = [&](BOOL on, LPCSTR name)
	{
		if (on)
			add(name, "1");
		put('0' + char(on ? 1 : 0));
	};
	flag(o.fp16_filter, "FP16_FILTER");
	flag(o.fp16_blend, "FP16_BLEND");
	flag(o.HW_smap, "USE_HWSMAP");
	flag(o.HW_smap_PCF, "USE_HWSMAP_PCF");
	flag(o.HW_smap_FETCH4, "USE_FETCH4");
	flag(o.sjitter, "USE_SJITTER");
	flag(o.use_branching, "USE_BRANCHING");
	flag(o.use_vtf, "USE_VTF");
	flag(o.Tshadows, "USE_TSHADOWS");
	flag(ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR), "USE_MBLUR");
	flag(o.sunfilter, "USE_SUNFILTER");
	flag(o.sunstatic, "USE_R2_STATIC_SUN");
	flag(o.forceskinw, "SKIN_COLOR");
	flag(o.ssao_blur_on, "USE_SSAO_BLUR");
#if defined(USE_VK)
	// No sh_name digit, like the vendor defines. The define is hashed into
	// every cache key, so the two skin layouts never share a compiled module.
	if (r__vk_skin_bone_ubo)
		add("R5_SKIN_BONE_UBO", "1");
	// R4 defines this for every shader (r4.cpp). The r3 detail shaders test it to
	// read their blades by instance from a structured buffer, which
	// r5_detail_manager_vs.cpp feeds. No sh_name digit either.
	add("USE_DX11", "1");
	// The device takes a shading rate from the vertex shader (SV_ShadingRate).
	// Only then: a module that writes it is refused otherwise (vkHW.cpp).
	if (HWVK.has_primitive_shading_rate)
		add("R5_SHADING_RATE", "1");
#endif	//	USE_VK

	// --- AO family: 3 sh_name digits either way, R4's shape
	if (o.ssao_hdao)
	{
		add("HDAO", "1");
		put('1'); put('0'); put('0');
	}
	else
	{
		put('0');
		put('0' + char(o.ssao_hbao ? 1 : 0));
		put('0' + char(o.ssao_half_data ? 1 : 0));
		if (o.ssao_hbao)
		{
			add("SSAO_OPT_DATA", o.ssao_half_data ? "2" : "1");
			if (o.hbao_vectorized)
				add("VECTORIZED_CODE", "1");
			add("USE_HBAO", "1");
			//	ssao_hbao.ps declares its ray table as the legacy lower-case
			//	`uniform texture2D jitter4;`, which FXC accepts and DXC rejects
			//	("unknown type name 'texture2D'"). A macro rather than a shim
			//	rule: it exists only in this permutation, so no other shader's
			//	cache key changes, and nothing else in the tree spells the type
			//	that way. Checked offline with r5_shader_validator over the
			//	stock r3 tree and the GAMMA VFS winners (combine_1 and its
			//	_nomsaa wrapper compile with it, fail without).
			add("texture2D", "Texture2D");
		}
	}

	// --- ISAMPLE, R4's slot
	if (o.dx10_msaa)
		add("ISAMPLE", "0");
	put('0');

	// --- skinning, R4's block
	const int m_skinning = Engine.External.GetSkinningMode();
	if (m_skinning < 0)
	{
		add("SKIN_NONE", "1");
		put('1');
	}
	else
		put('0');
	for (int s = 0; s <= 4; ++s)
	{
		if (s == m_skinning)
		{
			xr_sprintf(tmp, sizeof(tmp), "SKIN_%d", s);
			add(tmp, "1");
		}
		put('0' + char(s == m_skinning ? 1 : 0));
	}

	// --- advanced post-process gated options, R4's block
	auto adv_flag = [&](BOOL on, LPCSTR name)
	{
		const BOOL v = o.advancedpp && on;
		if (v)
			add(name, "1");
		put('0' + char(v ? 1 : 0));
	};
	adv_flag(ps_r2_ls_flags.test(R2FLAG_SOFT_WATER), "USE_SOFT_WATER");
	adv_flag(ps_r2_ls_flags.test(R2FLAG_SOFT_PARTICLES), "USE_SOFT_PARTICLES");
	adv_flag(ps_r2_ls_flags.test(R2FLAG_DOF), "USE_DOF");

	auto adv_value = [&](BOOL on, LPCSTR name, u32 value)
	{
		if (o.advancedpp && on)
		{
			xr_sprintf(tmp, sizeof(tmp), "%d", value);
			add(name, tmp);
			put('0' + char(value));
		}
		else
			put('0');
	};
	adv_value(ps_sunshafts_mode != 0, "SUN_SHAFTS_QUALITY", ps_r_sun_shafts);
	//	Local clamp only, at this define/cache-key emission site - R4
	//	instead mutates the global ps_r_ssao cvar itself (r4_rendertarget.cpp
	//	:354-355), gated on the live ps_r_ssao_mode cvar (the source of the
	//	mode==2/hdao special path elsewhere, e.g. r5_rendertarget.cpp's
	//	m_ssao_mode/m_ssao_ultra latch). Porting that global mutation would
	//	change what every OTHER ps_r_ssao reader sees this frame - accepted
	//	divergence, so only the value fed to this one define/cache-key is
	//	clamped. adv_value's "on" gate stays the raw, unclamped value,
	//	matching R4's own `if (... && ps_r_ssao)` gate.
	//	HBAO is clamped too, independent of the mode token: ssao_hbao.ps defines
	//	its direction/step counts only for SSAO_QUALITY 1..3 and does not compile
	//	at 4, which the r2_ssao_hbao flag plus st_opt_ultra can still reach with
	//	the mode token left on hdao.
	const u32 ssao_quality_local =
	    (2 != ps_r_ssao_mode || o.ssao_hbao) ? _min(ps_r_ssao, 3) : ps_r_ssao;
	adv_value(ps_r_ssao != 0, "SSAO_QUALITY", ssao_quality_local);
	adv_value(ps_r_sun_quality != 0, "SUN_QUALITY", ps_r_sun_quality);
	adv_flag(ps_r2_ls_flags.test(R2FLAG_STEEP_PARALLAX), "ALLOW_STEEPPARALLAX");

	// --- lvutner block, R4's shape
	{
		const BOOL refl = ps_r2_anomaly_flags.test(R2_AN_FLAG_WATER_REFLECTIONS);
		if (refl)
			add("USE_REFLECTIONS", "1");
		put('0' + char(refl ? 1 : 0));
	}
	if (ps_smaa_quality)
	{
		xr_sprintf(tmp, sizeof(tmp), "%d", ps_smaa_quality);
		add("SMAA_QUALITY", tmp);
		put('0' + char(ps_smaa_quality));
	}
	else
		put('0');

	// vendor defines carry no sh_name digit in R4 either: the GPU cannot change
	// between two compiles in one process
	if (o.vendor_amd)
		add("INT_RENDER_AMD", "1");
	if (o.vendor_nvidia)
		add("INT_RENDER_NVIDIA", "1");

	// --- shader model, R4's digits
	flag(o.dx10_sm4_1, "SM_4_1");
	flag(o.sm_5, "SM_5");
	if (o.dx10_minmax_sm)
		add("USE_MINMAX_SM", "1");
	put('0' + char(o.dx10_minmax_sm != 0 ? 1 : 0));

	// --- SSFX quality values, all console-driven, R4's block
	auto ssfx_opt = [&](bool enabled, LPCSTR name, u32 value)
	{
		if (enabled)
		{
			xr_sprintf(tmp, sizeof(tmp), "%d", value);
			add(name, tmp);
			puts_(tmp);
		}
		else
			put('0');
	};
	auto ssfx_val = [&](LPCSTR name, u32 value)
	{
		xr_sprintf(tmp, sizeof(tmp), "%d", value);
		add(name, tmp);
		puts_(tmp);
	};
	ssfx_opt(ps_ssfx_rain_1.w > 0, "SSFX_RAIN_QUALITY", u8(ps_ssfx_rain_1.w));
	ssfx_opt(ps_ssfx_grass_interactive.y > 0, "SSFX_INT_GRASS", u8(ps_ssfx_grass_interactive.y));
	ssfx_val("SSFX_SSR_QUALITY", u8(std::min(std::max(ps_ssfx_ssr_quality, 0), 5)));
	ssfx_val("SSFX_WATER_QUALITY", u8(r5_clamp_finite(ps_ssfx_water_quality.x, 0.0f, 4.0f)));
	ssfx_val("SSFX_WATER_PARALLAX", u8(r5_clamp_finite(ps_ssfx_water_quality.y, 0.0f, 3.0f)));
	ssfx_val("SSFX_IL_QUALITY", u8(std::min(std::max(ps_ssfx_il_quality, 0), 64)));
	ssfx_val("SSFX_AO_QUALITY", u8(std::min(std::max(ps_ssfx_ao_quality, 2), 8)));
	ssfx_val("SSFX_POM_REFINE", u8(std::min(std::max(ps_ssfx_pom_refine, 0), 1)));
	ssfx_val("SSFX_TERRA_POM_REFINE", u8(std::min(std::max(ps_ssfx_terrain_pom_refine, 0), 1)));
	ssfx_val("SSFX_SSS_DIR_QUALITY", u8(std::min(std::max((int)ps_ssfx_sss_quality.x, 1), 24)));
	ssfx_val("SSFX_SSS_OMNI_QUALITY", u8(std::min(std::max((int)ps_ssfx_sss_quality.y, 1), 12)));
	add("SSFX_MODEXE", "1");
	put('1');

	// --- MSAA tail: must stay last, R4 relies on the digit order
	if (o.dx10_msaa)
	{
		add("USE_MSAA", "1");
		put('1');
		xr_sprintf(tmp, sizeof(tmp), "%d", o.dx10_msaa_samples);
		add("MSAA_SAMPLES", tmp);
		put('0' + char(o.dx10_msaa_samples));
		if (o.dx10_msaa_opt)
			add("MSAA_OPTIMIZATION", "1");
		put('0' + char(o.dx10_msaa_opt ? 1 : 0));
		switch (o.dx10_msaa_alphatest)
		{
		case R5_MSAA_ATEST_DX10_0_ATOC:
			add("MSAA_ALPHATEST_DX10_0_ATOC", "1");
			put('1'); put('0'); put('0');
			break;
		case R5_MSAA_ATEST_DX10_1_ATOC:
			add("MSAA_ALPHATEST_DX10_1_ATOC", "1");
			put('0'); put('1'); put('0');
			break;
		case R5_MSAA_ATEST_DX10_1_NATIVE:
			add("MSAA_ALPHATEST_DX10_1", "1");
			put('0'); put('0'); put('1');
			break;
		default:
			put('0'); put('0'); put('0');
		}
	}
	else
	{
		for (int i = 0; i < 6; ++i)
			put('0');
	}

	// The bus version gates shader-side declarations (`#if SHADER_BUS >= 8`), so
	// it is part of the variant identity exactly as in R4.
	xr_sprintf(tmp, sizeof(tmp), "%d", ShaderBus::version());
	add("SHADER_BUS", tmp);
	puts_(tmp);

	sh_name[len] = 0;
}
