//	r5_rendertarget_pp.cpp - CRenderTarget's post-process chain: final combine,
//	pp stage compile helpers, blur/bloom/DOF/LUT/vision/gas-mask stages, menu
//	compositor, SMAA, combine_final and phase_pp. Split out of
//	r5_rendertarget.cpp; each pass keeps its shader/state/table statics here.
//	Declarations shared with the other r5_rendertarget*.cpp files are in
//	r5_rendertarget_internal.h.

#include "stdafx.h"

//	For dxEnvDescriptorMixerRender: the composite reads the weather blend's two
//	sky cubes straight off the mixer, the same way r4_rendertarget_phase_combine
//	does, so the ambient term carries the sky's own direction and colour.
#include "../xrRender/dxEnvironmentRender.h"
#include "r5.h"
#include "../xrRender/FBasicVisual.h"
#include "r5_rendertarget.h"
#include "r5_rt_ops.h"
#include "r5_bus_passes.h" // r5_bus_post_needs_image
#include "r5_hdr10.h" // r5_hdr10_create_targets/_destroy_targets - HDR10 bloom/flare targets
#include "r5_ssfx_scope.h"
#include "r5_upscaler.h" // R5RenderSizeScope
#include "r5_ssfx_special_pos.h"
#include "r5_ssfx_terrain.h"
#include "r5_ssfx_water_data.h"
#include "r5_ui3d_atlas.h"
//	FVF::TL / FVF::F_TL - the "already transformed" vertex R4 feeds every
//	mounted full-screen stub.vs through (its g_combine, r4_rendertarget.cpp).
//	Not reachable through any other header in this chain; r5_sectors.cpp and
//	r5_stubs.cpp include it explicitly for the same reason.
#include "../xrRender/FVF.h"
#include "../xrRender/ResourceManager.h"
//	The DEV macro, which on this build resolves to r5_resources() rather than
//	the D3D device-render instance. ssfxwater_final_init below needs it to ask
//	the resource manager whether a shader NAME is in the script library, and
//	ResourceManager.h above only declares the class.
#include "../xrRender/dxRenderDeviceRender.h"
//	CLight_R5::gi_generate's raycast against the level's static collision
//	model, same two headers r5_sectors.cpp's detectSector port already needed
//	for the identical g_pGameLevel->ObjectSpace/xrXRC pattern (see that file's
//	own include comment).
#include "../../xrEngine/xrLevel.h"
#include "../../xrCDB/xrCDB.h"
//	XRDX10SAMP_COMPARISONFILTER/COMPARISONFUNC - r5_set_sampler's neighbours
//	don't need them (plain samplers), but composite_init's smp_smap setup
//	does, and nothing else in this translation unit's include chain pulls
//	tss.h in (ResourceManager.h only reaches tss_def.h, which doesn't
//	declare these tokens).
#include "../xrRender/tss.h"
#include "../xrRenderVK/vkShaderCompiler.h"
//	VK_ShaderCache - corpus-PS helper (r5_pp_corpus_compile) caches the
//	compiled r3\<name>.ps the same way every embedded pass in this file already
//	caches through it via CRender::shader_compile; nothing before this port's
//	corpus route pulled it in directly.
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h" // DrawStatsVK.draws, phase_occq's skipped-draw check
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderPC_R4/r2_types.h"
#include "r5_fluid.h" // r5_fluid_sim_shutdown() - CRenderTarget::Destroy() below
//	r5_build_shader_defines (corpus-PS helper needs the same engine define set
//	every embedded compile in this file already gets) and nothing else - the
//	rest of r5_stubs.h is CRenderDeviceRenderR5, which this file has no
//	business calling.
#include "r5_stubs.h"
#include "r5_corpus_shader.h"
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe scale clamps (AO / IL / SSR build)
#include "r5_pass_util.h" // r5_fullscreen_vs_hlsl, r5_pass_barrier
//	R4's light-volume meshes, byte-for-byte: r4_rendertarget_accum_point_geom
//	/_spot_geom/_omnipart_geom feed these same three POD tables into
//	dx10BufferUtils as production geometry, and draw_volume picks between them
//	on L->flags.type. Already compiled into this project (xrRender_R5.vcxproj
//	lists all three.cpp for r5_debug_render's static meshes), so this is a new
//	consumer of existing files, not a new dependency.
#include "../xrRender/du_sphere.h"
#include "../xrRender/du_cone.h"
#include "../xrRender/du_sphere_part.h"
#include "../xrRenderDX10/dx10BufferUtils.h"
#include "r5_rendertarget_internal.h"

//////////////////////////////////////////////////////////////////////////
//	SMAA 1x. Pixel AND vertex shaders are both mounted, so no SMAA formula and
//	no SMAA interpolant layout is expressed in this file.
static VkShaderModule g_smaa_ed_ps = VK_NULL_HANDLE;
static VkShaderModule g_smaa_bc_ps = VK_NULL_HANDLE;
static VkShaderModule g_smaa_nb_ps = VK_NULL_HANDLE;
//	One mounted vertex module per pass rather than one shared: the three
//	interpolant structs differ, and each pass's vertex reflection has to land
//	in that pass's own table. Handles into the shared pool, so a preset rebuild
//	hands them back for reuse and spends no new slot; only the pool drain
//	clears them.
static SVS* g_smaa_ed_vs = nullptr;
static SVS* g_smaa_bc_vs = nullptr;
static SVS* g_smaa_nb_vs = nullptr;
static vkState* g_smaa_ed_state = nullptr;
static vkState* g_smaa_bc_state = nullptr;
static vkState* g_smaa_nb_state = nullptr;
//	One table per pass, carrying BOTH stages' reflection: the screen extent is
//	read by the vertex transform and by the pixel body, and a merged table is
//	what lets one upload feed both.
static R_constant_table g_smaa_ed_table;
static R_constant_table g_smaa_bc_table;
static R_constant_table g_smaa_nb_table;
//	The edge and neighbourhood passes sample whatever the post chain currently
//	holds, so each is TWO immutable lists keyed by the chain parity, never one
//	mutated in place - the texture bind early-outs on list-pointer equality.
//	The blend pass has no such dependency and stays a single list.
static STextureList* g_smaa_ed_tex[2] = {};
static STextureList* g_smaa_bc_tex = nullptr;
static STextureList* g_smaa_nb_tex[2] = {};
//	The precomputed area and search tables the weights are looked up in:
//	install textures under their own names, never baked-in headers.
static ref_texture g_smaa_area;
static ref_texture g_smaa_search;

//	Retires the three PIXEL modules and everything reflected out of them.
//	Separate from the composite teardown because a changed preset is a changed
//	quality define, hence a changed pixel shader, and must rebuild mid-session
//	without disturbing anything else.
//
//	The mounted vertex handles and the quad are deliberately NOT cleared here:
//	they are preset-invariant, and keeping the handles is what lets the rebuild
//	re-reflect into the freshly cleared tables through the same pool slots. The
//	composite teardown clears both at its own call site instead.
static void r5_smaa_shutdown()
{
	for (VkShaderModule* m : {&g_smaa_ed_ps, &g_smaa_bc_ps, &g_smaa_nb_ps})
	{
		r5_destroy_module(*m);
	}
	g_smaa_ed_table.clear();
	g_smaa_bc_table.clear();
	g_smaa_nb_table.clear();
	for (STextureList*& list : g_smaa_ed_tex)
		xr_delete(list);
	xr_delete(g_smaa_bc_tex);
	for (STextureList*& list : g_smaa_nb_tex)
		xr_delete(list);
	r5_release_state(g_smaa_ed_state);
	r5_release_state(g_smaa_bc_state);
	r5_release_state(g_smaa_nb_state);
}

//	The mounted body's own constants, none of which reach an R5 corpus
//	reflection on their own: R4 feeds shader_param_7/8 and ssfx_lut through
//	R_constant_setup binders registered on the BLENDER path, and
//	CBlender_Compile::r_Constant is the only writer of R_constant::handler - a
//	table filled by r5_comp_compile/ r5_pp_corpus_compile carries no handlers
//	at all, so phase_combine_final uploads these by name itself, reading the
//	exact globals those binders read. Same local-extern shape ps_ssfx_bloom_1
//	above already uses: these are plain globals in xrRender_console.cpp, not
//	ECORE_API.
extern Fvector4 ps_dev_param_7;
extern Fvector4 ps_dev_param_8;
extern Fvector4 ps_ssfx_lut;

//	R4's own combine quad. MUST be bound before the mounted draw: that vertex
//	body declares a real input, so an unset declaration is a pipeline-build gap.
//	Bound on the mounted arm ONLY - the legacy and visualiser arms draw the
//	vertex-id triangle and must not bind it.
static ref_geom g_final_geom;
//	The G-buffer visualiser arm: its own module, table and state so the mounted
//	body never needs a debug branch inside it.
static VkShaderModule g_final_copy_ps = VK_NULL_HANDLE;
static R_constant_table g_final_copy_table;
static vkState* g_final_copy_state = nullptr;
//	Both mounted final combines (edge-AA and non-AA) are TWO elements each,
//	plain and distorted, matching R4's own pairs. Each owns its vertex handle,
//	module, reflection, state and lists: the two bodies differ by a compile
//	define, so their reflected locations may differ and a shared table would
//	bind one element's slots to the other's. The vertex and pixel bodies of one
//	element share ONE table, because both stages read the screen extent and a
//	merged reflection is what lets a single upload reach both.
//	The texture lists are indexed [post-chain parity][edge-AA on]. Never one
//	list mutated in place - a texture list is rebound only when its pointer
//	changes. The _nb variants drop the bloom source alone.
enum R5FinalElement : u32
{
	FinalPlain,
	FinalDistort,
	FinalElementCount,
};

struct R5FinalPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	R_constant_table table;
	vkState* state = nullptr;
	STextureList* tex[2][2] = {};
	STextureList* tex_nb[2][2] = {};
};
static R5FinalPass g_final_aa[FinalElementCount];
static R5FinalPass g_final_naa[FinalElementCount];
//	The visualiser arm's lists, out of its own reflection: the image alone, and
//	no bloom twin because that arm samples none.
static STextureList* g_final_copy_tex[2][2] = {};
//	Textures the combine element registers by file name. The grade lookup is a
//	live consumer here; the other two exist so an override that reflects them
//	still resolves to real content.
static ref_texture g_final_lut_atlas;
static ref_texture g_final_lens_dirt;
static ref_texture g_final_noise_1;

//	The s_image texture for one [chain][smaa] slot of the final-combine lists:
//	the chain source, or the SMAA output on the smaa=1 slots. These lists are
//	built once, when final_init/final_aa_init first run, but rt_smaa_out only
//	exists once r2_smaa has been on. The smaa=1 slots therefore take the
//	texture by its registry name, which is the object rt_smaa_out's own create
//	later attaches its image to, so the lists need no rebuild when the target
//	appears. Nothing selects a smaa=1 slot before phase_smaa has drawn.
static ref_texture r5_final_image_texture(u32 smaa, const ref_rt& chain_img, const ref_rt& smaa_out)
{
	if (!smaa)
		return chain_img->pTexture;
	if (smaa_out)
		return smaa_out->pTexture;
	ref_texture by_name;
	by_name.create("$user$smaa_out");
	return by_name;
}

//	The final combine init. Load-bearing in a way the chain is not: once the
//	composite renders offscreen, this pass is the only road to the swapchain.
//
//	TWO pipelines, not one shader with a debug branch: the mounted
//	r3\stub_notransform_aa_AA.vs + r3\combine_2_naa.ps / combine_2_naa_d.ps
//	pairs over R4's own dynamic quad for every real frame (the distorted one
//	only while distortion work exists, as R4 picks its E[2]/E[4]), and
//	g_FinalCopyPS + g_comp_vs for the G-buffer visualiser. Both are built here
//	so a visualiser toggle mid-session costs no compile. See g_FinalCopyPS's
//	own header for why the debug arm is a separate pass.
BOOL CRenderTarget::final_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	//	The visualiser arm's VS. The mounted arm drives each element's own handle instead.
	if (!r5_fullscreen_vs())
		return FALSE;

	//	BOTH mounted halves of R4's combine_2_NAA and combine_2_NAA_D elements,
	//	each pair reflected into ONE table: stub_notransform_aa_AA.vs reads
	//	screen_res out of the corpus static_globals block and the pixel body
	//	reads the same name, and parse_vk merges the two stages' views of one
	//	name into a single R_constant with a per-stage offset each - so they
	//	MUST share a table (r5_accum_pass_compile's own reason for the same
	//	pairing). Both helpers log their corpus-side failure reason themselves.
	//
	//	The distorted final element's pixel body is a stock file rather than a mod
	//	override, and carries nothing but a distortion define and an include of the
	//	undistorted body - so the FORMULAS still come from whichever override of
	//	that body the compiler's own include handler resolves. Its vertex body is
	//	stock and unoverridden too. R4 compiles both pairs, which is the
	//	in-repo proof all the names resolve.
	static LPCSTR const naa_ps_name[FinalElementCount] = {
		"combine_2_naa",
		"combine_2_naa_d",
	};
	for (u32 element = FinalPlain; element < FinalElementCount; ++element)
	{
		R5FinalPass& pass = g_final_naa[element];
		pass.vs = r5_corpus_vs("stub_notransform_aa_AA", "r5_combine_final_vs", pass.table, pass.vs);
		if (!pass.vs)
			return FALSE;
		pass.ps = r5_pp_corpus_compile(naa_ps_name[element], pass.table, "r5_combine_final");
		if (VK_NULL_HANDLE == pass.ps)
			return FALSE;
	}

	//	R4's g_aa_AA, fvf and streams verbatim: XYZRHW + seven texcoord sets,
	//	2D for 0-4 and 4D for 5-6, over the shared dynamic vertex stream and
	//	RCache.QuadIB. r5_decl_from_fvf turns that into exactly v_aa_AA's input
	//	signature, so the declaration this pipeline is built against is the
	//	corpus struct itself - see the g_final_geom declaration comment.
	//	Created here rather than in Create because it is only meaningful once
	//	the mounted VS that consumes it compiled.
	const u32 fvf_aa_AA = D3DFVF_XYZRHW | D3DFVF_TEX7 | D3DFVF_TEXCOORDSIZE2(0) |
		D3DFVF_TEXCOORDSIZE2(1) | D3DFVF_TEXCOORDSIZE2(2) | D3DFVF_TEXCOORDSIZE2(3) |
		D3DFVF_TEXCOORDSIZE2(4) | D3DFVF_TEXCOORDSIZE4(5) | D3DFVF_TEXCOORDSIZE4(6);
	g_final_geom.create(fvf_aa_AA, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_final_geom)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK combine_2: v_aa_AA geometry creation failed");
		return FALSE;
	}

	//	Every sampler common_samplers.h declares that reflects, each with its
	//	R4 semantics: the mounted body reaches s_distort/s_position through
	//	smp_nofilter (point/clamp), s_image and s_bloom through smp_rtlinear
	//	(linear/clamp), and s_lut_atlas plus screenspace_debanding.h's own
	//	taps through smp_linear (linear/wrap). smp_nofilter is the `required`
	//	name because gbuffer_load_data's non-MSAA arm samples exclusively
	//	through it - see r5_pp_prog_samplers for why that stays advisory.
	for (R5FinalPass& pass : g_final_naa)
		if (!r5_pp_fixed_function_state(pass.table, "smp_nofilter", pass.state))
			return FALSE;

	VK_StageReflection copy_stage;
//	The G-buffer visualiser arm and ONLY that arm - never a fallback for the
//	mounted body. It puts buffer values on screen with no tonemap, grade,
//	bloom, displacement, motion blur or dither, and pairs with the vertex-id
//	triangle rather than with the mounted vertex shader and its quad.
static LPCSTR g_FinalCopyPS =
	"Texture2D s_image;\n"
	"sampler smp_rtlinear;\n"
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"float4 main(VSOut i) : SV_Target\n"
	"{\n"
	"    return float4(s_image.Sample(smp_rtlinear, i.uv).rgb, 1.0);\n"
	"}\n";

	g_final_copy_ps = r5_comp_compile(g_FinalCopyPS, "ps_5_0", RC_dest_pixel, copy_stage,
	                                  g_final_copy_table, "r5_combine_final_copy");
	if (VK_NULL_HANDLE == g_final_copy_ps)
		return FALSE;
	if (!r5_pp_fixed_function_state(g_final_copy_table, "smp_rtlinear", g_final_copy_state))
		return FALSE;

	//	HARD-FAIL SET. Four names the mounted body provably samples on every
	//	path, so an absent one means the compiled shader is not the one this
	//	code was written against: s_image - loaded at the frame centre s_bloom
	//	- sampled through the linear sampler s_distort - the distortion read,
	//	compiled in by the distorted variant ONLY (the plain body declares it
	//	but never samples it, so it does not reflect there) s_position - the
	//	G-buffer decode
	//	s_ssfx_bloom is NOT in this set, and that is the corpus speaking rather
	//	than a relaxation: the winning bloom-define header may leave its define
	//	commented out, so the mounted body never declares the resource and
	//	takes the core-bloom branch instead. When a profile turns SSFX_BLOOM on
	//	(stock G.A.M.M.A) the body declares s_ssfx_bloom INSTEAD of s_bloom, so
	//	s_bloom is then optional and the SSFX pyramid bound below is the source.
	R_constant* c_copy_img = g_final_copy_table.get("s_image");
	if (!c_copy_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK combine_2: s_image missing from the visualiser copy reflection");
		return FALSE;
	}
	for (u32 element = FinalPlain; element < FinalElementCount; ++element)
	{
		R_constant_table& table = g_final_naa[element].table;
		R_constant* c_img = table.get("s_image");
		R_constant* c_blm = table.get("s_bloom");
		R_constant* c_dst = table.get("s_distort");
		R_constant* c_pos = table.get("s_position");
		const bool blm_optional = table.get("s_ssfx_bloom") != nullptr;
		if (!c_img || (!c_blm && !blm_optional) || (FinalDistort == element && !c_dst) || !c_pos)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK combine_2: %s texture missing from reflection (image %d bloom %d distort %d position %d)",
			    naa_ps_name[element], !!c_img, !!c_blm, !!c_dst, !!c_pos);
			return FALSE;
		}
	}

	//	OPTIONAL SET, bound iff the compiled body reflects the name AND R5
	//	owns the target. This is blender_combine.cpp's case-2/4 registration
	//	list minus what R5 has no producer for, and it is reflection-driven
	//	for exactly R4's own reason (r_dx10Texture's `if (!C) return;`,
	//	Blender_Recorder_R3.cpp): a declared name the body never samples is
	//	absent from the constant table and never reaches a slot. On THIS
	//	corpus every entry here is expected to be absent -
	//	 - s_diffuse: gbuffer_load_data samples it, but the mounted body reads
	//	   only gbd.P, so DXC eliminates the albedo tap;
	//	 - s_bloom_new: no r3 body in this install references it at all;
	//	 - s_ssfx_bloom: SSFX_BLOOM is commented out (see above);
	//	 - s_blur_2/4/8 and s_motion_vectors: night_vision.h declares taps on
	//	   them, but combine_2_naa.ps calls only compute_lens_mask /
	//	   aspect_ratio_correction(), so nvg_process/luma_sharpen/glitchEffect/
	//	   bokeh_pass are all unreachable.
	//	Registering them anyway costs one table lookup each at init and binds
	//	the moment a corpus variant does read one. An unbound reflected slot
	//	would read R5's 1x1 transparent-black stand-in, this file's
	//	established idiom for a missing optional input.
	struct FinalOptTex { LPCSTR name; ref_rt* rt; };
	const FinalOptTex opt[] = {
		{"s_diffuse", &rt_Color},
		{"s_bloom_new", &rt_pp_bloom},
		{"s_ssfx_bloom", &rt_ssfx_bloom1},
		{"s_ssfx_sss", &rt_ssfx_sss},
		{"s_blur_2", &rt_blur_2},
		{"s_blur_4", &rt_blur_4},
		{"s_blur_8", &rt_blur_8},
		{"s_motion_vectors", &rt_MotionVectors},
	};

	//	Corpus textures, R4's exact registry paths. Filesystem FIRST,
	//	then .create: CResourceManager::_CreateTexture always allocates and
	//	registers a CTexture before Preload/Load run, so a ref_texture handle
	//	is truthy even for a name with no backing file - the same fact
	//	ppgasmask_dudv_init's own comment records. A missing lut_atlas.dds
	//	leaves that slot on the stand-in, and ssfx_lut.x (ps_ssfx_lut, default
	//	all-zero) makes ssfx_lut_pp's closing lerp the identity, so the LUT
	//	degrades as the LUT and never as the frame.
	struct FinalCorpusTex { LPCSTR name; LPCSTR path; ref_texture* tex; };
	const FinalCorpusTex corpus_tex[] = {
		{"s_lut_atlas", "shaders\\lut_atlas", &g_final_lut_atlas},
		{"s_lens_dirt", "shaders\\lens_dirt", &g_final_lens_dirt},
		{"s_noise_1", "shaders\\noise\\noise_tex", &g_final_noise_1},
	};

	//	[chain][smaa]: smaa=1 is the SMAA variant - identical but for s_image,
	//	which reads rt_smaa_out instead of the chain source (see g_final_naa's
	//	texture-list comment (R5FinalPass) for why smaa=1 is still built
	//	twice, once per chain value, rather than shared). Built even when the
	//	SMAA/ chain targets are absent; phase_smaa/phase_pp_chain decide which
	//	entry the frame uses, and neither ever reports work it did not do.
	for (u32 chain = 0; chain < 2; ++chain)
	{
		ref_rt& chain_img = (1 == chain && rt_pp_scratch) ? rt_pp_scratch : post_scene();
		for (u32 aa = 0; aa < 2; ++aa)
		{
			g_final_copy_tex[chain][aa] = xr_new<STextureList>();
			g_final_copy_tex[chain][aa]->push_back(
				std::make_pair(u32(c_copy_img->samp.index), r5_final_image_texture(aa, chain_img, rt_smaa_out)));
		}
	}
	for (u32 element = FinalPlain; element < FinalElementCount; ++element)
	{
		R5FinalPass& pass = g_final_naa[element];
		R_constant* c_img = pass.table.get("s_image");
		R_constant* c_blm = pass.table.get("s_bloom");
		R_constant* c_dst = pass.table.get("s_distort");
		R_constant* c_pos = pass.table.get("s_position");
		for (u32 chain = 0; chain < 2; ++chain)
		{
			ref_rt& chain_img = (1 == chain && rt_pp_scratch) ? rt_pp_scratch : post_scene();
			for (u32 aa = 0; aa < 2; ++aa)
			{
				const ref_texture img_tex = r5_final_image_texture(aa, chain_img, rt_smaa_out);
				pass.tex[chain][aa] = xr_new<STextureList>();
				pass.tex_nb[chain][aa] = xr_new<STextureList>();
				//	The chainless list drops s_bloom and nothing else: rt_bloom_1
				//	is undefined image memory until composite_bloom_init has run,
				//	and blend_soft(img, 0) - an sRGB inverse-tonemap add in the
				//	mounted closure - is the identity for a zero
				//	addend, so bloom fails as bloom, never as the frame. Every
				//	other input is orthogonal to whether the chain came up.
				STextureList* both[2] = {pass.tex[chain][aa], pass.tex_nb[chain][aa]};
				for (STextureList* list : both)
				{
					list->push_back(std::make_pair(u32(c_img->samp.index), img_tex));
					if (c_dst)
						list->push_back(std::make_pair(u32(c_dst->samp.index), rt_Distort->pTexture));
					list->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
					for (const FinalOptTex& o : opt)
					{
						R_constant* c = pass.table.get(o.name);
						if (c && *o.rt)
							list->push_back(std::make_pair(u32(c->samp.index), (*o.rt)->pTexture));
					}
					for (const FinalCorpusTex& t : corpus_tex)
					{
						R_constant* c = pass.table.get(t.name);
						if (!c)
							continue;
						string_path fn;
						if (!*t.tex && !FS.exist(fn, "$game_textures$", t.path, ".dds"))
							continue;
						if (!*t.tex)
							t.tex->create(t.path);
						list->push_back(std::make_pair(u32(c->samp.index), *t.tex));
					}
				}
				if (c_blm)
					pass.tex[chain][aa]->push_back(
						std::make_pair(u32(c_blm->samp.index), rt_bloom_1->pTexture));
			}
		}

		//	One line per reflected optional, so a corpus swap that switches one on
		//	is visible in the log rather than only in the picture.
		if (RenderDebug::Enabled())
		{
			for (const FinalOptTex& o : opt)
				VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK %s: %-18s %s", naa_ps_name[element], o.name,
				    !pass.table.get(o.name) ? "not reflected (no consumer in this body)"
				    : *o.rt                 ? "bound"
				                            : "reflected but no R5 target - reads the stand-in");
			for (const FinalCorpusTex& t : corpus_tex)
				VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK %s: %-18s %s", naa_ps_name[element], t.name,
				    !pass.table.get(t.name) ? "not reflected (no consumer in this body)"
				    : *t.tex                ? "bound"
				                            : "reflected but $game_textures$ has no file - reads the stand-in");
		}
	}
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK combine_2: ready (mounted plain + distorted elements)");
	return TRUE;
}

