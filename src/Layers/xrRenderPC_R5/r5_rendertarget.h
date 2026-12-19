//	r5_rendertarget.h: the G-buffer, and the composite that puts it on screen.
//	Counterpart of r4_rendertarget.h, cut down to the targets a base pass
//	actually writes. R4 owns some seventy targets covering every post-process
//	stage; declaring them here before the phases that fill them exist would
//	just be VRAM with no reader.
//	Formats follow r4_rendertarget.cpp so the r3 shaders see the same precision
//	they were authored against. The depth target is the one place R5 deviates:
//	R4 asks for D24S8, which AMD and Intel do not expose as a depth-stencil
//	attachment, so CRT maps it to the device-verified
//	HWVK.depth_stencil_format.

#pragma once

//	Sun shadow cascade count. Defined here and guarded so r5.h can size its
//	matrices and frusta from the same number whichever header lands first.
#ifndef R5_SMAP_CASCADES
#define R5_SMAP_CASCADES 3
#endif

#include "../xrRender/sh_rt.h"
//	VkImageView (rt_frame below) is a real Vulkan pointer typedef, not one of
//	the forward-declared struct tags vkCommonTypes.h exposes early from
//	stdafx.h - this header needs the actual type, which only vkHW.h's
//	<vulkan/vulkan.h> include provides. Safe here (unlike vkCommonTypes.h's
//	own deliberate no-vulkan.h rule): this header is never pulled in ahead of
//	stdafx.h's own vkHW.h include, so the platform-surface definition is
//	already fixed by the time this one runs, and the #pragma once guard makes
//	a second inclusion here a no-op in every TU that already has it.
#include "../xrRenderVK/vkHW.h"

struct VK_UpscaleFrame; // vkUpscaler.h

//	A failed CRT::create leaves the ref_rt non-null with no image (vkSH_RT.cpp), so "the target exists" is a
//	question about the image, not the reference.
inline bool r5_rt_has_image(const ref_rt& rt)
{
	return rt && (rt->pRT || rt->pZRT);
}

//	Reflected constant names the per-light accumulation paths upload every
//	draw, docked ONCE per target so each set_c takes the shared_str overload
//	(ctable->get(shared_str&), pointer-compare lookup) instead of the LPCSTR
//	one, which re-docks the literal through g_pStringContainer - a lock plus a
//	non-atomic refcount touch per upload. A member of CRenderTarget and NOT a
//	function-local static: the names must be released in CRenderTarget::
//	Destroy(), strictly before the string container is torn down at
//	Core._destroy(), so a shutdown never frees through a dead container.
//	FrustumClipPlane and m_lmap are arrays uploaded with set_ca(name, i, ...),
//	hence one name each.
struct R5LightConstNames
{
	shared_str Ldynamic_pos, Ldynamic_color, Ldynamic_dir, direction;
	shared_str m_WVP, m_shadow, m_texgen, m_texgen_J, m_P, m_lmap;
	shared_str screen_res, pos_decompression_params, ssfx_shadow_bias, sss_id;
	shared_str vMinBounds, vMaxBounds, FrustumClipPlane;

	void init()
	{
		Ldynamic_pos = "Ldynamic_pos";
		Ldynamic_color = "Ldynamic_color";
		Ldynamic_dir = "Ldynamic_dir";
		direction = "direction";
		m_WVP = "m_WVP";
		m_shadow = "m_shadow";
		m_texgen = "m_texgen";
		m_texgen_J = "m_texgen_J";
		m_P = "m_P";
		m_lmap = "m_lmap";
		screen_res = "screen_res";
		pos_decompression_params = "pos_decompression_params";
		ssfx_shadow_bias = "ssfx_shadow_bias";
		sss_id = "sss_id";
		vMinBounds = "vMinBounds";
		vMaxBounds = "vMaxBounds";
		FrustumClipPlane = "FrustumClipPlane";
	}

	void clear() { *this = R5LightConstNames(); }
};

class CRenderTarget
{
public:
	//	The four the base pass writes, in the order and formats
	//	r4_rendertarget_phase_scene.cpp binds them. There is no separate
	//	normal target: X-Ray packs the normal into the unused channels of
	//	position and albedo, which is why binding one here produced a shader
	//	writing SV_Target3 into an attachment set that only had three slots.
	ref_rt rt_Position;      // P.xyz + material
	ref_rt rt_Color;         // albedo + gloss
	ref_rt rt_Heat;          // heat vision mask
	//	Created, bound at G-buffer MRT slot 3 and destroyed here (R4's
	//	rt_ssfx_motion_vectors, gated on o.ssfx_motionvectors); what lands in it is
	//	decided by the mounted shaders, not by the renderer. R5's own base pass writes
	//	nothing into it: the per-pixel velocity write lives in the corpus G-buffer PS
	//	(r3\screenspace_mvectors.h). On the stock unpacked r3 tree that header is
	//	absent, gbuffer_stage.h's f_deffer declares two targets, and R4's own base pass
	//	writes nothing into slot 3 despite binding it. Where a screen-space shader pack
	//	wins, the header resolves, o.ssfx_motionvectors probes TRUE, f_deffer extends to
	//	four targets (SV_Target2 heat, SV_Target3 velocity) and deffer_base_bump.ps
	//	assigns the velocity itself. Nothing here may be special-cased on either answer,
	//	and any claim about what this target contains must name the install it was
	//	measured on. Renderer-side invariant: create it, bind it at slot 3 for the
	//	G-buffer scope, expose it under R4's names to the mounted consumers
	//	(blender_blur/_combine/_smaa/_bloom_build's "s_motion_vectors"), and let the
	//	mounted body decide what lands in it.
	//
	//	Reprojection history, independent of this target: CRender::CaptureFrameHistory
	//	(r5.cpp) captures m_prev_view/m_prev_project/m_prev_full/m_prev_cam_pos (r5.h)
	//	and rt_prev_color every real scene frame (SVP and menu frames excluded). A
	//	consumer that wants camera-uniform reprojection composes Matrix_previous from
	//	those itself, as the mounted combine_2_naa_d.ps mblur does (m_current/m_previous
	//	uploaded by phase_combine_final) and as R4's AO/IL consumers do alongside their
	//	rt_ssfx_motion_vectors bind. RCache.xforms.m_v_prev/m_p_prev is fed every frame
	//	by engine device.cpp (SetCacheXform_prev, which R5 overrides identically), but
	//	device.cpp has no visible SVP-frame guard, so whether the scope camera
	//	contaminates it on an SVP frame is unresolved: a consumer reading
	//	m_v_prev/m_p_prev instead of m_prev_view/m_prev_project MUST verify that first.
	//
	//	Writers that DO land here:
	//	- RAIN: effects_rain.ps writes velocity/mask to SV_Target2 whenever
	//	  phase_forward_begin binds it; s_hud_mask (r5_rendertarget.cpp) reads it for
	//	  the wet-surface HUD mask / rain-patch normal.
	//	- SKY: skybox_2t's E[1] (ssfx_sky_mv, SV_Target2) is drawn into this target
	//	  ALONE, ahead of the G-buffer bind, by CRender::Render's producer (r5.cpp) under
	//	  o.ssfx_motionvectors; phase_scene_begin then drops slot 3 from its clear mask
	//	  on those frames (m_sky_mv_drawn) so the velocity survives, matching R4's
	//	  non-clearing rebind.
	//	Not delivered: the DYNAMIC/SKINNED arm. Per-bone previous-transform state lives
	//	in shared xrRender/SkeletonX.cpp (CSkeletonX::_Render), not in
	//	CRender/CRenderTarget; it would also need the previous bone palette
	//	(m_wvp_prev) in the vertex shader and a per-pixel write in the G-buffer PS,
	//	both outside this renderer.
	ref_rt rt_MotionVectors; // HUD mask + velocity
	ref_rt rt_Depth;
	//	3DSS (3D Shader Scopes) producer target - R4's rt_tempzb
	//	("$user$temp_zb", r4_rendertarget.cpp), a full-resolution D24S8
	//	snapshot of the base depth buffer taken once per frame after Part-0
	//	scene draws (CRenderTarget::gbuffer_prehud_snapshot(), below) so type-2
	//	lens shaders (models_scope_zwrite.s's "s_base" bind) can sample a
	//	static depth reference while the LIVE base depth keeps moving under
	//	later G-buffer/forward work. Same format/lifetime as rt_Depth - created
	//	unconditionally in Create(), destroyed in Destroy() - never gated on
	//	scope_3D_fake_enabled at CREATE time: a console toggle mid-level must
	//	not need a vid_restart to take effect.
	ref_rt rt_tempzb;
	//	R4's "$user$3dssmask" (r4_rendertarget.cpp, L8): the scope silhouette the
	//	3DSS border shader reads to draw the ring around the lens. Created only
	//	under o.ssfx_core when the install ships both fix shaders; null otherwise.
	ref_rt rt_ssfx_3dssmask;
	//	R4's s_ssfx_3dss_mask / s_ssfx_3dss_edge ("ssfx_3dss_mask",
	//	"ssfx_3dss_border"): mask-only and border draws of the reticle meshes
	//	(CRender::render_scope_fix). Resolved lazily on the first scope frame
	//	for the reason s_ssfx_water is (constant-setup list registered after
	//	Create()), and guarded on BOTH the .s file and the loaded script
	//	library for the same stub_default-substitution reason. A failed resolve
	//	latches and leaves both null: the reticle then draws without the gap
	//	fix.
	ref_shader s_ssfx_3dss_mask;
	ref_shader s_ssfx_3dss_edge;
	BOOL ssfx_3dss_fix_init();
	//	Resolves once (latched) and reports whether both materials are usable.
	BOOL ssfx_3dss_fix_ensure();
	BOOL m_ssfx_3dss_fix_tried = FALSE;
	BOOL m_ssfx_3dss_fix_ready = FALSE;
	//	TRUE when this frame's phase_ssfx_hudfull cleared and filled rt_ssfx_taa
	//	and rt_hud_zb. The upscaled-position pass only samples rt_ssfx_taa as
	//	s_fullres_hud (any value with z > 0.05 replaces the position) while this
	//	holds, and the reticle/afterupscaling draws depth-test against rt_hud_zb
	//	only while it holds. Reset at the start of the pass.
	BOOL m_hudfull_done = FALSE;
	//	R4's SSFX_FULLRES_STENCIL block (o.ssfx_core, every frame, after TAA):
	//	clears rt_ssfx_taa to 0 and rt_hud_zb to 1, then draws the un-jittered HUD
	//	(CRender::render_hudfull) and the scope mesh silhouette into them. Returns
	//	m_hudfull_done.
	BOOL phase_ssfx_hudfull();
	//	R4's "Render stuff after upscaling" block: the afterupscaling(true)
	//	entries into post_scene() with the HUD depth (the base depth when the
	//	HUD pass could not run and no upscaler is active).
	void phase_ssfx_afterupscaling();
	//	Depth for the draws into post_scene() after the resolve: the HUD depth
	//	while the HUD pass ran, else the scene's own depth. With an upscaler
	//	active the scene depth is render-sized against an output-sized colour,
	//	so there is no fallback: post_draw_blocked() says those draws must wait.
	ID3DDepthStencilView* post_scene_depth();
	BOOL post_draw_blocked() const;

	//	R4's registry aliases/size/format (r2_types.h: rt_ssfx_taa is registered as
	//	r2_RT_ssfx_taa_data = "$user$ssfx_rt_ssfx_taa_data" and rt_prev_color as
	//	r2_RT_ssfx_taa_pv_frame = "$user$ssfx_taa_pv_frame"; r2_RT_ssfx_accum = "$user$ssfx_accum";
	//	r4_rendertarget.cpp's CRenderTarget::CRenderTarget() - both full-res
	//	A16B16G16R16F, created unconditionally). rt_ssfx_taa is TAA's own
	//	persistent "prepared motion vector" history, ping-ponged via a copy
	//	each frame (this file's phase_ssfx_taa reads last frame's value before
	//	overwriting it, same shape as R4's own E[0]). rt_ssfx_accum is E[0]'s
	//	scratch destination before that copy - R4 reuses this SAME buffer for
	//	volumetric accumulation elsewhere in its own frame (r2_types.h's
	//	r2_RT_ssfx_accum define, "SSS Volumetric"); R5's own volumetric
	//	accumulator is the unrelated, rt_vol_spot (full-
	//	resolution, a different shape for a different reason - see its own
	//	header comment), so no multiplexing is needed here and this pair stays
	//	TAA-dedicated.
	//	Under o.ssfx_core the full-resolution HUD pass (phase_ssfx_hudfull)
	//	repurposes rt_ssfx_taa after TAA each frame, exactly as R4 does: it is
	//	cleared and the un-jittered HUD G-buffer output is drawn into it, which
	//	is what the upscaled-position pass samples as s_fullres_hud. TAA only
	//	reads it earlier in the same frame, before that pass, so the one
	//	cross-frame consequence is R4's own: next frame's E[0] history read
	//	sees the HUD pass output instead of the TAA copy.
	ref_rt rt_ssfx_taa;
	ref_rt rt_ssfx_accum;

	//	Distortion offsets, written by water and glass. Their shaders do not
	//	output colour: they encode a screen-space offset as offset*0.5+0.5 in
	//	RG. Decoded in phase_combine_final, R4's application point, so the
	//	offset displaces the LDR image AFTER the forward set (particles, rain,
	//	water, PP-UI) has drawn into it - as combine_2_naa.ps does. Applying it
	//	in the composite instead, against rt_Color, left every one of those
	//	rigid. The R5_NO_BLOOM composite arm still applies it the old way,
	//	because on that path combine_final never runs.
	//
	//	Its own registry name, NOT r2_RT_generic1 - see CRenderTarget::Create.
	ref_rt rt_Distort;

	//	R4's rt_fakescope: "$user$scopeRT" (r2_RT_scopert), A8R8G8B8, full
	//	res, no in-engine writer. See CRenderTarget::Create.
	ref_rt rt_ScopeRT;

	//	Dedicated menu colour/mask targets, R4's render_menu() shape - own
	//	$user$ names, NOT r2_RT_generic0/1 (R5 already claims those for
	//	rt_scene/ rt_bloom_src) and NOT rt_Distort above, whose own comment
	//	already explains why: rt_Distort carries heat-shimmer UV offsets for
	//	phase_combine_final, a different contract than a menu lens-warp mask,
	//	and feeding one into the other would push garbage through the
	//	displacement read. rt_menu_color is R4's rt_Generic_0 step (the menu
	//	colour, undistorted); rt_menu_mask is R4's rt_Generic_1 step (the
	//	distortion mask OnRenderPPUI_PP draws, cleared to R4's 127/127/0/127
	//	neutral - see menu_mask_begin). Both consumed by the corpus `distort`
	//	shader (r3\distort.ps/.s) in menu_distort_composite.
	ref_rt rt_menu_color;
	ref_rt rt_menu_mask;

	//	Sun shadow map. Depth only - the shadow elements the r3 shaders carry
	//	write no colour, which is why this scope binds zero colour attachments.
	//	Square and independent of the screen: it is the sun's view, not the
	//	camera's.
	//	Sun shadow cascades, near to far. R4 splits its sun shadow three ways
	//	(R_sun.cpp) with ps_r2_sun_near = 20 m for the nearest; a single cascade
	//	spread over the whole range is what made R5's shadows blocky - 160 m over
	//	2048 texels is 7.8 cm per texel everywhere, near and far alike.
	ref_rt rt_smap[R5_SMAP_CASCADES];