//	The edge-AA family: R4's own pair of mounted elements, plain and
//	distorted, both over the same mounted vertex body. Lazily invoked from
//	phase_combine_final() only when the AA flag is actually set, and latched
//	independently - a compile failure degrades to the always-available
//	non-AA pipeline rather than taking down the swapchain combine.
BOOL CRenderTarget::final_aa_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	R4's two elements differ only by the distortion define, which the
	//	second body supplies itself before including the first.
	static LPCSTR const aa_ps_name[FinalElementCount] = {
		"combine_2_aa",
		"combine_2_aa_d",
	};
	for (u32 element = FinalPlain; element < FinalElementCount; ++element)
	{
		R5FinalPass& pass = g_final_aa[element];
		//	Both stages share THIS element's table: the mounted vertex body
		//	and the pixel closure both consume screen_res, and a merged table
		//	is what lets one texture list carry both stages' bindings.
		//	Handle passed back as `reuse` so a re-init recycles this element's
		//	pool slot instead of spending another.
		pass.vs = r5_corpus_vs("stub_notransform_aa_AA", "r5_combine_final_aa_vs",
		                       pass.table, pass.vs);
		if (!pass.vs)
			return FALSE;
		pass.ps = r5_pp_corpus_compile(aa_ps_name[element], pass.table,
		                               "r5_combine_final_aa");
		if (VK_NULL_HANDLE == pass.ps)
			return FALSE;
		if (!r5_pp_fixed_function_state(pass.table, "smp_nofilter", pass.state))
			return FALSE;

		//	The three inputs the AA bodies genuinely sample. Distortion is
		//	required of the distorted element only; on the plain one it is
		//	bound if reflected, which is R4's registration parity.
		R_constant* c_img = pass.table.get("s_image");
		R_constant* c_blm = pass.table.get("s_bloom");
		R_constant* c_pos = pass.table.get("s_position");
		//	s_bloom is optional once this closure reflects s_ssfx_bloom instead
		//	(same rule as final_init above).
		const bool blm_optional = pass.table.get("s_ssfx_bloom") != nullptr;
		if (!c_img || (!c_blm && !blm_optional) || !c_pos)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK combine_2 aa: '%s' missing from the %s reflection",
			    !c_img ? "s_image" : ((!c_blm && !blm_optional) ? "s_bloom" : "s_position"),
			    aa_ps_name[element]);
			return FALSE;
		}
		R_constant* c_dst = pass.table.get("s_distort");
		if (!c_dst && FinalDistort == element)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK combine_2 aa: 's_distort' missing from the distorted element's reflection");
			return FALSE;
		}

		//	Everything else R4's element registers: bound when this closure
		//	reflects it AND this renderer owns the source, never required. An
		//	include closure that turns a dead resource live gets its binding
		//	without any renderer change.
		struct AAOptTex { LPCSTR name; ref_rt* rt; };
		const AAOptTex opt[] = {
			{"s_diffuse", &rt_Color},
			{"s_bloom_new", &rt_pp_bloom},
			{"s_ssfx_bloom", &rt_ssfx_bloom1},
			{"s_ssfx_sss", &rt_ssfx_sss},
			{"s_blur_2", &rt_blur_2},
			{"s_blur_4", &rt_blur_4},
			{"s_blur_8", &rt_blur_8},
			{"s_motion_vectors", &rt_MotionVectors},
		};
		struct AACorpusTex { LPCSTR name; ref_texture* tex; };
		const AACorpusTex corpus_tex[] = {
			{"s_lut_atlas", &g_final_lut_atlas},
			{"s_lens_dirt", &g_final_lens_dirt},
			{"s_noise_1", &g_final_noise_1},
		};
		for (u32 chain = 0; chain < 2; ++chain)
		{
			ref_rt& chain_img = (1 == chain && rt_pp_scratch) ? rt_pp_scratch : post_scene();
			for (u32 aa = 0; aa < 2; ++aa)
			{
				const ref_texture img_tex = r5_final_image_texture(aa, chain_img, rt_smaa_out);
				//	Two lists per slot, differing ONLY in the bloom source:
				//	set_Textures rebinds on list POINTER change, so the
				//	with-bloom and no-bloom shapes must be separate objects
				//	rather than one list mutated per frame.
				auto build = [&](STextureList*& list, BOOL with_bloom)
				{
					list = xr_new<STextureList>();
					list->push_back(std::make_pair(u32(c_img->samp.index), img_tex));
					if (with_bloom && c_blm)
						list->push_back(std::make_pair(u32(c_blm->samp.index), rt_bloom_1->pTexture));
					list->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
					if (c_dst && rt_Distort)
						list->push_back(std::make_pair(u32(c_dst->samp.index), rt_Distort->pTexture));
					for (const AAOptTex& o : opt)
					{
						R_constant* c = pass.table.get(o.name);
						if (c && *o.rt)
							list->push_back(std::make_pair(u32(c->samp.index), (*o.rt)->pTexture));
					}
					for (const AACorpusTex& t : corpus_tex)
					{
						R_constant* c = pass.table.get(t.name);
						if (!c)
							continue;
						if (*t.tex)
							list->push_back(std::make_pair(u32(c->samp.index), *t.tex));
					}
				};
				build(pass.tex[chain][aa], TRUE);
				build(pass.tex_nb[chain][aa], FALSE);
			}
		}
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK combine_2 aa: ready (mounted plain + distorted elements)");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	The corpus-PS compile helper. Every other pass in this file compiles an
//	embedded LPCSTR literal (r5_comp_compile above); this one reads a DEPLOYED
//	r3\<ps_name>.ps off $game_shaders$ instead, because the remaining corpus
//	stages ARE the mod-authoring surface (blur, pp-bloom, DoF, gasmask,
//	nightvision, heatvision, fakescope) - embedding the stock body would ship
//	an identity where the install has content, and embedding a GAMMA body is
//	not something this repo can read. CResourceManager::_CreatePS is the
//	R4-parity name for this on paper but is NOT usable here: it fills an
//	SVS/SPS and destroying one routes through DEV (dxRenderDeviceRender.h) into
//	a CResourceManager R5 does not own - the same limitation r5_stubs.cpp's
//	r5_pso_load works around (that helper has this exact shape but is `static`
//	and file-local, so it cannot be called across the translation unit
//	boundary). This duplicates that shape instead: read straight off
//	$game_shaders$, compile/cache through the same ShaderCompilerVK/
//	VK_ShaderCache pair every embedded pass in this file already uses, reflect
//	into the caller's own table, and pull in the normal R5 shader configuration
//	(r5_build_shader_defines) exactly as CRender:: shader_compile does for every
//	OTHER shader this engine compiles - a corpus .ps is not exempt from the
//	option/quality define set.
VkShaderModule r5_pp_corpus_compile(LPCSTR ps_name, R_constant_table& table, LPCSTR debug_name)
{
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	VkShaderModule module = VK_NULL_HANDLE;
	VK_StageReflection stage;
	if (!r5_corpus_shader_load(ps_name, ".ps", "ps_5_0", RC_dest_pixel, defines, module, table, stage))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK corpus pass: %s.ps unavailable for %s", ps_name, debug_name);
		return VK_NULL_HANDLE;
	}
	return module;
}

//	One mounted PASS: R4's own vertex body and R4's own pixel body, both
//	reflected into THIS pass's single table. The vertex reflection has to land
//	in this table because a constant upload is dispatched by its destination
//	stage, so the vertex handle is per pass and never shared between passes.
//	The handle goes in and comes back out, so a re-init recycles its pool slot
//	rather than spending another.
//
//	Order is load bearing: the vertex stage must be reflected into the table
//	before the caller builds its state from that same table.
BOOL CRenderTarget::pp_stage_init(LPCSTR vs_name, LPCSTR ps_name, LPCSTR debug_name,
                                  R_constant_table& table, VkShaderModule& out_ps,
                                  SVS*& out_vs)
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!r5_screen_geom_ensure())
		return FALSE;
	out_vs = r5_corpus_vs(vs_name, debug_name, table, out_vs);
	if (!out_vs)
		return FALSE;
	out_ps = r5_pp_corpus_compile(ps_name, table, debug_name);
	return VK_NULL_HANDLE != out_ps;
}

//	R4's phase_pp_bloom constants, shared code already compiled into R5.
extern Fvector4 ps_pp_bloom_thresh;
extern Fvector4 ps_pp_bloom_weight;

static VkShaderModule g_ppblur_ps = VK_NULL_HANDLE;
static SVS* g_ppblur_vs = nullptr;
static VkShaderModule g_ppbloom_ps = VK_NULL_HANDLE;
static SVS* g_ppbloom_vs = nullptr;
static vkState* g_ppblur_state = nullptr;
static vkState* g_ppbloom_state = nullptr;
static R_constant_table g_ppblur_table;
static R_constant_table g_ppbloom_table;
//	Four immutable lists - one per blur draw's SOURCE, never mutated in place:
//	CBackend::set_Textures early-outs on pointer equality
//	(R_Backend_Runtime.cpp, `if (T == _T) return`), so reusing one list object
//	across draws whose source differs would leave the SECOND draw sampling the
//	FIRST draw's texture. The three "Horizontal" draws share g_ppblur_tex_src
//	(all three read the same post_scene() image - see phase_pp_chain's own comment); each
//	"Vertical" draw gets its own, since each reads a DIFFERENT octave's
//	horizontal scratch.
static STextureList* g_ppblur_tex_src = nullptr;
static STextureList* g_ppblur_tex_h2 = nullptr;
static STextureList* g_ppblur_tex_h4 = nullptr;
static STextureList* g_ppblur_tex_h8 = nullptr;
static STextureList* g_ppbloom_tex = nullptr;

//	DoF's two elements (blender_dof.cpp case 0/1), independent
//	shader/state/table pairs - E[0] depth_of_field writes rt_dof, E[1]
//	post_processing reads it back into the chain.
static VkShaderModule g_ppdof_ps = VK_NULL_HANDLE;
static SVS* g_ppdof_vs = nullptr;
static VkShaderModule g_ppdofcopy_ps = VK_NULL_HANDLE;
static SVS* g_ppdofcopy_vs = nullptr;
static vkState* g_ppdof_state = nullptr;
static vkState* g_ppdofcopy_state = nullptr;
static R_constant_table g_ppdof_table;
static R_constant_table g_ppdofcopy_table;
//	E[0]'s s_image source varies with pp_chain_src() (index 0 = post_scene(), 1 =
//	rt_pp_scratch) - two lists, indexed by m_pp_chain, never one mutated in
//	place, same trap as g_final_naa[].tex[2]/g_ppblur_tex_* above. E[1]'s
//	samplero_pepero is always rt_dof, one fixed list suffices.
static STextureList* g_ppdof_tex[2] = {nullptr, nullptr};
static STextureList* g_ppdofcopy_tex = nullptr;

//	LUT stage globals - see lut_init's own header comment (r5_rendertarget.h)
//	for the full R4 citation. Chain-indexed like DoF/gasmask above
//	(0=post_scene(), 1=rt_pp_scratch), same set_Textures pointer-equality reason.
static VkShaderModule g_lut_ps = VK_NULL_HANDLE;
static SVS* g_lut_vs = nullptr;
static vkState* g_lut_state = nullptr;
static R_constant_table g_lut_table;
static STextureList* g_lut_tex[2] = {nullptr, nullptr};
//	The LUT stage sits between DoF and gasmask in R4's actual order. See
//	lut_init's own header comment (r5_rendertarget.h) for the full R4 citation
//	and why this stage is functionally identity on the deployed corpus.
BOOL CRenderTarget::lut_init()
{
	if (!pp_stage_init("stub_screen_space", "pp_lut", "r5_pp_lut", g_lut_table, g_lut_ps, g_lut_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_lut_table, "smp_nofilter", g_lut_state))
		return FALSE;

	R_constant* c_img = g_lut_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from lut reflection");
		return FALSE;
	}
	xr_delete(g_lut_tex[0]);
	xr_delete(g_lut_tex[1]);
	g_lut_tex[0] = xr_new<STextureList>();
	g_lut_tex[1] = xr_new<STextureList>();
	g_lut_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
	g_lut_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: lut ready");
	return TRUE;
}

//	The gasmask dudv stage, R4's blender_gasmask_dudv.cpp verbatim. Owns no
//	dedicated render target - reads pp_chain_src() and writes pp_chain_dst()
//	directly (R5's ping-pong standing in for R4's u_setrt/CopyResource pair),
//	the same shape as DoF's E[1]. Droplets (blender_gasmask_drops.cpp)
//	is a separate stage, independently gated but nested inside the SAME
//	mask_control.x gate at the draw site, matching R4's own nesting
//	(r4_rendertarget_phase_combine.cpp: droplets without a mask is not a
//	reachable state).
static VkShaderModule g_ppgasmask_dudv_ps = VK_NULL_HANDLE;
static SVS* g_ppgasmask_dudv_vs = nullptr;
static VkShaderModule g_ppgasmask_drops_ps = VK_NULL_HANDLE;
static SVS* g_ppgasmask_drops_vs = nullptr;
static vkState* g_ppgasmask_dudv_state = nullptr;
static vkState* g_ppgasmask_drops_state = nullptr;
static R_constant_table g_ppgasmask_dudv_table;
static R_constant_table g_ppgasmask_drops_table;
//	Indexed by m_pp_chain (0=post_scene(), 1=rt_pp_scratch) for the same
//	set_Textures pointer-equality reason as g_ppdof_tex above.
static STextureList* g_ppgasmask_dudv_tex[2] = {nullptr, nullptr};
static STextureList* g_ppgasmask_drops_tex[2] = {nullptr, nullptr};
//	Content textures, R4's exact registry paths - loaded once, guarded, and
//	kept across Create() calls: unlike the render targets above these do not
//	depend on m_width/ m_height, so a vid_restart gains nothing by reloading
//	them. r5_ppchain_shutdown releases them, since a file static would
//	otherwise outlive the device it was created against.
static ref_texture g_mask_nm[10];
static ref_texture g_mask_droplets;
static ref_texture g_mask_noise;

//	Night vision / heat vision / fake scope globals -
//	see their init functions' own header comments (r5_rendertarget.h) for the
//	full R4 citations. Chain-indexed like DoF/gasmask/LUT above (0=post_scene(),
//	1=rt_pp_scratch).
static VkShaderModule g_nightvision_ps[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
static SVS* g_nightvision_vs[3] = {};
static vkState* g_nightvision_state[3] = {nullptr, nullptr, nullptr};
static R_constant_table g_nightvision_table[3];
static STextureList* g_nightvision_tex[3][2] = {};
static VkShaderModule g_heatvision_ps = VK_NULL_HANDLE;
static SVS* g_heatvision_vs = nullptr;
static vkState* g_heatvision_state = nullptr;
static R_constant_table g_heatvision_table;
static STextureList* g_heatvision_tex[2] = {nullptr, nullptr};
static VkShaderModule g_fakescope_ps = VK_NULL_HANDLE;
static SVS* g_fakescope_vs = nullptr;
static vkState* g_fakescope_state = nullptr;
static R_constant_table g_fakescope_table;
static STextureList* g_fakescope_tex[2] = {nullptr, nullptr};
//	s_scope's registry alias. $user$ name, not a file asset -
//	lazy-created and released by r5_ppchain_shutdown, because
//	r2_RT_scopert has no R5 writer either. Create() allocates rt_ScopeRT under
//	that name (R4's rt_fakescope), so the handle resolves to a real target
//	holding whatever its initial transition left, as R4's own
//	undefined-until-written one does; the 1x1 stand-in only covers a failed
//	allocation.
static ref_texture g_fakescope_scope;


//	The menu compositor. Single fixed list, not chain-indexed like the pp-chain
//	stages above - rt_menu_color/ rt_menu_mask are dedicated targets whose
//	pointer never changes frame to frame (unlike post_scene()/rt_pp_scratch's ping-
//	pong), so one STextureList built once at init is not the set_Textures
//	pointer-equality trap - only a list that changes WHICH texture it names
//	between draws needs the two-list alternation.
static VkShaderModule g_menu_distort_ps = VK_NULL_HANDLE;
static SVS* g_menu_distort_vs = nullptr;
static vkState* g_menu_distort_state = nullptr;
static R_constant_table g_menu_distort_table;
static STextureList* g_menu_distort_tex = nullptr;

void r5_menu_distort_shutdown()
{
	r5_destroy_module(g_menu_distort_ps);
	g_menu_distort_vs = nullptr;
	g_menu_distort_table.clear();
	xr_delete(g_menu_distort_tex);
	r5_release_state(g_menu_distort_state);
}


void r5_ppchain_shutdown()
{
	r5_destroy_module(g_ppblur_ps);
	g_ppblur_vs = nullptr;
	r5_destroy_module(g_ppbloom_ps);
	g_ppbloom_vs = nullptr;
	r5_destroy_module(g_ppdof_ps);
	g_ppdof_vs = nullptr;
	r5_destroy_module(g_ppdofcopy_ps);
	g_ppdofcopy_vs = nullptr;
	r5_destroy_module(g_ppgasmask_dudv_ps);
	g_ppgasmask_dudv_vs = nullptr;
	r5_destroy_module(g_ppgasmask_drops_ps);
	g_ppgasmask_drops_vs = nullptr;
	r5_destroy_module(g_lut_ps);
	g_lut_vs = nullptr;
	r5_destroy_module(g_heatvision_ps);
	g_heatvision_vs = nullptr;
	r5_destroy_module(g_fakescope_ps);
	g_fakescope_vs = nullptr;
	g_ppblur_table.clear();
	g_ppbloom_table.clear();
	g_ppdof_table.clear();
	g_ppdofcopy_table.clear();
	g_ppgasmask_dudv_table.clear();
	g_ppgasmask_drops_table.clear();
	for (u32 i = 0; i < 3; ++i)
	{
		r5_destroy_module(g_nightvision_ps[i]);
		g_nightvision_vs[i] = nullptr;
	}
	g_heatvision_table.clear();
	g_fakescope_table.clear();
	xr_delete(g_ppblur_tex_src);
	xr_delete(g_ppblur_tex_h2);
	xr_delete(g_ppblur_tex_h4);
	xr_delete(g_ppblur_tex_h8);
	xr_delete(g_ppbloom_tex);
	xr_delete(g_ppdof_tex[0]);
	xr_delete(g_ppdof_tex[1]);
	xr_delete(g_ppdofcopy_tex);
	xr_delete(g_ppgasmask_dudv_tex[0]);
	xr_delete(g_ppgasmask_dudv_tex[1]);
	xr_delete(g_ppgasmask_drops_tex[0]);
	xr_delete(g_ppgasmask_drops_tex[1]);
	xr_delete(g_lut_tex[0]);
	xr_delete(g_lut_tex[1]);
	for (u32 i = 0; i < 3; ++i)
	{
		xr_delete(g_nightvision_tex[i][0]);
		xr_delete(g_nightvision_tex[i][1]);
	}
	xr_delete(g_heatvision_tex[0]);
	xr_delete(g_heatvision_tex[1]);
	xr_delete(g_fakescope_tex[0]);
	xr_delete(g_fakescope_tex[1]);
	r5_release_state(g_ppblur_state);
	r5_release_state(g_ppbloom_state);
	r5_release_state(g_ppdof_state);
	r5_release_state(g_ppdofcopy_state);
	r5_release_state(g_ppgasmask_dudv_state);
	r5_release_state(g_ppgasmask_drops_state);
	r5_release_state(g_lut_state);
	for (u32 i = 0; i < 3; ++i)
		r5_release_state(g_nightvision_state[i]);
	r5_release_state(g_heatvision_state);
	r5_release_state(g_fakescope_state);

	//	Assets and reflection tables held in file statics; their texture lists are
	//	deleted above, so these drop the last references before the device goes.
	g_lut_table.clear();
	for (R_constant_table& t : g_nightvision_table)
		t.clear();
	for (ref_texture& t : g_mask_nm)
		t.destroy();
	g_mask_droplets.destroy();
	g_mask_noise.destroy();
	g_fakescope_scope.destroy();
}

//	True when the reflected body declares at least one sampler of any name.
//	ParseResources files every reflected standalone sampler as an RC_sampler
//	constant, so this is what separates a texel-fetch-only body (nothing to
//	program) from one whose samplers the bank does not know (a real failure).
BOOL r5_table_declares_sampler(const R_constant_table& table)
{
	for (const ref_constant& c : table.table)
		if (RC_sampler == c->type)
			return TRUE;
	return FALSE;
}

//	Programs every sampler common_samplers.h declares that a corpus stage in
//	this file is known to need, each by its reflected slot and only when the
//	compiled module's reflection actually carries it (an unused declaration
//	never reflects out of a given .ps). States are common_samplers.h's own
//	inline comments - R4's real semantics, NOT this file's unrelated reuse of
//	the smp_base NAME for a point-filtered G-buffer read in its own EMBEDDED
//	shaders (the R5_SCENE_COMMON/SSAO comment) - that is a different, R5-only
//	convention that does not apply to a corpus-compiled body: smp_nofilter:
//	CLAMP, POINT/NONE/POINT smp_rtlinear: CLAMP, LINEAR/NONE/LINEAR smp_linear:
//	WRAP, LINEAR/LINEAR/LINEAR (gasmask_drops needs this one -
//	blender_gasmask_drops.cpp) smp_base: WRAP, ANISOTROPIC/LINEAR/ANISOTROPIC
//	'required' is the caller's EXPECTED sampler (a diagnostic, not a contract -
//	see the note below); every name is bound only if present. Sets every SAMP
//	state directly rather than through r5_set_sampler: that helper hardcodes
//	MIPFILTER=NONE, which smp_linear/smp_base's R4 semantics both contradict
//	(MIPFILTER=LINEAR).
BOOL r5_pp_prog_samplers(R_constant_table& table, SimulatorStates& code, LPCSTR required)
{
	struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
	static const SampSpec samplers[] = {
		{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
		{"smp_base", D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
		//	The first corpus shader in this file to actually SAMPLE through a
		//	locally-declared "smp_point" (ssfx_taa.ps/ssfx_taa_sharp.ps -
		//	motion blur's own smp_point declaration, by contrast, is dead in
		//	that shader's body and was deliberately left unbound). Same
		//	point/no-mip/clamp semantics as smp_nofilter - X-Ray's own naming
		//	convention for this exact filter combination, just a different
		//	declared name in this corpus family.
		{"smp_point", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
	};
	BOOL found_required = FALSE, found_any = FALSE;
	for (const auto& s : samplers)
	{
		const R_constant* c = table.get(s.name);
		if (!c)
			continue;
		const u32 slot = u32(c->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
		found_any = TRUE;
		if (required && 0 == xr_strcmp(s.name, required))
			found_required = TRUE;
	}
	//	`required` is the caller's EXPECTED sampler, not a hard contract:
	//	corpus versions legitimately swap which bank sampler a body uses
	//	(deployed ssfx_rain.ps samples smp_rtlinear where R4's blender
	//	declares smp_nofilter - that shader's own init comment; this
	//	install's IL/SSR/blur/gasmask/sss_ext bodies do the same). DXC
	//	reflection only keeps SAMPLED names, so requiring one exact name
	//	hard-failed five whole features over a filtering-neutral corpus
	//	difference. Every reflected bank sampler above is programmed with
	//	its correct per-name state regardless; the only genuine failure is
	//	a body reflecting samplers of which NONE is in the bank (it would
	//	draw through whatever the pipeline defaults to - that stays a hard
	//	error).
	if (required && !found_required && found_any)
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK pp_chain: '%s' not reflected (corpus samples through another bank sampler) - continuing", required);
	//	A body that fetches only by texel (Load / operator[]) declares no
	//	sampler at all, because DXC drops every unused one: the mounted SSFX
	//	SSS/IL blur and wave bodies are of this kind. There is no sampler state
	//	to get wrong, so it is a success, not the "draws through defaults"
	//	failure below.
	if (!found_any && !r5_table_declares_sampler(table))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK pp_chain: body declares no sampler ('%s' expected) - nothing to program", required ? required : "none");
		return TRUE;
	}
	if (!found_any)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: no known sampler ('%s' expected) in reflection", required ? required : "none");
		return FALSE;
	}
	return TRUE;
}

//	Collapses the fixed-function tail every pp-chain stage repeats right after
//	pp_stage_init()'s shader-compile and reflection step: depth test and write,
//	stencil and blend all off, culling none, then the sampler programming and
//	the state create.
//
//	Output-parameter shape rather than a return value, so every call site's
//	failure behaviour is exactly what it was inlined: a sampler-bind failure
//	returns FALSE WITHOUT touching `out`, leaving the caller's global at
//	whatever it held, and only a successful bind reaches the state create -
//	whose result is assigned unconditionally, including a null one.
BOOL r5_pp_fixed_function_state(R_constant_table& table, LPCSTR sampler_req, vkState*& out)
{
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	if (!r5_pp_prog_samplers(table, code, sampler_req))
		return FALSE;
	out = vkState::Create(code);
	return TRUE;
}

//	Independent of ppbloom_init below - requires each corpus stage to degrade
//	on its own rather than one compile failure taking down the sibling that
//	does not actually depend on it on THIS install (the vanilla pp_bloom.ps
//	stub never samples s_blur_ 2/4/8 - see phase_pp_chain's own note). A real
//	GAMMA pp_bloom.ps that DOES sample the blur octaves degrades gracefully too
//	if blur alone failed: the unbound optional s_blur_2/4/8 slots read the 1x1
//	transparent-black stand-in, this file's established idiom for a missing
//	optional input (rt_Distort/s_occ and siblings) - bloom fails as bloom,
//	never as the frame.
BOOL CRenderTarget::ppblur_init()
{
	if (!pp_stage_init("stub_screen_space", "pp_blur", "r5_pp_blur", g_ppblur_table, g_ppblur_ps, g_ppblur_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppblur_table, "smp_nofilter", g_ppblur_state))
		return FALSE;

	R_constant* c_img_blur = g_ppblur_table.get("s_image");
	if (!c_img_blur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from pp_blur reflection");
		return FALSE;
	}
	const u32 slot_blur_img = u32(c_img_blur->samp.index);
	g_ppblur_tex_src = xr_new<STextureList>();
	g_ppblur_tex_src->push_back(std::make_pair(slot_blur_img, post_scene()->pTexture));
	g_ppblur_tex_h2 = xr_new<STextureList>();
	g_ppblur_tex_h2->push_back(std::make_pair(slot_blur_img, rt_blur_h_2->pTexture));
	g_ppblur_tex_h4 = xr_new<STextureList>();
	g_ppblur_tex_h4->push_back(std::make_pair(slot_blur_img, rt_blur_h_4->pTexture));
	g_ppblur_tex_h8 = xr_new<STextureList>();
	g_ppblur_tex_h8->push_back(std::make_pair(slot_blur_img, rt_blur_h_8->pTexture));

	//	s_position, bind-if-reflected: the mounted pp_blur.ps's NVG-branch
	//	half-res DOF passes read `s_position.Load(...).z` (both the centre tap
	//	and every ring sample) to weight the blur by scene depth so it does
	//	not blur across a depth discontinuity - divided by farthest_depth and
	//	compared with a 0.04 threshold. Left unbound, the 1x1 transparent-
	//	black stand-in's .z reads 0 for every tap, collapsing every one of
	//	those comparisons to the same constant and degrading the NVG DOF
	//	blur to a plain non-depth-aware blur - narrow (NVG-only) but real, so
	//	this is a genuine bind, not a cosmetic one. Bound to all four lists:
	//	the shader's NVG branch is reached regardless of which blur_params.z
	//	tier is running, the same reach s_image already has across all four.
	R_constant* c_pos_blur = g_ppblur_table.get("s_position");
	if (c_pos_blur && rt_Position)
	{
		const u32 slot_pos_blur = u32(c_pos_blur->samp.index);
		g_ppblur_tex_src->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
		g_ppblur_tex_h2->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
		g_ppblur_tex_h4->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
		g_ppblur_tex_h8->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: blur ready");
	return TRUE;
}

//	Independent of ppblur_init above - see that function's own comment.
BOOL CRenderTarget::ppbloom_init()
{
	if (!pp_stage_init("stub_screen_space", "pp_bloom", "r5_pp_bloom", g_ppbloom_table, g_ppbloom_ps, g_ppbloom_vs))
		return FALSE;

	//	Every name this helper knows is bound if present - smp_nofilter is
	//	the only one THIS install's stub reflects, but a real GAMMA body
	//	declaring smp_rtlinear/smp_linear/smp_base too (all four are
	//	global declarations, common_samplers.h) gets each one's correct R4
	//	state rather than drawing with whatever the pipeline defaults to.
	if (!r5_pp_fixed_function_state(g_ppbloom_table, "smp_nofilter", g_ppbloom_state))
		return FALSE;

	R_constant* c_img_bloom = g_ppbloom_table.get("s_image");
	if (!c_img_bloom)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from pp_bloom reflection");
		return FALSE;
	}
	g_ppbloom_tex = xr_new<STextureList>();
	g_ppbloom_tex->push_back(std::make_pair(u32(c_img_bloom->samp.index), post_scene()->pTexture));
	//	R4's blender binds these unconditionally, but the compiled module only
	//	carries what its body actually samples - absent on this install's
	//	identity stub, present the moment a real body reads them. blur may have
	//	failed independently (this function's own header comment); an absent
	//	rt_blur_2/4/8 read is impossible here since m_ppchain_ok (Create's all-
	//	or-nothing target latch) already gates both stages on every target
	//	existing, blur's compiled state notwithstanding.
	if (R_constant* c = g_ppbloom_table.get("s_blur_2"))
		g_ppbloom_tex->push_back(std::make_pair(u32(c->samp.index), rt_blur_2->pTexture));
	if (R_constant* c = g_ppbloom_table.get("s_blur_4"))
		g_ppbloom_tex->push_back(std::make_pair(u32(c->samp.index), rt_blur_4->pTexture));
	if (R_constant* c = g_ppbloom_table.get("s_blur_8"))
		g_ppbloom_tex->push_back(std::make_pair(u32(c->samp.index), rt_blur_8->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: pp_bloom ready%s",
	    g_ppbloom_table.get("s_blur_2") ? "" : " (identity stub on this install)");
	return TRUE;
}

//	DoF's two elements, R4's blender_dof.cpp verbatim - E[0] "depth_of_field"
//	(s_position=r2_RT_P, s_image= r2_RT_generic0, s_blur_2=r2_RT_blur_2, writes
//	r2_RT_dof), E[1] "post_processing" (samplero_pepero=r2_RT_dof, writes back
//	into the scene image). Both corpus files exist in the deployed install
//	(r3/depth_of_field.ps and r3/post_processing.ps), so R4's two-element shape
//	is used rather than a single-stage fallback. Independent of
//	ppblur_init/ppbloom_init above for the same reason they are independent of
//	each other; E[0]'s own draw additionally requires m_ppblur_ready (see this
//	function's header declaration).
BOOL CRenderTarget::ppdof_init()
{
	if (!pp_stage_init("stub_screen_space", "depth_of_field", "r5_depth_of_field", g_ppdof_table, g_ppdof_ps, g_ppdof_vs))
		return FALSE;

	//	Depth_of_field.ps samples exclusively through smp_nofilter (verified
	//	against the deployed .ps, same as pp_blur/pp_bloom).
	if (!r5_pp_fixed_function_state(g_ppdof_table, "smp_nofilter", g_ppdof_state))
		return FALSE;

	R_constant* c_img = g_ppdof_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from depth_of_field reflection");
		return FALSE;
	}
	xr_delete(g_ppdof_tex[0]);
	xr_delete(g_ppdof_tex[1]);
	g_ppdof_tex[0] = xr_new<STextureList>();
	g_ppdof_tex[1] = xr_new<STextureList>();
	//	E[0]'s source is pp_chain_src() - index 0 reads post_scene(), index 1 reads
	//	rt_pp_scratch. Two lists, never one mutated in place (the set_Textures
	//	pointer-equality trap, R_Backend_Runtime.cpp).
	g_ppdof_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
	g_ppdof_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));
	//	s_position and s_blur_2 do not vary with the chain index, so both
	//	lists carry the same fixed binding for each.
	if (R_constant* c = g_ppdof_table.get("s_position"))
	{
		g_ppdof_tex[0]->push_back(std::make_pair(u32(c->samp.index), rt_Position->pTexture));
		g_ppdof_tex[1]->push_back(std::make_pair(u32(c->samp.index), rt_Position->pTexture));
	}
	//	Blur may have failed independently (m_ppblur_ready, checked at the call
	//	site, not here) - an absent rt_blur_2 read is impossible regardless,
	//	since m_ppchain_ok already gates every target existing.
	if (R_constant* c = g_ppdof_table.get("s_blur_2"))
	{
		g_ppdof_tex[0]->push_back(std::make_pair(u32(c->samp.index), rt_blur_2->pTexture));
		g_ppdof_tex[1]->push_back(std::make_pair(u32(c->samp.index), rt_blur_2->pTexture));
	}

	if (!pp_stage_init("stub_screen_space", "post_processing", "r5_post_processing", g_ppdofcopy_table, g_ppdofcopy_ps, g_ppdofcopy_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppdofcopy_table, "smp_nofilter", g_ppdofcopy_state))
		return FALSE;

	R_constant* c_pepero = g_ppdofcopy_table.get("samplero_pepero");
	if (!c_pepero)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 'samplero_pepero' missing from post_processing reflection");
		return FALSE;
	}
	xr_delete(g_ppdofcopy_tex);
	g_ppdofcopy_tex = xr_new<STextureList>();
	//	Always rt_dof - E[1] never reads the chain, only E[0]'s own output.
	g_ppdofcopy_tex->push_back(std::make_pair(u32(c_pepero->samp.index), rt_dof->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: dof ready");
	return TRUE;
}

//	R4's blender_gasmask_dudv.cpp verbatim - s_image=r2_RT_generic0,
//	s_mask_droplets="shaders\gasmasks\mask_droplets",
//	s_mask_nm_1..10="shaders\gasmasks\mask_nm_1..10". gasmask_dudv.ps selects
//	among the ten normal maps by mask_control.x (1..10; the deployed .ps body
//	reads .x, not .y) - the constant is passed through verbatim regardless, so
//	the shader's own branch is authoritative and R5 does not need to reproduce
//	the selection logic CPU-side - and gates its glass-reflection arm on
//	mask_control.z == 1 (visor_reflection, SampleLevel through smp_rtlinear -
//	reflected and programmed whenever present, same as smp_nofilter's ten
//	Sample() taps).
BOOL CRenderTarget::ppgasmask_dudv_init()
{
	if (!pp_stage_init("stub_screen_space", "gasmask_dudv", "r5_gasmask_dudv", g_ppgasmask_dudv_table, g_ppgasmask_dudv_ps, g_ppgasmask_dudv_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppgasmask_dudv_table, "smp_nofilter", g_ppgasmask_dudv_state))
		return FALSE;

	R_constant* c_img = g_ppgasmask_dudv_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from gasmask_dudv reflection");
		return FALSE;
	}
	xr_delete(g_ppgasmask_dudv_tex[0]);
	xr_delete(g_ppgasmask_dudv_tex[1]);
	g_ppgasmask_dudv_tex[0] = xr_new<STextureList>();
	g_ppgasmask_dudv_tex[1] = xr_new<STextureList>();
	g_ppgasmask_dudv_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
	g_ppgasmask_dudv_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	Ten normal maps, R4's exact registry paths. `CResourceManager::
	//	_CreateTexture` always allocates and registers a CTexture before
	//	Preload/Load run, so a `ref_texture` handle is truthy even for a name
	//	with no backing file - checking `!g_mask_nm[i]` after `.create()` can
	//	never detect a missing asset. Check the filesystem FIRST, the same
	//	shape r5_pp_corpus_compile uses for a missing corpus .ps: a name with no
	//	file under $game_textures$ never calls .create() and never gets a
	//	binding, so that reflected slot falls to R5's own 1x1 transparent-
	//	black stand-in (the same fallback rt_secondVP's absence leaves the
	//	scope lens reading) - degrades that texture, not the stage. Present
	//	files are loaded once (guarded) and kept across later Create() calls
	//	until r5_ppchain_shutdown releases them with the device.
	static LPCSTR nm_path[10] = {
		"shaders\\gasmasks\\mask_nm_1", "shaders\\gasmasks\\mask_nm_2",
		"shaders\\gasmasks\\mask_nm_3", "shaders\\gasmasks\\mask_nm_4",
		"shaders\\gasmasks\\mask_nm_5", "shaders\\gasmasks\\mask_nm_6",
		"shaders\\gasmasks\\mask_nm_7", "shaders\\gasmasks\\mask_nm_8",
		"shaders\\gasmasks\\mask_nm_9", "shaders\\gasmasks\\mask_nm_10"};
	u32 nm_missing = 0;
	for (u32 i = 0; i < 10; ++i)
	{
		string32 nm_name;
		xr_sprintf(nm_name, "s_mask_nm_%u", i + 1);
		R_constant* c = g_ppgasmask_dudv_table.get(nm_name);
		if (!c)
			continue;
		string_path fn;
		if (!FS.exist(fn, "$game_textures$", nm_path[i], ".dds"))
		{
			++nm_missing;
			continue;
		}
		if (!g_mask_nm[i])
			g_mask_nm[i].create(nm_path[i]);
		g_ppgasmask_dudv_tex[0]->push_back(std::make_pair(u32(c->samp.index), g_mask_nm[i]));
		g_ppgasmask_dudv_tex[1]->push_back(std::make_pair(u32(c->samp.index), g_mask_nm[i]));
	}
	if (nm_missing)
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask dudv - %u/10 normal maps not found under "
		    "$game_textures$\\shaders\\gasmasks, those slots read the stand-in",
		    nm_missing);

	{
		string_path fn;
		R_constant* c = g_ppgasmask_dudv_table.get("s_mask_droplets");
		if (c && FS.exist(fn, "$game_textures$", "shaders\\gasmasks\\mask_droplets", ".dds"))
		{
			if (!g_mask_droplets)
				g_mask_droplets.create("shaders\\gasmasks\\mask_droplets");
			g_ppgasmask_dudv_tex[0]->push_back(std::make_pair(u32(c->samp.index), g_mask_droplets));
			g_ppgasmask_dudv_tex[1]->push_back(std::make_pair(u32(c->samp.index), g_mask_droplets));
		}
		else if (c)
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask dudv - mask_droplets not found under "
			    "$game_textures$\\shaders\\gasmasks, that slot reads the stand-in");
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: gasmask dudv ready");
	return TRUE;
}