	//	Quarter-res R32F minmax reduction of rt_smap[0]'s raw depth (R4's
	//	rt_smap_depth_minmax, r4_rendertarget.cpp) - built once per frame
	//	(phase_smap_minmax_build, only when
	//	r5_minmax_sm_mode()/r5_use_minmax_sm_this_frame() resolve on) and sampled
	//	by scene_shadow()'s near-cascade (casc==0) cheap_reject early-out.
	//	Created only when the mode is not OFF at Create() time (see Create()'s own
	//	comment); an empty ref_rt here means the feature is unconditionally off
	//	for this session.
	ref_rt rt_smap_minmax;


	//	Adaptive exposure. R4 meters the frame through a reduction chain and
	//	feeds the average back as the tonemap scale
	//	(r4_rendertarget_phase_luminance.cpp), which is why DX11 recovers over
	//	a second or two when the view swings into the sun. A fixed middlegray
	//	cannot do that: it clips whatever the weather happens to make bright.
	//	Two passes rather than R4's three. R4 reduces 256 -> 64 -> 8 -> 1 off
	//	its bloom target, which R5 does not have; sampling rt_Color into an 8x8
	//	with 64 taps per cell meters 4096 points directly, the same order of
	//	coverage for one pass fewer. R4's r2_RT_luminance_t64: the 64x64 middle
	//	stage of the 256->64->8->1 chain. Without it the meter has to jump
	//	straight from the chain head to 8x8, which no tap budget can cover
	//	completely - and an incompletely covered average is a view-dependent
	//	one.
	ref_rt rt_LUM_64;
	ref_rt rt_LUM_8;

	//	The scale itself, ping-ponged: the final pass reads last frame's value to
	//	smooth against and writes this frame's, so one cannot be both.
	ref_rt rt_LUM_pool[2];

	//	R4's t_LUM_dest: the alias sky2.vs samples as s_tonemap in the VERTEX
	//	stage. Not a target - it borrows the completed pool's surface each
	//	frame so the sky is exposed BEFORE sky2.ps applies its own curve.
	ref_texture t_LUM_dest;

	//	Dynamic light accumulation. RGBA16F, additive blend, cleared black
	//	each frame. Every point/spot light draws its contribution here; the
	//	composite samples it and adds it to the sun+ambient term before fog
	//	and tonemap. Registry name is R4's, since shader resolution goes
	//	through the name.
	ref_rt rt_Accumulator;

	//	Volumetric spot-cone accumulation. RGBA16F, same shape as
	//	rt_Accumulator and same reason: additive across lights, cleared black
	//	by its first writer each frame, so it holds meaningless data on a frame
	//	with no volumetric producer (see m_vol_spot_written_this_frame). R4's
	//	counterpart is rt_Generic_2 (phase_vol_accumulator,
	//	r4_rendertarget_phase_combine.cpp) - a dedicated scratch target rather
	//	than drawing into rt_scene directly, because rt_scene doesn't exist yet
	//	at phase_accumulate time (it's produced later, by phase_composite).
	//	phase_volumetric_spot tonemaps and additively blends this into rt_scene,
	//	R4's phase_combine_volumetric slot.
	ref_rt rt_vol_spot;

	//	Screen-space ambient occlusion, one R16F channel of 0..1 per pixel,
	//	cleared to 1.0 - no occlusion - at scope open, so a frame in which the
	//	AO pass does not run still reads as identity. Written by phase_ssao,
	//	sampled by the ambient term of the composite and of the exposure
	//	meter, always through a normalised texcoord. Registry name is R4's,
	//	so a mounted body resolves it by R4's alias.
	//
	//	The EXTENT follows the active AO family and is not always the screen:
	//	R4 rasterises its ssao-calc element at half the screen on each axis
	//	while handing the shader full-screen G-buffer constants, and this
	//	backend takes the raster extent from the bound attachment rather than
	//	from a separate viewport call, so that halving lives in the target
	//	itself. The HDAO families rasterise full-screen.
	ref_rt rt_ssao;

	//	The downsampled depth R4's opt-data AO family reads as s_half_depth.
	//	Registry name is R4's, so a mounted body resolves it by that alias.
	//	Created only when the opt-data option is on, at half the device extent
	//	on each axis when the half-data option is also on and at the full extent
	//	otherwise, in a single-channel float whose width follows the vendor.
	//	Colour attachment only: the pass that fills it binds no depth-stencil.
	//	Pure per-frame scratch - its writer clears it and then covers all of it,
	//	so nothing carries across frames and a resolution change only re-creates
	//	it at the new extent. When the option is off the target does not exist
	//	and every read of the name lands on the unbound-slot stand-in, which is
	//	the same value R4 produces in that configuration.
	ref_rt rt_half_depth;

	//	R4's shared scratch trio (r4_rendertarget.cpp's
	//	CRenderTarget::CRenderTarget()) - rt_ssfx_temp/rt_ssfx_temp3 ping-pong
	//	across BOTH phase_ssfx_ao's own blur chain and
	//	phase_ssfx_il's, since R4 never runs the two concurrently within a
	//	frame (r4_rendertarget_phase_combine.cpp's
	//	CRenderTarget::phase_combine: AO's four blur draws finish before IL's
	//	first one starts). rt_ssfx_ao is phase_ssfx_ao's own persistent history
	//	- this frame's pre-blur build result, sampled next frame's build pass
	//	for the temporal blend (r4_rendertarget_phase_ssao.cpp's
	//	CRenderTarget::phase_ssfx_ao, CopyResource). Created UNCONDITIONALLY -
	//	R4's own choice (r4_rendertarget.cpp's CRenderTarget::CRenderTarget()
	//	creation calls sit outside any o.ssfx_ao/o.ssfx_il guard, unlike its
	//	rt_ssfx_bloom* block a few lines below, which IS gated - see
	//	rt_ssfx_bloom1's own comment). o.ssfx_ao/o.ssfx_il gate the PASS, not
	//	the target, exactly as R4 gates them.
	ref_rt rt_ssfx_temp;
	ref_rt rt_ssfx_temp3;
	ref_rt rt_ssfx_ao;

	//	Previous-frame view-space position (P.xyz+material, same layout as
	//	rt_Position), R4's rt_ssfx_prevPos. Refreshed once per frame - a plain
	//	copy of THIS frame's rt_Position - after every SSFX consumer that reads
	//	last frame's value has had its turn: R4's ssfx_PrevPos_Requiered flag
	//	collapses the AO/IL/SSR refreshes into ONE copy per frame, not one per
	//	consumer; ssfx_prevpos_update() below is that copy, and the r5.cpp call
	//	site's local bool mirrors R4's flag.
	ref_rt rt_ssfx_prevPos;

	//	rt_ssfx_temp3 above is SHARED with phase_ssfx_ao's own blur chain (see
	//	its own comment); rt_ssfx_temp2 is IL's dedicated scratch (R4's
	//	rt_ssfx_temp2, r4_rendertarget.cpp), and rt_ssfx_il is IL's own
	//	persistent build-pass history (R4's rt_ssfx_il, r4_rendertarget.cpp) -
	//	the IL counterpart of rt_ssfx_ao above. Created unconditionally, same
	//	reasoning as rt_ssfx_ao's own comment.
	ref_rt rt_ssfx_temp2;
	ref_rt rt_ssfx_il;

	//	R4's exact registry aliases/sizes/formats. Gated on o.ssfx_bloom AT
	//	CREATE TIME - R4's own choice for this effect (unlike rt_ssfx_ao/
	//	rt_ssfx_temp/rt_ssfx_il/rt_ssfx_temp2 above, which R4 creates
	//	unconditionally - see rt_ssfx_ao's own comment for the contrast).
	//	R4's final combine reads the completed bloom pyramid as "s_ssfx_bloom"
	//	(blender_combine.cpp) and, when o.ssfx_bloom is live, ALSO redraws
	//	r_dsgraph_render_emissive's list a second time into
	//	rt_ssfx_bloom_emissive. R5 does both: CRender::render_scene_emissive
	//	(r5.cpp) redraws its collected list into rt_ssfx_bloom_emissive, gated on
	//	o.ssfx_bloom, before clearing that list, and phase_ssfx_bloom's BUILD
	//	pass samples it as s_emissive (r5_rendertarget.cpp). rt_ssfx_bloom1 (the
	//	pyramid's final result) is OFFERED to the final combine as "s_ssfx_bloom"
	//	by final_init, but with the stock corpus nothing consumes it there:
	//	combine_2_naa.ps picks s_ssfx_bloom over s_bloom under `#ifdef
	//	SSFX_BLOOM`, and the winning check_screenspace_BLOOM.h has `//#define
	//	SSFX_BLOOM` COMMENTED OUT, so the mounted body never declares the
	//	resource and `#else` takes s_bloom. final_init's bind is therefore
	//	reflection-optional: it takes effect once a mod re-enables that define
	//	and costs one table lookup until then. g_FinalAAPS (R2FLAG_AA, legacy
	//	path) is the same shape for its own reason - the SSFX corpus ships no
	//	combine_2_aa.ps override, so R4's own r2_aa path never samples it either.
	ref_rt rt_ssfx_bloom1;
	ref_rt rt_ssfx_bloom_emissive;
	ref_rt rt_ssfx_bloom_lens;
	ref_rt rt_ssfx_bloom_tmp2;
	ref_rt rt_ssfx_bloom_tmp4;
	ref_rt rt_ssfx_bloom_tmp8;
	ref_rt rt_ssfx_bloom_tmp16;
	ref_rt rt_ssfx_bloom_tmp32;
	ref_rt rt_ssfx_bloom_tmp64;
	ref_rt rt_ssfx_bloom_tmp32_2;
	ref_rt rt_ssfx_bloom_tmp16_2;
	ref_rt rt_ssfx_bloom_tmp8_2;
	ref_rt rt_ssfx_bloom_tmp4_2;

	//	R4's dedicated 1/8-resolution blur pair, exact registry aliases/format
	//	(r4_rendertarget.cpp: r2_RT_ssfx_volumetric/_tmp, w/8, h/8,
	//	D3DFMT_A16B16G16R16F) - created UNCONDITIONALLY, R4's own choice (that
	//	creation line sits outside the o.ssfx_bloom/o.ssfx_sss guards
	//	immediately above it). Size is m_width/m_height / RImplementation.o.volsize
	//	(r5_rendertarget.cpp's Create()); o.volsize is derived in r5_stubs.cpp
	//	from R4's -volumetric1/2/4 launch switches, default 8.
	ref_rt rt_ssfx_volumetric;
	ref_rt rt_ssfx_volumetric_tmp;

	//	R4's exact registry alias/size/format (r2_types.h: r2_RT_ssfx_rain =
	//	"$user$ssfx_rain"; r4_rendertarget.cpp, w/8 x h/8, D3DFMT_A8R8G8B8,
	//	"Rain refraction buffer"), created UNCONDITIONALLY - R4's own creation
	//	line sits in the same unconditional block as rt_ssfx_volumetric above.
	//	NOT rt_rain_patch (this file's own vanilla wet-surface scratch,
	//	phase_rain's E1/E2/E3 set) - orthogonal targets under two different
	//	registry names feeding two unrelated shader groups; see
	//	phase_ssfx_rain's own header comment for the full rationale.
	ref_rt rt_ssfx_rain;

	//	R4's build scratch (r2_RT_ssfx, "$user$ssfx", r4_rendertarget.cpp) -
	//	NOT rt_ssfx_temp. SSR's build element (E[0]) and SSS's build element
	//	both target this SAME buffer at different points in the frame (R4 never
	//	runs the two concurrently - SSS's call site is CRender::Render, well
	//	before phase_combine's own SSR call site), one buffer over from the
	//	AO/IL scratch trio's own sharing.
	ref_rt rt_ssfx;

	//	SSR's persistent one-frame-old reflection history (R4's rt_ssfx_ssr,
	//	r4_rendertarget.cpp, r2_RT_ssfx_ssr, D3DFMT_A8R8G8B8, full res),
	//	created UNCONDITIONALLY on the SAME line R4 creates
	//	rt_ssfx_ao/rt_ssfx_il - see rt_ssfx_ao's own header comment for why.
	ref_rt rt_ssfx_ssr;

	//	R4's rt_Generic_temp ("$user$generic_temp", r4_rendertarget.cpp non-
	//	HDR10 branch, D3DFMT_A8R8G8B8, full res) - a same-frame copy of the
	//	just-composited scene (R4's rt_Generic_0, R5's rt_scene) taken
	//	immediately after phase_composite, before phase_ssfx_ssr reads it as
	//	"s_rimage" (both SSR's build and combine elements bind "s_rimage" to
	//	this exact registry name, blender_blur.cpp).
	ref_rt rt_ssfx_generic_temp;
	//	Reused by phase_ssfx_fog_scattering (this file's own section) as its
	//	dest_rt ping-pong scratch - R4 borrows rt_Color/rt_Generic for that,
	//	never concurrently with SSR's own use of this buffer (fog runs much
	//	later in the frame, after SSR/water/forward/bloom have all finished
	//	with it).

	//	R4's screen-space shadow targets, created GATED on o.ssfx_sss AT CREATE
	//	TIME - R4's own choice for this effect (unlike
	//	rt_ssfx_ao/rt_ssfx_temp/rt_ssfx above, which R4 creates unconditionally
	//	- see rt_ssfx_ao's own comment for the contrast; this matches
	//	rt_ssfx_bloom1's gated-at-create precedent instead). rt_ssfx_sss is
	//	phase_ssfx_sss's own persistent history.
	//	rt_ssfx_sss_ext/rt_ssfx_sss_ext2/rt_ssfx_sss_tmp are the targets of R4's
	//	EXTENDED (point/spot-light) SSS arm, created under the SAME create-time
	//	gate and written every frame o.ssfx_sss is live and
	//	ps_ssfx_sss_quality.w > 0 by CRenderTarget::phase_ssfx_sss_ext
	//	(r5_rendertarget.cpp; see its declaration below for the side table keyed
	//	by CLight_R5* that stands in for R4's per-light SSS slot fields).
	//	rt_ssfx_sss_ext/rt_ssfx_sss_ext2 are the producer's two-slot temporal
	//	history (R4's CopyResource destinations); rt_ssfx_sss_tmp is BOTH its
	//	build scratch AND its final combined output - the buffer R4's
	//	blender_light_point.cpp/blender_light_spot.cpp sample as "s_ssfx_sss".
	//	g_AccumPointPS/g_AccumSpotPS (r5_rendertarget.cpp) declare and sample
	//	"s_ssfx_sss" through "smp_rtlinear", gated per-light by an "sss_id"
	//	cbuffer field CRenderTarget::phase_accumulate uploads from
	//	r5_ssfxsssext_slot_of(L) (the same eight-slot table) - exactly R4's
	//	accum_base.ps gate/sample shape. accum_init binds this target's texture
	//	into both reflections the same way it binds s_lmap above.
	ref_rt rt_ssfx_sss;
	ref_rt rt_ssfx_sss_ext;
	ref_rt rt_ssfx_sss_ext2;
	ref_rt rt_ssfx_sss_tmp;

	//	R4's water-SSR reflection save (r2_RT_ssfx_water, r4_rendertarget.cpp)
	//	and independent wave height map (r2_RT_ssfx_water_waves,
	//	r4_rendertarget.cpp, 512x512 - NOT full res), both created UNCONDITIONALLY
	//	alongside rt_ssfx_ao/ rt_ssfx_ssr - see rt_ssfx_ao's own header
	//	comment. rt_ssfx_water holds a REAL reflection only on frames where
	//	phase_ssfx_water_ssr's build ran (its shader resolved and water was
	//	collected); otherwise it holds the black seed that function clears
	//	rt_ssfx_temp to - see phase_ssfx_water_blur's own header comment.
	ref_rt rt_ssfx_water;
	ref_rt rt_ssfx_water_waves;

	//	Scratch for the rain patch pass (E1's perturbed normal + strength).
	//	Dedicated, where R4 borrows rt_Accumulator. Borrowing would tie this
	//	pass's correctness to another phase's clear discipline, and reading a
	//	stale (N, s) here is a near-constant term on every geometry pixel - a
	//	flat grey frame. Not worth saving one target.
	ref_rt rt_rain_patch;
	ref_rt rt_rain_smap;
	u32 m_rain_smap_size = 0;

	//	Per-light spot shadow map. ONE physical target, reused serially - see
	//	CRender::render_spot_smap (r5.cpp) for why there is no atlas. Small and
	//	fixed: this lights a room-scale radius, not the sun's whole view
	//	frustum, so it does not need cascade-sized resolution.
	//	Every shadowing spot renders and is consumed the SAME frame, inside the
	//	SAME light's loop iteration (CRenderTarget::phase_accumulate), so a single
	//	physical target, overwritten by each shadowing spot in turn and sampled by
	//	that light's accumulate draw before the loop moves on, is the R4-parity
	//	minimum: R4 also renders into one smap per light per frame and consumes it
	//	immediately, through atlas rect offsets into one shared texture, where a
	//	whole-texture swap is cheaper here and needs no allocator. Nothing needs to
	//	know WHICH light last rendered into it, so there is no cross-frame
	//	identity tracking.
	ref_rt rt_spot_smap;
	//	Four cached physical targets, one per fixed bucket size
	//	(768/1024/1280/1536), backing rt_spot_smap above. rt_spot_smap itself
	//	is a REPOINTABLE ALIAS into whichever bucket the frame's
	//	current light needs - these four own the actual GPU allocations and are
	//	never destroy()ed once created, so switching buckets never reallocates.
	//	Lazily created: a scene that never asks for the 1536 bucket never pays
	//	for it.
	ref_rt rt_spot_smap_bucket[4];

	//	Six faces of ONE point light's shadow, index order
	//	CRender::build_point_xform's own (+X,-X,+Y,-Y, +Z,-Z). Six flat 2D
	//	depth targets, NOT a Vulkan cube image with array layers: a full
	//	static-caster walk over a 28,718-visual level runs ~2.0-2.1ms CPU,
	//	dominated by the walk itself (0.6% hit rate), so six per-face caster
	//	walks cost roughly SIX TIMES that regardless of what the target looks
	//	like, and per-face frustum culling (build_point_xform's
	//	out_center/out_radius, reused with CFrustum::testSphere_dirty exactly
	//	as render_spot_smap does) is what actually buys anything. A true cube
	//	render target would also cut accumulate from six draws to one, but
	//	VK_RenderTargets::Create is 2D-only (arrayLayers pinned to 1,
	//	vkRenderTarget.cpp), and CUBE_COMPATIBLE layers plus six per-layer
	//	attachment views are not worth that plumbing to save a handful of
	//	full-screen accumulate draws next to a walk costing orders of magnitude
	//	more. Six 512x512 D32_SFLOAT targets (D24S8 only if the device cannot
	//	attach+sample+filter D32_SFLOAT), the same flat-guess size as
	//	rt_spot_smap above.
	//	ONE point light's worth AT A TIME, not one set per light - the same
	//	reused-serially-per-light storage as rt_spot_smap (see that member's
	//	comment): the set is overwritten by each shadowing point light in turn
	//	and sampled by that light's up-to-six accumulate draws before the loop
	//	moves to the next one, never held across two lights' turns. No cap, no
	//	ranking, no ownership pick: every shadowing point light renders,
	//	matching R4. Sector-scoped gather already bounds the per-face walk cost
	//	the way it bounds spot's.
	ref_rt rt_point_smap[6];
	//	Same bucket-cache mechanism as rt_spot_smap_bucket above, one set of
	//	four per face - see ensure_point_smap_size's own comment.
	ref_rt rt_point_smap_bucket[6][4];

	//	The bloom set, R4's shapes end to end. rt_scene and rt_bloom_src are
	//	R4's rt_Generic_0 / rt_Generic_1: the composite's dual output - the
	//	tonemapped LDR frame and the pre-curve high image (rgb*scale/def_hdr,
	//	common_functions.h tonemap()). rt_bloom_1/rt_bloom_2 are the 256x256
	//	ping-pong chain (BLOOM_size_X/Y). All four exist or none does:
	//	m_bloom_ok keys the composite's MRT shape, the forward retarget and the
	//	final combine together.
	ref_rt rt_scene;
	ref_rt rt_bloom_src;
	//	Upscaling (r5_upscaler.h). All three exist only while an upscaler is active, and are output-sized.
	//	  rt_upscale_out  what the upscaler writes: FP16 with storage usage, because the SDR scene format
	//	                  is not a storage format on every device.
	//	  rt_sceneAA      R4's rt_sceneAA: the upscaled frame in the scene's own format, after the sharpen
	//	                  pass. The post chain starts here instead of at rt_scene (post_scene()).
	//	  rt_hud_zb       depth for the output-size HUD, scope mask and after-upscaling draws. Without an
	//	                  upscaler this is rt_tempzb itself; with one, rt_tempzb stays render-sized for the
	//	                  3DSS lens shaders that sample it during the scene.
	ref_rt rt_upscale_out;
	ref_rt rt_sceneAA;
	ref_rt rt_hud_zb;
	//	These targets were built for an upscaler. The frame asks this, never the console mode: the mode can
	//	change before the targets are rebuilt, and the frame can only be drawn the way its targets allow.
	//	A ref_rt stays non-null when its GPU image could not be created, so the image decides.
	bool upscaling() const { return r5_rt_has_image(rt_sceneAA); }
	//	Steps the main-frame sequence once per non-SVP frame.
	void upscale_step_frame();
	//	The Halton jitter of the main frame `frames_back` ago; zero on an SVP frame.
	Fvector2 upscale_jitter(u32 frames_back) const;
	//	The image the post chain starts from: the upscaled frame, or the scene when nothing upscales.
	ref_rt& post_scene() { return upscaling() ? rt_sceneAA : rt_scene; }
	ref_rt rt_bloom_1;
	ref_rt rt_bloom_2;

	//	Last frame's composited scene colour, for the screen-space reprojection
	//	consumers (SSR, water blur, motion blur, SSS...). R4 ties its own copy
	//	(rt_ssfx_prev_frame, r4_rendertarget.h) to TAA alone - phase_ssfx_taa
	//	(rendertarget_phase_smaa.cpp) is its ONLY writer - so mirroring that wiring
	//	would leave every OTHER consumer without a previous-colour source. It is
	//	captured unconditionally instead (CRender::CaptureFrameHistory, r5.cpp)
	//	whenever a real scene frame renders, like rt_MotionVectors' infrastructure.
	//	Source is FinalCompositeSource() (declared below, next to
	//	SceneComposited()) - m_smaa_drew ? rt_smaa_out : pp_chain_src() - NOT
	//	always rt_scene: a live postprocess effector (DoF, gas-mask) or SMAA can
	//	leave the frame's latest image in rt_pp_scratch or rt_smaa_out, and
	//	blitting a fixed rt_scene would capture a stale intermediate on those
	//	frames. NOT "rt_Color" either: R5 has no analogue of R4's rt_Color (R4's
	//	fully composited main scene target); R5's OWN rt_Color (top of this file)
	//	is the G-buffer albedo+gloss attachment, and blitting it here would
	//	capture pre-lighting data. rt_scene (R4's rt_Generic_0), FinalCompositeSource()'s
	//	fallback and common case, is the earliest point R5 holds a FULLY
	//	composited frame, written unconditionally by the deferred lighting
	//	composite before the optional bloom/final-gamma refinements, so it is
	//	present on every real scene frame whichever of THOSE stages ran or
	//	failed. Same size/format as rt_scene (Create()) so the capture blit
	//	never stretches. The registry name is R4's r2_RT_ssfx_taa_pv_frame
	//	(Create(), r5_rendertarget.cpp) even though the write trigger differs.
	//	CaptureFrameHistory checks SceneComposited() before blitting, so when
	//	composite never once succeeds this stays whatever it last held
	//	(uninitialized) rather than copying garbage forward.
	ref_rt rt_prev_color;
	//	R4's sunshafts pair (r4_rendertarget.cpp), full resolution, ping-ponged
	//	by the three radial blurs between the mask and the blend.
	ref_rt rt_sunshafts_0;
	ref_rt rt_sunshafts_1;

	//	SMAA 1x. rt_smaa_edge / rt_smaa_blend are R4's rt_smaa_edgetex and
	//	rt_smaa_blendtex, same full-screen A8R8G8B8 shape
	//	(r4_rendertarget.cpp, the SMAA block). rt_smaa_out is the
	//	neighbourhood-blend destination: R4 borrows rt_Color for it and copies
	//	the result back into rt_Generic_0 (rendertarget_phase_smaa.cpp), which
	//	R5 declines for the reason rt_rain_patch is dedicated - a borrowed
	//	buffer owes its contents to another phase's contract, and this one
	//	breaks the moment anything after the composite wants the albedo again.
	//	The dedicated target also removes R4's whole-surface CopyResource.
	//	Allocated when r2_smaa is on at Create, or by phase_smaa on the first
	//	frame it runs with r2_smaa on (smaa_targets_create); until then all
	//	three are null. Nothing reads them while r2_smaa is off: phase_smaa is
	//	their only writer and m_smaa_drew gates every other reader.
	ref_rt rt_smaa_edge;
	ref_rt rt_smaa_blend;
	ref_rt rt_smaa_out;

	//	R4's rt_ui_pda. The in-hands 3D PDA screen is NOT drawn where it
	//	appears: CLevel::OnRender draws the whole 2D PDA dialog onto the
	//	backbuffer BEFORE the scene renders, then asks the renderer to capture
	//	the backbuffer into this target (CRender::RenderToTarget). The PDA
	//	model's screen face carries shader `pda_overlay`, whose pixel shader
	//	samples it as s_pdascreen through the registry name r2_RT_ui
	//	("$user$ui"). Without the target that name resolves to no surface at
	//	all, the descriptor push substitutes the 1x1 transparent-black stand-in
	//	(VK_TextureRegistry::View), and pda_overlay.ps returns
	//	float4(0,0,0, pda_params.x) * pda_params.z - opaque black over the
	//	whole screen face, which is the failure mode. The detector
	//	and dosimeter screens are unaffected because they go through
	//	CHudItem::render_item_3d_ui / UIRender instead and never touch a target.
	ref_rt rt_ui_pda;

	//	The actor post-process hand-off buffer - R4's rt_Color in its
	//	PP_Complex arm (r4_rendertarget_phase_combine.cpp: `if (PP_Complex)
	//	u_setrt(rt_Color, 0, 0, HW.pBaseZB)`). Only bound on frames where an
	//	effector is actually live; see CRenderTarget::pp_begin.
	//
	//	Dedicated rather than borrowed for the reason rt_rain_patch is: the
	//	obvious donor, rt_bloom_src, is dead by combine_2 time only as long as
	//	nothing later in the chain reuses it.
	ref_rt rt_pp;

	//	The blur octave chain, R4's exact registry names and sizes - three
	//	octaves, a horizontal scratch and a vertical/final target apiece, all
	//	A8R8G8B8. Every "Horizontal" pass reads the SAME source
	//	(r2_RT_generic0/rt_scene), not a cascade off the previous octave - see
	//	blender_blur.cpp's cases 0/2/4, all three bind r2_RT_generic0.
	ref_rt rt_blur_h_2, rt_blur_2;
	ref_rt rt_blur_h_4, rt_blur_4;
	ref_rt rt_blur_h_8, rt_blur_8;

	//	R4's phase_pp_bloom target (rendertarget_phase_pp_bloom.cpp), full-
	//	screen A8R8G8B8. Vanilla note: pp_bloom.ps is a 7-line identity stub on
	//	stock 1.5.3 (ground state, verified against.../r3/pp_bloom.ps - `return
	//	float4(s_image.Sample(smp_nofilter, I.tc0).xyz, 1.0);`) - the target
	//	and the arm both exist regardless, because a mod can replace the .ps and
	//	R4 always runs this schedule slot (r4_rendertarget_phase_combine.cpp's
	//	non-SSFX `else` branch).
	ref_rt rt_pp_bloom;

	//	R4's phase_dof E[0] destination, R4's exact registry name (r2_types.h:
	//	r2_RT_dof = "$user$dof"), full-screen A8R8G8B8 - NOT R4's
	//	HDR10-conditional format. Written by the corpus depth_of_field.ps, read
	//	back by the corpus post_processing.ps into the pp chain
	//	(phase_pp_chain's own DOF block).
	ref_rt rt_dof;

	//	R5's own scratch, no R4 counterpart: R4's post chain ping-pongs through
	//	whole-surface CopyResource (rendertarget_phase_dof.cpp and siblings),
	//	which this file declines everywhere else - see rt_smaa_out's own
	//	comment. "$user$pp_chain" is a private R5 alias, not one of R4's
	//	r2_RT_* names: nothing outside this chain ever needs to resolve it by
	//	name.
	ref_rt rt_pp_scratch;

	//	The second-viewport capture. R4's exact registry name and shape - the
	//	scope-lens shader (model_scope_lense.s) samples it by this name as
	//	s_vp2, so the alias is mod-facing and is copied verbatim. Primed before
	//	its first possible sample (phase_frame_begin, the m_lum_primed idiom)
	//	rather than left undefined until the second-viewport wiring's first
	//	capture, since a scope-lens element could in principle draw before
	//	that. Target creation/lifecycle only: the SVP-frame detection, the PDA-
	//	style capture into it, and the present-hazard restore belong to the
	//	second-viewport wiring in r5_stubs.cpp and r5.cpp.
	ref_rt rt_secondVP;

	//	The offscreen final-frame target VK_FrameLoop::BeginFrame binds
	//	instead of an acquired swapchain image on a presentation-suppressed
	//	(SVP/scope-camera) frame - CRenderDeviceRenderR5::Begin's latch
	//	(r5_stubs.cpp). Full swapchain resolution and format, owned here and
	//	created directly through RenderTargetsVK.Create() against
	//	HWVK.swapchain_format - NEVER through ref_rt/CRT::create(): that path
	//	forces a D3DFORMAT translation (vkSH_RT.cpp maps D3DFMT_A8R8G8B8 to
	//	VK_FORMAT_B8G8R8A8_UNORM unconditionally), which silently stops
	//	matching the swapchain the moment CreateSwapchain negotiates
	//	VK_FORMAT_R8G8B8A8_UNORM instead. RenderTargetsVK.Destroy()/ImageOf()/
	//	FormatOf()/ExtentOf() are this target's entire lifecycle and metadata
	//	surface, exactly like the swapchain views the frame loop drives,
	//	minus the WSI machinery. NEVER sampled by a shader - PDA/SVP capture
	//	(RenderToTarget, r5_rendertarget.cpp) and the screenshot mirror
	//	(r5_stubs.cpp) only ever copy it via r5_transfer_blit/vkCmdCopyImage -
	//	so it carries none of the CTexture/$user$ registry weight ref_rt/
	//	CRT::create() would add for a target nothing ever binds as a texture.
	VkImageView rt_frame = VK_NULL_HANDLE;