//	R4's blender_gasmask_drops.cpp verbatim - s_image=r2_RT_generic0,
//	s_noise="shaders\gasmasks\ mask_noise" (precomputed noise, per the
//	blender's own comment). gasmask_drops.ps (191 lines, REAL in the deployed
//	install) is entirely stateless: its droplet field is a pure function of
//	drops_control, mask_control and the engine's own `timers` global
//	(drops_control.z*(timers.x + rainAmount*2.0) drives every layer, no texture
//	or buffer carries frame-to-frame accumulation) - so "reset without stale
//	state" holds by construction: the instant the gate closes, the draw simply
//	stops, and there is no accumulator left behind to clear. `timers` has no R5
//	auto-binder (Blender_Recorder_StandartBinding.cpp's r_Constant registry is
//	a D3D-era mechanism VK_ConstantTable::Parse does not consult) - the draw
//	call site sets it explicitly, R4's cl_times::setup packing verbatim: (t,
//	t*10, t/10, sin(t)).
BOOL CRenderTarget::ppgasmask_drops_init()
{
	if (!pp_stage_init("stub_screen_space", "gasmask_drops", "r5_gasmask_drops", g_ppgasmask_drops_table, g_ppgasmask_drops_ps, g_ppgasmask_drops_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppgasmask_drops_table, "smp_nofilter", g_ppgasmask_drops_state))
		return FALSE;

	R_constant* c_img = g_ppgasmask_drops_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from gasmask_drops reflection");
		return FALSE;
	}
	xr_delete(g_ppgasmask_drops_tex[0]);
	xr_delete(g_ppgasmask_drops_tex[1]);
	g_ppgasmask_drops_tex[0] = xr_new<STextureList>();
	g_ppgasmask_drops_tex[1] = xr_new<STextureList>();
	g_ppgasmask_drops_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
	g_ppgasmask_drops_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	Same FS.exist-before-.create() discipline as the ten normal maps above (a
	//	CTexture handle is truthy even for a missing asset) - a missing noise
	//	texture degrades that slot to the stand-in and logs once rather than
	//	failing the stage.
	if (R_constant* c = g_ppgasmask_drops_table.get("s_noise"))
	{
		string_path fn;
		if (FS.exist(fn, "$game_textures$", "shaders\\gasmasks\\mask_noise", ".dds"))
		{
			if (!g_mask_noise)
				g_mask_noise.create("shaders\\gasmasks\\mask_noise");
			g_ppgasmask_drops_tex[0]->push_back(std::make_pair(u32(c->samp.index), g_mask_noise));
			g_ppgasmask_drops_tex[1]->push_back(std::make_pair(u32(c->samp.index), g_mask_noise));
		}
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask drops - mask_noise not found under "
			    "$game_textures$\\shaders\\gasmasks, that slot reads the stand-in");
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: gasmask drops ready");
	return TRUE;
}

//	See this method's own header comment (r5_rendertarget.h) for the full R4
//	citation. Fails as a UNIT: any of the three gens missing/failing to compile
//	fails the whole stage, matching SMAA's own three-shader-group shape - there
//	is no sane single-gen degrade when r__nightvision could select any of the
//	three at draw time.
BOOL CRenderTarget::nightvision_init()
{
	static const LPCSTR gens[3] = {"nightvision_gen_1", "nightvision_gen_2", "nightvision_gen_3"};
	static const LPCSTR dbg[3] = {"r5_nightvision_gen_1", "r5_nightvision_gen_2", "r5_nightvision_gen_3"};
	for (u32 g = 0; g < 3; ++g)
	{
		if (!pp_stage_init("stub_screen_space", gens[g], dbg[g], g_nightvision_table[g],
		                   g_nightvision_ps[g], g_nightvision_vs[g]))
			return FALSE;
		if (!r5_pp_fixed_function_state(g_nightvision_table[g], "smp_nofilter", g_nightvision_state[g]))
			return FALSE;

		R_constant* c_img = g_nightvision_table[g].get("s_image");
		if (!c_img)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from %s reflection", gens[g]);
			return FALSE;
		}
		xr_delete(g_nightvision_tex[g][0]);
		xr_delete(g_nightvision_tex[g][1]);
		g_nightvision_tex[g][0] = xr_new<STextureList>();
		g_nightvision_tex[g][1] = xr_new<STextureList>();
		g_nightvision_tex[g][0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
		g_nightvision_tex[g][1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

		//	R4's remaining registration:
		//	s_position/s_bloom_new/s_blur_2/4/8/s_heat. Dead on the vanilla gen
		//	shaders (identity body only ever samples s_image - see this
		//	method's own header comment) - bound anyway, reflection-gated, so a
		//	GAMMA gen shader that DOES use them picks them up with no further
		//	R5 work, exactly R4's own registration set.
		auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
		{
			if (const R_constant* c = table.get(name))
				list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
		};
		auto bind_crt_if = [](STextureList* list, R_constant_table& table, LPCSTR name, CRT* rt)
		{
			if (const R_constant* c = table.get(name))
				list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
		};
		//	Under o.ssfx_core R4 binds $user$upscaled_pos as s_position in all three
		//	generations (blender_nightvision.cpp), falling back to the G-buffer
		//	position when the SSS upscale producer is not running; s_heat stays the
		//	plain heat buffer here, as in R4.
		CRT* pos_src = r5_ssfx_upscaled_pos();
		if (!pos_src)
			pos_src = rt_Position._get();
		for (u32 c = 0; c < 2; ++c)
		{
			bind_crt_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_position", pos_src);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_bloom_new", rt_pp_bloom);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_blur_2", rt_blur_2);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_blur_4", rt_blur_4);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_blur_8", rt_blur_8);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_heat", rt_Heat);
		}
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: nightvision ready (3 generations)");
	return TRUE;
}

//	See this method's own header comment (r5_rendertarget.h) for the full R4
//	citation, including why a clean fail- to-compile here on this install IS
//	"the same inert result as R4" rather than a gap.
BOOL CRenderTarget::heatvision_init()
{
	if (!pp_stage_init("stub_screen_space", "heatvision", "r5_heatvision", g_heatvision_table, g_heatvision_ps, g_heatvision_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_heatvision_table, "smp_nofilter", g_heatvision_state))
		return FALSE;

	R_constant* c_img = g_heatvision_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from heatvision reflection");
		return FALSE;
	}
	xr_delete(g_heatvision_tex[0]);
	xr_delete(g_heatvision_tex[1]);
	g_heatvision_tex[0] = xr_new<STextureList>();
	g_heatvision_tex[1] = xr_new<STextureList>();
	g_heatvision_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
	g_heatvision_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	R4's remaining registration, reflection-gated same as nightvision's own
	//	bind_if above.
	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	auto bind_crt_if = [](STextureList* list, R_constant_table& table, LPCSTR name, CRT* rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	//	Under o.ssfx_core R4 binds $user$upscaled_pos / $user$upscaled_heat here
	//	(blender_nightvision.cpp, heatvision element), falling back to the G-buffer
	//	position and heat buffers when the SSS upscale producer is not running.
	CRT* pos_src = r5_ssfx_upscaled_pos();
	if (!pos_src)
		pos_src = rt_Position._get();
	CRT* heat_src = r5_ssfx_upscaled_heat();
	if (!heat_src)
		heat_src = rt_Heat._get();
	for (u32 c = 0; c < 2; ++c)
	{
		bind_crt_if(g_heatvision_tex[c], g_heatvision_table, "s_position", pos_src);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_bloom_new", rt_pp_bloom);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_blur_2", rt_blur_2);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_blur_4", rt_blur_4);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_blur_8", rt_blur_8);
		bind_crt_if(g_heatvision_tex[c], g_heatvision_table, "s_heat", heat_src);
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: heatvision ready");
	return TRUE;
}

//	See this method's own header comment (r5_rendertarget.h) for the full R4
//	citation and the same corpus-absence reasoning as heat vision above.
BOOL CRenderTarget::fakescope_init()
{
	if (!pp_stage_init("stub_screen_space", "fakescope", "r5_fakescope", g_fakescope_table, g_fakescope_ps, g_fakescope_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_fakescope_table, "smp_nofilter", g_fakescope_state))
		return FALSE;

	R_constant* c_img = g_fakescope_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from fakescope reflection");
		return FALSE;
	}
	xr_delete(g_fakescope_tex[0]);
	xr_delete(g_fakescope_tex[1]);
	g_fakescope_tex[0] = xr_new<STextureList>();
	g_fakescope_tex[1] = xr_new<STextureList>();
	g_fakescope_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), post_scene()->pTexture));
	g_fakescope_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	R4's remaining registration: s_scope bound to r2_RT_scopert BY REGISTRY
	//	NAME, the same $user$ alias R4 itself resolves - not a hardcoded
	//	handle. No dedicated rt_fakescope target is allocated for it, but the slot
	//	must still be bound: the compiled fakescope.ps declares s_scope, so
	//	leaving it out of reflection would be an identity-pass bug.
	if (!g_fakescope_scope)
		g_fakescope_scope.create(r2_RT_scopert);
	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	//	Same reflection-gated shape as bind_if, for a plain ref_texture
	//	instead of a chain-indexed ref_rt, the same reflection-gated shape the
	//	diagnostic pass's own bind uses.
	auto bind_tex_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_texture& tex)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), tex));
	};
	//	Under o.ssfx_core R4 binds $user$upscaled_pos as s_position here
	//	(CBlender_fakescope), falling back to the G-buffer position when the SSS
	//	upscale producer is not running.
	CRT* pos_src = r5_ssfx_upscaled_pos();
	if (!pos_src)
		pos_src = rt_Position._get();
	for (u32 c = 0; c < 2; ++c)
	{
		if (const R_constant* c_pos = g_fakescope_table.get("s_position"))
			g_fakescope_tex[c]->push_back(std::make_pair(u32(c_pos->samp.index), pos_src->pTexture));
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_bloom_new", rt_pp_bloom);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_blur_2", rt_blur_2);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_blur_4", rt_blur_4);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_blur_8", rt_blur_8);
		bind_tex_if(g_fakescope_tex[c], g_fakescope_table, "s_scope", g_fakescope_scope);
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: fakescope ready");
	return TRUE;
}

//	The menu compositor's corpus stage. R4's s_menu blender
//	(r4_rendertarget.cpp:.create("distort")), distort.ps/.s in
//	the deployed r3 corpus: a 6-line PS, `Texture2D s_distort;` declared
//	locally, `s_base` reflecting in from common_samplers.h (common.h's own
//	include, distort.ps), both sampled through smp_rtlinear explicitly (not the
//	smp_base its declaration comments, distort.ps samples it with its own named
//	sampler), offset = (distort.xy-.5h)*def_distort - def_distort is a compile-
//	time #define (common_defines.h), no CPU-side constant to wire. v2p carries
//	only TEXCOORD0 (no SV_Position input - the PS never reads position), which
//	is what pp_stage_init's g_comp_vs pairing already requires: an unread VS
//	output is never a link failure, only an unread one would be.
BOOL CRenderTarget::menu_distort_init()
{
	if (!pp_stage_init("stub_notransform_t", "distort", "r5_menu_distort", g_menu_distort_table, g_menu_distort_ps, g_menu_distort_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_menu_distort_table, "smp_rtlinear", g_menu_distort_state))
		return FALSE;

	R_constant* c_base = g_menu_distort_table.get("s_base");
	R_constant* c_dst = g_menu_distort_table.get("s_distort");
	if (!c_base || !c_dst)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK menu: 's_base'/'s_distort' missing from distort reflection");
		return FALSE;
	}
	xr_delete(g_menu_distort_tex);
	g_menu_distort_tex = xr_new<STextureList>();
	//	Fixed pair, not chain-indexed - see the static declarations' own
	//	comment for why this is not the set_Textures pointer-equality trap.
	g_menu_distort_tex->push_back(std::make_pair(u32(c_base->samp.index), rt_menu_color->pTexture));
	g_menu_distort_tex->push_back(std::make_pair(u32(c_dst->samp.index), rt_menu_mask->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK menu: distort compositor ready");
	return TRUE;
}









//	Step 1 of R4's render_menu() - bind rt_menu_color. Target-only check,
//	deliberately NOT gated on the compositor shader here: a missing SHADER must
//	not cost the menu draw itself (menu_distort_composite's own degrade covers
//	that), only a missing TARGET does - see this method's header declaration
//	for the two-tier contract. No clear: R4's own step 1 does not clear
//	rt_Generic_0 either - OnRenderPPUI_main's dialog draws are expected to
//	cover what the compositor reads, and LOAD preserves whatever this target
//	held the last time this path ran, exactly as an uncleared rt_Generic_0
//	would on R4.
BOOL CRenderTarget::menu_color_begin()
{
	if (!rt_menu_color || !rt_menu_mask)
		return FALSE;
	r5_set_single_RT(rt_menu_color->pRT, nullptr);
	return TRUE;
}

//	Step 2: bind rt_menu_mask and clear it to R4's exact 127/127/0/127 neutral
//	(r4_R_render.cpp's render_menu, step 2's ClearRenderTargetView call) - the
//	same value phase_distort_begin's rt_Distort clear carries for the identical
//	reason: distort.ps decodes distort.xy-.5h as the no-offset value, and
//	127/255 is the shader's own quantised approximation of .5, not an R5
//	rounding choice. Only reachable after menu_color_begin returned TRUE - both
//	targets are validated together there.
void CRenderTarget::menu_mask_begin()
{
	r5_set_single_RT(rt_menu_mask->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("menu mask begin", 127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f);
	//	OnRenderPPUI_PP draws m_pp_draw_wnds, which is legitimately empty
	//	(no pp-graded window registered) - a pass that draws nothing leaves
	//	the armed clear unopened (rule 1, this file's header comment) and
	//	the compositor would then sample whatever rt_menu_mask held two
	//	frames ago instead of R4's neutral. The mask, unlike rt_menu_color,
	//	must be reliably neutral every frame the compositor runs - a stale
	//	non-neutral texel is a wrong distortion OFFSET, not just stale menu
	//	art - so apply unconditionally, the same shape phase_frame_begin's
	//	exposure-pool prime and phase_accumulate already use for exactly
	//	this "must clear regardless" case.
	RCache.set_RT_apply();
}

//	Step 3: R4's s_menu draw, to the swapchain. Lazy-inits the compositor
//	on first use, same shape as every other corpus stage's ready/failed
//	pair in this file. On shader-compile failure - the corpus distort.ps
//	missing or failing to compile on this install - the menu content
//	already drew into rt_menu_color at step 1, so the
//	degrade is a raw copy of it onto the swapchain rather than losing the
//	menu entirely: a missing SHADER costs the warp, never the menu.
void CRenderTarget::menu_distort_composite()
{
	if (!m_menu_distort_ready && !m_menu_distort_failed)
	{
		m_menu_distort_ready = menu_distort_init();
		m_menu_distort_failed = !m_menu_distort_ready;
	}

	if (m_menu_distort_ready)
	{
		RCache.set_RT_present();
		RCache.set_States(g_menu_distort_state);
		RCache.set_VS(g_menu_distort_vs);
		RCache.set_PS((ID3DPixelShader*)g_menu_distort_ps, "r5_menu_distort");
		RCache.set_Constants(&g_menu_distort_table);
		RCache.set_Textures(g_menu_distort_tex);
		//	R4's own screen quad in device pixels: the mounted vertex body maps
		//	them to clip space through the extent uploaded with them.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));
		return;
	}

	//	Degrade: raw copy of rt_menu_color onto this frame's active target,
	//	R4's own rtPDA/rtSVP blit shape (r5_transfer_blit, factored out for
	//	exactly this kind of reuse - see its own header comment).
	//	FrameLoopVK.ActiveColorView()/ActiveColorImage() rather than a raw
	//	HWVK.swapchain_views/images[image_index] read, matching every other
	//	migrated frame-target consumer in this file - the menu compositor
	//	only ever runs with no level loaded, never on a presentation-
	//	suppressed frame, but the active-target accessors resolve correctly
	//	in both modes through the same binding method for registered offscreen
	//	views and WSI views. The active target is always
	//	COLOR_ATTACHMENT_OPTIMAL here regardless of which PPUI path got us
	//	to this call: VK_FrameLoop::BeginFrame opens its scope (and the
	//	UNDEFINED->COLOR_ATTACHMENT_OPTIMAL transition, or LOAD on a
	//	registered offscreen view) before CRender::Render ever runs, so "no
	//	level loaded" changes what drew into it since, never its tracked
	//	layout. rt_menu_color's source barrier is the same "real layout,
	//	real last access" contract: although the source rests in a readable
	//	layout, that layout is
	//	VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL (menu_mask_begin's scope
	//	switch away from it already transitioned it there, matching every
	//	other ref_rt's resting-layout contract - vkRenderTarget.cpp's
	//	Transition), but nothing has actually SAMPLED it yet, so the access
	//	that barrier must make visible is still the COLOR_ATTACHMENT_WRITE
	//	step 1's draw performed - declaring SHADER_SAMPLED_READ as the
	//	source would describe a read that never happened and leave the
	//	real write unsynchronized against this transfer read.
	if (!FrameLoopVK.m_frame_valid || !rt_menu_color || !rt_menu_color->pRT)
		return;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	//	The frame target opens lazily (VK_FrameLoop::BeginFrame): if nothing has
	//	drawn into it yet its image is still UNDEFINED, and the transfer below
	//	declares COLOR_ATTACHMENT_OPTIMAL. Open (clear) and close it first.
	if (FrameLoopVK.OpenPendingFrameScope())
		RenderScopeVK.End(cmd);
	const VkImageView active_view = FrameLoopVK.ActiveColorView();
	VkImage active_img = FrameLoopVK.ActiveColorImage();
	VkImage mc_img = RenderTargetsVK.ImageOf((VkImageView)rt_menu_color->pRT);
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == active_img || VK_NULL_HANDLE == mc_img)
		return;
	const VkExtent2D active_extent = RenderTargetsVK.ExtentOf(active_view);

	RenderScopeVK.End(cmd);
	const r5_blit_side active_side{active_img, active_extent.width, active_extent.height,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
	r5_transfer_blit(cmd,
		{mc_img, rt_menu_color->dwWidth, rt_menu_color->dwHeight,
		 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT},
		active_side);
	RenderScopeVK.SetFrameTarget(cmd, active_view, active_extent, 0.f, 0.f, 0.f, FALSE);

	static u32 s_degrade_next = 0;
	if (RenderDebug::Enabled() && r5_throttled(s_degrade_next, 5000))
		VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK menu: distort compositor unavailable, showing rt_menu_color unwarped");
}

//	Blur octave chain + pp-bloom source. R4's slot: after phase_bloom(), before
//	phase_smaa() - see this function's own header declaration for the call-site
//	line.
void CRenderTarget::phase_pp_chain()
{
	//	Reset first and unconditionally - every early return below has to leave
	//	phase_smaa/phase_combine_final reading post_scene() (see the header comment
	//	on m_pp_chain for the shape this avoids).
	m_pp_chain = 0;
	if (!Valid() || !m_ppchain_ok || r__vkdebug_gbuffer)
		return;

	//	SVP gate is PER-STAGE, not whole-function: R4 gates ONLY phase_blur on
	//	!IsSVPFrame(); pp_bloom/DoF/LUT/gasmask below all run on an SVP frame
	//	exactly as they do on an ordinary one - none of those blocks test
	//	IsSVPFrame() (r4_rendertarget_phase_combine.cpp). The one OTHER SVP-aware
	//	branch in R4's whole sequence is the SSFX bloom arm, which has its own
	//	R4-documented clear-instead-of-draw shape - see that arm's own comment
	//	below.
	//	An SVP frame's swapchain content is still never shown - Begin()'s own
	//	suppression latch (r5_stubs.cpp) diverts the entire frame onto the
	//	offscreen final-frame target before this function ever runs, so there
	//	is no swapchain acquire for these draws to reach in the first place -
	//	but R4 still spends the non-blur stages on it, so R5 does too: this
	//	is a parity narrowing, not a performance argument either way.
	const BOOL svp = Device.m_SecondViewport.IsSVPFrame();

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);

	//	Blur, R4's element order verbatim: h -> rt_blur_h_2, v -> rt_blur_2, h
	//	-> rt_blur_h_4, v -> rt_blur_4, h -> rt_blur_h_8, v -> rt_blur_8.
	//	blur_params = (dirX, dirY, target_w, target_h) - the TARGET's
	//	dimensions, not the screen's; pp_blur.ps steps by 1/blur_params.z or .w,
	//	so passing screen dims would give a quarter-strength blur at 1/4 res.
	//	Every "Horizontal" element reads the SAME source, r2_RT_generic0 - NOT
	//	a cascade off the previous octave's vertical output (blender_blur.cpp
	//	cases 0/2/4 all bind r2_RT_generic0). The blur chain does NOT
	//	participate in the ping-pong (the index is not flipped for it) -
	//	nothing downstream reads its output as the scene image, so its source
	//	is always post_scene() by construction: the reset at the top of this
	//	function runs first, and nothing before blur in R4's fixed order ever
	//	flips m_pp_chain. Independent latch (see ppblur_init's own comment): a
	//	blur compile failure costs blur alone, not pp_bloom below. !svp: R4's
	//	OWN gate on this stage alone - see this function's own header comment
	//	above.
	if (!svp)
	{
		if (!m_ppblur_ready && !m_ppblur_failed)
		{
			m_ppblur_ready = ppblur_init();
			if (!m_ppblur_ready)
			{
				m_ppblur_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: blur setup failed, blur disabled");
			}
		}
		//	m_ppblur_ready stays true: this is a
		//	draw bypass, never a latch change.
		if (m_ppblur_ready)
		{
			//	The pyramids are render-sized, so the blur draws at render size
			//	like R4's bracket around phase_blur
			//	(r4_rendertarget_phase_combine.cpp). The source image is output
			//	sized and is read by UV, which does not care.
			R5RenderSizeScope at_render_size;
			const float rw = float(Device.dwWidth);
			const float rh = float(Device.dwHeight);
			auto blur_pass = [&](ref_rt& dst, STextureList* tex, float w_dst, float h_dst, BOOL horizontal)
			{
				r5_set_single_RT(dst->pRT, nullptr);
				//	Sampled before any consumer knows whether it was written
				//	this frame: a CLEAR load op costs less than the LOAD it replaces and
				//	retires the question, same reasoning as phase_smaa's own
				//	begin_pass lambda.
				RenderScopeVK.ClearNextOpen("pp_chain blur", 0.f);
				RCache.set_VS(g_ppblur_vs);
				r5_set_pass(g_ppblur_state, g_ppblur_ps, "r5_pp_blur", &g_ppblur_table, tex);
				RCache.set_c("blur_params", horizontal ? 1.f : 0.f, horizontal ? 0.f : 1.f, w_dst, h_dst);
				//	R4's own quad in the DESTINATION extent this octave writes: the
				//	mounted body maps it through the same extent, uploaded with it.
				r5_screen_quad_draw(w_dst, h_dst,
				                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			};
			blur_pass(rt_blur_h_2, g_ppblur_tex_src, rw * 0.5f, rh * 0.5f, TRUE);
			blur_pass(rt_blur_2, g_ppblur_tex_h2, rw * 0.5f, rh * 0.5f, FALSE);
			blur_pass(rt_blur_h_4, g_ppblur_tex_src, rw * 0.25f, rh * 0.25f, TRUE);
			blur_pass(rt_blur_4, g_ppblur_tex_h4, rw * 0.25f, rh * 0.25f, FALSE);
			blur_pass(rt_blur_h_8, g_ppblur_tex_src, rw * 0.125f, rh * 0.125f, TRUE);
			blur_pass(rt_blur_8, g_ppblur_tex_h8, rw * 0.125f, rh * 0.125f, FALSE);
		}
	}

	//	Pp-bloom, R4's non-SSFX `else` branch verbatim
	//	(r4_rendertarget_phase_combine.cpp: `if (o.ssfx_bloom)
	//	phase_ssfx_bloom(); else phase_pp_bloom();`) - phase_ssfx_bloom is the
	//	later and must not appear here, and this arm must not run in its place:
	//	an install with the SSFX bloom shader present takes R4's OTHER branch
	//	and never writes rt_pp_bloom at all, so drawing here regardless would
	//	leave a target populated that R4 leaves untouched on that install.
	//	o.ssfx_bloom is probed once at boot - FALSE on stock 1.5.3, so this arm
	//	runs on THIS install. Independent latch, same reasoning as blur's
	//	above: a pp_bloom compile failure (or blur's, above) never gates the
	//	other.
	if (!RImplementation.o.ssfx_bloom)
	{
		if (!m_ppbloom_ready && !m_ppbloom_failed)
		{
			m_ppbloom_ready = ppbloom_init();
			if (!m_ppbloom_ready)
			{
				m_ppbloom_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: pp_bloom setup failed, pp_bloom disabled");
			}
		}
		if (m_ppbloom_ready)
		{
			//	Vanilla note: pp_bloom.ps is a 7-line identity stub on
			//	stock 1.5.3 (.../r3/pp_bloom.ps), so this draw is correct-
			//	by-construction identity here and only becomes visible
			//	bloom once a mod supplies a real body - the arm still
			//	exists and still runs R4's schedule either way, which is
			//	the point.
			//	rt_pp_bloom is render-sized, so it draws at render size like the blur pyramids above. The scope
			//	closes at the end of this block, ahead of the stages that draw at output size.
			R5RenderSizeScope at_render_size;
			r5_set_single_RT(rt_pp_bloom->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain bloom", 0.f);
			RCache.set_VS(g_ppbloom_vs);
			r5_set_pass(g_ppbloom_state, g_ppbloom_ps, "r5_pp_bloom", &g_ppbloom_table, g_ppbloom_tex);
			RCache.set_c("pp_bloom_thresh", ps_pp_bloom_thresh.x, ps_pp_bloom_thresh.y,
			             ps_pp_bloom_thresh.z, ps_pp_bloom_thresh.w);
			RCache.set_c("pp_bloom_weight", ps_pp_bloom_weight.x, ps_pp_bloom_weight.y,
			             ps_pp_bloom_weight.z, ps_pp_bloom_weight.w);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
		}
	}
	else
	{
		//	SVP-narrowed: R4's OTHER branch verbatim: `if (o.ssfx_bloom) { if
		//	(!SVP) phase_ssfx_bloom(); else ClearRenderTargetView(rt_ssfx_bloom1,
		//	{0,0,0,0}); }`. This function does not return wholesale on SVP
		//	(see the header comment above) - an SVP frame reaches here and
		//	takes R4's own SVP sub-arm: clear rt_ssfx_bloom1 to the neutral
		//	colour instead of running the build, so every downstream reader of
		//	rt_ssfx_bloom1 (SMAA/ combine_final on a later ordinary frame that
		//	happens to sample stale content) sees a defined-empty pyramid
		//	rather than last frame's, matching R4's own reasoning for clearing
		//	here at all.
		if (!svp)
		{
			//	Render-size pyramid, same bracket as the blur above.
			R5RenderSizeScope at_render_size;
			phase_ssfx_bloom();
		}
		else if (rt_ssfx_bloom1)
		{
			r5_set_single_RT(rt_ssfx_bloom1->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain ssfx_bloom SVP clear", 0.f);
			RCache.set_RT_apply();
		}
	}

	//	R4's exact gate, ps_r2_ls_flags.test(R2FLAG_DOF). R2FLAG_DOF ships
	//	CLEARED - so r2_dof_enable 0 is the shipped default and this whole
	//	block below never runs: no shader compiles, rt_dof is never bound,
	//	m_pp_chain never flips, and the frame is byte-identical to a build
	//	without this stage. rt_dof's own creation latch and m_ppblur_ready
	//	(DoF's body samples s_blur_2 unconditionally - see ppdof_init's own
	//	header comment) both gate the draw, not just init.
	if (ps_r2_ls_flags.test(R2FLAG_DOF) && rt_dof && m_ppblur_ready)
	{
		if (!m_ppdof_ready && !m_ppdof_failed)
		{
			m_ppdof_ready = ppdof_init();
			if (!m_ppdof_ready)
			{
				m_ppdof_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: dof setup failed, depth of field disabled");
			}
		}
		if (m_ppdof_ready)
		{
			//	E[0] depth_of_field (blender_dof.cpp case 0): reads
			//	pp_chain_src() (still always post_scene() here - DoF is the FIRST
			//	stage in R4's fixed order that ever flips the chain, so
			//	m_pp_chain is still 0 at this point every frame), writes
			//	rt_dof. Constants R4's exact packing: dof_params = (near,
			//	focus, far, sky), dof_kernel = (0.5/W*k, 0.5/H*k, k, 0).
			Fvector3 dof;
			g_pGamePersistent->GetCurrentDof(dof);
			const float kx = (0.5f / w) * ps_r2_dof_kernel_size;
			const float ky = (0.5f / h) * ps_r2_dof_kernel_size;

			r5_set_single_RT(rt_dof->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain dof", 0.f);
			RCache.set_VS(g_ppdof_vs);
			r5_set_pass(g_ppdof_state, g_ppdof_ps, "r5_depth_of_field", &g_ppdof_table,
			            g_ppdof_tex[m_pp_chain]);
			RCache.set_c("dof_params", dof.x, dof.y, dof.z, ps_r2_dof_sky);
			RCache.set_c("dof_kernel", kx, ky, ps_r2_dof_kernel_size, 0.f);
			//	The deployed body declares no dof_params/dof_kernel, so the two
			//	uploads above are harmless no-ops against its reflection. What it
			//	does declare is a near/focus threshold pair and a strength, and its
			//	enable gate is depth-based rather than weapon-state-based. Leaving
			//	those thresholds unset degenerates the depth smoothstep for every
			//	on-screen depth, so the blur weight becomes whatever garbage the slot
			//	held and the WHOLE frame blurs instead of the near field. This
			//	renderer has no reflection-driven auto-binder, so every
			//	corpus-declared constant must be uploaded here by name.
			extern Fvector4 ps_ssfx_wpn_dof_1;
			extern float ps_ssfx_wpn_dof_2;
			RCache.set_c("ssfx_wpn_dof_1", ps_ssfx_wpn_dof_1.x, ps_ssfx_wpn_dof_1.y, ps_ssfx_wpn_dof_1.z,
			             ps_ssfx_wpn_dof_1.w);
			//	Mounted E0 declares this as scalar (RC_1x1). The four-float
			//	overload reaches VK_ConstantBufferShadow::set(Fvector4), which
			//	rejects RC_1x1 and returns: CPU telemetry changed, GPU value did
			//	not. R4's typed binder uses the scalar setter; match it exactly.
			RCache.set_c(g_ppdof_table.get("ssfx_wpn_dof_2"), ps_ssfx_wpn_dof_2);
			//	R4 binder parity: the mounted screenspace_dof.h reads
			//	screen_res for CA and aspect-correct blur taps; without this
			//	upload the tap math is undefined. set_c is null-safe if a
			//	future corpus stops declaring the constant.
			RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
			             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));

			//	E[1] post_processing (blender_dof.cpp case 1):
			//	samplero_pepero=rt_dof, writes into the chain's DESTINATION and
			//	flips - R5's ping-pong standing in for R4's u_setrt/
			//	CopyResource pair. Downstream stages
			//	(gasmask/nightvision/ smaa/combine_final) read pp_chain_src() and
			//	see DoF's output from here on.
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain dof copy", 0.f);
			RCache.set_VS(g_ppdofcopy_vs);
			r5_set_pass(g_ppdofcopy_state, g_ppdofcopy_ps, "r5_post_processing",
			            &g_ppdofcopy_table, g_ppdofcopy_tex);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Blur/DoF per-frame ENABLE state log: the "ready"/"failed" logs above
	//	fire once, at first shader compile, and say nothing about whether a
	//	given frame actually draws - so a missing ssfx_wpn_dof_1/2 upload would
	//	go unnoticed, since nothing else correlates "blur turned on" with
	//	"player just drew a 3DSS weapon". Edge-triggered against last frame's
	//	state (not polled every frame) and DedicatedOnly - this is
	//	per-frame-adjacent render state, not something the main log needs.
	{
		const BOOL blur_active_now = !svp && m_ppblur_ready;
		const BOOL dof_active_now = ps_r2_ls_flags.test(R2FLAG_DOF) && rt_dof && m_ppblur_ready && m_ppdof_ready;
		static BOOL s_blur_active_last = FALSE;
		static BOOL s_dof_active_last = FALSE;
		if (blur_active_now != s_blur_active_last || dof_active_now != s_dof_active_last)
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK pp_chain: blur %s -> %s | dof %s -> %s", s_blur_active_last ? "on" : "off",
			    blur_active_now ? "on" : "off", s_dof_active_last ? "on" : "off", dof_active_now ? "on" : "off");
			s_blur_active_last = blur_active_now;
			s_dof_active_last = dof_active_now;
		}
		//	Value telemetry for full-frame-blur diagnosis: the mounted DoF
		//	pair (BetterBeefs depth_of_field.ps + C190 screenspace_dof.h, per
		//	the corpus pin) has THREE blur arms all driven by
		//	ssfx_wpn_dof_1/_2, script-set per weapon/UI state
		//	(ssfx_weapons_dof.script). Which arm fires, and with what values,
		//	cannot be inferred from screenshots - log the values on CHANGE
		//	(edge-triggered, the script writes them via console at state
		//	transitions) while dof is active.
		if (dof_active_now)
		{
			extern Fvector4 ps_ssfx_wpn_dof_1;
			extern float ps_ssfx_wpn_dof_2;
			static Fvector4 s_dof1_last = {-1.f, -1.f, -1.f, -1.f};
			static float s_dof2_last = -1.f;
			if (!s_dof1_last.similar(ps_ssfx_wpn_dof_1) || _abs(s_dof2_last - ps_ssfx_wpn_dof_2) > EPS)
			{
				s_dof1_last = ps_ssfx_wpn_dof_1;
				s_dof2_last = ps_ssfx_wpn_dof_2;
				VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK pp_chain: wpn_dof_1 (%.3f %.3f %.3f %.3f) wpn_dof_2 %.3f",
				    ps_ssfx_wpn_dof_1.x, ps_ssfx_wpn_dof_1.y, ps_ssfx_wpn_dof_1.z, ps_ssfx_wpn_dof_1.w,
				    ps_ssfx_wpn_dof_2);
			}
		}
	}

	//	The LUT stage: R4's phase_lut - UNCONDITIONAL
	//	(r4_rendertarget_phase_combine.cpp: `phase_lut();`, no gate), R4's
	//	position verbatim - after DoF, before gasmask. See lut_init's own
	//	header comment for why this reads as identity on this corpus.
	//	Independent latch, same reasoning as every other stage above: a LUT
	//	compile failure costs LUT alone.
	if (!m_lut_ready && !m_lut_failed)
	{
		m_lut_ready = lut_init();
		if (!m_lut_ready)
		{
			m_lut_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: lut setup failed, LUT stage disabled");
		}
	}
	if (m_lut_ready)
	{
		r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("pp_chain lut", 0.f);
		RCache.set_VS(g_lut_vs);
		r5_set_pass(g_lut_state, g_lut_ps, "r5_pp_lut", &g_lut_table, g_lut_tex[m_pp_chain]);
		//	R4's own screen quad in device pixels: the mounted vertex body maps
		//	them to clip space through the extent uploaded with them.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
		pp_chain_flip();
	}

	//	Mask displacement, R4's exact gate ps_r2_mask_control.x > 0.
	//	ps_r2_mask_control ships all-zero - the feature is off until gameplay
	//	writes it (equipping a gas mask) - so this block never runs by default:
	//	no shader compiles, m_pp_chain never flips, byte-identical to a build
	//	without this stage, same disabled-path shape as DoF above. Droplets is
	//	nested inside this SAME gate, per R4's own nesting
	//	(r4_rendertarget_phase_combine.cpp: droplets without a mask is not a
	//	reachable state) - its own gate, ps_r2_drops_control.x > 0, is checked
	//	after dudv draws.
	if (ps_r2_mask_control.x > 0.f)
	{
		if (!m_ppgasmask_dudv_ready && !m_ppgasmask_dudv_failed)
		{
			m_ppgasmask_dudv_ready = ppgasmask_dudv_init();
			if (!m_ppgasmask_dudv_ready)
			{
				m_ppgasmask_dudv_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask dudv setup failed, mask displacement disabled");
			}
		}
		if (m_ppgasmask_dudv_ready)
		{
			//	Blender_gasmask_dudv.cpp's single element: reads
			//	pp_chain_src(), writes pp_chain_dst(), flips - R5's ping-pong
			//	for R4's u_setrt/CopyResource pair.
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain gasmask dudv", 0.f);
			RCache.set_VS(g_ppgasmask_dudv_vs);
			r5_set_pass(g_ppgasmask_dudv_state, g_ppgasmask_dudv_ps, "r5_gasmask_dudv",
			            &g_ppgasmask_dudv_table, g_ppgasmask_dudv_tex[m_pp_chain]);
			RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y,
			             ps_r2_mask_control.z, ps_r2_mask_control.w);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}

		//	Droplets, R4's exact nested gate ps_r2_drops_control.x > 0 -
		//	unreachable unless the mask gate above already passed.
		//	ps_r2_drops_control ships {0, 1.15, 0}, so .x is 0 (off) by default
		//	even with a mask armed. Stateless (ppgasmask_drops_init's own
		//	header comment): "reset without stale state" holds by construction,
		//	there is no accumulator to clear.
		if (ps_r2_drops_control.x > 0.f)
		{
			if (!m_ppgasmask_drops_ready && !m_ppgasmask_drops_failed)
			{
				m_ppgasmask_drops_ready = ppgasmask_drops_init();
				if (!m_ppgasmask_drops_ready)
				{
					m_ppgasmask_drops_failed = TRUE;
					VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask drops setup failed, droplets disabled");
				}
			}
			if (m_ppgasmask_drops_ready)
			{
				//	Blender_gasmask_drops.cpp's single element: reads
				//	pp_chain_src(), writes pp_chain_dst(), flips - same ping-
				//	pong shape as dudv above.
				const float t = Device.fTimeGlobal;

				r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
				RenderScopeVK.ClearNextOpen("pp_chain gasmask drops", 0.f);
				RCache.set_VS(g_ppgasmask_drops_vs);
				r5_set_pass(g_ppgasmask_drops_state, g_ppgasmask_drops_ps, "r5_gasmask_drops",
				            &g_ppgasmask_drops_table, g_ppgasmask_drops_tex[m_pp_chain]);
				RCache.set_c("drops_control", ps_r2_drops_control.x, ps_r2_drops_control.y,
				             ps_r2_drops_control.z, 0.f);
				RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y,
				             ps_r2_mask_control.z, ps_r2_mask_control.w);
				//	R4's cl_times::setup verbatim - no R5 auto-binder for
				//	'timers' (ppgasmask_drops_init's own header comment).
				RCache.set_c("timers", t, t * 10.f, t / 10.f, _sin(t));
				//	R4's own screen quad in device pixels: the mounted vertex body maps
				//	them to clip space through the extent uploaded with them.
				r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
				                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
				pp_chain_flip();
			}
		}
	}

	//	Night vision. R4's exact gate ps_r2_nightvision > 0, R4's position
	//	verbatim - after gasmask, before heat vision. See nightvision_init's
	//	own header comment for the unit-latch reasoning and the element-
	//	selection-by-value citation.
	if (ps_r2_nightvision > 0)
	{
		if (!m_nightvision_ready && !m_nightvision_failed)
		{
			m_nightvision_ready = nightvision_init();
			if (!m_nightvision_ready)
			{
				m_nightvision_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: nightvision setup failed, night vision disabled");
			}
		}
		if (m_nightvision_ready)
		{
			const u32 gen = u32(clampr(ps_r2_nightvision, 1, 3)) - 1;
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain nightvision", 0.f);
			RCache.set_VS(g_nightvision_vs[gen]);
			r5_set_pass(g_nightvision_state[gen], g_nightvision_ps[gen], "r5_nightvision",
			            &g_nightvision_table[gen], g_nightvision_tex[gen][m_pp_chain]);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Heat vision. R4's exact gate ps_r2_heatvision > 0, R4's position
	//	verbatim - after night vision, before fake scope. See heatvision_init's
	//	own header comment for why a clean fail-to-compile here is "the same
	//	inert result as R4" on this corpus.
	if (ps_r2_heatvision > 0)
	{
		if (!m_heatvision_ready && !m_heatvision_failed)
		{
			m_heatvision_ready = heatvision_init();
			if (!m_heatvision_ready)
			{
				m_heatvision_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: heatvision setup failed (heatvision.ps not in this "
				    "install), heat vision disabled");
			}
		}
		if (m_heatvision_ready)
		{
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain heatvision", 0.f);
			RCache.set_VS(g_heatvision_vs);
			r5_set_pass(g_heatvision_state, g_heatvision_ps, "r5_heatvision", &g_heatvision_table,
			            g_heatvision_tex[m_pp_chain]);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Fake scope. R4's exact gate scope_fake_enabled, R4's position verbatim
	//	- after heat vision, before SMAA. See fakescope_init's own header
	//	comment for the same corpus-absence reasoning as heat vision above.
	if (scope_fake_enabled)
	{
		if (!m_fakescope_ready && !m_fakescope_failed)
		{
			m_fakescope_ready = fakescope_init();
			if (!m_fakescope_ready)
			{
				m_fakescope_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: fakescope setup failed (fakescope.ps not in this "
				    "install), fake scope disabled");
			}
		}
		if (m_fakescope_ready)
		{
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain fakescope", 0.f);
			RCache.set_VS(g_fakescope_vs);
			r5_set_pass(g_fakescope_state, g_fakescope_ps, "r5_fakescope", &g_fakescope_table,
			            g_fakescope_tex[m_pp_chain]);
			//	The corpus reflection has no R4-style auto-
			//	binder (R_constant.handler stays null -
			//	Blender_Recorder_StandartBinding.cpp's r_Constant registry has
			//	no R5 port), so every constant fakescope.ps declares must be
			//	uploaded here by name, set_c-by-name idiom every other corpus
			//	stage above already uses. Read PER FRAME from the SAME
			//	cvar/engine state R4's own binders read - these globals are
			//	game-owned, never cached here across frames.
			extern float scope_scrollpower, scope_innerblur, scope_outerblur, scope_brightness;
			//	Binder_fakescope_params, Blender_Recorder_StandartBinding.cpp
			RCache.set_c("fakescope_params1", scope_scrollpower, scope_innerblur, scope_outerblur,
			             scope_brightness);
			extern float scope_ca, scope_fog_attack, scope_fog_mattack, scope_fog_travel;
			//	Binder_fakescope_ca, Blender_Recorder_StandartBinding.cpp
			RCache.set_c("fakescope_params2", scope_ca, scope_fog_attack, scope_fog_mattack,
			             scope_fog_travel);
			extern float scope_radius, scope_fog_radius, scope_fog_sharp;
			//	Binder_fakescope_params3, Blender_Recorder_StandartBinding.cpp
			//	- w is a literal 0.f in R4 too (scope_drift_amount, commented
			//	out there since), not this port's gap to fill.
			RCache.set_c("fakescope_params3", scope_radius, scope_fog_radius, scope_fog_sharp, 0.f);
			//	Binder_hud_params, Blender_Recorder_StandartBinding.cpp - same
			//	ShadersExternalData field R5 already reads verbatim at r5.cpp.
			RCache.set_c("m_hud_params", g_pGamePersistent->m_pGShaderConstants->hud_params);
			//	Eye_position_lerp/eye_direction_lerp: R4's per-frame
			//	exponential smoothing towards the live camera (cl_eye_PL/
			//	cl_eye_DL, Blender_Recorder_StandartBinding.cpp) - each binder
			//	instance owns ONE persistent Fvector and re-lerps it every
			//	setup() call, so the smoothing rate is genuinely per-FRAME, not
			//	per-second (R4's own quirk, kept verbatim). Function-local
			//	statics stand in for the binders' own persistent members.
			extern float scope_fog_interp;
			static Fvector s_fakescope_eye_pos_lerp, s_fakescope_eye_dir_lerp;
			s_fakescope_eye_pos_lerp.lerp(s_fakescope_eye_pos_lerp, Device.vCameraPosition,
			                              scope_fog_interp);
			s_fakescope_eye_dir_lerp.lerp(s_fakescope_eye_dir_lerp, Device.vCameraDirection,
			                              scope_fog_interp);
			RCache.set_c("eye_position_lerp", s_fakescope_eye_pos_lerp.x, s_fakescope_eye_pos_lerp.y,
			             s_fakescope_eye_pos_lerp.z, 1.f);
			RCache.set_c("eye_direction_lerp", s_fakescope_eye_dir_lerp.x, s_fakescope_eye_dir_lerp.y,
			             s_fakescope_eye_dir_lerp.z, 0.f);
			//	screen_res and m_VP are two more fakescope.ps constants
			//	(gamedata/shaders/r3/fakescope.ps - night_vision.h's
			//	aspect_ratio_correction() and the eye_velocity mul(m_VP, ...) pair):
			//	left unset they read garbage/stale values from whatever pass last wrote
			//	those slots, every frame phase_pp_chain runs (menu frames included,
			//	since R5 always runs phase_pp_chain). R4's exact per-frame values
			//	(Blender_Recorder_StandartBinding.cpp): binder_screen_res
			//	(registered) uploads (dwWidth, dwHeight, 1/dwWidth,
			//	1/dwHeight); binder_vp (BIND_DECLARE(vp), registered) uploads
			//	xforms.m_vp = mul(m_p, m_v), the SAME value as
			//	Device.mFullTransform (xrEngine/device.cpp: mul(mProject,
			//	mView), and CHudInitializer.cpp keeps mFullTransform synced to
			//	whichever view/proj pair is active) - this file's own
			//	established set_c("m_VP", Device.mFullTransform) idiom
			//	already used by sunshafts_render's set_common lambda above,
			//	reused verbatim here rather than re-deriving.
			RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
			RCache.set_c("m_VP", Device.mFullTransform);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Blur and pp_bloom write only their own targets and never call
	//	pp_chain_flip (see the blur comment above). DoF, LUT, gasmask
	//	dudv/drops, night vision, heat vision and fake scope above are the
	//	stages that can move m_pp_chain, each only when its own gate is
	//	live (LUT's gate is "always" - R4 gates it on nothing). This is
	//	every stage phase_pp_chain runs; SMAA and combine_final are
	//	separate functions with their own call sites.

	//	Chain trace: m_pp_chain's FINAL value for this
	//	frame - the single fact every downstream [m_pp_chain]-indexed list
	//	selection keys off - plus both physical ping-pong images, so a log
	//	diff shows whether this frame landed on post_scene() or rt_pp_scratch
	//	without re-deriving it from the flip count by hand. Expected: with
	//	DoF active m_pp_chain==0 (scene); without DoF,
	//	m_pp_chain==1 (pp_scratch).
	static u32 s_chaintrace_ppchain_next = 0;
	if (r5_throttled(s_chaintrace_ppchain_next, 1000))
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK chain trace: pp_chain end m_pp_chain=%u scene=%p pp_scratch=%p",
		    m_pp_chain,
		    (void*)(post_scene() ? (VkImage)post_scene()->pTexture->surface_get_raw() : VK_NULL_HANDLE),
		    (void*)(rt_pp_scratch ? (VkImage)rt_pp_scratch->pTexture->surface_get_raw() : VK_NULL_HANDLE));
}

//////////////////////////////////////////////////////////////////////////
//	SMAA setup: the three MOUNTED r3 pass pairs - each its own vertex body and
//	pixel body reflected into one table - their states and their lists. Fails as
//	a unit - a half-built chain would blend against an unwritten weight map -
//	and the failure costs antialiasing alone: phase_smaa reports no draw and
//	phase_combine_final keeps reading post_scene(), which is the r2_smaa-off frame.
BOOL CRenderTarget::smaa_init()
{
	//	The preset the mounted bodies are being compiled AT, latched so
	//	phase_smaa can spot an r2_smaa change and rebuild. It is not applied
	//	here: SMAA_QUALITY is part of the ordinary engine define set
	//	r5_build_shader_defines emits from ps_smaa_quality and
	//	r5_pp_corpus_compile passes through, and pp_smaa_*.ps map it onto
	//	smaa.h's SMAA_PRESET_* themselves. 0 never reaches this function -
	//	phase_smaa gates on it - and any other value falls to LOW inside the
	//	shipped `#if !defined(SMAA_QUALITY)` chain.
	m_smaa_quality = ps_smaa_quality;

	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The shared screen-space quad, built once. Before the shaders, because a
	//	mounted.vs that reflects a POSITIONT input is unbindable without it.
	if (!r5_screen_geom_ensure())
		return FALSE;

	//	One mounted.vs + one mounted.ps per pass, both reflected into that
	//	pass's single table (screen_res is read by both stages - see the block
	//	comment on the shared screen quad's own section). The VS handles go in
	//	and come back out so a preset rebuild recycles its three pool slots.
	auto pass_init = [](LPCSTR name, LPCSTR debug_name, R_constant_table& table,
	                    SVS*& out_vs, VkShaderModule& out_ps) -> BOOL
	{
		SVS* vs = r5_corpus_vs(name, debug_name, table, out_vs);
		if (!vs)
			return FALSE;
		out_vs = vs;
		out_ps = r5_pp_corpus_compile(name, table, debug_name);
		return VK_NULL_HANDLE != out_ps;
	};
	if (!pass_init("pp_smaa_ed", "r5_smaa_ed", g_smaa_ed_table, g_smaa_ed_vs, g_smaa_ed_ps) ||
	    !pass_init("pp_smaa_bc", "r5_smaa_bc", g_smaa_bc_table, g_smaa_bc_vs, g_smaa_bc_ps) ||
	    !pass_init("pp_smaa_nb", "r5_smaa_nb", g_smaa_nb_table, g_smaa_nb_vs, g_smaa_nb_ps))
		return FALSE;

	//	One state recipe per pass, and NOT r5_pp_fixed_function_state, which
	//	every other corpus stage in this file uses: that helper programs
	//	common_samplers.h's smp_* bank and hard-fails when none of them
	//	reflects. These three bodies sample exclusively through the
	//	LinearSampler/PointSampler that smaa.h declares for itself, so no
	//	smp_* name survives their reflection and the bank helper would reject
	//	them. Everything else in the recipe is that helper's, state for state.
	//
	//	DXC keeps only the sampler a given pass actually uses - edge detection
	//	samples through SMAASamplePoint alone, the other two through
	//	SMAASample/SMAASampleLevelZero alone - so each table carries exactly
	//	one of the names and both are programmed when present.
	//	The filters are the ones smaa.h's own (ignored) state blocks ask for.
	//	They are NOT R4's: r_dx10Sampler resolves by name against the
	//	reflection (Blender_Recorder_R3.cpp), and blender_smaa.cpp names
	//	smp_nofilter/smp_rtlinear, which these shaders do not declare - so on
	//	DX11 both slots keep whatever D3D last left there. Bilinear on
	//	areaTex/searchTex is load-bearing (SMAAArea and SMAASearchLength both
	//	index between texels), so guessing is not an option here.
	auto make_state = [](R_constant_table& table) -> vkState*
	{
		const R_constant* lin = table.get("LinearSampler");
		const R_constant* pnt = table.get("PointSampler");
		if (!lin && !pnt)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK SMAA: neither LinearSampler nor PointSampler in reflection");
			return nullptr;
		}
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		//	R4 stencils these passes (write 1 on edges, test EQUAL in the
		//	weight pass) purely to skip non-edge pixels. R5 has no stencil
		//	attachment in the post chain and both passes write every pixel
		//	anyway - the weight shader returns zero where no edge was found -
		//	so dropping it changes the picture not at all.
		//	shortcut: full-screen weight pass instead of R4's stencil-masked
		//	one. Attach a stencil aspect to the SMAA scope if the pass ever
		//	shows up in a frame capture as a real cost.
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		if (lin)
		{
			const u32 slot = u32(lin->samp.index);
			r5_set_sampler(code, slot, D3DTEXF_LINEAR);
		}
		if (pnt)
		{
			const u32 slot = u32(pnt->samp.index);
			r5_set_sampler(code, slot, D3DTEXF_POINT);
		}
		return vkState::Create(code);
	};
	g_smaa_ed_state = make_state(g_smaa_ed_table);
	g_smaa_bc_state = make_state(g_smaa_bc_table);
	g_smaa_nb_state = make_state(g_smaa_nb_table);
	if (!g_smaa_ed_state || !g_smaa_bc_state || !g_smaa_nb_state)
		return FALSE;

	//	The two lookup tables, by the names R4's blender uses
	//	(blender_smaa.cpp). They ship as install textures, not as a
	//	baked AreaTex.h/SearchTex.h, so the ordinary registry resolves them.
	if (!g_smaa_area)
		g_smaa_area.create("shaders\\smaa\\area_tex_dx11");
	if (!g_smaa_search)
		g_smaa_search.create("shaders\\smaa\\search_tex");

	auto bind = [](R_constant_table& table, STextureList*& list, LPCSTR name, CTexture* tex) -> BOOL
	{
		R_constant* C = table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK SMAA: '%s' missing from reflection", name);
			return FALSE;
		}
		if (!list)
			list = xr_new<STextureList>();
		list->push_back(std::make_pair(u32(C->samp.index), ref_texture(tex)));
		return TRUE;
	};
	//	two immutable s_image sources, chain index 0/1 - see
	//	g_smaa_ed_tex's own declaration comment for why not one list mutated in
	//	place. rt_pp_scratch may not exist (m_ppchain_ok false); degrade slot 1
	//	to post_scene() too, matching final_init's identical guard below -
	//	m_pp_chain can only become 1 when m_ppchain_ok is true
	//	(phase_pp_chain's own gate), so this is defensive, not reachable.
	CTexture* chain_src[2] = {
		post_scene()->pTexture._get(),
		rt_pp_scratch ? rt_pp_scratch->pTexture._get() : post_scene()->pTexture._get(),
	};
	for (u32 c = 0; c < 2; ++c)
		if (!bind(g_smaa_ed_table, g_smaa_ed_tex[c], "s_image", chain_src[c]))
			return FALSE;
	if (!bind(g_smaa_bc_table, g_smaa_bc_tex, "s_edgetex", rt_smaa_edge->pTexture._get()) ||
	    !bind(g_smaa_bc_table, g_smaa_bc_tex, "s_areatex", g_smaa_area._get()) ||
	    !bind(g_smaa_bc_table, g_smaa_bc_tex, "s_searchtex", g_smaa_search._get()))
		return FALSE;
	for (u32 c = 0; c < 2; ++c)
		if (!bind(g_smaa_nb_table, g_smaa_nb_tex[c], "s_image", chain_src[c]) ||
		    !bind(g_smaa_nb_table, g_smaa_nb_tex[c], "s_blendtex", rt_smaa_blend->pTexture._get()))
			return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK SMAA: ready, preset %u", m_smaa_quality);
	return TRUE;
}

//	R4's phase_smaa (rendertarget_phase_smaa.cpp), pass for pass, in R4's slot:
//	after bloom has read the high image, before combine_2 grades the LDR. R4
//	runs these three on rt_Generic_0 and copies the result back over it; R5
//	writes rt_smaa_out and re-points phase_combine_final's s_image, which is
//	the same thing minus a full-screen CopyResource.
//
//	Everything here is at the output resolution (post_scene()'s, equal to the
//	render resolution unless an upscaler is active), never the
//	swapchain's: under borderless render-scale phase_combine_final is still the
//	only pass that stretches, so SMAA sees the image at the resolution the
//	aliasing is actually in and the upscale semantics are untouched.
void CRenderTarget::phase_smaa()
{
	//	Cleared first and unconditionally: every early return below has to
	//	leave combine_final on post_scene().
	m_smaa_drew = FALSE;
	//	R4's gate, verbatim: `if (ps_smaa_quality)`. Off means off - no pass
	//	runs, no target is bound, nothing is cleared.
	//	m_bloom_ok is re-tested rather than trusted from Create: a failed
	//	final_init demotes it mid-session and sends the composite back to the
	//	swapchain, and rt_smaa_out has no consumer on that path.
	if (!Valid() || !m_bloom_ok || 0 == ps_smaa_quality)
		return;
	//	The visualiser must reach the screen as buffer values; antialiasing an
	//	instrument misreports which texel a value came from. Same reasoning as
	//	phase_bloom's debug skip.
	if (r__vkdebug_gbuffer)
		return;
	//	First frame with r2_smaa on since the targets were last built: Create
	//	left them out. Allocated before anything below binds them, and kept for
	//	the rest of the session so toggling r2_smaa back and forth costs nothing.
	if (!m_smaa_targets_made)
		smaa_targets_create();
	if (!m_smaa_ok)
		return;

	//	A changed r2_smaa preset is a changed SMAA_QUALITY define, which changes
	//	thresholds and loop bounds inside smaa.h, so the mounted pixel shaders
	//	have to be recompiled. Clearing the failed latch with them lets a preset
	//	that failed to compile be escaped by picking another. The adapter VS are
	//	preset-invariant but are recompiled anyway - r5_smaa_shutdown clears
	//	their tables, and their reflection has to be back in them - which is
	//	free after the first time (VK_ShaderCache) and slot-neutral (see
	//	r5_adapter_vs's `reuse`).
	if (m_smaa_ready && m_smaa_quality != ps_smaa_quality)
	{
		r5_smaa_shutdown();
		m_smaa_ready = FALSE;
		m_smaa_failed = FALSE;
	}
	if (!m_smaa_ready)
	{
		if (m_smaa_failed)
			return;
		m_smaa_ready = smaa_init();
		if (!m_smaa_ready)
		{
			m_smaa_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK SMAA: setup failed, antialiasing disabled");
			return;
		}
	}

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	//	Each pass drives its OWN mounted r3.vs, not the engine's fullscreen
	//	triangle: the three p_smaa interpolant layouts differ from one another
	//	and none is that VS's p_screen shape. The shared screen quad supplies
	//	the FVF::TL vertices they consume.
	auto begin_pass = [&](ref_rt& dest, BOOL clear, SVS* vs)
	{
		r5_set_single_RT(dest->pRT, nullptr);
		if (clear)
			RenderScopeVK.ClearNextOpen("smaa begin", 0.f);
		RCache.set_VS(vs);
	};

	//	1: colour edge detection. R4 clears this target before drawing; both
	//	clears are kept even though every pixel is written, because a CLEAR
	//	load op costs less than the LOAD it replaces and it retires the
	//	question of what an untouched first frame holds. s_image reads whatever
	//	chain currently holds - g_smaa_ed_tex[m_pp_chain], NOT a
	//	hardcoded post_scene(): m_pp_chain is 0 on every frame until a stage inside
	//	phase_pp_chain() calls pp_chain_flip(), so this is a no-op selection today
	//	and the required wiring for later.
	begin_pass(rt_smaa_edge, TRUE, g_smaa_ed_vs);
	r5_set_pass(g_smaa_ed_state, g_smaa_ed_ps, "r5_smaa_ed",
	            &g_smaa_ed_table, g_smaa_ed_tex[m_pp_chain]);
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 255));

	//	2: blending weight calculation, against the area and search tables.
	begin_pass(rt_smaa_blend, TRUE, g_smaa_bc_vs);
	r5_set_pass(g_smaa_bc_state, g_smaa_bc_ps, "r5_smaa_bc",
	            &g_smaa_bc_table, g_smaa_bc_tex);
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 255));

	//	3: neighbourhood blending. Writes every pixel, so no clear. Same
	//	chain-indexed s_image as the edge pass above - both read the
	//	pre-antialiasing image, not just the edge/weight intermediates.
	begin_pass(rt_smaa_out, FALSE, g_smaa_nb_vs);
	r5_set_pass(g_smaa_nb_state, g_smaa_nb_ps, "r5_smaa_nb",
	            &g_smaa_nb_table, g_smaa_nb_tex[m_pp_chain]);
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 255));

	m_smaa_drew = TRUE;
}