	u32 SmapSize() const { return m_smap_size; }
	//	Edge length of sun cascade c's map. Under o.ssfx_core each cascade has
	//	its own size (ssfx_cascades_resolution, as R4), so per-cascade code asks
	//	this instead of SmapSize(). 0 when the cascade has no map.
	u32 SmapCascadeSize(u32 c) const { return (c < R5_SMAP_CASCADES && rt_smap[c]) ? rt_smap[c]->dwWidth : 0; }

	BOOL Create();
	void Destroy();

	//	Cached per-light constant names - see R5LightConstNames. Filled by
	//	Create(), cleared by Destroy().
	R5LightConstNames m_const_names;

	//	Destroy() owns the shader modules. CRender's destroy() does
	//	xr_delete(Target), so without this the implicit destructor would leave
	//	VkShaderModules alive at vkDestroyDevice. Teardown belongs to the
	//	object, not to whoever happens to delete it.
	~CRenderTarget() { Destroy(); }

	BOOL Valid() const
	{
		return r5_rt_has_image(rt_Position) && r5_rt_has_image(rt_Color) && r5_rt_has_image(rt_Heat) &&
		       r5_rt_has_image(rt_MotionVectors) && r5_rt_has_image(rt_Depth) && r5_rt_has_image(rt_Distort);
	}

	//	Whether phase_composite() actually wrote THIS frame's real content into
	//	rt_scene, rather than falling back to the swapchain directly
	//	(m_bloom_ok false, phase_composite's own else branch,
	//	r5_rendertarget.cpp) or binding rt_scene as a render target and then
	//	bailing out before its first draw because its shader setup was never
	//	ready or had already failed (m_composite_ready false /
	//	m_composite_failed true, r5_rendertarget.cpp) - both private below,
	//	both real, documented degrade paths this file's own comments describe,
	//	NOT edge cases invented for this check. Valid() above answers a
	//	different question (does the G-BUFFER exist) and is true in every one
	//	of those cases, so it cannot stand in for this one.
	//	CRender::CaptureFrameHistory (r5.cpp/r5_rendertarget.cpp) needs this
	//	before trusting FinalCompositeSource() below as a source for
	//	rt_prev_color.
	bool SceneComposited() const { return m_bloom_ok && m_composite_ready && !m_composite_failed; }

	//	TRUE between phase_combine_final's pp_begin() and phase_pp() on a frame whose final
	//	combine (and the lens flares) went into rt_pp instead of the swapchain, i.e. while rt_pp
	//	holds the finished frame the actor post-process is about to present. The shader bus post
	//	stage reads and writes that image.
	bool PostImageInPP() const { return m_pp_active != FALSE; }

	//	Distortion slot: R4's mask-production slot (post-forward,
	//	post-bloom, r4_rendertarget_phase_combine.cpp) only exists when the
	//	bloom MRT set is alive - R5_NO_BLOOM has no equivalent late point,
	//	since its composite owns the swapchain directly and applies distortion
	//	itself, pre-forward, as the accepted degraded path (see the composite
	//	shader's own R5_NO_BLOOM arm). CRender::Render reads this raw
	//	m_bloom_ok, not SceneComposited() above: a composite that is ready-but-
	//	hasn't-run-yet this frame still targets the same slot the bloom set
	//	implies, where SceneComposited() would read FALSE until composite's OWN
	//	call site executes later in the same frame.
	bool BloomActive() const { return m_bloom_ok != FALSE; }

	//	The ACTUAL final pre-grading image this frame - phase_combine_final's
	//	own selection (r5_rendertarget.cpp: `aa = m_smaa_drew ? 1 : 0`, then
	//	g_final_naa[].tex[m_pp_chain][aa]) is not always rt_scene. m_pp_chain flips
	//	to 1 the moment a postprocess stage (DoF, gas-mask drops - see
	//	pp_chain_flip's own callers) writes its output into rt_pp_scratch
	//	instead of back into rt_scene (pp_chain_src()/pp_chain_dst()'s own
	//	header comment); m_smaa_drew is set the moment phase_smaa succeeds and
	//	rt_smaa_out becomes the frame's later image than either. Blitting a
	//	fixed rt_scene regardless would history a stale INTERMEDIATE whenever
	//	an effector or SMAA is active - this mirrors combine_final's own
	//	precedence (SMAA output first, else whichever of rt_scene/rt_pp_scratch
	//	m_pp_chain currently names) instead of assuming one fixed target.
	ref_rt& FinalCompositeSource() { return m_smaa_drew ? rt_smaa_out : pp_chain_src(); }

	//	Render size: the scene's targets.
	u32 Width() const { return m_width; }
	u32 Height() const { return m_height; }
	//	Output size: the post chain's targets. Equal to the render size unless an upscaler is active.
	u32 OutWidth() const { return m_out_width; }
	u32 OutHeight() const { return m_out_height; }

	// Binds the G-buffer and asks for the frame's one clear. Every later scope
	// switch inside the phase loads instead, so nothing already drawn is lost.
	void phase_scene_begin();

	// Frame-start plumbing: the one-time exposure-pool and second-viewport
	// primes, the per-frame repoint of the tonemap alias at the completed pool
	// entry, and the per-frame reset of m_sky_mv_drawn. Owns no render target.
	void phase_frame_begin();

	// Clears the dual LDR combine destination, attaches the scene
	// depth-stencil for the combine's stencil mask, and leaves BOTH colour
	// slots bound for the sky and cloud draws that precede the combine - the
	// mounted sky body writes SV_Target1 as well as SV_Target0.
	void phase_scene_combine_begin();

	// Binds rt_Distort alone and clears it to the no-offset value, for the
	// distortion elements water and glass carry.
	void phase_distort_begin();

	// Binds the shadow map as the only attachment and clears it. Zero colour
	// attachments: nothing writes colour in a depth-only pass.
	void phase_smap_begin(u32 cascade);
	void phase_rain_smap_begin();
	//	Depth-only scope for rt_spot_smap. Clears every call - it opens once
	//	per shadowing spot light this frame, and the previous light's occluders
	//	must not leak into this light's test. rt_spot_smap is re-pointed at one
	//	of four cached physical targets (rt_spot_smap_bucket[], see that
	//	member's own comment) by ensure_spot_smap_size below - not resized in
	//	place: the ONE physical target is shared by every shadowing light THAT
	//	SAME FRAME, so destroy()+create() every time r5_compute_smap_size's
	//	per-light value crossed the 1% hysteresis band thrashed it every frame
	//	whenever two lights wanted different sizes (smapP 103-109ms vs a 34.5ms
	//	baseline on the same scene).
	//	ensure_spot_smap_size snaps the requested size UP to the nearest of four
	//	fixed buckets (768/1024/1280/1536, r5_rendertarget.cpp's
	//	s_smap_bucket_sizes) and repoints rt_spot_smap at that bucket's CACHED
	//	target - created once, on first use, and never destroy()ed again, so a
	//	light alternating between buckets costs a pointer swap plus a
	//	texture-table repoint, never a GPU realloc. R4-parity density is
	//	preserved: rounding UP means the bound target's real texel density is
	//	never coarser than r5_compute_smap_size asked for, and c_smap_meta
	//	(uploaded from the bound target's own dwWidth, r5_rendertarget.cpp
	//	phase_accumulate) already reads the REAL bound size, so no shader change
	//	is needed. A genuine bucket switch must re-point every table entry
	//	accum_init/vol_spot_init snapshotted against the OLD pTexture
	//	(g_accum_sp_shadowed.tex/g_vol_spot_tex, r5_rendertarget.cpp) - see this
	//	method's definition comment for why point's own table needs no
	//	equivalent call. Called from CRender::render_spot_smap (r5.cpp) before
	//	phase_spot_smap_begin below opens the depth-clear scope - a bucket switch
	//	must land before anything binds/clears the old image.
	void ensure_spot_smap_size(u32 size);
	//	Same mechanism as ensure_spot_smap_size above, per rt_point_smap [face]
	//	against its own rt_point_smap_bucket[face][] cache - one set of four
	//	buckets PER FACE, since up to six different-sized point-light faces can
	//	each want a different bucket within the same frame. No table re-point
	//	needed here: g_accum_pt_shadowed.tex's entry is already re-read fresh
	//	from rt_point_smap[face]->pTexture every accumulate draw (the existing
	//	per-face rebind loop, r5_rendertarget.cpp) - unlike spot's single
	//	target, point never stopped rebinding per draw, so a bucket switch
	//	earlier the same frame is picked up automatically.
	void ensure_point_smap_size(u32 face, u32 size);
	void phase_spot_smap_begin();
	//	Depth-only scope for one face of rt_point_smap[6]. Same shape as
	//	phase_spot_smap_begin - clears every call, so the previous point
	//	light's (or previous face's) occluders never leak into this face's
	//	test. Opens once per FACE per shadowing point light this frame (every
	//	one of them, no ownership pick - see rt_point_smap's own
	//	comment). 'face' is 0..5, build_point_xform's own
	//	+X,-X,+Y,-Y,+Z,-Z order.
	void phase_point_smap_begin(u32 face);

	// Meters rt_bloom_src - the composite's high output, R4's rt_Generic_1 -
	// and updates the exposure scale the next frame's sky and composite
	// sample. Runs after phase_composite, ahead of phase_bloom, which is
	// R4's slot for it (r4_rendertarget_phase_bloom.cpp).
	void phase_luminance();

	// Closes the scene scope, returns to the swapchain, and draws the finished
	// frame. It is the composite equivalent - samples the G-buffer, sky, and
	// accumulator, applies fog and tonemap.
	void phase_composite();

	// Binds the LDR image the composite just wrote at slot 0, with the scene
	// depth (rt_Depth) still attached. The forward pass draws into this after
	// the tonemap - R4's "Forward rendering" block binds rt_Generic_0 with
	// HW.pBaseZB the same way (r4_rendertarget_phase_combine.cpp). With the
	// bloom set alive that image is rt_scene; without it, the swapchain.
	// with_heat attaches rt_Heat at slot 1, R4's forward set
	// u_setrt(rt_Generic_0, rt_Heat, rt_ssfx_motion_vectors, HW.pBaseZB) -
	// the forward/particle/rain draws, whose hot-emitter shaders write
	// SV_Target1. The water draw passes FALSE: R4's own water slot binds
	// u_setrt(rt_Generic_0, 0, 0, HW.pBaseZB), slot 1 empty. PrewarmPipelines
	// (r5_loader.cpp) mirrors both shapes; change them together or every
	// prewarmed PSO of the changed shape misses.
	void phase_forward_begin(BOOL with_heat);

	//	R4's phase_bloom, ported pass for pass: the build bright-passes the
	//	high image into rt_bloom_1 (alpha-blended over last frame's chain,
	//	the temporal factor R4 carries in f_bloom_factor), then the gauss
	//	X/Y pair - or the fast box pair under R2FLAG_FASTBLOOM - ping-pongs
	//	bloom_1 -> bloom_2 -> bloom_1. Skipped while the G-buffer visualiser
	//	is up so a debug frame never leaves residue in the chain.
	void phase_bloom();

	//	R4's screen-space sun shafts (rendertarget_phase_sunshafts.cpp): a sky
	//	mask, three radial blurs toward the sun, and a blend into the LDR.
	//	Sits between the forward block and bloom, R4's slot exactly. No-ops
	//	unless r2_sunshafts_mode selects the screen-space chain AND the
	//	weather carries shaft intensity - R4 gates on both.
	void phase_sunshafts();

	//	R4's OTHER sun-shaft path (r4_rendertarget_accum_direct.cpp
	//	accum_direct_volumetric + r3/accum_volumetric_sun.ps): marches the FAR
	//	sun cascade along the view ray and adds the integrated sunlight into
	//	the LDR. Answers r2_sunshafts_mode volumetric and combined, the two
	//	tokens the screen-space chain above declines; runs immediately before
	//	it, R4's order (phase_combine calls phase_combine_volumetric first).
	//	A true no-op in every other mode - nothing compiles, nothing binds.
	void phase_volumetric_sun();

	//	R4's legacy volumetric arm: tonemaps the shared volumetric
	//	accumulator and additively blends the result into rt_scene. The
	//	accumulator is written by phase_accumulate's per-light cones, for both
	//	SPOT and POINT - POINT reuses the same march with a spherical falloff
	//	in place of the cone test and needs no shadow map - and by the sun
	//	march. Readiness is this pass's OWN: either producer alone is enough
	//	to make the composite worth running, so neither producer's failure may
	//	discard the other's output.
	//
	//	Runs where R4's phase_combine_volumetric runs relative to
	//	phase_combine, i.e. ahead of the screen-space shaft chain, so
	//	immediately before phase_sunshafts and mirroring
	//	phase_volumetric_sun's slot one line above.
	//
	//	A light qualifies on its own opt-in (CLight_R5::get_volumetric) and
	//	nothing else - that is the ONLY per-light gate for either type, and
	//	neither type additionally requires a shadow map this frame.
	void phase_volumetric_spot();

	//	R4's SSFX volumetric blur arm (CBlender_ssfx_volumetric_blur,
	//	blender_blur.cpp; CRenderTarget::phase_ssfx_volumetric_blur,
	//	rendertarget_phase_blur.cpp, shared xrRender). R4 calls this once per
	//	frame after every light has accumulated, BEFORE
	//	phase_combine_volumetric's tonemap-and-add - phase_volumetric_spot's
	//	own R4-parity slot. Called from the r5.cpp frame function immediately
	//	after phase_accumulate, same R5P_vol_spot timer phase_volumetric_spot
	//	already uses further down. Gated on o.ssfx_volumetric at that call
	//	site, R4's exact condition (r4_R_render.cpp: `if (o.ssfx_volumetric)`).
	void phase_ssfx_volumetric_blur();

	//	SMAA 1x, R4's three passes in R4's slot: edge detection, blending
	//	weight calculation, neighbourhood blending, run on the tonemapped LDR
	//	frame BEFORE combine_2 grades it (r4_rendertarget_phase_combine.cpp
	//	gates `if (ps_smaa_quality) phase_smaa();` and combine_2 follows). Reads
	//	rt_scene, writes rt_smaa_out, and tells phase_combine_final to read
	//	that instead. Gated on the same r2_smaa console token R4 uses, so the
	//	vanilla options UI drives it; OFF is a true no-op - no pass runs, no
	//	target is bound, and combine_final keeps its rt_scene binding.
	void phase_smaa();
	//	Allocates rt_smaa_edge / rt_smaa_blend / rt_smaa_out and decides
	//	m_smaa_ok. Create() calls it when r2_smaa is already on; phase_smaa calls
	//	it on the first frame it runs with r2_smaa on after Create left them out.
	void smaa_targets_create();

	//	R4's combine_2 (combine_2_naa.ps): samples rt_scene and rt_bloom_1
	//	onto the swapchain, applies blend_soft bloom, then the active Atmos
	//	img_corrections highlight rolloff, colour grade, saturation and gamma.
	//	that owns the swapchain scope the UI inherits. In the visualiser it
	//	degrades to a pure copy so the instrument reaches the screen
	//	untouched.
	void phase_combine_final();