//	R4's combine_2: scene + bloom onto the swapchain, with Anomaly's optional
//	Uncharted2 curve and img_corrections. Owns the swapchain scope the UI
//	inherits, which is why its failure demotes the whole bloom path back to
//	the direct-swapchain composite rather than latching quietly.
void CRenderTarget::phase_combine_final()
{
	if (!Valid() || !m_bloom_ok)
		return;
	if (!m_final_ready)
	{
		if (m_final_failed)
			return;
		m_final_ready = final_init();
		if (!m_final_ready)
		{
			m_final_failed = TRUE;
			//	Demote: next frame the composite recompiles single-target and
			//	owns the swapchain again. The SCENE is lost to black for this
			//	one frame - the same cost composite_init's own failure carries -
			//	but the swapchain scope is reopened so everything after this
			//	call (flares, HUD 3D-UI, the game UI, the console) still lands
			//	on screen instead of recording into whatever offscreen scope
			//	bloom or SMAA left open.
			m_bloom_ok = FALSE;
			m_composite_ready = FALSE;
			RCache.set_RT_present();
			//	Targets built for an upscaler hold a render-size and an output-size set, and the
			//	direct-swapchain composite cannot serve that mix. The mode is refused and the whole
			//	set rebuilt at the next BeginFrame, as pp_begin does when HDR10 setup fails. Nothing
			//	left in this frame reads the render size.
			if (upscaling())
			{
				r5_upscaler_refuse("the final combine could not be set up");
				FrameLoopVK.ArmRecreate(FALSE);
			}
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK combine_2: setup failed, composite returns to the swapchain");
			return;
		}
	}

	//	R4 re-tests the AA flag every frame and picks between two
	//	ALREADY-compiled elements - mirrored here as a lazily stood-up,
	//	independently latched pair. A compile failure degrades to the non-AA
	//	pipeline, logged once, rather than failing the whole combine the way
	//	final_init()'s own failure does above: the AA flag is a user-toggleable
	//	cvar, not a boot-time capability, so a setup failure must not cost
	//	the swapchain.
	const bool r2_aa_requested = ps_r2_ls_flags.test(R2FLAG_AA);
	if (r2_aa_requested && !m_final_aa_ready && !m_final_aa_failed)
	{
		m_final_aa_ready = final_aa_init();
		if (!m_final_aa_ready)
		{
			m_final_aa_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK combine_2 aa: setup failed, r2_aa falls back to the non-AA combine");
		}
	}
	const bool use_aa = r2_aa_requested && m_final_aa_ready;

	const BOOL dbg = r__vkdebug_gbuffer ? TRUE : FALSE;
	//	PP hand-off, R4's PP_Complex fork: with an effector live this pass
	//	writes an offscreen LDR image instead of the swapchain, and phase_pp
	//	carries it the rest of the way. pp_begin answers FALSE unless it can
	//	guarantee that hand-off, so this is the ordinary swapchain path on
	//	every frame that has no effector.
	if (pp_begin())
	{
		r5_set_single_RT(rt_pp->pRT, nullptr);
	}
	else
		RCache.set_RT_present();
	//	The chainless list doubles as the visualiser's: either way s_bloom must
	//	not be read (not ready = undefined memory, visualiser = residue).
	//	m_smaa_drew picks the s_image source - rt_smaa_out on frames phase_smaa
	//	actually ran; otherwise m_pp_chain picks between post_scene() and
	//	rt_pp_scratch - byte for byte the pre-SMAA binding
	//	today, since m_pp_chain is still 0 every frame until a stage flips it.
	const u32 aa = m_smaa_drew ? 1 : 0;
	//	Chain trace: the actual [chain][aa] indices this
	//	frame's final combine selects, plus the raw handle of the s_image
	//	it lands on - cross-reference against the pp_chain-end and taa-
	//	resolve trace lines (same 1 Hz window) to confirm the sampled
	//	image is genuinely post_scene() and not a selection bug.
	static u32 s_chaintrace_final_next = 0;
	if (r5_throttled(s_chaintrace_final_next, 1000))
	{
		ref_rt& img_for_log = (aa && rt_smaa_out) ? rt_smaa_out : pp_chain_src();
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK chain trace: final combine chain=%u aa=%u s_image=%p",
		    m_pp_chain, aa,
		    (void*)(img_for_log ? (VkImage)img_for_log->pTexture->surface_get_raw() : VK_NULL_HANDLE));
	}
	//	Mblur's runtime half, hoisted above the branch because every mounted
	//	arm carries mblur.h's globals. See the upload block below for the full
	//	gate.
	const bool mblur_on =
		ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR) && RImplementation.m_history_valid;
	//	Base-vertex index of the mounted quad inside the shared dynamic
	//	stream, handed back by RCache.Vertex.Lock and consumed by the Render at
	//	the tail of this function. Stays zero on the visualiser arm, which
	//	draws the vertex-id fullscreen triangle and never touches the stream.
	u32 quad_offset = 0;
	//	The visualiser takes precedence: it is a pure copy with no AA, no
	//	grading and no bloom, and it is the ONLY arm that draws the fullscreen
	//	triangle. Both mounted arms below share R4's dynamic quad and the same
	//	closure uploads; they differ only in which element they bind.
	if (dbg)
	{
		//	Buffer values to the screen, nothing applied.
		RCache.set_States(g_final_copy_state);
		RCache.set_VS(g_comp_vs);
		RCache.set_PS((ID3DPixelShader*)g_final_copy_ps, "r5_combine_final_copy");
		RCache.set_Constants(&g_final_copy_table);
		RCache.set_Textures(g_final_copy_tex[m_pp_chain][aa]);
	}
	else
	{
		//	R4's OWN dynamic quad, r4_rendertarget_phase_combine.cpp verbatim:
		//	four transformed-position vertices spanning pixel [EPS, w+EPS] x
		//	[EPS, h+EPS], uv0 running p0 to p1, and the six star taps at a
		//	constant per-axis texel delta off uv0. Nothing here pre-transforms
		//	or pre-offsets anything - the mounted stub_notransform_aa_AA.vs
		//	does its own `I.P.xy += 0.5` and screen_res.zw NDC map, exactly as
		//	it does under R4.
		//	Streamed per frame rather than built once because R4 streams it per
		//	frame and because p0/p1/ddw/ddh are all functions of the current
		//	back-buffer extent; a cached buffer would need its own resize
		//	invalidation for no gain at four vertices.
		struct v_aa
		{
			Fvector4 p;
			Fvector2 uv0;
			Fvector2 uv1;
			Fvector2 uv2;
			Fvector2 uv3;
			Fvector2 uv4;
			Fvector4 uv5;
			Fvector4 uv6;
		};
		//	R4's own assertion: the struct above and the FVF final_init
		//	declared must agree, or every vertex past the first reads shifted.
		VERIFY(sizeof(v_aa) == g_final_geom->vb_stride);
		const float qw = float(Device.dwWidth), qh = float(Device.dwHeight);
		const float ddw = 1.f / qw, ddh = 1.f / qh;
		Fvector2 q0, q1;
		q0.set(.5f / qw, .5f / qh);
		q1.set((qw + .5f) / qw, (qh + .5f) / qh);
		v_aa* pv = (v_aa*)RCache.Vertex.Lock(4, g_final_geom->vb_stride, quad_offset);
		//	One writer for all four corners: R4 spells the identical
		//	uv1..uv6 arithmetic out four times, and every line of it is the
		//	same function of that corner's own (u, v).
		auto corner = [&](float px, float py, float u, float v)
		{
			pv->p.set(px, py, EPS, 1.f);
			pv->uv0.set(u, v);
			pv->uv1.set(u - ddw, v - ddh);
			pv->uv2.set(u + ddw, v + ddh);
			pv->uv3.set(u + ddw, v - ddh);
			pv->uv4.set(u - ddw, v + ddh);
			pv->uv5.set(u - ddw, v, v, u + ddw);
			pv->uv6.set(u, v - ddh, v + ddh, u);
			++pv;
		};
		corner(EPS, qh + EPS, q0.x, q1.y);
		corner(EPS, EPS, q0.x, q0.y);
		corner(qw + EPS, qh + EPS, q1.x, q1.y);
		corner(qw + EPS, EPS, q1.x, q0.y);
		RCache.Vertex.Unlock(4, g_final_geom->vb_stride);

		//	R4 picks between two already-compiled elements every frame. The
		//	distorted one is chosen only when distortion work actually exists
		//	this frame, not merely because the target does.
		const u32 final_element = RImplementation.m_distort_active ? FinalDistort : FinalPlain;
		R5FinalPass& aa_pass = g_final_aa[final_element];
		R5FinalPass& naa_pass = g_final_naa[final_element];
		if (use_aa)
		{
			RCache.set_States(aa_pass.state);
			RCache.set_VS(aa_pass.vs);
			RCache.set_PS((ID3DPixelShader*)aa_pass.ps, "r5_combine_final_aa");
			RCache.set_Constants(&aa_pass.table);
			RCache.set_Textures(m_bloomchain_ready ? aa_pass.tex[m_pp_chain][aa]
			                                       : aa_pass.tex_nb[m_pp_chain][aa]);
		}
		else
		{
			RCache.set_States(naa_pass.state);
			//	The mounted VS declares a real vertex input, so this arm MUST
			//	bind geometry - an unset declaration is a pipeline-build gap, not
			//	an implicit fullscreen triangle.
			RCache.set_VS(naa_pass.vs);
			RCache.set_PS((ID3DPixelShader*)naa_pass.ps, "r5_combine_final");
			RCache.set_Constants(&naa_pass.table);
			RCache.set_Textures(m_bloomchain_ready ? naa_pass.tex[m_pp_chain][aa]
			                                       : naa_pass.tex_nb[m_pp_chain][aa]);
		}
		RCache.set_Geometry(g_final_geom);
		//	EVERY constant the mounted closure reads, by its corpus name. None
		//	of these arrive on their own: R_constant::handler is written only
		//	by CBlender_Compile::r_Constant, so a table built by
		//	r5_comp_compile/r5_pp_corpus_compile has no auto-binders at all and
		//	every value has to be pushed here. screen_res feeds BOTH mounted
		//	stages off one name: the .vs reads it out of common.h's
		//	static_globals for its own `I.P.xy * screen_res.zw` NDC map, and
		//	the .ps reads the same name. parse_vk merges them into one
		//	R_constant carrying a per-stage offset each, so a single set_c
		//	feeds both stages - this file's established cross-stage idiom.
		//	Pixel-side consumers: s_image's Load(int3(center * screen_res.xy,
		//	0)), apply_smart_clarity's pixel step, screenspace_common.h's
		//	ssfx_pixel_size and night_vision.h's aspect_ratio_correction().
		const float w = float(Device.dwWidth), h = float(Device.dwHeight);
		RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
		//	Gbuffer_stage.h's gbuffer_load_data view-space reconstruction. R4's
		//	binder_pos_decompress_params verbatim (r5.cpp carries the same
		//	class, registered on the blender path this table is not on).
		const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
		const float horz_tan = -vert_tan / Device.fASPECT;
		RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
		             (2.f * horz_tan) / w, (2.f * vert_tan) / h);
		//	"ssfx_jitter" needs no manual upload here, unlike the globals
		//	above: r5_corpus_shader_load's r5_attach_standard_binders wires
		//	this name to the DX/VK standard binder (Blender_Recorder_
		//	StandartBinding.cpp's ssfx_jitter class) on this exact table, and
		//	set_Constants already dispatched it before this call - a manual
		//	set_c here would overwrite that real value with a stale one.
		//	Common_functions.h's noise, reached through
		//	screenspace_debanding.h's own per-pixel direction hash. Same
		//	packing cl_times uses and the same call this file already makes for
		//	gasmask_drops.
		const float t = Device.fTimeGlobal;
		RCache.set_c("timers", t, t * 10.f, t / 10.f, _sin(t));
		//	Img_corrections.h. R4's own auto-binder values, which R5 already
		//	sourced from these same cvars.
		RCache.set_c("pp_img_corrections", ps_r2_img_exposure, ps_r2_img_gamma,
		             ps_r2_img_saturation, 1.f);
		RCache.set_c("pp_img_cg", ps_r2_img_cg.x, ps_r2_img_cg.y, ps_r2_img_cg.z, 1.f);
		//	Screenspace_lut.h's strength/group selector, all-zero by default
		//	which makes ssfx_lut_pp's closing lerp the identity - so a missing
		//	lut_atlas.dds costs nothing.
		RCache.set_c("ssfx_lut", ps_ssfx_lut);
		//	Night_vision.h's MCM-driven packing, read by compute_lens_mask
		//	(tube count, tube radius, flip-down scale) - the ONE thing
		//	combine_2_naa.ps uses that header for: bloom is suppressed inside
		//	the NVG tubes. Both all-zero by default, which resolves to no tube
		//	shape and therefore the plain blend_soft path.
		RCache.set_c("shader_param_7", ps_dev_param_7);
		RCache.set_c("shader_param_8", ps_dev_param_8);

		//	R4's own edge-AA globals, uploaded against the SELECTED element's
		//	table only - the non-AA closure declares none of them.
		if (use_aa)
		{
			RCache.set_c("e_barrier", ps_r2_aa_barier.x, ps_r2_aa_barier.y, ps_r2_aa_barier.z, 0.f);
			RCache.set_c("e_weights", ps_r2_aa_weight.x, ps_r2_aa_weight.y, ps_r2_aa_weight.z, 0.f);
			RCache.set_c("e_kernel", ps_r2_aa_kernel, ps_r2_aa_kernel, ps_r2_aa_kernel, 0.f);
		}
	}
	//	Mblur.h's three globals, shared by the AA and mounted arms (the copy
	//	arm reflects none of them, and set_c by name is a no-op for a name the
	//	bound table does not carry). The COMPILE-time half of the gate is R4's
	//	own: r5_build_shader_defines emits USE_MBLUR from R2_AN_FLAG_MBLUR, so
	//	with the flag off at init mblur.h compiles its `#ifndef USE_MBLUR`
	//	identity stub and these three names do not reflect at all. Toggling the
	//	flag mid-session therefore needs the same restart R4's own compile-time
	//	variant needs. The RUN-time half is m_history_valid, which R4 has no
	//	equivalent of: its static-local Matrix_previous/m_saved_viewproj carry
	//	whatever they default-construct to on the first frame after a level
	//	load. R5 has CaptureFrameHistory's own contract, so this consumer uses
	//	it - and because the mounted body has no runtime branch to skip mblur
	//	with, the OFF state is expressed as m_previous == m_current (an exactly
	//	zero texture-coordinate delta) PLUS a zero m_blur. m_previous is not
	//	left holding an unvalidated m_prev_full with only m_blur zeroed: a NaN
	//	in that matrix would survive the multiply, and NaN * 0 is NaN.
	Fmatrix mblur_prev = Device.mProject;
	if (mblur_on)
	{
		//	R4's Matrix_previous.mul(m_saved_viewproj, Device.mInvView) -
		//	m_saved_viewproj there is a static local holding LAST frame's
		//	Device.mFullTransform, which is exactly what CaptureFrameHistory
		//	latches into m_prev_full (r5.h/this file) one frame lagged.
		//	Device.mInvView is THIS frame's, live, shared xrEngine state - R4
		//	reads it live too.
		mblur_prev.mul(RImplementation.m_prev_full, Device.mInvView);
	}
	RCache.set_c("m_current", Device.mProject);
	RCache.set_c("m_previous", mblur_prev);
	//	R4_rendertarget_phase_combine.cpp verbatim: scale halves ps_r2_mblur to
	//	convert an NDC-space (span 2) delta into a UV-space (span 1) one, then
	//	divides by MBLUR_SAMPLES so the shader's per-step loop walks evenly
	//	spaced UV offsets from 0 to the full velocity. Y is negated for the
	//	NDC-up/UV-down flip.
	const float mblur_scale = mblur_on ? ps_r2_mblur / 2.f : 0.f;
	RCache.set_c("m_blur", mblur_scale / 12.f, -mblur_scale / 12.f, 0.f, 0.f);

	//	R4's "lvutner" upload, straight after m_blur in the same block: the
	//	combine_2 closures read mask_control (mask-displacement/glass-reflection
	//	arms), and with no upload here the name keeps whatever an earlier pass
	//	left in the constant ring. set_c by name is a no-op for a closure that
	//	does not declare it.
	RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y, ps_r2_mask_control.z,
	             ps_r2_mask_control.w);

	//	Tonemap (tnmp_*) globals, R4_rendertarget_phase_combine.cpp verbatim.
	//	ps_r2_tnmp_onoff defaults to 0, and set_c by name is a no-op for a name
	//	the bound table does not carry, so default visuals are unchanged.
	RCache.set_c("tnmp_a", ps_r2_tnmp_a);
	RCache.set_c("tnmp_b", ps_r2_tnmp_b);
	RCache.set_c("tnmp_c", ps_r2_tnmp_c);
	RCache.set_c("tnmp_d", ps_r2_tnmp_d);
	RCache.set_c("tnmp_e", ps_r2_tnmp_e);
	RCache.set_c("tnmp_f", ps_r2_tnmp_f);
	RCache.set_c("tnmp_w", ps_r2_tnmp_w);
	RCache.set_c("tnmp_exposure", ps_r2_tnmp_exposure);
	RCache.set_c("tnmp_gamma", ps_r2_tnmp_gamma);
	RCache.set_c("tnmp_onoff", ps_r2_tnmp_onoff);

	//	The bloom-source capture gate. Emitted HERE, at the frame's own source
	//	pick, because every earlier site can only prove the SSFX shader file
	//	exists (r5_stubs.cpp's FS.exist probe) or that its targets allocated
	//	(ssfxbloom_init) - neither says which pyramid the composite actually
	//	samples.
	//	owner is what THIS draw reads. The mounted body's source pick is
	//	COMPILE-time, so ssfx_selected reads the reflection rather than the
	//	producer's readiness latch. The edge-AA bodies carry no such pick and
	//	always read core bloom. produced is the pyramid's own write stamp, not
	//	the session latch.
	//	Field names/order paired with R4's "R4 bloom source:" record
	//	(r4_rendertarget_phase_combine.cpp). Named "bloom source", NOT "bloom":
	//	"VK bloom:" already belongs to the legacy core chain's own setup lines
	//	in this file (bloom_init's reflection failures and "chain ready",
	//	phase_bloom's "setup failed") - a different record family answering a
	//	different question, and one grep must not return both shapes.
	//	On-change only, rate-limited to 1 Hz: a steady frame says nothing, a
	//	flapping one cannot outrun the throttle, and no change is ever lost -
	//	the cached word advances only on an emit.
	if (RenderDebug::Enabled())
	{
		//	Reason codes rather than string compares: the change detector below
		//	needs an exact identity for the decision, and a code is that
		//	identity. The table is the operator-facing wording, nothing else
		//	reads it.
		enum
		{
			reason_clean = 0,
			reason_visualiser,
			reason_svp_cleared,
			reason_producer_idle,
			reason_shader_absent,
			reason_aa_arm,
			reason_setup_failed,
			reason_pre_first_run,
			reason_chain_unavailable,
			reason_define_off,
		};
		static LPCSTR const reason_text[] = {
			"",
			"gbuffer visualiser - bloom bypassed",
			"svp frame cleared the pyramid",
			"producer idle this frame",
			"SSFX bloom option off - core producer owns bloom",
			"edge-AA reads core bloom",
			"ssfx producer setup failed",
			"ssfx producer pre-first-run",
			"bloom chain unavailable - composite blends nothing",
			"mounted shader does not reflect SSFX bloom - core producer owns bloom",
		};

		//	Two independent facts, deliberately not conflated. REFLECTION
		//	decides whether the SSFX pyramid is this draw's source at all: a
		//	ready pyramid the compiled body cannot see is not the source. The
		//	LIST PREDICATE decides whether core bloom rides the bound list,
		//	because s_bloom is carried only by the with-bloom variant.
		const bool core_bound = m_bloomchain_ready;
		const bool ssfx_bound = rt_ssfx_bloom1 &&
			((use_aa ? g_final_aa : g_final_naa)[RImplementation.m_distort_active ? FinalDistort : FinalPlain]
			     .table.get("s_ssfx_bloom") != nullptr);
		//	Reflection, NOT m_ssfxbloom_ready - see this block's own header.
		const bool ssfx_selected = !dbg && !use_aa && ssfx_bound;
		const bool produced = m_ssfxbloom_frame == Device.dwFrame;

		LPCSTR owner = "none";
		u32 reason = reason_clean;
		if (dbg)
			reason = reason_visualiser;
		else if (ssfx_selected)
		{
			owner = "ssfx";
			if (!produced)
				reason = RImplementation.m_svp_frame ? reason_svp_cleared : reason_producer_idle;
		}
		else if (!core_bound)
			reason = reason_chain_unavailable;
		else
		{
			owner = "core";
			reason = !RImplementation.o.ssfx_bloom ? reason_shader_absent
			       : use_aa                        ? reason_aa_arm
			       : !ssfx_bound                   ? reason_define_off
			       : m_ssfxbloom_failed            ? reason_setup_failed
			                                       : reason_pre_first_run;
		}

		const u32 state = (reason << 5) | (use_aa ? 1u : 0u) | (m_ssfxbloom_ready ? 2u : 0u) |
			(ssfx_bound ? 4u : 0u) | (produced ? 8u : 0u) | (core_bound ? 16u : 0u);
		static u32 s_bloom_state = 0xFFFFFFFFu;
		static u32 s_bloom_next = 0;
		if (state != s_bloom_state && r5_throttled(s_bloom_next, 1000))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK bloom source: owner=%s%s%s", owner,
			    reason_text[reason][0] ? " - " : "", reason_text[reason]);
			s_bloom_state = state;
		}
	}
	//	Gamma/brightness/contrast grading no longer applies here -
	//	r5_output_grade_apply() grades the swapchain AFTER UI, once per frame.
	//	TWO DRAW CONVENTIONS, one per geometry. Both mounted arms issue R4's
	//	own indexed call: base vertex quad_offset, min-index 0, four vertices,
	//	start-index 0, two triangles out of RCache.QuadIB. The visualiser keeps
	//	the vertex-id fullscreen triangle - no vertex buffer, no index buffer,
	//	one primitive.
	if (dbg)
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	else
		RCache.Render(D3DPT_TRIANGLELIST, quad_offset, 0, 4, 0, 2);
}