	//	Asked by phase_combine_final, at the one point where it decides which
	//	image it is writing into. TRUE means an effector is live AND the pass
	//	below is compiled, so combine_2's output must go to rt_pp instead of the
	//	swapchain. Answering here rather than inside phase_pp is what makes the
	//	redirect safe: a shader that failed to compile can never leave the frame
	//	stranded in an offscreen buffer nobody copies out.
	BOOL pp_begin();

	//	R4's phase_pp (r4_rendertarget_phase_PP.cpp): the actor/camera post-
	//	process - duality, blur, gray, noise, colour base/gray/add - read off
	//	rt_pp and written to the swapchain. R4's slot exactly: AFTER combine_2
	//	and after the lens flares, so everything that draws into the LDR frame
	//	is affected. No-ops unless pp_begin claimed the frame, so an idle
	//	effector list costs nothing - not a pass, not a target bind.
	void phase_pp();

	//	R4 runs seven separate phase functions between bloom and SMAA; this
	//	collapses them to ONE call site (R5_PHASE(R5P_ppchain);
	//	Target->phase_pp_chain(), census slot eR5Phase in r5.h), so further
	//	corpus stages are appended inside this function and r5.cpp never needs
	//	another edit. R4's slot: after phase_bloom(), before phase_smaa().
	void phase_pp_chain();

	//	Accumulates every visible point and spot light into rt_Accumulator,
	//	one additive draw per light, then closes the scope. Runs after the
	//	G-buffer base pass (which it reads) and before the composite (which
	//	reads it).
	//	Opens and clears rt_Accumulator UNCONDITIONALLY, before it even checks
	//	whether accumulation is available: zero surviving lights and disabled
	//	accumulation must both leave the composite a zeroed accumulator, not
	//	last frame's lighting. R4's per-frame ClearRenderTargetView contract.
	void phase_accumulate();

	//	r__vk_light_occq 1/2 ( the mode-1 gate is elsewhere): issues one async
	//	occlusion query per eligible shadowed light face - the light's bounding
	//	hull drawn with the mask pass, depth-tested against the scene depth - and
	//	records it in CRender's pending table; CRenderDeviceRenderR5::Begin()
	//	applies the results two frames later. Called from CRender::Render right
	//	after render_scene_particles_gbuffer(), inside the G-buffer scope, before
	//	gbuffer_prehud_snapshot() and the HUD. Changes nothing that is rendered.
	//	Lives in r5_rendertarget.cpp because the hull geometry and mask pass are
	//	file-statics there. Skips itself before phase_accumulate's lazy accum_init
	//	has run (m_accum_ready) and on SVP frames.
	void phase_occq();

	//	R4's DEFER_RAIN wet-surface set (rain_patch/apply_normal/apply_gloss).
	//	R5 builds a dedicated down-facing rain shadow map (render_rain_smap,
	//	r5.cpp) before this phase; the shelter shader samples it with the
	//	port's fixed four-tap spread (R4's jitter textures have no Vulkan
	//	binding here). The 3D splash volume remains approximated with the 2D
	//	flowing map. E1 writes perturbed view normals + rain strength into
	//	rt_Accumulator (scratch - phase_accumulate clears it AFTER this), E2
	//	repacks the normal into rt_Position.xy (colour mask RG), and E3
	//	multiplies rt_Color by wet darkening and rewrites gloss = old * s. Runs
	//	at R4's slot: end of the scene phase, before sky/distort/accumulate, so
	//	AO and the whole lighting chain see wet normals and gloss.
	void phase_rain();

	//	Wallmarks: binds rt_Color with the scene depth still attached and sets
	//	R4's phase_wallmarks state (stencil LE 0x01, CCW cull, RGB-only write).
	//	Draws nothing: CWallmarksEngine::Render follows and draws the bullet and
	//	blood marks, then calls phase_wallmarks_level from inside its
	//	WallmarkSHIFT projection and view shift, as R4 does.
	//	Call site lives in the frame function (r5_scene.cpp): after the scene
	//	phase, before render_rain_smap(), R4's slot exactly.
	void phase_wallmarks();

	//	Draws the level wallmarks collected in m_wmarks, R5's replacement for
	//	R4's r_dsgraph_render_wmarks, which has no dsgraph to dispatch. Called
	//	only by CWallmarksEngine::Render, after its own marks and under the state
	//	phase_wallmarks set.
	void phase_wallmarks_level();

	//	Draws R4's ssao-calc element - mounted vertex and pixel bodies over
	//	R4's own quad stream - or the HDAO pixel/compute path, whichever
	//	family the active AO mode selects, into rt_ssao. Reads the G-buffer
	//	and the jitter noise table. Must run after the base pass and before
	//	the composite, which consumes the result; the exposure meter inherits
	//	it through the composed image and needs no ordering of its own.
	//	Losing AO must cost AO only: every failure path here leaves rt_ssao at
	//	its cleared identity instead of failing the frame.
	//	Fills the downsampled depth target from the G-buffer, through R4's own
	//	mounted pass for that element. Runs at the head of the AO slot so both
	//	of its readers - the AO body in this same slot and the scene combine
	//	later in the frame - see this frame's own values. Returns silently when
	//	the option is off and the target was never created.
	void phase_downsamp();
	void phase_ssao();

	//	R4's SSFX ambient-occlusion arm, gated on o.ssfx_ao at the r5.cpp call
	//	site exactly as R4 gates it (r4_rendertarget_phase_combine.cpp: `if
	//	(o.ssfx_ao && ps_ssfx_ao.y > 0)`) - independent of, and beside,
	//	phase_ssao() above (R4's vanilla/HDAO SSAO, which R4 runs unconditionally
	//	regardless of this probe). Returns TRUE iff it actually drew (lazy-init
	//	succeeded and the caller's gate passed), so the r5.cpp call site knows
	//	whether rt_ssfx_prevPos needs refreshing this frame (R4's
	//	ssfx_PrevPos_Requiered).
	BOOL phase_ssfx_ao();

	//	R4's SSFX indirect-light arm, gated on o.ssfx_il at the r5.cpp call
	//	site exactly as R4 gates it (r4_rendertarget_phase_combine.cpp: `if (o.
	//	ssfx_il && ps_ssfx_il.y > 0)`) - runs immediately after phase_ssfx_ao
	//	at that call site, R4's own position (both sit in the same `if
	//	(!m_bAdvancedPP) {...}` block, AO's if before IL's). Returns TRUE iff
	//	it drew, same rt_ssfx_prevPos contract as phase_ssfx_ao.
	BOOL phase_ssfx_il();

	//	R4's per-frame {0,0,0,1} clear of rt_ssfx_temp (AO's result) and
	//	rt_ssfx_temp2 (IL's result), applied to whichever of the two no arm
	//	drew into this frame so the combine's ssfx_ao/ssfx_il inputs read
	//	black-opaque rather than last frame's scratch. One clear-only scope
	//	over both when both are skipped.
	void ssfx_aoil_seed_black(BOOL temp, BOOL temp2);

	//	R4's SSFX bloom arm (CBlender_ssfx_bloom_build/
	//	_lens/_downsample/_upsample, blender_bloom_build.cpp;
	//	CRenderTarget::phase_ssfx_bloom, r4_rendertarget_phase_bloom.cpp), the
	//	exclusive counterpart of phase_pp_chain's existing pp_bloom arm - R4's
	//	own if/else (r4_rendertarget_phase_combine.cpp: `if (o.ssfx_bloom)
	//	phase_ssfx_bloom(); else phase_pp_bloom();`), called from the same
	//	phase_pp_chain() call site that already gates pp_bloom on !o.ssfx_bloom.
	void phase_ssfx_bloom();

	//	R4's SSFX screen-space reflection arm (CBlender_ssfx_ssr,
	//	blender_blur.cpp; CRenderTarget::phase_ssfx_ssr,
	//	rendertarget_phase_blur.cpp), gated on o.ssfx_ssr at the r5.cpp call
	//	site exactly as R4 gates it (r4_rendertarget_phase_combine.cpp: `if
	//	(o.ssfx_ssr && !IsSVPFrame()) { ssfx_PrevPos_Requiered = true;
	//	phase_ssfx_ssr(); }`), immediately after phase_composite - R4's own
	//	position (right after combine_1's CopyResource into rt_Generic_temp,
	//	before the water/forward block).
	void phase_ssfx_ssr();

	//	R4's SSFX screen-space (directional) shadow arm - CBlender_ssfx_sss;
	//	CRenderTarget::phase_ssfx_sss, gated on o.ssfx_sss &&
	//	ps_ssfx_sss_quality.z > 0 at the r5.cpp call site, R4's own condition.
	//	R4's OTHER SSS arm, phase_ssfx_sss_ext (the point/spot local-light
	//	screen-space shadow producer), is declared separately immediately below
	//	this method - see that declaration's own header comment for the R5
	//	architecture-seam adaptation.
	BOOL phase_ssfx_sss();

	//	Local-light (point/spot) counterpart of phase_ssfx_sss above - R4's
	//	phase_ssfx_sss_ext, gated on the SAME o.ssfx_sss install probe but its
	//	own quality threshold, ps_ssfx_sss_quality.w > 0 (R4's own condition,
	//	r4_R_render.cpp), at the r5.cpp call site right after phase_ssfx_sss's
	//	own gate. R4 tracks per-light sss_id/sss_refresh/sss_remove_latency/
	//	sss_on_light_destroy slots directly on its shared `light` class, keyed
	//	against LP.v_shadowed, and dedups a shadowed POINT light's six omnipart[f]
	//	children back down to one slot occupant (omnipart_num==0 admission
	//	test, rendertarget_phase_blur.cpp). R5 has neither: it does not compile
	//	xrRender/light.cpp or light_Package/LP_normal, and CLight_R5 represents a
	//	point light's six faces as ONE instance (r5.h CLight_R5 class comment),
	//	so there is no omnipart dedup to port. The per-light slot table is
	//	therefore NOT on CLight_R5: it is a static side table in
	//	r5_rendertarget.cpp (CLight_R5* slots[8], keyed by raw pointer),
	//	re-validated every frame against RImplementation.v_all_lights' current
	//	membership BEFORE any occupant pointer is dereferenced (a light
	//	destroyed since assignment is dropped from its slot by pointer-value
	//	comparison alone, never read). R4's `light::distance`/`distance_lpos`
	//	(two cached fields) collapse to one fresh
	//	Device.vCameraPosition.distance_to() computed every frame: R5 has
	//	nowhere to cache it, and a fresh read is never stale. R4's SortLights
	//	comparator (rendertarget_phase_blur.cpp, `i->distance < j->distance &&
	//	i->sss_priority < j->sss_priority`) is not a strict weak ordering
	//	(std::sort UB risk), so it is ported as priority-primary/
	//	distance-secondary, keeping the evident intent (near/in-range lights
	//	first) with a valid comparator. Writes rt_ssfx_sss_tmp - see
	//	rt_ssfx_sss's comment above for the consumer wiring that reads it
	//	(g_AccumPointPS/g_AccumSpotPS, r5_rendertarget.cpp).
	BOOL phase_ssfx_sss_ext();

	//	R4's "else clear buffer" branch - when o.ssfx_sss is live but
	//	ps_ssfx_sss_quality.z has just dropped to 0 after a frame that DID
	//	render, R4 clears rt_ssfx_sss to white (ColorRGBA={1,1,1,1}) rather
	//	than leaving the last real frame's mask stuck on screen. Called from
	//	the r5.cpp call site's own static-bool toggle, the same shape R4's own
	//	`static bool sss_rendered` local uses.
	void ssfx_sss_clear();

	//	Local-light counterpart of ssfx_sss_clear above - R4's own "else clear"
	//	branch for the ext arm: when o.ssfx_sss is live but
	//	ps_ssfx_sss_quality.w has just dropped to 0 after a frame that DID
	//	render, R4 clears rt_ssfx_sss_tmp to white rather than leaving the last
	//	real frame's per-light masks stuck on screen. Called from the r5.cpp
	//	call site's own static-bool toggle, the same shape R4's own `static
	//	bool sss_extended_rendered` local uses.
	void ssfx_sss_ext_clear();

	//	R4's water block has TWO halves - (1) a REFLECTION BUILD,
	//	RImplementation.GMBase. r_dsgraph_render_water_ssr(), drawing water
	//	GEOMETRY through a dedicated shader (s_ssfx_water_ssr) into
	//	rt_ssfx_temp at a scaled-down viewport - and (2) the POST-PROCESS
	//	blur/waves (phase_ssfx_water_blur/ phase_ssfx_water_waves below;
	//	CBlender_ssfx_water_blur, blender_blur.cpp, three .ps files:
	//	ssfx_water_blur/ssfx_water_noblur/ssfx_water_waves; R4's
	//	CRenderTarget::phase_ssfx_water_blur/ _waves,
	//	rendertarget_phase_blur.cpp, shared xrRender). Both gated on
	//	o.ssfx_water at the r5.cpp call site, R4's own condition. This
	//	declaration covers (1).
	//	R5 has no dsgraph mapWater list to reuse - render_scene_water() (r5.cpp)
	//	is a self-contained per-visual water draw with ONE pre-resolved shader
	//	element per WaterEntry (built at LOAD time, r5_loader.cpp) - so
	//	phase_ssfx_water_ssr drains R5's OWN m_water stash, sorted ascending by
	//	WaterEntry::distSQ (r5.h) to match R4's std::sort(mapWater) (sortKey is
	//	distSQ, r__dsgraph_build.cpp). Per node R4 binds a SEPARATE dedicated
	//	shader (s_ssfx_water_ssr, r4_rendertarget.cpp
	//	`s_ssfx_water_ssr.create("ssfx_water_ssr")`) rather than each node's own
	//	WaterEntry::e - a different shader from the one the FINAL (on-screen)
	//	draw binds, s_ssfx_water (its declaration below; render_scene_water,
	//	r5.cpp). Two overrides, two shaders, one m_water list. World/object/
	//	material match R4's static-water push (r__dsgraph_build.cpp,
	//	pObject=nullptr/pMatrix=&Fidentity - R5's m_water walk is this same
	//	static case, as render_scene_water's apply_object(nullptr)/Fidentity
	//	world shows); camera constants (cam_pos/m_current/m_previous) reuse the
	//	frame-history recipe phase_ssfx_ao/_il's build passes use
	//	(RImplementation.m_prev_cam_pos/Device.mProject/m_prev_full.
	//	mul(Device.mInvView) - see those sections' comments).
	//	s_ssfx_water_ssr is probe-gated like every sibling SSFX corpus stage
	//	(ssfxwaterssr_init() below). The "ssfx_water_ssr" shader script is NOT
	//	covered by the o.ssfx_water flag's own r3\ssfx_water.ps probe (a
	//	different shader name/file), so a corpus that ships the post-process trio
	//	but not this mesh-material shader still degrades cleanly instead of
	//	risking whatever placeholder the generic shader-resource fallback would
	//	substitute.
	//	R4's clear of rt_ssfx_temp/rt_ssfx_temp2 to black and its "Save Frame"
	//	CopyResource(rt_ssfx_water<-rt_ssfx_temp) run once, before the build,
	//	shared with blur/waves, so they live in phase_ssfx_water_ssr below and
	//	phase_ssfx_water_blur does not repeat them. When ssfxwaterssr_ready is
	//	FALSE (corpus absent or this specific shader missing), the clear still
	//	runs but the geometry draw does not, so rt_ssfx_temp keeps its black
	//	seed: an always-off water SSR reflection, not a broken/noisy one.
	ref_shader s_ssfx_water_ssr;
	BOOL ssfxwaterssr_init();
	BOOL m_ssfxwaterssr_ready = FALSE;
	BOOL m_ssfxwaterssr_failed = FALSE;
	BOOL phase_ssfx_water_ssr();
	BOOL phase_ssfx_water_blur();

	//	R4's global final-water override: one shader bound for EVERY node of
	//	the on-screen water drain (r4_rendertarget.cpp
	//	`s_ssfx_water.create("ssfx_water")`, bound in r__dsgraph_render.cpp's
	//	mapWater loop under `if (o.ssfx_water)`), replacing each visual's own
	//	element rather than merging with it. Resolved LAZILY on the first
	//	water draw (render_scene_water, r5.cpp) instead of in this class's
	//	constructor: the mounted ssfx_water pixel shader reads
	//	pos_decompression_params, whose handler comes from the per-renderer
	//	constant-setup list, and on R5 CRender::create registers that list
	//	AFTER Target->Create(). An element compiled in the constructor would
	//	carry a null handler for it and reconstruct view-space position from
	//	whatever the previous draw left in the constant ring. Resolved ONCE,
	//	reported once, and then left alone, and guarded on BOTH artefacts:
	//	ssfxwater_final_init() requires r3\ssfx_water.s on disk AND the name
	//	"ssfx_water" in the loaded shader script library, because
	//	CResourceManager::Create (ResourceManager.cpp) substitutes stub_default
	//	for a name the library does not carry (USE_VK as well as USE_DX10/
	//	USE_DX11) and the water drain would silently draw with the stub.
	//	Either probe failing leaves s_ssfx_water null, which the
	//	water drain reads as "keep each visual's own element", and the refusal
	//	is logged. m_ssfxwater_final_tried is the latch, kept apart
	//	from the producer passes' own m_ssfxwaterssr_ready/_failed and
	//	m_ssfxwater_ready/_failed pairs: these are four different mounted
	//	files and any one of them can be absent alone.
	ref_shader s_ssfx_water;
	BOOL ssfxwater_final_init();
	BOOL m_ssfxwater_final_tried = FALSE;

	//	R4's s_ssfx_ice (r4_rendertarget.cpp: `if (o.ssfx_ice)
	//	s_ssfx_ice.create("ssfx_ice")`): the Winter pack's ice material, bound
	//	for every node of the Part-0 water drain in place of s_ssfx_water.
	//	Resolved lazily exactly like s_ssfx_water (constant-setup list
	//	registered after Create(), same two probes: r3\ssfx_ice.s on disk AND
	//	"ssfx_ice" in the loaded script library), by CRender::Render before the
	//	scene walk, which needs the answer to route water. Null when either probe
	//	fails; CRender::ssfx_ice_on() then reads FALSE.
	ref_shader s_ssfx_ice;
	BOOL ssfx_ice_init();
	BOOL m_ssfx_ice_tried = FALSE;
	//	Resolves once (latched); no-op unless o.ssfx_ice.
	void ssfx_ice_ensure();
	//	R4's Part-0 copies before the ice water draw (r4_R_render.cpp):
	//	rt_Color -> rt_ssfx_temp and rt_Position -> rt_ssfx_accum, the scene
	//	colour and position the ice shader refracts and fades against. Closes the
	//	G-buffer scope, copies, and reopens the same four-target set with LOAD,
	//	like gbuffer_prehud_snapshot. TRUE when both copies were recorded.
	BOOL ssfx_ice_snapshot();

	//	R4's s_ui_icons[skinning + 1] (r4_rendertarget.cpp): the "ui_icons"
	//	material built once per skinning mode, because the vertex shader is
	//	compiled per mode. Resolved on first use for the reason s_ssfx_water
	//	above is: the constant-handler list is registered after Create().
	//	A failed resolve latches and leaves ui_icons_shader() null.
	ref_shader s_ui_icons[6];
	BOOL m_ui_icons_tried = FALSE;
	BOOL m_ui_icons_ready = FALSE;
	BOOL ui_icons_init();
	//	Null when the "ui_icons" script is absent from this install.
	Shader* ui_icons_shader(s32 skinning);

	//	Attachment bindings of the colour/depth set UI3D icons draw into.
	struct Ui3dBindings
	{
		ID3DRenderTargetView* rt[4];
		ID3DDepthStencilView* zb;
	};
	//	Re-targets the draw at the colour image the UI is drawing into, with
	//	rt_Depth cleared on top of it (R4's ClearDepthStencilView on the base
	//	depth). Returns what was bound, for ui3d_end.
	Ui3dBindings ui3d_begin();
	void ui3d_end(const Ui3dBindings& previous);

	//	Post-process half of the water arm (see phase_ssfx_water_ssr's own
	//	header comment above for the build half and the shared clear/
	//	Save-Frame ownership split). phase_ssfx_water_blur reads whatever
	//	phase_ssfx_water_ssr left in rt_ssfx_temp - a real reflection when its
	//	corpus resolved, the R4-matching black seed when it did not - and
	//	blurs/copies it. phase_ssfx_water_waves is fully self-contained: it
	//	reads ONLY a static registry asset ("fx\\water_height") and the wind
	//	constants, with no G-buffer/geometry coupling and no dependency on
	//	phase_ssfx_water_blur's output. Full R4 parity, no seam.
	void phase_ssfx_water_waves();

	//	R4's SSFX fog scattering arm - CBlender_ssfx_fog_scattering;
	//	CRenderTarget::phase_ssfx_fog_scattering, gated on o.ssfx_fog &&
	//	ps_ssfx_fog_scattering > 0 at the r5.cpp call site, R4's own condition
	//	and position, after bloom and before R4's OWN regular blur-pyramid
	//	rebuild (this file's phase_pp_chain equivalent). Both R4 and R5 reuse
	//	the SAME blur-octave scratch (r2_RT_blur_2/blur_4, here rt_blur_2/
	//	rt_blur_4) for fog's own build, then overwrite it again later that frame
	//	for bloom/DOF; fog reads its own build back within this one function
	//	call, so there is no cross-function ordering hazard. Self-contained, no
	//	seam: unlike SSR/water, fog scattering has no G-pass/geometry coupling -
	//	its inputs (rt_Position, rt_scene) and output (rt_scene, via
	//	rt_ssfx_generic_temp's ping-pong - see that target's own header
	//	comment) are existing R5 targets.
	BOOL phase_ssfx_fog_scattering();

	//	R4's SSFX motion blur arm - CBlender_ssfx_motion_blur;
	//	CRenderTarget::phase_ssfx_motion_blur, gated on o.ssfx_motionblur &&
	//	ps_ssfx_motionblur.y > 0 at the r5.cpp call site, R4's own condition
	//	and position - immediately after fog scattering, before R4's own blur-
	//	pyramid rebuild. See the .cpp definition's own header comment for the R4
	//	legacy-vs-SSFX mblur arbitration evidence (there is none in R4; this
	//	port does not invent one). Reuses rt_ssfx_generic_temp (SSR/fog's own
	//	dest_rt ping-pong scratch) and the shared "ssfx copy back" utility - no
	//	new render targets.
	BOOL ssfxmblur_init();
	BOOL m_ssfxmblur_ready = FALSE;
	BOOL m_ssfxmblur_failed = FALSE;
	BOOL phase_ssfx_motion_blur();

	//	R4's render_menu(), R4's slot on the tail PPUI call site (r5.cpp). Three-
	//	step contract, mirroring R4's three binds exactly: menu_color_begin()
	//	stages rt_menu_color (target-only check - BOTH rt_menu_color and
	//	rt_menu_mask must exist, or FALSE, and the caller keeps today's direct
	//	OnRenderPPUI_main() path); menu_mask_begin() stages rt_menu_mask and clears
	//	it (only reachable once color_begin returned TRUE);
	//	menu_distort_composite() draws the corpus `distort` compositor to the
	//	swapchain, or - shader-compile failure only, the menu content already
	//	drew into rt_menu_color successfully - degrades to a raw copy of
	//	rt_menu_color onto the swapchain instead of losing the menu. A missing
	//	TARGET costs the whole compositor; a missing SHADER costs only the
	//	warp.
	BOOL menu_color_begin();
	void menu_mask_begin();
	void menu_distort_composite();

private:
	BOOL composite_init();
	// The engine diagnostic pass: owns the G-buffer visualiser modes, compiled
	// lazily on the first frame one is selected and never on a normal frame.
	BOOL scene_debug_init();
	BOOL luminance_init();
	BOOL accum_init();
	// The mounted direct sun: the stencil mask that admits sun-lit geometry
	// pixels, then one draw per cascade in ascending order, because each
	// cascade retires the marker of the pixels it lights. Runs inside the
	// accumulator scope its caller opened, as that scope's FIRST writer.
	BOOL sun_accum_init();
	void sun_accum();
	void sun_accum_mask(const Fvector& sun_dir_view, const Fvector& sun_color);
	void sun_accum_cascade(u32 cascade, const Fmatrix& inv_view,
	                       const Fvector& sun_dir_view, const Fvector& sun_color,
	                       const Fmatrix& clouds_xform);
	BOOL ssao_init();
	//	Compiles the mounted vertex and pixel bodies of R4's depth-downsample
	//	element into one table, with its own state, geometry and parity texture
	//	lists. Same lazy-init-on-first-use shape as ssao_init above.
	BOOL halfdepth_init();
	//	Compiles the minmax
	//	build pass (g_MinmaxBuildPS) - own shader/state/texture-list
	//	statics, same lazy-init-on-first-use shape as ssao_init above.
	BOOL minmax_init();
public: //	called from CRender::Render (r5.cpp) - cross-class, same
	//	exception, as for ssfx_prevpos_update
	void phase_smap_minmax_build();
private:

	u32 m_width = 0, m_height = 0;
	u32 m_out_width = 0, m_out_height = 0;
	u32 m_smap_size = 0;
	BOOL m_composite_ready = FALSE;
	BOOL m_composite_failed = FALSE;
	//	The engine diagnostic pass latches separately: a visualiser that fails
	//	to compile must not disable the normal scene combine, and vice versa.
	BOOL m_scene_debug_ready = FALSE;
	BOOL m_scene_debug_failed = FALSE;
	BOOL m_accum_ready = FALSE;
	BOOL m_accum_failed = FALSE;
	//	R4's dwLightMarkerID: the stencil value the next accumulated light
	//	volume marks its contained receivers with, stepped once per volume and
	//	reseeded by phase_accumulate on every frame before any light draws -
	//	which is why the declared value here is only a safe placeholder and
	//	never the sequence's first marker.
	u32 m_light_marker = 0;
	//	The mounted direct-sun producer. Its own latch pair, because a corpus
	//	without a sun body must cost the sun and nothing else.
	BOOL m_sun_accum_ready = FALSE;
	BOOL m_sun_accum_failed = FALSE;
	//	Set by accum_init only when the shadowed spot pass reflected a shadow
	//	map slot. phase_accumulate uses this latch to choose the shadowed or
	//	unshadowed spot path, so a reflection miss degrades to unshadowed
	//	instead of trying to bind garbage.
	BOOL m_spot_smap_ok = FALSE;
	//	Set by accum_init only when the shadowed point pass reflected a shadow
	//	map slot. phase_accumulate gates every shadowing point light on this
	//	latch, then rebinds the six face textures immediately before that
	//	light's per-face draws; a missing readiness condition therefore
	//	degrades the light to unshadowed.
	BOOL m_point_smap_ok = FALSE;
	//	R4's dwAccumulatorClearMark equivalent
	//	(r4_rendertarget_phase_accumulator.cpp: first opener of the frame
	//	clears, every later reopen loads). Set by phase_accumulate's
	//	unconditional per-frame clear arm, reset in phase_scene_begin.
	//	render_scene_emissive's reopen (r5.cpp) consults it: clearing there on
	//	a frame where phase_accumulate already ran discards the whole frame's
	//	dynamic lighting whenever the volumetric-blur pass left another RT
	//	bound and any emissive entry is in frustum.
public: //	consulted+written by CRender::render_scene_emissive (r5.cpp) -
	//	Cross-class, same exception as ssfx_prevpos_update
	BOOL m_accum_cleared_frame = FALSE;
	//	Whether CRender::Render's sky-velocity producer (r5.cpp) actually ran
	//	this frame. Reset in phase_frame_begin (the frame's first phase, ahead
	//	of the producer), set by the producer, read by phase_scene_begin to
	//	decide whether slot 3 stays in its clear mask: dropping it is what lets
	//	the sky velocity survive into the G-buffer pass, exactly as R4's own
	//	phase_scene rebind does by never clearing that slot. Carried rather
	//	than re-derived from o.ssfx_motionvectors, so the producer's gate can
	//	only be stated once.
	BOOL m_sky_mv_drawn = FALSE;
private:
	BOOL m_ssao_ready = FALSE;
	BOOL m_ssao_failed = FALSE;
	BOOL m_halfdepth_ready = FALSE;
	BOOL m_halfdepth_failed = FALSE;
	BOOL m_minmax_ready = FALSE;
	BOOL m_minmax_failed = FALSE;
	//	Set by phase_smap_minmax_build every frame it runs (including the
	//	early-outs) - r5_set_scene_shadow_constants reads it to decide
	//	c_minmax.x, the runtime gate scene_shadow()'s cheap_reject call checks.
	//	FALSE by construction whenever rt_smap_minmax does not exist or this
	//	frame's r5_use_minmax_sm_this_frame() resolves off, so the shader always
	//	takes today's fixed 4-tap path in that case - the off-by-default parity
	//	requirement.
	BOOL m_smap_minmax_generated = FALSE;
	BOOL rain_init();
	BOOL m_rain_ready = FALSE;
	BOOL m_rain_failed = FALSE;

	//	Which AO family this device runs, decided at Create from the same gates
	//	R4 uses = idle (AO off, the downsample-only family, or HBAO, which the
	//	scene composite computes in place), 1 = R4's
	//	mounted ssao-calc element, 2 = HDAO.
	//	Restart contract, two tiers, and it is R4's own behaviour rather than
	//	an R5 shortcut. The off/on split and the quality define both come from
	//	the live console value and are re-read on every Create, so a display
	//	restart applies them. The SSAO/HDAO/HBAO FAMILY comes from shader
	//	options that are written once at engine start and never from a display
	//	reset, in this renderer and in R4 alike, so switching family needs a
	//	full engine restart. This pass compares the live console flags against
	//	this latch each frame and reports once when they disagree, so that
	//	requirement is surfaced instead of the request being silently dropped.
	u32 m_ssao_mode = 0;
	//	True only when mode 2 runs the compute kernel instead of the pixel
	//	path. Latched at Create together with m_ssao_mode and rt_ssao's
	//	storage-image usage: the console value alone cannot decide this at
	//	draw time, because a target's usage bits cannot change without a
	//	rebuild and because a device without single-channel-float
	//	storage-image support must degrade to the pixel path rather than
	//	dispatch into a target that was never given the bit. Unlike the family
	//	above this is re-read on every Create, so it is display-restart-live.
	BOOL m_ssao_ultra = FALSE;

	BOOL composite_bloom_init();
	BOOL sunshafts_init();
	BOOL final_init();
	//	Legacy r2_aa family: the R2FLAG_AA edge-detect combine variant,
	//	compiled lazily and separately from final_init()'s NAA pipeline - a
	//	failure here degrades to the NAA path instead of taking down the
	//	swapchain combine entirely. See g_FinalAAPS's own header comment for
	//	the full R4 citation.
	BOOL final_aa_init();