//////////////////////////////////////////////////////////////////////////
//	The actor/camera post-process. R4's r4_rendertarget_phase_PP.cpp ported as
//	it stands: the two mounted elements, the mounted
//	r3\stub_notransform_postpr.vs both use, and R4's own TL_2c3uv quad through
//	the shared dynamic vertex stream. Nothing about the geometry or the
//	interpolants is reconstructed engine-side any more.

//	R4's u_need_PP (r4_rendertarget_phase_PP.cpp), verbatim thresholds,
//	INCLUDING u_need_CM (r5.h's R5_PPParams/CRenderTargetR5) - a .ppe that
//	sets only colour maps must still arm the pass. R4's commented-out _menu_pp
//	is left commented-out there too - the menu is handled by CCameraManager::
//	ApplyDevice, which calls ResetPP instead of the setters whenever the main
//	menu is up, so by the time the values reach here the menu case is already
//	the identity.
//	R4's postprocess vertex stream, matching what the mounted postprocess
//	vertex stub declares: a transformed position, two packed colours and three
//	texture coordinate pairs. Declared locally because the shared vertex
//	structures carry no specular-bearing transformed-literal variant. Stride is
//	48 bytes and must stay that way - a mismatch shows up as shifted geometry
//	rather than as an error.
struct R5_TL_2c3uv
{
	Fvector4 p;
	u32 color0;
	u32 color1;
	Fvector2 uv[3];
	IC void set(float x, float y, u32 c0, u32 c1, float u0, float v0, float u1, float v1,
	            float u2, float v2)
	{
		p.set(x, y, EPS_S, 1.f);
		color0 = c0;
		color1 = c1;
		uv[0].set(u0, v0);
		uv[1].set(u1, v1);
		uv[2].set(u2, v2);
	}
};

//	The actor post-process, as two ELEMENTS rather than one shader with a
//	branch: the colour-mapped body is not a superset of the plain one - it maps
//	colour before the grain tail and feeds its gradient lookup from the
//	pre-grain image - so the two cannot share a pipeline.
//
//	Both pair with the mounted post-process vertex stub, one instance each
//	because a vertex reflection must resolve inside its own element's table.
//	That stub declares a real vertex stream, so both elements draw R4's own
//	geometry; one reference suffices since declaration and stride match.
//
//	The colour-mapped element is OPTIONAL: an install without that body keeps
//	the plain arm and simply never colour-maps. A null module IS the "no colour
//	map" state and the draw gates on it. Everything else here fails as a unit.
static VkShaderModule g_pp_ps = VK_NULL_HANDLE;
static vkState* g_pp_state = nullptr;
static R_constant_table g_pp_table;
static SVS* g_pp_vs = nullptr;
static STextureList* g_pp_tex = nullptr;
static ref_geom g_pp_geom;
static VkShaderModule g_ppcm_ps = VK_NULL_HANDLE;
static vkState* g_ppcm_state = nullptr;
static R_constant_table g_ppcm_table;
static SVS* g_ppcm_vs = nullptr;
//	Two ALTERNATING colour-map lists, never one mutated in place: a texture
//	list is rebound only when its POINTER changes, so an effector repointing
//	the gradients while the colour map stays armed would keep the previous
//	frame's gradients if only content changed. The plain list is exempt - its
//	content never changes after init.
static STextureList* g_ppcm_tex[2] = {nullptr, nullptr};
static u32 g_ppcm_cur = 0;
static u32 g_ppcm_grad0_slot = 0, g_ppcm_grad1_slot = 0;
static ref_texture g_pp_noise;
//	Grain frame state: the noise tile re-shifts at its own configured rate, not
//	once per frame.
static float g_pp_noise_time = 0.f;
static u32 g_pp_noise_shift_w = 0;
static u32 g_pp_noise_shift_h = 0;


static bool r5_pp_needed()
{
	if (r5_pp.blur > 0.001f || r5_pp.gray > 0.001f || r5_pp.noise > 0.001f)
		return true;
	if (r5_pp.duality_h > 0.001f || r5_pp.duality_v > 0.001f)
		return true;
	//	Color_base away from neutral grey. R4 compares each channel against
	//	0x7f with a tolerance of 2, which is what keeps pp_identity's 0x80 from
	//	counting as a live effector.
	if (_abs(int(color_get_R(r5_pp.color_base)) - 0x7f) > 2 ||
	    _abs(int(color_get_G(r5_pp.color_base)) - 0x7f) > 2 ||
	    _abs(int(color_get_B(r5_pp.color_base)) - 0x7f) > 2)
		return true;
	//	Color_add, R4's absolute 8-bit test on the float triple.
	if (_abs(int(r5_pp.color_add.x * 255)) > 2 || _abs(int(r5_pp.color_add.y * 255)) > 2 ||
	    _abs(int(r5_pp.color_add.z * 255)) > 2)
		return true;
	//	U_need_CM, verbatim threshold: influence alone arms the pass even when
	//	nothing else moved.
	if (r5_pp.cm_influence > 0.001f)
		return true;
	return false;
}

BOOL CRenderTarget::pp_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Postprocess.ps - R4's E[0], the plain element - paired with the MOUNTED
	//	r3\stub_notransform_postpr.vs, which is the .vs postprocess.s names.
	//	Hard requirement.
	g_pp_vs = r5_corpus_vs("stub_notransform_postpr", "r5_pp_vs", g_pp_table, g_pp_vs);
	if (!g_pp_vs)
		return FALSE;
	g_pp_ps = r5_pp_corpus_compile("postprocess", g_pp_table, "r5_pp");
	if (VK_NULL_HANDLE == g_pp_ps)
		return FALSE;
	//	Smp_rtlinear: clamped bilinear on the LDR image. Bilinear is what makes
	//	set_blur a blur at all - the blur term in R4's r0/r1 pair lands the
	//	read between texels, so the filter averages the 2x2 (postprocess.s asks
	//	for clamp + f_linear on s_base0/s_base1). It also absorbs the render-
	//	scale upscale that combine_2 would otherwise have done into the
	//	swapchain. smp_linear WRAPS and keeps its mips: the noise tc spans
	//	screen_w/tile_w tiles, so clamping it would smear one row of
	//	fx\fx_noise2 across the whole frame, and that texture (unlike this
	//	file's ~30 render-target fetches) really does carry a mip chain - R4's
	//	common_samplers.h declares it MIN/MAG/MIP all LINEAR.
	//	r5_pp_prog_samplers programs exactly those two recipes by name.
	if (!r5_pp_fixed_function_state(g_pp_table, "smp_rtlinear", g_pp_state))
		return FALSE;

	//	Postprocess.s's texture, through the ordinary registry.
	if (!g_pp_noise)
		g_pp_noise.create("fx\\fx_noise2");
	if (!g_pp_noise)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: fx\\fx_noise2 missing");
		return FALSE;
	}

	//	Both elements read the same three inputs, at their OWN reflected slots.
	//	s_base0 and s_base1 both resolve to rt_pp: SSS24's postprocess.s points both
	//	at $user$scene_final (SSS23: $user$albedo) - neither name is looked up here,
	//	this list binds rt_pp explicitly - so the mounted body's two reads are two reads of one
	//	target (the duality offset between them is in the tc, not the source).
	//	s_base1 is bind-if-present for the same reason every other optional
	//	slot in this file is - DXC reflection only keeps names a body actually
	//	samples.
	auto bind_base = [this](R_constant_table& table, STextureList* list) -> BOOL
	{
		R_constant* c_b0 = table.get("s_base0");
		R_constant* c_b1 = table.get("s_base1");
		R_constant* c_nse = table.get("s_noise");
		if (!c_b0 || !c_nse)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: 's_base0'/'s_noise' missing from reflection");
			return FALSE;
		}
		list->push_back(std::make_pair(u32(c_b0->samp.index), rt_pp->pTexture));
		if (c_b1)
			list->push_back(std::make_pair(u32(c_b1->samp.index), rt_pp->pTexture));
		list->push_back(std::make_pair(u32(c_nse->samp.index), g_pp_noise));
		return TRUE;
	};

	g_pp_tex = xr_new<STextureList>();
	if (!bind_base(g_pp_table, g_pp_tex))
		return FALSE;

	//	R4's g_postprocess, verbatim: the exact FVF code, the shared dynamic
	//	vertex stream and the shared quad index buffer. D3DFVF_SPECULAR is what
	//	carries v_postpr's second D3DCOLOR (Gray), and r5_decl_from_fvf handles
	//	it - so no hand-written element array. Shared by both elements: same
	//	stub, same declaration, same stride.
	g_pp_geom.create(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | D3DFVF_TEX3,
	                 RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_pp_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: geometry creation failed");
		return FALSE;
	}

	//	Postprocess_cm.ps - R4's E[4]. Its own table/state and its own instance
	//	of the same mounted stub, because a different body reflects different
	//	slots and the vertex stage's reflection has to land in that element's
	//	own table; optional, per the globals' own header.
	g_ppcm_vs = r5_corpus_vs("stub_notransform_postpr", "r5_pp_cm_vs", g_ppcm_table, g_ppcm_vs);
	bool cm_ok = nullptr != g_ppcm_vs;
	if (cm_ok)
	{
		g_ppcm_ps = r5_pp_corpus_compile("postprocess_cm", g_ppcm_table, "r5_pp_cm");
		cm_ok = VK_NULL_HANDLE != g_ppcm_ps;
	}
	cm_ok = cm_ok && !!r5_pp_fixed_function_state(g_ppcm_table, "smp_rtlinear", g_ppcm_state);
	if (cm_ok)
	{
		R_constant* c_g0 = g_ppcm_table.get("s_grad0");
		R_constant* c_g1 = g_ppcm_table.get("s_grad1");
		cm_ok = c_g0 && c_g1;
		if (cm_ok)
		{
			//	Two lists, never one mutated in place - see the globals' own
			//	comment. Seeded from whatever cm_tex0/cm_tex1 currently resolve
			//	to (possibly null, which reads as the 1x1 transparent-black
			//	stand-in); phase_pp refreshes both entries every frame the CM
			//	arm is live.
			g_ppcm_grad0_slot = u32(c_g0->samp.index);
			g_ppcm_grad1_slot = u32(c_g1->samp.index);
			for (STextureList*& list : g_ppcm_tex)
			{
				list = xr_new<STextureList>();
				cm_ok = bind_base(g_ppcm_table, list) && cm_ok;
				list->push_back(std::make_pair(g_ppcm_grad0_slot, r5_pp.get_cm_tex0()));
				list->push_back(std::make_pair(g_ppcm_grad1_slot, r5_pp.get_cm_tex1()));
			}
		}
	}
	if (!cm_ok)
	{
		//	Retired rather than half-live: phase_pp gates the CM arm on
		//	g_ppcm_ps, so a null module IS the "no colour map" state.
		r5_destroy_module(g_ppcm_ps);
		for (STextureList*& list : g_ppcm_tex)
			xr_delete(list);
		g_ppcm_table.clear();
		r5_release_state(g_ppcm_state);
		g_ppcm_vs = nullptr;
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK pp: colour-map element unavailable - postprocess runs without it");
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp: ready");
	return TRUE;
}

BOOL CRenderTarget::pp_begin()
{
	m_pp_active = FALSE;
	//	Suppressed under the visualiser for the reason every other grading pass
	//	is: an instrument frame must reach the screen as buffer values.
	//	A shader bus post pass that reads s_image or writes "scene" needs the final combine's
	//	image in a readable target, so it also claims the frame. R4 does the same for a screenshot
	//	(PP_Complex |= m_bMakeAsyncSS), running phase_pp with whatever identity values are set.
	//	HDR10: combine_2 leaves extended-gamma HDR and does NOT encode PQ - HDR10_ToDisplay_World()
	//	runs only in postprocess.ps / postprocess_cm.ps (R4 reaches them through PP_Complex |=
	//	o.dx11_hdr10). So with o.dx11_hdr10 phase_pp must run on EVERY frame, and the hdr10 bloom /
	//	lens flare need the image in rt_pp as well.
	if (!rt_pp || r__vkdebug_gbuffer ||
	    !(r5_pp_needed() || r5_bus_post_needs_image() || RImplementation.o.dx11_hdr10))
		return FALSE;
	if (!m_pp_ready)
	{
		if (m_pp_failed)
			return FALSE;
		m_pp_ready = pp_init();
		if (!m_pp_ready)
		{
			m_pp_failed = TRUE;
			if (RImplementation.o.dx11_hdr10)
			{
				//	postprocess.ps is the only place HDR10 is PQ-encoded, so without
				//	it the PQ swapchain would receive unencoded scene values. HDR10 is
				//	decided at swapchain creation and by every target format, so the
				//	only clean exit is a full rebuild with the request off: a full
				//	rebuild re-reads the request, and reset_end re-derives
				//	o.dx11_hdr10 from the swapchain that comes back. The rebuild runs
				//	at the next frame's BeginFrame; this frame is the last unencoded one.
				//	The saved r4_hdr10_on setting is left alone (a transient failure
				//	must not rewrite user.ltx); the suppression lasts until the device
				//	is recreated.
				HWVK.hdr10_suppressed = TRUE;
				FrameLoopVK.ArmRecreate(FALSE);
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK pp: setup failed under HDR10 - HDR10 is suppressed for this session and the swapchain is rebuilt as SDR");
			}
			else
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: setup failed, actor post-process disabled");
			return FALSE;
		}
	}
	m_pp_active = TRUE;
	return TRUE;
}

void CRenderTarget::phase_pp()
{
	if (!m_pp_active)
		return;
	m_pp_active = FALSE;

	//	R4's u_calc_tc_duality_ss, verbatim, down to the r0/r1 and l0/l1
	//	endpoint pairs the vertex fill below writes to the quad's four corners
	//	exactly as R4 does.
	//	R4's `if (dwHeight != Device.dwHeight) param_blur = 1.f` is here too:
	//	off-native render scale forces the full one-texel blur, which is what
	//	turns this pass into the upscale filter at the same time. The test
	//	compares the source image (rt_pp, output sized) with the size this
	//	pass draws at (Device.dwWidth, the output size from the resolve on), so
	//	an upscaler's render size never trips it.
	const float rt_w = float(m_out_width);
	const float rt_h = float(m_out_height);
	const float blur = (m_out_height != Device.dwHeight) ? 1.f : r5_pp.blur;
	const float dual_u = r5_pp.duality_h * 0.5f;
	const float dual_v = r5_pp.duality_v * 0.5f;
	const Fvector2 shift = {0.5f / rt_w * blur, 0.5f / rt_h * blur};
	const Fvector2 p0 = {0.5f / rt_w + shift.x, 0.5f / rt_h + shift.y};
	const Fvector2 p1 = {(rt_w + 0.5f) / rt_w + shift.x, (rt_h + 0.5f) / rt_h + shift.y};
	const Fvector2 r0 = p0;
	const Fvector2 r1 = {p1.x - dual_u, p1.y - dual_v};
	const Fvector2 l0 = {p0.x + dual_u, p0.y + dual_v};
	const Fvector2 l1 = p1;

	//	R4's u_calc_tc_noise, state and all. The tile is re-shifted at
	//	param_noise_fps rather than per frame, which is what gives the grain its
	//	characteristic low frame rate instead of a shimmer.
	u32 tw = 1, th = 1;
	if (g_pp_noise)
	{
		const u32 nw = g_pp_noise->get_Width();
		const u32 nh = g_pp_noise->get_Height();
		if (nw && nh)
		{
			tw = u32(iCeil(float(nw) * r5_pp.noise_scale + EPS_S));
			th = u32(iCeil(float(nh) * r5_pp.noise_scale + EPS_S));
		}
	}
	if (!tw) tw = 1;
	if (!th) th = 1;
	g_pp_noise_time -= Device.fTimeDelta;
	if (g_pp_noise_time < 0.f)
	{
		g_pp_noise_shift_w = u32(::Random.randI(s32(tw)));
		g_pp_noise_shift_h = u32(::Random.randI(s32(th)));
		const float fps_time = 1.f / r5_pp.noise_fps;
		while (g_pp_noise_time < 0.f)
			g_pp_noise_time += fps_time;
	}
	const float n_u = (float(g_pp_noise_shift_w) + 0.5f) / float(tw);
	const float n_v = (float(g_pp_noise_shift_h) + 0.5f) / float(th);
	//	Integer division, R4's: cnt is whole tiles across the screen.
	const float n_span_u = float(Device.dwWidth / tw) + 1.f;
	const float n_span_v = float(Device.dwHeight / th) + 1.f;

	//	R4's own draw order: the presented target and the fixed-function state
	//	first, then the vertex stream, then the declaration-bearing binds.

	//	Pick R4's E[4] element only when armed (its u_need_CM threshold,
	//	matching r5_pp_needed's own gate) and refresh its two grad entries from
	//	whatever cm_tex0/cm_tex1 currently resolve to - ping-ponging the
	//	pointer is what forces CBackend::set_Textures to see a real change; see
	//	g_ppcm_tex's own comment for why content alone is not enough. A null
	//	g_ppcm_ps means the element never compiled, so the plain arm runs and
	//	the colour map is simply absent.
	const bool cm_armed = r5_pp.cm_influence > 0.001f && VK_NULL_HANDLE != g_ppcm_ps;
	STextureList* pp_tex = g_pp_tex;
	if (cm_armed)
	{
		STextureList* list = g_ppcm_tex[g_ppcm_cur];
		g_ppcm_cur ^= 1;
		for (auto& kv : *list)
		{
			if (kv.first == g_ppcm_grad0_slot)
				kv.second = r5_pp.get_cm_tex0();
			else if (kv.first == g_ppcm_grad1_slot)
				kv.second = r5_pp.get_cm_tex1();
		}
		pp_tex = list;
	}
	RCache.set_RT_present();
	RCache.set_States(cm_armed ? g_ppcm_state : g_pp_state);
	//	R4's TL_2c3uv fill, verbatim. The quad is in PIXEL space of the
	//	PRESENTED target and the mounted stub maps it through screen_res - the
	//	+0.5 bias and the y flip are the stub's own, not reproduced here.
	//	gblend/nblend are R4's 8-bit alpha packing, and subst_alpha puts them
	//	in the two D3DCOLORs the stub swizzles.bgra on the way in.
	const int gblend = clampr(iFloor((1.f - r5_pp.gray) * 255.f), 0, 255);
	const int nblend = clampr(iFloor((1.f - r5_pp.noise) * 255.f), 0, 255);
	const u32 p_color = subst_alpha(r5_pp.color_base, u32(nblend));
	const u32 p_gray = subst_alpha(r5_pp.color_gray, u32(gblend));
	const float _w = float(Device.dwWidth);
	const float _h = float(Device.dwHeight);
	const float du = ps_r1_pps_u, dv = ps_r1_pps_v;
	//	R4's n0/n1 (u_calc_tc_noise): n1 = n0 + (whole tiles across + 1).
	const float n1_u = n_u + n_span_u;
	const float n1_v = n_v + n_span_v;

	u32 Offset = 0;
	R5_TL_2c3uv* pv = (R5_TL_2c3uv*)RCache.Vertex.Lock(4, g_pp_geom.stride(), Offset);
	pv->set(du + 0.f, dv + _h, p_color, p_gray, r0.x, r1.y, l0.x, l1.y, n_u, n1_v);
	pv++;
	pv->set(du + 0.f, dv + 0.f, p_color, p_gray, r0.x, r0.y, l0.x, l0.y, n_u, n_v);
	pv++;
	pv->set(du + _w, dv + _h, p_color, p_gray, r1.x, r1.y, l1.x, l1.y, n1_u, n1_v);
	pv++;
	pv->set(du + _w, dv + 0.f, p_color, p_gray, r1.x, r0.y, l1.x, l0.y, n1_u, n_v);
	pv++;
	RCache.Vertex.Unlock(4, g_pp_geom.stride());

	//	Set_Geometry BEFORE set_VS, for the reason r5_corpus_vs's header gives:
	//	a mounted VS has a NON-empty input signature and the pipeline pairs it
	//	against the bound declaration.
	RCache.set_Geometry(g_pp_geom);
	RCache.set_VS(cm_armed ? g_ppcm_vs : g_pp_vs);
	RCache.set_PS((ID3DPixelShader*)(cm_armed ? g_ppcm_ps : g_pp_ps), cm_armed ? "r5_pp_cm" : "r5_pp");
	RCache.set_Constants(cm_armed ? &g_ppcm_table : &g_pp_table);
	RCache.set_Textures(pp_tex);
	//	The mounted stub reads screen_res.zw to reach clip space. R4 feeds it
	//	from Device.dwWidth/dwHeight (cl_screen_res,
	//	Blender_Recorder_StandartBinding.cpp), which is also the extent this
	//	pass's target has - phase_pp draws into the presented RT.
	RCache.set_c("screen_res", _w, _h, 1.f / _w, 1.f / _h);
	//	R4 uploads both unconditionally; c_colormap simply does not exist in
	//	the plain element's table, where set_c is a no-op.
	RCache.set_c("c_brightness", r5_pp.color_add.x, r5_pp.color_add.y, r5_pp.color_add.z, 0.f);
	RCache.set_c("c_colormap", r5_pp.cm_influence, r5_pp.cm_interpolate, 0.f, 0.f);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

//	Chunk of r5_composite_shutdown, called from it at the same point in the order.
void r5_pp_release_final()
{
	r5_destroy_module(g_final_copy_ps);
	g_final_copy_table.clear();
	for (STextureList*(&row)[2] : g_final_copy_tex)
		for (STextureList*& list : row)
			xr_delete(list);
	//	Both elements of each mounted final combine (edge-AA and non-AA). The
	//	vertex handles are borrowed from the pool its own shutdown drains
	//	first, so only the dangling pointers are left to clear here.
	R5FinalPass* const final_families[2] = {g_final_aa, g_final_naa};
	for (R5FinalPass* passes : final_families)
		for (u32 element = FinalPlain; element < FinalElementCount; ++element)
		{
			R5FinalPass& pass = passes[element];
			r5_destroy_module(pass.ps);
			pass.table.clear();
			for (STextureList*(&row)[2] : pass.tex)
				for (STextureList*& list : row)
					xr_delete(list);
			for (STextureList*(&row)[2] : pass.tex_nb)
				for (STextureList*& list : row)
					xr_delete(list);
			r5_release_state(pass.state);
			pass.vs = nullptr;
		}
	r5_release_state(g_final_copy_state);
	g_final_geom = 0;
	g_final_lut_atlas = 0;
	g_final_lens_dirt = 0;
	g_final_noise_1 = 0;

	//	The edge-antialias set retires with the rest of the post chain. Its own
	//	shutdown deliberately leaves the vertex handles and the quad alone, so
	//	they are cleared here: the pool drain above already reclaimed the slots
	//	and they must not be handed back as reusable.
	r5_smaa_shutdown();
	g_smaa_area = 0;
	g_smaa_search = 0;
	g_smaa_ed_vs = nullptr;
	g_smaa_bc_vs = nullptr;
	g_smaa_nb_vs = nullptr;

	r5_destroy_module(g_pp_ps);
	r5_destroy_module(g_ppcm_ps);
	g_pp_table.clear();
	g_ppcm_table.clear();
	xr_delete(g_pp_tex);
	for (STextureList*& list : g_ppcm_tex)
		xr_delete(list);
	r5_release_state(g_pp_state);
	r5_release_state(g_ppcm_state);
	g_pp_vs = nullptr;
	g_ppcm_vs = nullptr;
	g_pp_geom.destroy();
	g_pp_noise = 0;
}