	//	Targets exist (decided at Create). The chain and final-pass latches
	//	follow the composite's ready/failed shape; a final-pass failure
	//	demotes m_bloom_ok and forces the composite to recompile in its
	//	single-target shape, because an MRT frame nobody copies to the
	//	swapchain is a black screen, not a degraded one.
	BOOL m_bloom_ok = FALSE;
	BOOL m_bloomchain_ready = FALSE;
	BOOL m_bloomchain_failed = FALSE;
	BOOL m_sunshafts_ok = FALSE;
	BOOL m_sunshafts_ready = FALSE;
	BOOL m_sunshafts_failed = FALSE;

	//	The volumetric arm. No _ok latch: it owns no target of its own - it
	//	reads rt_Position and rt_smap[2] and blends into rt_scene, all three
	//	re-checked per frame in the phase.
	BOOL volumetric_sun_init();
	BOOL m_volsun_ready = FALSE;
	BOOL m_volsun_failed = FALSE;
	BOOL m_final_ready = FALSE;
	BOOL m_final_failed = FALSE;
	BOOL m_final_aa_ready = FALSE;
	BOOL m_final_aa_failed = FALSE;

	//	The volumetric SPOT arm. Unlike volumetric_sun, this one DOES own a
	//	target (rt_vol_spot) since it accumulates across an unknown number of
	//	lights before phase_volumetric_spot combines it - see accum_init for
	//	the comparison-sampler shape it shares with the spot shadow read.
	BOOL vol_spot_init();
	BOOL m_vol_spot_ready = FALSE;
	BOOL m_vol_spot_failed = FALSE;
	//	rt_vol_spot is cleared lazily by whichever writer touches it first
	//	this frame (the local cones, or the legacy sun march), never
	//	unconditionally: a frame with no volumetric producer then pays no clear
	//	and the combine skips its full-screen pass. Reset at the top of
	//	phase_accumulate; every writer MUST call ensure_vol_spot_ready_for_write()
	//	before binding rt_vol_spot as a colour target.
	void ensure_vol_spot_ready_for_write(ID3DDepthStencilView* zb);
	BOOL m_vol_spot_written_this_frame = FALSE;
	//	R4's accum_volumetric_lv (pfx_volumetric_mode 1): the same accumulator,
	//	another producer. Built lazily the first frame the mode asks for it;
	//	a failed build latches and leaves the slice pass in charge.
	BOOL vol_lv_init();
	BOOL m_vol_lv_ready = FALSE;
	BOOL m_vol_lv_failed = FALSE;

	BOOL pp_init();
	BOOL m_pp_ready = FALSE;
	BOOL m_pp_failed = FALSE;
	//	Set by pp_begin on frames it redirected combine_2, cleared by phase_pp
	//	once it has drawn. A latch, not a re-evaluated predicate: the effector
	//	state can change between the two calls (the engine writes it from the
	//	camera update), and the two must never disagree about where the frame is.
	BOOL m_pp_active = FALSE;

	//	Target-availability latch: the blur/pp-bloom targets exist (decided at
	//	Create), the same shape m_bloom_ok/m_smaa_ok already use for their own
	//	sets.
	BOOL m_ppchain_ok = FALSE;
	//	Compiles one mounted PASS - R4's own vertex body and R4's own pixel
	//	body - and reflects BOTH stages into the caller's single table. The
	//	vertex handle goes in and comes back out, so a re-init recycles its
	//	pool slot; it is per pass and never shared, because a constant upload
	//	is dispatched by the stage its name reflected into. Must run before the
	//	caller builds state from that table, since the state is programmed from
	//	reflected sampler indices. The caller still owns its own sampler
	//	programming and texture lists, because both are genuinely per-shader.
	BOOL pp_stage_init(LPCSTR vs_name, LPCSTR ps_name, LPCSTR debug_name,
	                   R_constant_table& table, VkShaderModule& out_ps, SVS*& out_vs);
	//	Independent ready/failed latches, not one shared pair - requires each
	//	corpus stage to degrade on its own rather than one compile failure
	//	taking down a sibling that does not actually depend on it (see
	//	ppblur_init's own comment).
	BOOL ppblur_init();
	BOOL m_ppblur_ready = FALSE;
	BOOL m_ppblur_failed = FALSE;
	BOOL ppbloom_init();
	BOOL m_ppbloom_ready = FALSE;
	BOOL m_ppbloom_failed = FALSE;
	//	The two-element DoF pass (blender_dof.cpp E[0] depth_of_field ->
	//	rt_dof, E[1] post_processing reads rt_dof into the chain). Independent
	//	of blur/pp_bloom's latches above for the same reason those two are
	//	independent of each other - but the DRAW itself additionally checks
	//	m_ppblur_ready at the call site (not just at init): DoF's body samples
	//	s_blur_2 unconditionally in its 12-tap loop with no fallback branch
	//	(unlike pp_bloom's OPTIONAL taps, gated per-name on whether its own
	//	body references them), so a blur draw that never ran this frame would
	//	feed DoF stale or uninitialised blur content rather than a graceful
	//	reduction - the own-effect degrade is to skip DoF, not to sample
	//	garbage.
	BOOL ppdof_init();
	BOOL m_ppdof_ready = FALSE;
	BOOL m_ppdof_failed = FALSE;
	//	SSFX AO's corpus stage (r3\ssfx_ao.ps, r3\ ssfx_ao_blur.ps) -
	//	independent of every pp_chain latch above, its own targets
	//	(rt_ssfx_ao/rt_ssfx_temp/rt_ssfx_temp3/rt_ssfx_prevPos), lazily
	//	compiled the first frame phase_ssfx_ao() runs.
	BOOL ssfxao_init();
	BOOL m_ssfxao_ready = FALSE;
	BOOL m_ssfxao_failed = FALSE;
	//	Shared trivial copy stage backing rt_ssfx_ao's history save (inside
	//	phase_ssfx_ao) and rt_ssfx_prevPos's once-per-frame refresh
	//	(ssfx_prevpos_update, called from the r5.cpp call site) - R4's two
	//	CopyResource calls (r4_rendertarget_phase_ssao.cpp and
	//	r4_rendertarget_phase_combine.cpp), reproduced as a draw since R5's
	//	copy is a texture read, not a same-layout resource copy.
	BOOL ssfx_copy_init();
	BOOL m_ssfx_copy_ready = FALSE;
	BOOL m_ssfx_copy_failed = FALSE;
	//	Public: called from CRender::Render (r5.cpp), not just intra-class -
	//	the once-per-frame refresh's caller owns the frame position.
public:
	void ssfx_prevpos_update();
	//	R4's CopyResource(rt_Generic_temp<-rt_Generic_0), called once from the
	//	r5.cpp call site right after phase_composite, before phase_ssfx_ssr
	//	reads the result as "s_rimage" - see rt_ssfx_generic_temp's own header
	//	comment.
	void ssfx_generic_temp_update();
	//	Pre-HUD G-buffer snapshots behind ONE scope break. Called once per frame from the
	//	r5.cpp call site, after render_scene_particles_gbuffer(), before the HUD block -
	//	R4's own boundary. do_depth snapshots rt_Depth into rt_tempzb ("$user$temp_zb",
	//	3DSS producer 1 of 2, scope_3D_fake_enabled); independently, when the SSS24
	//	special-position module is active, rt_Position is copied into rt_Accumulator
	//	(R4's CopyResource at r4_R_render.cpp:242, the "no HUD" depth of
	//	$user$ssfx_pos_special). See the definition (r5_rendertarget.cpp) for the
	//	Vulkan barrier/copy shape. Returns TRUE when the Position snapshot was taken.
	BOOL gbuffer_prehud_snapshot(BOOL do_depth);
	//	3DSS (3D Shader Scopes) reticle phase - R4's phase_3DSSReticle. Called
	//	once per frame from the r5.cpp call site: vanilla path, between
	//	phase_ssfx_motion_blur and phase_pp_chain; o.ssfx_core path, after the
	//	HUD pass and the upscaled-position pass (R4's two bodies: the vanilla one
	//	draws into the scene with the base depth, the SSS one runs the mask/
	//	border gap fix first and draws into the scene with rt_tempzb).
	void phase_3DSSReticle();
	//	The o.ssfx_core body of phase_3DSSReticle.
	void phase_3DSSReticle_sss();
private:
	//	SSFX IL's corpus stage (r3\ssfx_il.ps, r3\ ssfx_il_blur.ps) - own
	//	targets (rt_ssfx_il/rt_ssfx_temp2), shares
	//	rt_ssfx_temp3/rt_ssfx_prevPos/the ssfx_copy stage/the procedural jitter
	//	texture with phase_ssfx_ao (r5_rendertarget.cpp, same section).
	BOOL ssfxil_init();
	BOOL m_ssfxil_ready = FALSE;
	BOOL m_ssfxil_failed = FALSE;
	//	SSFX bloom's corpus stage - five shaders (r3\ ssfx_bloom.ps,
	//	ssfx_bloom_combine.ps, ssfx_bloom_flares.ps, ssfx_bloom_downsample.ps,
	//	ssfx_bloom_upsample.ps), all against the rt_ssfx_bloom* targets above.
	BOOL ssfxbloom_init();
	BOOL m_ssfxbloom_ready = FALSE;
	BOOL m_ssfxbloom_failed = FALSE;
	//	Device.dwFrame of the last frame phase_ssfx_bloom actually ran its
	//	BUILD/DOWNSAMPLE/UPSAMPLE/COMBINE chain to completion. m_ssfxbloom_ready
	//	is a session latch and stays TRUE afterwards, so it cannot answer "did
	//	this frame's pyramid get written?" - an SVP frame clears rt_ssfx_bloom1
	//	instead of producing into it (phase_pp_chain's SVP arm), and the frames
	//	before the lazy first tick have written nothing at all. Read only by
	//	phase_combine_final's bloom-source record.
	u32 m_ssfxbloom_frame = 0;
	//	SSFX volumetric blur's corpus stage (r3\ ssfx_volumetric_blur.ps, one
	//	shader reused four times) - own reduced-resolution targets
	//	(rt_ssfx_volumetric/rt_ssfx_volumetric_tmp), plus the embedded resize
	//	bridge from full-resolution rt_vol_spot. When the mounted combine body
	//	is present, the blurred local term remains reduced until it is summed
	//	with the sun scratch in phase_volumetric_spot.
	BOOL ssfxvolblur_init();
	BOOL m_ssfxvolblur_ready = FALSE;
	BOOL m_ssfxvolblur_failed = FALSE;
	//	Mounted SSFX combine stage. The frame stamp is written by
	//	phase_accumulate only after at least one local volumetric cone draws;
	//	it preserves R4's skip-combine behaviour for sun-only frames.
	BOOL ssfxvolcombine_init();
	BOOL m_ssfxvolcombine_ready = FALSE;
	BOOL m_ssfxvolcombine_failed = FALSE;
	u32 m_ssfxvol_active_frame = u32(-1);
	//	SSFX SSR's corpus stage - four shaders (r3\ ssfx_ssr.ps,
	//	ssfx_ssr_blur.ps, ssfx_ssr_combine.ps, ssfx_ssr_gloss.ps), against
	//	rt_ssfx/rt_ssfx_ssr/rt_ssfx_generic_temp above plus the shared
	//	rt_ssfx_temp/temp2/temp3 scratch (AO/IL's own section).
	BOOL ssfxssr_init();
	BOOL m_ssfxssr_ready = FALSE;
	BOOL m_ssfxssr_failed = FALSE;
	//	SSFX SSS's corpus stage - two shaders (r3\ssfx_sss.ps,
	//	r3\ssfx_sss_blur.ps, the latter reused twice), against rt_ssfx_sss
	//	above plus the shared rt_ssfx/rt_ssfx_temp/temp2 scratch (SSR's own
	//	section) and jitter texture (AO's own section).
	BOOL ssfxsss_init();
	BOOL m_ssfxsss_ready = FALSE;
	BOOL m_ssfxsss_failed = FALSE;
	//	Local-light SSFX SSS's corpus stage (phase_ssfx_sss_ext's own
	//	declaration above) - two shaders: r3\ssfx_sss_ext.ps (build, reused for
	//	both the ext and ext2 slot-history draws via two texture lists) and
	//	r3\ssfx_sss_ext_combine.ps, against
	//	rt_ssfx_sss_ext/rt_ssfx_sss_ext2/rt_ssfx_sss_tmp above plus the jitter
	//	texture (AO's own section) and the shared trivial-copy stage
	//	(ssfx_copy_init) for both slots' history saves.
	BOOL ssfxsssext_init();
	BOOL m_ssfxsssext_ready = FALSE;
	BOOL m_ssfxsssext_failed = FALSE;
	//	SSFX water blur's corpus stage - three shaders (r3\ssfx_water_blur.ps,
	//	r3\ssfx_water_noblur.ps, r3\ssfx_water_waves.ps), against
	//	rt_ssfx_water/rt_ssfx_water_waves above plus the shared
	//	rt_ssfx_temp/temp2 scratch (SSR's own section).
	BOOL ssfxwater_init();
	BOOL m_ssfxwater_ready = FALSE;
	BOOL m_ssfxwater_failed = FALSE;
	//	SSFX fog scattering's corpus stage - two shaders
	//	(r3\ssfx_fog_scattering.ps, r3\ssfx_fog_scattering_blur.ps, the latter
	//	reused twice), against the existing rt_blur_2/rt_blur_4 (own targets)
	//	plus rt_ssfx_generic_temp (SSR's own section).
	BOOL ssfxfog_init();
	BOOL m_ssfxfog_ready = FALSE;
	BOOL m_ssfxfog_failed = FALSE;
	//	R4's SSFX rain arm - CBlender_ssfx_rain;
	//	CRenderTarget::phase_ssfx_rain, gated on o.ssfx_rain alone (R4's own
	//	gate has no intensity check) at the r5.cpp call site, R4's own
	//	position - right before the frame's Environment().RenderLast()
	//	call (r5.cpp). Writes rt_ssfx_rain above; reads rt_Position/rt_scene (R4's
	//	r2_RT_P/r2_RT_generic0) plus rt_ssfx_volumetric
	//	(R4's "volumetric_buffer" - populated earlier in the SAME frame by
	//	phase_ssfx_volumetric_blur's r5.cpp call site, R4's own ordering:
	//	r4_R_render.cpp runs before phase_combine) and, when the bloom set
	//	exists, rt_ssfx_bloom1 (R4's "bloom_buffer" - declared by the blender
	//	but unreferenced in the deployed ssfx_rain.ps body; bound if present,
	//	matching this file's bind_if idiom, never required).
	//	Relation to phase_rain (R4's DEFER_RAIN wet-surface set, E1/E2/E3 -
	//	perturbed normals, gloss darkening): NOT competing, NOT arbitrated by
	//	any probe. R4 runs the DEFER_RAIN equivalent unconditionally, with no
	//	o.ssfx_rain test anywhere near it - it darkens/wets EVERY surface's
	//	shading. phase_ssfx_rain is a separate, ADDITIVE precompute: a small
	//	screen-space refraction buffer ($user$ssfx_rain) that ONLY the
	//	rain-splash PARTICLE materials (effects_rain.ps/effects_rain_splash.ps,
	//	both probed by r5_stubs.cpp) sample as "ssfx_color_buffer" when drawing
	//	splash decals/streaks - a visual layer phase_rain never touches. R4 runs
	//	both simultaneously and independently when o.ssfx_rain is on; so does
	//	R5.
	BOOL ssfxrain_init();
	BOOL m_ssfxrain_ready = FALSE;
	BOOL m_ssfxrain_failed = FALSE;
public: //	called from CRender::Render (r5.cpp) - cross-class, same
	//	exception, as for ssfx_prevpos_update
	BOOL phase_ssfx_rain();
private:

	//	R4's SSFX TAA arm. Gated on the TAA option and its own quality value at
	//	the r5.cpp call site, R4's own condition and position - the first
	//	stage of the o.ssfx_core post-combine path (before the pp chain; SMAA
	//	never runs on that path). Under !o.ssfx_core TAA does not run, as R4.
	//
	//	History reuse: the resolve element's previous-frame input reads
	//	rt_prev_color rather than a dedicated target, because rt_prev_color
	//	already occupies R4's own registry string for that role. The sharpened
	//	result is written back into rt_scene, which the pp chain then reads, so
	//	the end-of-frame history capture still sees the final composite
	//	source. rt_prev_color itself is refreshed from the pre-sharpen
	//	resolve inside the pass (m_taa_history_fresh).
	//
	//	INPUT FIDELITY: every element of this family samples rt_MotionVectors
	//	for reprojection and for a disocclusion mask. This renderer itself
	//	guarantees exactly TWO writers of that target, both verified against
	//	their bind sites: the sky, drawn into its slot 2 before the G-buffer
	//	pass whenever the motion-vector option is on, and rain's forward pass,
	//	writing velocity and mask into the same slot. A pack whose
	//	screenspace_mvectors.h wins adds a base-pass writer (see rt_MotionVectors),
	//	so treat the renderer's two as fixed and the base-pass writer as
	//	corpus-dependent. phase_ssfx_taa only READS rt_MotionVectors and
	//	writes rt_ssfx_accum, rt_ssfx_taa, rt_ssfx_generic_temp and
	//	rt_prev_color. Dynamic or skinned production remains an open corpus
	//	prerequisite, so the rest of the image reads ZERO rather than garbage:
	//	on a frame the sky producer ran, from that producer's own slot clear,
	//	which is why scene-begin drops the slot from its mask that frame; on any
	//	other frame, from the scene-begin clear, forced open even on an empty
	//	scene.
	//
	//	With an all-zero motion vector reprojection is a no-op, the disocclusion
	//	mask never trips its early exit, and every pixel takes the full temporal
	//	blend against same-position history. That is correct and stable for a
	//	static camera and static geometry, and ghosts on any pan or moving
	//	skinned geometry, bounded only by the body's own colour clipping. It is
	//	an image-quality gap, not a corruption risk. The zero input is not
	//	special-cased in C++: rt_MotionVectors is bound exactly where R4's
	//	blender binds it and the mounted body's own math runs on it.
	//
	//	First-frame and reset safety: gated on the history-valid latch, so the
	//	whole pass is skipped - leaving rt_scene as the combine left it -
	//	rather than blending against invalid history. A resolution change
	//	destroys and recreates both targets and routes through the same reset
	//	every level transition uses. Camera cuts within a level are not
	//	separately detected; the body's own colour clip is R4's actual defence
	//	there, ported unchanged.
	BOOL ssfxtaa_init();
	BOOL m_ssfxtaa_ready = FALSE;
	BOOL m_ssfxtaa_failed = FALSE;

	//	The resolve while an upscaler is active (r5_upscaler.h). Two stages: a
	//	bilinear copy that scales one image into rt_sceneAA, and R4's sharpen
	//	pass (phase_ssfx_dlss_sharp, shader ssfx_taa_sharp). The sharpen stage
	//	is optional; the copy stage is not.
	BOOL ssfx_upscale_init();
	BOOL ssfx_upscale_sharp_init();
	BOOL m_ssfx_upscale_ready = FALSE;
	BOOL m_ssfx_upscale_failed = FALSE;
	BOOL m_ssfx_upscale_sharp_ready = FALSE;
	//	The upscaler reuses its history only across consecutive main frames. Device.dwFrame cannot count
	//	them: with a 3D scope up every second device frame is the scope's own (SVP) and never resolves.
	//	m_upscale_main_seq steps once per non-SVP frame; m_upscale_last_seq is its value at the last dispatch.
	BOOL m_upscale_have_history = FALSE;
	u32 m_upscale_main_seq = 0;
	u32 m_upscale_last_seq = 0;
	BOOL m_upscale_dispatch_logged = FALSE;
	BOOL upscale_stages_ready();
	VK_UpscaleFrame upscale_frame(VkCommandBuffer cmd) const;
	BOOL upscale_inputs_valid() const;
	BOOL upscale_dispatch(VkCommandBuffer cmd);
	void upscale_finish_into_scene_aa();
public: //	called from CRender::Render (r5.cpp) - cross-class, same
	//	exception, as for ssfx_prevpos_update
	BOOL phase_ssfx_taa();
	//	The resolve in place of phase_ssfx_taa while an upscaler is active:
	//	rt_scene (render size) through the temporal upscaler and the sharpen
	//	pass into rt_sceneAA (output size), which the rest of the frame reads
	//	through post_scene(). Falls back to phase_ssfx_upscale_blit() when the
	//	upscaler cannot run, so rt_sceneAA always holds a frame.
	void phase_ssfx_upscale();
	//	The same hand-off without the temporal upscaler: a bilinear scaling
	//	copy of rt_scene into rt_sceneAA. For a frame the upscaler must not
	//	see, a second-viewport frame, whose camera would corrupt its history.
	void phase_ssfx_upscale_blit();
	//	Start of the o.ssfx_core post-combine path (r5.cpp): TAA is its first
	//	stage and reads/sharpens rt_scene in place, so both "which image is
	//	current" flags must name rt_scene before it runs. phase_pp_chain resets
	//	m_pp_chain again itself; this also clears m_smaa_drew, which only
	//	phase_smaa sets and the SSS path never runs.
	void ssfx_core_chain_reset()
	{
		m_pp_chain = 0;
		m_smaa_drew = FALSE;
	}
	//	R4's phase_ssfx_upscale_pos (SSFX_POS_UPSCALE), o.ssfx_core only: the
	//	temporal $user$upscaled_pos/$user$upscaled_heat pass, once per non-SVP
	//	frame whether or not a 3DSS reticle is queued, so night vision, heat
	//	vision and fake scope can sample them. See r5_ssfx_scope.h. A no-op
	//	when the install ships no ssfx_upscale_pos pair.
	void phase_ssfx_upscale_pos();
private:


	//	The LUT stage sits between DoF and gasmask in R4's actual order. R4's
	//	phase_lut runs UNCONDITIONALLY every frame (r4_rendertarget_phase_combine.cpp
	//	- `phase_lut();`, no gate at all, unlike DoF/gasmask around it). The shared
	//	rendertarget_phase_lut.cpp draws into an intermediate target then
	//	CopyResources back into rt_Generic_0 - the net effect on THIS install is
	//	identity (vanilla pp_lut.ps: `return
	//	float4(s_image.Sample(smp_nofilter, I.tc0).xyz, 1.0)`; s_lut_atlas is
	//	declared by the blender but never sampled by the shader body, a dead
	//	reflection entry R4 itself drops silently - see r_dx10Texture's
	//	`if (!C) return;`). Reads pp_chain_src()/writes pp_chain_dst()/flips, the
	//	same ping-pong shape as gasmask_dudv below, standing in for R4's
	//	setrt/CopyResource pair - the only mechanism-preserving translation of
	//	"draws through an intermediate then copies its result back into the
	//	buffer downstream stages keep reading" this file's ping-pong model has.
	BOOL lut_init();
	BOOL m_lut_ready = FALSE;
	BOOL m_lut_failed = FALSE;

	//	Mask displacement. Independent of DoF's latches above for the same per-
	//	stage-degrade reason; nested at the DRAW site under R2's exact
	//	ps_r2_mask_control.x > 0 gate, not here.
	BOOL ppgasmask_dudv_init();
	BOOL m_ppgasmask_dudv_ready = FALSE;
	BOOL m_ppgasmask_dudv_failed = FALSE;
	//	Droplets - independently gated (its own ready/failed pair), but nested
	//	inside dudv's ps_r2_mask_control.x > 0 gate at the draw site, matching
	//	R4's own nesting.
	BOOL ppgasmask_drops_init();
	BOOL m_ppgasmask_drops_ready = FALSE;
	BOOL m_ppgasmask_drops_failed = FALSE;

	//	Night vision. R4's exact gate ps_r2_nightvision > 0, R4's position
	//	verbatim - after gasmask, before heat vision. Three generation shaders
	//	(nightvision_gen_1/2/3.ps), R4's element selection by r__nightvision's
	//	value (1/2/3) verbatim (rendertarget_phase_nightvision.cpp:
	//	`s_nightvision->E[ps_r2_nightvision]`) - E[0] ("copy_nomsaa" dummy) is
	//	unreachable here since this stage never runs when ps_r2_nightvision is
	//	0. Fails as a UNIT (one ready/failed pair for all three gens, SMAA's
	//	own shape): a missing gen_2 with r__nightvision 2 selected has no sane
	//	degrade target among the other two, unlike DoF/gasmask's independent
	//	latches where "skip this stage" is always safe. Vanilla corpus: all
	//	three gens are byte-identical passthrough stubs - a real, live,
	//	compiled pass that is a provable no-op on this content, not a disabled
	//	path; R5 reproduces the SAME no-op mechanism rather than special-casing
	//	identity content into an early return.
	BOOL nightvision_init();
	BOOL m_nightvision_ready = FALSE;
	BOOL m_nightvision_failed = FALSE;

	//	Heat vision. R4's exact gate ps_r2_heatvision > 0. heatvision.ps is
	//	ABSENT from the vanilla corpus - this port uses pp_stage_init/
	//	r5_pp_corpus_compile (r5_rendertarget.cpp), NOT the
	//	CResourceManager::_CreatePS / vkResourceManager_Resources.cpp route,
	//	which silently substitutes stub_default.ps for a missing file:
	//	r5_pp_corpus_compile's OWN first step is an FS.exist() check that
	//	returns VK_NULL_HANDLE with a logged reason on absence, never falling
	//	through to any other file. Without the shader, m_heatvision_ready
	//	therefore latches FALSE at the first frame that ever tries
	//	(r__heatvision defaults 0, so that first try may be arbitrarily late or
	//	never), and the stage silently does not draw. R4 would ALSO fail to
	//	produce real heat vision here (its silent-substitution bug yields
	//	garbage, mismatched output instead of a clean skip, but only if
	//	r__heatvision is ever turned on with this shader absent - off by
	//	default, so that bug is as unreachable on a stock run as this port's
	//	clean skip is). The mechanism (compile from corpus, gate, draw) is
	//	live and takes effect once content ships heatvision.ps.
	BOOL heatvision_init();
	BOOL m_heatvision_ready = FALSE;
	BOOL m_heatvision_failed = FALSE;

	//	Fake scope. R4's exact gate scope_fake_enabled - a plain int flag
	//	defaulting 1, NOT further conditioned on a scope actually being up
	//	(the shader's s_scope tap is what would no-op when nothing is aiming
	//	through a scope, and r2_RT_scopert/rt_ScopeRT (R4's rt_fakescope) has
	//	no writer on this install either, so this would be a no-op even with
	//	the shader present). fakescope.ps is ABSENT from the vanilla corpus -
	//	the same existence-checked, no-silent-substitution shape as heat vision
	//	above, with the same reasoning for why the clean skip IS "the same
	//	inert result as R4" on this content set.
	BOOL fakescope_init();
	BOOL m_fakescope_ready = FALSE;
	BOOL m_fakescope_failed = FALSE;
	//	Compositor. Not part of the pp-chain latch group above - independent
	//	lifecycle, own targets, runs on the PPUI tail rather than inside
	//	phase_pp_chain(). menu_color_begin/menu_distort_composite own the lazy-
	//	init/degrade sequencing; this is the corpus stage's own ready/failed
	//	pair, the same shape every sibling above uses.
	BOOL menu_distort_init();
	BOOL m_menu_distort_ready = FALSE;
	BOOL m_menu_distort_failed = FALSE;
	//	Which physical target holds the chain's current image = rt_scene, 1 =
	//	rt_pp_scratch. Reset unconditionally at the top of every
	//	phase_pp_chain() call, before any gate is tested - the same discipline
	//	phase_smaa's own m_smaa_drew clear documents ("every early return below
	//	has to leave combine_final on rt_scene"). A value left at 1 by an early
	//	return is the defect shape: a "which image is current" pointer whose
	//	reader is guarded by state derived from the pointer itself.
	u32 m_pp_chain = 0;
	ref_rt& pp_chain_src() { return m_pp_chain ? rt_pp_scratch : post_scene(); }
	ref_rt& pp_chain_dst() { return m_pp_chain ? post_scene() : rt_pp_scratch; }
	void pp_chain_flip() { m_pp_chain ^= 1; }

	BOOL smaa_init();
	//	The three SMAA targets exist and the bloom set is up (decided by
	//	smaa_targets_create), and the usual ready/failed latch.
	BOOL m_smaa_ok = FALSE;
	//	smaa_targets_create has run since the last Create/Destroy, pass or fail.
	BOOL m_smaa_targets_made = FALSE;
	//	The scene chain's colour format as Create() chose it (HDR10 widens it),
	//	kept for the targets phase_smaa allocates after Create has returned.
	D3DFORMAT m_hdr_f16_fmt = D3DFMT_A8R8G8B8;
	BOOL m_smaa_ready = FALSE;
	BOOL m_smaa_failed = FALSE;
	//	Which r2_smaa preset the compiled modules carry. The preset changes
	//	loop bounds and the diagonal/corner arms inside smaa.h, so it cannot be
	//	a uniform: a changed token retires the three modules and recompiles.
	u32 m_smaa_quality = 0;
	//	Set by phase_smaa on frames it actually drew, read by
	//	phase_combine_final to pick the s_image binding. A flag rather than a
	//	re-evaluated predicate so the two can never disagree - a failed
	//	smaa_init would otherwise leave combine_final sampling an unwritten
	//	rt_smaa_out.
	BOOL m_smaa_drew = FALSE;

	//	R4's temporal bloom weight, seeded exactly as r4_rendertarget.cpp.
	float f_bloom_factor = 0.5f;

	//	Which pool entry holds this frame's scale. The composite reads the same
	//	index, so both have to agree within a frame.
	u32 m_lum_cur = 0;

	//	R4's smoothing weight, carried frame to frame.9 * prev + 0.1 * dt *
	//	adaptation, seeded at 0.5 exactly as r4_rendertarget.cpp does.
	float m_lum_adapt = 0.5f;
	BOOL m_lum_ready = FALSE;
	BOOL m_lum_failed = FALSE;
	//	R4 clears both pool entries to 127/255 in its ctor
	//	(r4_rendertarget.cpp, the TONEMAP block). R5 cannot: Create() runs
	//	outside the frame loop and the only clear the VK layer exposes is a
	//	scope load op, which needs the frame's command buffer. So the prime
	//	happens at the first phase_frame_begin instead - see CRenderTarget::
	//	phase_frame_begin. Per-CRenderTarget, so vid_restart (which deletes and
	//	re-Creates the object, CRender::reset_begin/reset_end) re-primes.
	BOOL m_lum_primed = FALSE;
	//	rt_secondVP prime, same idiom/reason as m_lum_primed immediately above
	//	- see rt_secondVP's own header comment.
	BOOL m_secondvp_primed = FALSE;
};
