//	r5_rendertarget_accum.cpp - CRenderTarget's light accumulation and shadow
//	passes: accumulation elements, light volumes, spot/point/sun accumulation,
//	shadow-map sizing, min/max shadow reduction, SSAO/half-depth, volumetric
//	sun/spot, sunshafts, occlusion queries and rain. Split out of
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

//	Defined in xrRender_console.cpp; the console header does not declare it.
extern Fvector4 ps_ssfx_fog;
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
extern u32 g_sector_admission_trivial;
extern u32 g_sector_admission_seed_unresolved;
extern u32 g_sector_admission_walk_empty;
extern u32 g_sector_admission_visible;
extern u32 g_sector_admission_not_visible;
//	The moving cloud/dust mask: a plain registry asset, so one create() and no
//	per-frame repoint, unlike the cubes above.
static ref_texture g_sunmask;
//	The cookie every spot light without its own texture projects. File scope so
//	r5_accum_release_textures can drop it: a function-local static would keep
//	the registry texture alive past device teardown and never re-create it
//	after a device rebuild.
static ref_texture g_default_spot_cookie;
static bool g_default_spot_cookie_dirty = true;


//	One pass per R4 shader ELEMENT, never one per light type. R4's unshadowed
//	and normal/fullsize elements are separate mounted files, so each carries
//	its own reflection and MUST own its own constant table; a shared table
//	would resolve one element's names against another's layout.
//	Field contracts: vs - this pass's own compile of the mounted light-volume
//	vertex shader, never a module shared with a sibling pass. The vertex
//	reflection has to resolve inside THIS table, because a constant upload is
//	dispatched by its destination stage, and the volume transform block is read
//	by both stages of the pair. Identical SPIR-V across the elements, so only
//	the first compile is paid. tex[2] - alternated once per draw. Binding a
//	texture list is skipped when the list POINTER is unchanged, so one list
//	mutated in place between consecutive draws would silently keep the first
//	draw's binding. Two consecutive lights, or two faces of one point light,
//	must therefore never present the same pointer. slot_* - the reflected
//	sampler slots a draw rewrites per light or per face: the projected cookie
//	and that draw's own shadow depth. R5_ACCUM_NO_SLOT means the compiled body
//	samples that name on no reachable path and there is nothing to rebind,
//	which is the expected state for shadow depth in an unshadowed element.
enum { R5_ACCUM_NO_SLOT = 0xffffffffu };
struct R5AccumPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	//	Shadow-sampling elements only: one body per s_smap_bucket_sizes rung,
	//	indexed by r5_smap_bucket_index of the map the draw binds. ps stays
	//	VK_NULL_HANDLE on those elements.
	VkShaderModule ps_bucket[4] = {};
	R_constant_table table;
	vkState* state = nullptr;
	STextureList* tex[2] = {nullptr, nullptr};
	u32 cur = 0;
	u32 slot_lmap = R5_ACCUM_NO_SLOT;
	u32 slot_smap = R5_ACCUM_NO_SLOT;
	LPCSTR dbg = nullptr;
};
static R5AccumPass g_accum_pt_unshadowed;
static R5AccumPass g_accum_pt_shadowed;
static R5AccumPass g_accum_sp_unshadowed;
static R5AccumPass g_accum_sp_shadowed;
//	R4's SE_L_NORMAL for spot - a sub-max shadow-map bucket - a genuinely
//	different mounted PS from g_accum_sp_shadowed's SE_L_FULLSIZE
//	("accum_spot_normal_nomsaa" vs "_fullsize_nomsaa", blender_light_spot.cpp).
//	Point has no equivalent slot: R4's own SE_L_NORMAL and SE_L_FULLSIZE
//	compile the IDENTICAL "accum_omni_normal_nomsaa" pass for point
//	(blender_light_point.cpp), so g_accum_pt_shadowed already serves both.
static R5AccumPass g_accum_sp_normal;
//	R4's SE_L_TRANSLUENT for point - "accum_omni_transluent_nomsaa", a real
//	third PS distinct from point's NORMAL/FULLSIZE (blender_light_point.cpp).
//	Spot has no equivalent slot: R4's own SE_L_TRANSLUENT for spot compiles
//	the SAME "accum_spot_fullsize_nomsaa" pass SE_L_FULLSIZE already uses
//	(blender_light_spot.cpp) - g_accum_sp_shadowed already serves both.
static R5AccumPass g_accum_pt_transluent;
//	The reflected/indirect element. Same paired-list shape, so reflection can
//	bind every alias an arbitrary override resolves.
static R5AccumPass g_accum_reflected;
//	R4's stencil volume mask (blender_light_mask.cpp, SE_MASK_POINT and
//	SE_MASK_SPOT): the colour-less, depth-tested pass that marks the receivers
//	a local light actually contains, so the accumulate draw can be gated on
//	that marker instead of on hull coverage alone. Both R4 slots compile the
//	same accum_mask/dumb pass, so one object serves point, spot and every face
//	of a decomposed point light - see r5_accum_mask_init.
static R5AccumPass g_accum_mask;
//	R4's out-of-markers reset (blender_light_occq.cpp element 2, drawn by
//	reset_light_marker): the full-screen quad that zeroes every stencil bit but
//	bit 0 so one frame's marker sequence can restart.
static R5AccumPass g_accum_marker_clear;

//	R4's three light-volume hulls, and the shape each light class must draw:
//	point and reflected a sphere, spot a cone, a shadowed point FACE a sphere
//	part. POSITION-only declaration is what the mounted light-volume vertex
//	shader's single float4 input requires; the missing w arrives as 1.0 from
//	Vulkan's attribute component defaults, matching D3D's behaviour for a
//	FLOAT3 element feeding a float4 input.
enum { R5_LV_SPHERE = 0, R5_LV_CONE = 1, R5_LV_SPHERE_PART = 2, R5_LV_COUNT = 3 };
static ID3DVertexBuffer* g_lv_vb[R5_LV_COUNT] = {nullptr, nullptr, nullptr};
static ID3DIndexBuffer* g_lv_ib[R5_LV_COUNT] = {nullptr, nullptr, nullptr};
static ref_geom g_lv_geom[R5_LV_COUNT];
static BOOL g_lv_ready = FALSE, g_lv_tried = FALSE;
//	Indexed the same way, so a draw site names one constant instead of a pair
//	per shape.
static const u32 g_lv_vcount[R5_LV_COUNT] = {DU_SPHERE_NUMVERTEX, DU_CONE_NUMVERTEX,
                                             DU_SPHERE_PART_NUMVERTEX};
static const u32 g_lv_fcount[R5_LV_COUNT] = {DU_SPHERE_NUMFACES, DU_CONE_NUMFACES,
                                             DU_SPHERE_PART_NUMFACES};

//	Built on the first frame that accumulates and torn down with the
//	accumulation shaders. Initialisation must stay lazy: target creation runs
//	before the shader compiler is guaranteed up, and a failure here has to
//	degrade the pass rather than the device.
static BOOL r5_light_volume_geom_ensure()
{
	if (g_lv_tried)
		return g_lv_ready;
	g_lv_tried = TRUE;

	//	POSITION-only, FLOAT3 - the hull vertices are plain Fvector tables.
	static D3DVERTEXELEMENT9 layout[] = {
		{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
		D3DDECL_END(),
	};
	struct Src { const Fvector* v; u32 vcount; const u16* i; u32 icount; LPCSTR name; };
	const Src src[R5_LV_COUNT] = {
		{du_sphere_vertices, DU_SPHERE_NUMVERTEX, du_sphere_faces, DU_SPHERE_NUMFACES * 3, "sphere"},
		{du_cone_vertices, DU_CONE_NUMVERTEX, du_cone_faces, DU_CONE_NUMFACES * 3, "cone"},
		{du_sphere_part_vertices, DU_SPHERE_PART_NUMVERTEX, du_sphere_part_faces,
		 DU_SPHERE_PART_NUMFACES * 3, "sphere_part"},
	};
	for (u32 k = 0; k < R5_LV_COUNT; ++k)
	{
		if (FAILED(dx10BufferUtils::CreateVertexBuffer(&g_lv_vb[k], src[k].v,
		                                               src[k].vcount * u32(sizeof(Fvector)))) ||
		    FAILED(dx10BufferUtils::CreateIndexBuffer(&g_lv_ib[k], src[k].i,
		                                              src[k].icount * u32(sizeof(u16)))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: light-volume '%s' buffer creation failed", src[k].name);
			return FALSE;
		}
		g_lv_geom[k].create(layout, g_lv_vb[k], g_lv_ib[k]);
		if (!g_lv_geom[k])
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: light-volume '%s' geometry creation failed", src[k].name);
			return FALSE;
		}
	}
	g_lv_ready = TRUE;
	return TRUE;
}

static void r5_light_volume_geom_destroy()
{
	for (u32 k = 0; k < R5_LV_COUNT; ++k)
	{
		g_lv_geom[k].destroy();
		_RELEASE(g_lv_vb[k]);
		_RELEASE(g_lv_ib[k]);
	}
	g_lv_ready = FALSE;
	g_lv_tried = FALSE;
}

//	The six point-light face axes, in the +X,-X,+Y,-Y,+Z,-Z order every
//	per-face structure in this renderer is indexed by: the per-face shadow
//	targets, their capture transforms and the per-face hulls must all agree on
//	it, because a draw that disagrees lights the wrong wedge. The capture side
//	(r5.cpp) owns its own copy and cannot export it across that boundary; six
//	unit axes in a fixed order are a contract, not a formula, so the
//	accumulation side states its own.
static const Fvector r5_lv_face_axis[6] = {
	{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f},
	{0.f, 1.f, 0.f}, {0.f, -1.f, 0.f},
	{0.f, 0.f, 1.f}, {0.f, 0.f, -1.f},
};

//	The two texgen matrices a mounted accumulation body projects its own clip
//	position with. The screen form maps the light volume's clip position into
//	the [0,1] space the body divides by w; the jitter twin additionally tiles
//	by screen extent over jitter extent and is read only when the jittered
//	variant is compiled. `wvp` must be world*view*projection for THIS light's
//	volume - any other product mislocates every lit pixel.
static void r5_accum_texgen(const Fmatrix& wvp, Fmatrix& out_screen, Fmatrix& out_jitter)
{
	const Fmatrix adjust = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.5f, 0.5f, 0.0f, 1.0f
	};
	out_screen.mul(adjust, wvp);
	out_jitter.mul(adjust, wvp);
	//	Scale OVERWRITES into a pure scale matrix, which is why the tile term
	//	is built in its own local rather than accumulated in place.
	Fmatrix tile;
	tile.scale(float(Device.dwWidth) / float(TEX_jitter),
	           float(Device.dwHeight) / float(TEX_jitter), 1.f);
	out_jitter.mulA_44(tile);
}

//	World, view and projection for a light-volume draw, set on RCache's xform
//	state. The deployed accum_mask.vs / accum_volume.vs (Atmospherics) transform
//	the hull through atmos_light_volume(), which reads m_WV and m_P - NOT only
//	m_WVP - and both are fed by the standard binders out of RCache.xforms. R4
//	sets all three before every volume draw; uploading m_WVP alone leaves m_WV at
//	whatever the last scene or shadow draw left (a smap pass leaves world =
//	identity), and the shader's near-uniform-scale branch then draws every hull
//	as a unit sphere at the world origin, so no local light lights a pixel. Call
//	AFTER the pass bind that makes this pass's table current.
static void r5_accum_volume_xforms(const Fmatrix& volume)
{
	RCache.set_xform_world(volume);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
}

//	Leaves RCache's world transform at identity when a phase that draws light
//	volumes ends, on every exit path, so nothing after it inherits a hull's matrix.
struct R5VolumeXformScope
{
	~R5VolumeXformScope() { RCache.set_xform_world(Fidentity); }
};

//	The volume-transform half of a light's per-draw constants: the volume
//	world*view*projection the mounted vertex shader consumes, plus the texgens
//	derived from that same product. A table built by reflection carries no
//	automatic binder, so every one of these MUST be uploaded here by reflected
//	name; call this AFTER the pass bind that makes this pass's table current,
//	or the upload lands in a foreign table.
//
//	`xform` is the volume's WORLD matrix. The full transform is
//	view*projection in X-Ray's apply-B-then-A convention, so multiplying it by
//	`xform` applies the light transform first.
static void r5_accum_set_volume_xform(const Fmatrix& xform)
{
	r5_accum_volume_xforms(xform);
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	Fmatrix wvp;
	wvp.mul(Device.mFullTransform, xform);
	RCache.set_c(N.m_WVP, wvp);
	Fmatrix texgen, texgen_j;
	r5_accum_texgen(wvp, texgen, texgen_j);
	RCache.set_c(N.m_texgen, texgen);
	//	Present only in the jittered variant; an upload by name is a no-op
	//	against a table that does not carry it.
	RCache.set_c(N.m_texgen_J, texgen_j);
}

//	The mounted closure's remaining globals, which for the same missing-binder
//	reason must be uploaded by reflected name:
//	  screen_res / pos_decompression_params - required to rebuild a
//	  VIEW-space position from the G-buffer; a body reading these unset
//	  shades against a collapsed depth reconstruction.
//	  ssfx_shadow_bias - the normal-offset term the shadow tap applies,
//	  packed x, y, 0, 0.
//	"ssfx_jitter" is NOT in that list: r5_corpus_shader_load's
//	r5_attach_standard_binders wires it to the DX/VK standard binder
//	(Blender_Recorder_StandartBinding.cpp's ssfx_jitter class) on this
//	table too, and set_Constants already dispatches it before this call -
//	a manual set_c here would overwrite that real value with a stale one.
static void r5_accum_set_corpus_constants()
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	const float w = float(Device.dwWidth), h = float(Device.dwHeight);
	RCache.set_c(N.screen_res, w, h, 1.f / w, 1.f / h);
	//	R4's binder_pos_decompress_params formula (r4.cpp/r5.cpp
	//	cl_pos_decompress_params) verbatim - NOT 1.f/Device.mProject._22.
	//	build_projection_HAT (_matrix.h) sets _22 = +cot(fovY/2), the exact
	//	negation of R4's VertTan = -tan(fovY/2); reciprocating it instead of
	//	copying R4's formula flips BOTH pos_decompression_params.xy and .zw,
	//	which cancel to leave gbuffer_stage.h's gbd.P.xy exactly negated
	//	(mirrored) for every accumulation draw this feeds - sun mask, and
	//	every point/spot/omni light (call sites throughout this file). A
	//	mirrored P corrupts light-to-surface direction and cone/cookie tests
	//	for every LOCAL light (the sun, direction-only, is unaffected) -
	//	the player's own headlamp among them.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c(N.pos_decompression_params, horz_tan, vert_tan,
	             (2.f * horz_tan) / w, (2.f * vert_tan) / h);
	//	-dxdebug, 1 Hz: the sign is the whole bug, so the sign is what a
	//	paired run needs back. Read the two lines above for the invariant:
	//	vert_tan is ALWAYS negative, and horz_tan = -vert_tan/aspect is
	//	therefore ALWAYS positive for any positive aspect. The regression
	//	this guards is both components flipping TOGETHER (reciprocating
	//	mProject._22 instead of copying R4's formula, as above), so the
	//	tripwire is vert_tan >= 0, or horz_tan <= 0 - NOT "horz_tan is
	//	positive", which is the correct and expected reading.
	static u32 pdp_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(pdp_logged, 1000))
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK accum recon: pos_decompression_params horz %.4f vert %.4f (expect horz > 0, vert < 0) | fov %.2f aspect %.3f | screen %.0fx%.0f",
		    horz_tan, vert_tan, Device.fFOV, Device.fASPECT, w, h);
	extern Fvector3 ps_ssfx_shadow_bias;
	RCache.set_c(N.ssfx_shadow_bias, ps_ssfx_shadow_bias.x, ps_ssfx_shadow_bias.y, 0.f, 0.f);
}

//	The whole of the geometry decision for one accumulation draw: an indexed
//	triangle list over the named hull's full vertex and face count, through
//	this pass's own volume vertex shader. Must be called LAST, after the
//	caller's per-light constants - it is what consumes them.
//
//	`stencil_ref` is the marker r5_accum_mask_volume left on the receivers this
//	hull actually contains: the draw is admitted only where the stencil still
//	holds it, which is R4's gate for a local light (accum_point's own
//	D3DCMP_EQUAL against dwLightMarkerID). Zero means this helper programs no
//	gate at all: the caller either wants the state block's own stencil program
//	(the test is off there) or has already issued its own set_Stencil, which is
//	what the reflected/GI draw does - R4 gates that one LESSEQUAL against 0x01
//	to admit any surface and reject sky, so it must not be routed through the
//	marker parameter here. R4's spot arm writes the same
//	gate as LESSEQUAL; the two agree because the marker sequence only increases
//	between wraps, and r5_accum_mask_volume's wrap retires every marker in the
//	buffer (r5_accum_marker_clear, bits 1-7) before restarting the sequence, so
//	no stencil value above the one being drawn exists - LESSEQUAL and EQUAL
//	admit the same pixels.
static void r5_accum_draw_volume(const R5AccumPass& pass, u32 shape, u32 stencil_ref = 0)
{
	if (stencil_ref)
		RCache.set_Stencil(TRUE, D3DCMP_EQUAL, stencil_ref, 0xff, 0x00);
	RCache.set_VS(pass.vs);
	RCache.set_Geometry(g_lv_geom[shape]);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, g_lv_vcount[shape], 0, g_lv_fcount[shape]);
}

//	The light volume's world transform: an orthonormal basis built from the
//	volume's axis, then the per-shape scale. `dir` is that axis - a spot's own
//	direction, or the FACE axis for one wedge of a point light - and `cone` is
//	read only by the cone shape. A sphere is invariant under the rotation, so
//	its axis argument only has to be non-degenerate.
//
//	`right` is the light's own roll reference, so a cone hull is oriented the
//	same way its shadow projection is. Callers whose hull is roll-invariant - a
//	full sphere, one wedge of a point light's decomposition - pass a zero vector
//	to select the world-up fallback deliberately.
static void r5_light_volume_xform(const Fvector& pos, const Fvector& dir, const Fvector& right,
                                  float range, float cone, u32 shape, Fmatrix& out)
{
	Fvector L_dir = dir;
	if (L_dir.square_magnitude() < EPS_S)
		L_dir.set(0.f, 0.f, 1.f);
	L_dir.normalize();
	const Fvector L_up = r5_light_basis_up(L_dir, right);
	Fvector L_right;
	L_right.crossproduct(L_up, L_dir);
	L_right.normalize();

	Fmatrix mR;
	mR.i = L_right; mR._14 = 0.f;
	mR.j = L_up; mR._24 = 0.f;
	mR.k = L_dir; mR._34 = 0.f;
	mR.c = pos; mR._44 = 1.f;

	Fmatrix mScale;
	switch (shape)
	{
	case R5_LV_CONE:
		//	Radius must span the full cone aperture at `range`.
		mScale.scale(2.f * range * tanf(cone / 2.f), 2.f * range * tanf(cone / 2.f), range);
		break;
	case R5_LV_SPHERE_PART:
		//	The sphere-part hull is authored at half radius, hence 2*range.
		mScale.scale(2.f * range, 2.f * range, 2.f * range);
		break;
	default:
		//	A full sphere spans exactly the light's range.
		mScale.scale(range, range, range);
		break;
	}
	out.mul_43(mR, mScale);
}

//	Shadow-compare texel adjust, applied over a caller-supplied
//	light-clip*inv_view basis. One-texel inset (the size-2 scale, the
//	pos+1 origin) so a PCF tap at the cone edge never samples outside the
//	caster pass's own render; fTexelOffs is the separate half-texel centre.
//	`smapsize` is THIS light's actual shadow target resolution - the
//	texture the compare samples.
static void r5_accum_shadow_xform(const Fmatrix& basis, float smapsize, Fmatrix& out)
{
	const float view_dim = (smapsize - 2.f) / smapsize;
	const float view_s = 1.f / smapsize;
	const float fTexelOffs = 0.5f / smapsize;
	const float view_t = view_dim / 2.f + view_s + fTexelOffs;
	const Fmatrix adjust = {
		view_dim / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -view_dim / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, ps_r2_ls_depth_scale, 0.0f,
		view_t, view_t, ps_r2_ls_depth_bias, 1.0f
	};
	out.mul(adjust, basis);
}

//	Cookie (m_lmap) full-range projection, same basis and depth scale/bias
//	as the compare above but no atlas inset (view_dim=1, no origin term).
//	`smapsize` here is R4's CONFIGURED atlas resolution
//	(RImplementation.o.smapsize), not the caller's shadow target: the
//	cookie addresses a separate fixed asset whose storage never became the
//	per-light shadow target, so its half-texel must size against the value
//	R4 itself uses for this term, not this light's own map.
static void r5_accum_lmap_xform(const Fmatrix& basis, float smapsize, Fmatrix& out)
{
	const float fTexelOffs = 0.5f / smapsize;
	const float view_t = 0.5f + fTexelOffs;
	const Fmatrix adjust = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, ps_r2_ls_depth_scale, 0.0f,
		view_t, view_t, ps_r2_ls_depth_bias, 1.0f
	};
	out.mul(adjust, basis);
}

//	The slice volume the mounted vertex body consumes, and its capacity.
//	The normalised slice ordinate is a contract shared with that body:
//	changing the base count alone changes slice spacing and with it the
//	weight every slice carries. Capacity is deliberately larger, so no
//	selected count is ever clamped or renormalised.
enum { R5_VOLUMETRIC_SLICES = 100 };
enum { R5_VOLUMETRIC_SLICE_BUDGET = 120 };
enum { R5_VOLUMETRIC_SLICE_CAPACITY = R5_VOLUMETRIC_SLICE_BUDGET };
static ID3DVertexBuffer* g_vol_slice_vb = nullptr;
static ID3DIndexBuffer* g_vol_slice_ib = nullptr;
static ref_geom g_vol_slice_geom;
static BOOL g_vol_slice_ready = FALSE, g_vol_slice_tried = FALSE;

//	Volumetric cone pass state. One mounted pair, one reflection, one state:
//	vertex and pixel stages share the table because they share names.
static R_constant_table g_vol_spot_table;
static SVS* g_vol_spot_vs = nullptr;
static VkShaderModule g_vol_spot_ps_bucket[4] = {};
static vkState* g_vol_spot_state = nullptr;
//	The projected cookie the cone is modulated by. It is the pass's own fixed
//	texture rather than the per-light one the surface pass takes: the
//	volumetric shader is created with a single cookie argument and every
//	light's cone is shaped by it.
static ref_texture g_vol_spot_lmap;
//	Two lists, alternated per draw. A texture list is rebound only when its
//	POINTER changes, so one list mutated in place between two consecutive draws
//	leaves the second draw on the first draw's binding. Every draw that
//	repoints the shadow image - each sub-volume of a point light - therefore
//	needs a pointer-distinct list.
static STextureList* g_vol_spot_tex[2] = {nullptr, nullptr};
static u32 g_vol_spot_tex_cur = 0;
static u32 g_vol_spot_smap_slot = 0;

//	pfx_volumetric_mode 1 - R4's accum_volumetric_lv pass (the .peak
//	volumetric-light variant): the shadowed light's own hull, drawn once, with
//	an eight-tap march in the pixel body, instead of the slice stack above. One
//	mounted pair (r3\pfx_volumetric_light.vs/.ps, R4's combine element 5), one
//	reflection, one state, the same two-list alternation as the cone pass and
//	for the same reason. The pair ships with the mod that selects this mode, not
//	with the stock tree, so an install without it keeps the slice pass.
static R_constant_table g_vol_lv_table;
static SVS* g_vol_lv_vs = nullptr;
static VkShaderModule g_vol_lv_ps_bucket[4] = {};
static vkState* g_vol_lv_state = nullptr;
static STextureList* g_vol_lv_tex[2] = {nullptr, nullptr};
static u32 g_vol_lv_tex_cur = 0;
static u32 g_vol_lv_smap_slot = 0;

//	The light's registration sphere - the one input the camera-space volume
//	bounds are derived from. These lights carry no spatial-database node, so it
//	is recomputed from the stored light state.
//
//	`dir` is the light's own direction for a cone, and the sub-volume AXIS for
//	one face of a point light. `shape` selects the rule and is the same
//	selector the volume hull is chosen by, so a draw cannot take one sphere
//	rule together with a different hull.
static void r5_light_spatial_sphere(u32 shape, const Fvector& pos, const Fvector& dir,
                                    float range, float cone, Fvector& out_P, float& out_R)
{
	switch (shape)
	{
	case R5_LV_CONE:
		//	Minimal enclosing sphere of the cone; which of the two forms is
		//	minimal flips at a right-angled cone.
		if (cone >= PI_DIV_2)
		{
			out_P.mad(pos, dir, range);
			out_R = range * tanf(cone / 2.f);
		}
		else
		{
			out_R = range / (2.f * _sqr(_cos(cone / 2.f)));
			out_P.mad(pos, dir, out_R);
		}
		break;
	case R5_LV_SPHERE_PART:
		CLight_R5::face_sphere(pos, dir, range, out_P, out_R);
		break;
	default:
		out_P = pos;
		out_R = range;
		break;
	}
}

//	Everything one cone draw needs that only the renderer can know, then the
//	draw itself. Call after the pass is bound.
//
//	`light_vp` is THIS volume's world -> light-clip transform: the spot's own,
//	or the face's for one sub-volume of a point light. `sphere_*` is that
//	volume's registration sphere, `vol_distance` shortens it along the light's
//	reach, `quality` is the slice-count fraction the caller already normalised
//	intensity by, and `slices` is the count actually drawn.
//
//	`L_dir_vs` is THIS volume's own axis in view space - the spot's aim, or the
//	face axis for one sub-volume of a point light - and must agree with the
//	light_vp handed in alongside it. The mounted body reads it as Ldynamic_dir
//	for the cone falloff along each slice; leaving it unuploaded let the slices
//	fall off against whatever direction the previous draw left in the ring.
//
//	Invariant: the shadow compare transform, the cookie projection and the
//	clip planes all derive from the SAME light_vp, and the caller binds the
//	depth image that matches it. The three can never describe different
//	frusta, which is what makes a point light's sub-volumes tile rather than
//	overlap.
static void r5_vol_draw_slices(const Fmatrix& light_vp, const Fmatrix& inv_view, float smapsize,
                               const Fvector& lpos, const Fvector& sphere_P, float sphere_R,
                               float vol_distance, float quality, int slices,
                               const Fvector& L_pos_vs, const Fvector& L_dir_vs, float att_factor,
                               const Fvector& L_clr, float L_spec)
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	//	Shadow compare (this light's own target) and cookie (R4's configured
	//	atlas size) are separate transforms, uniformly for both shared-volume
	//	callers below - neither needs an unshadowed alias, since this
	//	function is only ever reached from an already-shadowed arm.
	Fmatrix basis;
	basis.mul(light_vp, inv_view);
	Fmatrix m_shadow;
	r5_accum_shadow_xform(basis, smapsize, m_shadow);
	RCache.set_c(N.m_shadow, m_shadow);
	Fmatrix m_lmap;
	r5_accum_lmap_xform(basis, float(RImplementation.o.smapsize), m_lmap);
	RCache.set_ca(N.m_lmap, 0, m_lmap._11, m_lmap._21, m_lmap._31, m_lmap._41);
	RCache.set_ca(N.m_lmap, 1, m_lmap._12, m_lmap._22, m_lmap._32, m_lmap._42);

	//	Camera-space bounds of the shortened volume. The far z is stretched by
	//	1/quality so a reduced slice count still spans the whole volume: fewer,
	//	thicker slices rather than a truncated cone.
	const float scaled_R = sphere_R * vol_distance;
	Fvector pt = sphere_P;
	pt.sub(lpos);
	pt.mul(vol_distance);
	pt.add(lpos);
	Device.mView.transform_tiny(pt);
	Fbox aabb;
	aabb.setb(pt, Fvector().set(scaled_R, scaled_R, scaled_R));
	RCache.set_c(N.vMinBounds, aabb.x1, aabb.y1, aabb.z1, 0.f);
	RCache.set_c(N.vMaxBounds, aabb.x2, aabb.y2, aabb.z1 + (aabb.z2 - aabb.z1) / quality, 0.f);

	//	This volume's own clip frustum, in clip space and inward-facing, for
	//	the vertex body to emit as clip distances. The far plane is pulled in
	//	by the same factor the bounds were shortened by, so the clipped volume
	//	and the sliced volume stay the same shape.
	Fmatrix frustum_src = light_vp;
	CFrustum clip;
	clip.CreateFromMatrix(frustum_src, FRUSTUM_P_ALL);
	clip.planes[4].d -= (clip.planes[4].d + clip.planes[5].d) * (1.f - vol_distance);
	Fmatrix plane_xform;
	plane_xform.transpose(Device.mInvFullTransform);
	for (int i = 0; i < 6; ++i)
	{
		Fvector4 plane;
		plane_xform.transform(plane, *(Fvector4*)&clip.planes[i].n.x);
		plane.mul(-1.f);
		RCache.set_ca(N.FrustumClipPlane, i, plane);
	}

	RCache.set_c(N.Ldynamic_pos, L_pos_vs.x, L_pos_vs.y, L_pos_vs.z, att_factor);
	//	View-space TRAVEL direction of this volume's axis, matching the space
	//	Ldynamic_pos is already in. The body negates it itself, exactly as the
	//	surface accumulation arm's copy of this constant does.
	RCache.set_c(N.Ldynamic_dir, L_dir_vs.x, L_dir_vs.y, L_dir_vs.z, 0.f);
	RCache.set_c(N.Ldynamic_color, L_clr.x, L_clr.y, L_clr.z, L_spec);
	//	The vertex body builds its slices directly in camera space, so the
	//	projection alone carries them to clip space.
	RCache.set_c(N.m_P, Device.mProject);
	const float sw = float(Device.dwWidth), sh = float(Device.dwHeight);
	RCache.set_c(N.screen_res, sw, sh, 1.f / sw, 1.f / sh);

	RCache.set_VS(g_vol_spot_vs);
	RCache.set_Geometry(g_vol_slice_geom);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, u32(slices) * 4, 0, u32(slices) * 2);
}

//	One accum_volumetric_lv draw: R4's constants, in R4's spaces - position and
//	axis in WORLD space, the shadow transform taking a world position (so the
//	light-clip transform goes straight under the texel adjust, with no inv_view
//	in between: the body rebuilds the world position itself through m_inv_V and
//	eye_position). `shape`/`axis`/`right`/`cone` pick the hull the same way the
//	surface pass does - the spot's cone, or one sphere part for a face of a
//	point light, whose cone is the face's own PI/2. Ldynamic_color.w carries the
//	light's LOD fade, which the body reads as an early-out. Call after the pass
//	is bound, and last: it issues the draw.
static void r5_vol_lv_draw(const Fmatrix& light_vp, float smapsize, u32 shape, const Fvector& pos,
                           const Fvector& axis, const Fvector& right, float range, float cone,
                           float att_factor, const Fvector& L_clr, float lod)
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	Fmatrix volume;
	r5_light_volume_xform(pos, axis, right, range, cone, shape, volume);
	r5_accum_volume_xforms(volume);
	Fmatrix wvp;
	wvp.mul(Device.mFullTransform, volume);
	RCache.set_c(N.m_WVP, wvp);

	Fmatrix m_shadow;
	r5_accum_shadow_xform(light_vp, smapsize, m_shadow);
	RCache.set_c(N.m_shadow, m_shadow);

	Fvector dir = axis;
	dir.normalize_safe();
	RCache.set_c(N.Ldynamic_pos, pos.x, pos.y, pos.z, att_factor);
	RCache.set_c(N.Ldynamic_dir, dir.x, dir.y, dir.z, -_cos(cone * 0.5f));
	RCache.set_c(N.Ldynamic_color, L_clr.x, L_clr.y, L_clr.z, lod);

	//	The body's globals. A table built by direct reflection carries no
	//	handler for the ones the standard mapping does not own, so each is
	//	uploaded by name; a name the resolved body does not declare is skipped.
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("eye_position", Device.vCameraPosition.x, Device.vCameraPosition.y,
	             Device.vCameraPosition.z, 1.f);
	r5_accum_set_corpus_constants();

	RCache.set_VS(g_vol_lv_vs);
	RCache.set_Geometry(g_lv_geom[shape]);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, g_lv_vcount[shape], 0, g_lv_fcount[shape]);
}

//	Exposure metering: three mounted stages (the 256x256 chain head down to
//	64x64, then 8x8, then the single scale the composite samples). Meters the
//	IMAGE, which is what R4 does: combine_1.ps writes rt_Generic_1,
//	bloom_build.ps folds it into rt_Bloom_1, and blender_luminance.cpp names
//	r2_RT_bloom1 as the luminance source - so every value R4's exposure weighs
//	is a pixel R4 also displayed. Reconstructing the frame from the G-buffer
//	instead (re-running the lighting and shadow terms at 4096 taps) is wrong
//	twice over: the reconstruction is not the image, so anything the composite
//	does that the meter does not reproduce is invisible to the exposure and
//	every lighting change would have to be made in two places; and the taps
//	would read s_position and s_diffuse through THIS pass's sampler, which
//	luminance_init sets LINEAR while composite_init sets the same slot POINT.
//	rt_Position's w is a bit-packed word (sky flag, hemi byte, material index)
//	read back with asuint, and a tap that misses a texel centre - nearly all of
//	them at 1/64 spacing on a full-res target - hands asuint a bilinear BLEND
//	of two packed words: scrambled sky bit, hemi and material, noise whose
//	amount and direction depend on what is on screen. That swings the exposure
//	with view direction (turning INTO the sun could brighten the frame instead
//	of stopping it down). rt_bloom_src is R4's rt_Generic_1 by construction
//	(phase_composite writes it as MRT 1, phase_bloom reads it as s_image), so
//	metering it is metering the composed image - sky, fog, exposure and all -
//	through one plain colour fetch where linear filtering is meaningful.
//	All three stages compile the MOUNTED r3\bloom_luminance_1.ps / _2.ps /
//	_3.ps; there are no embedded bodies, so the install's own tap rings are the
//	single source of truth. The mounted PS entries take p_build
//	(bloom_luminance_1) and p_filter (_2/_3), interpolants no fullscreen VS
//	writes, so each pairs with the mounted VERTEX shader R4's own blender names
//	for it - stub_notransform_build and stub_notransform_filter
//	(blender_luminance.cpp) - fed by R4's v_build/v_filter dynamic quad. See the
//	R4'S BLOOM/LUMINANCE VERTEX STREAMS block below for the stream
//	declarations, the one forced screen_res adaptation R5's viewport rule
//	requires, and why an engine-written ring adapter is not an acceptable
//	stand-in even when its arithmetic matches. The corpus bodies read s_image
//	through smp_rtlinear, and _3 additionally reads the previous scale through
//	s_tonemap/smp_nofilter and takes MiddleGray as a free global -
//	luminance_init binds all three by REFLECTED name.

//////////////////////////////////////////////////////////////////////////
//	Dynamic light accumulation - MOUNTED CORPUS. Point and spot surface
//	lighting compiles the DEPLOYED R4 closure off $game_shaders$, exactly as R4
//	selects it: vertex r3\accum_volume.vs (all four families, one file); point
//	r3\accum_omni_unshadowed_nomsaa.ps (SE_L_UNSHADOWED) and
//	r3\accum_omni_normal_nomsaa.ps (SE_L_NORMAL / SE_L_FULLSIZE); spot
//	r3\accum_spot_unshadowed_nomsaa.ps (SE_L_UNSHADOWED) and
//	r3\accum_spot_fullsize_nomsaa.ps (SE_L_FULLSIZE).
//	blender_light_point.cpp and blender_light_spot.cpp are the
//	C.r_Pass calls those names come from; the *_nomsaa.ps files are one-line
//	`#undef MSAA_OPTIMIZATION` + `#include` wrappers over accum_omni_*.ps /
//	accum_spot_*.ps, which are themselves `#define USE_SHADOW`/`USE_LMAP`
//	permutations of accum_base.ps. So every local-light formula - plight_local,
//	compute_lighting, shadow/shadow_pcss, the SSFX_FLORAFIX/SSFX_SSS/
//	SSFX_ENHANCED_SHADERS arms - comes from the install's own accum_base.ps +
//	lmodel.h + shadow.h, never from a copy kept in this file.
//	WHY THE LIGHT VOLUME IS DRAWN, NOT A FULL-SCREEN TRIANGLE:
//	accum_volume.vs takes `float4 P: POSITION` and
//	emits p_volume (float4 tc TEXCOORD0, and tcJ TEXCOORD1 under USE_SJITTER);
//	accum_base.ps's entry IS p_volume and its first line is `I.tc.xy / I.tc.w`,
//	a PROJECTIVE screen coordinate produced by m_texgen from the light volume's
//	own clip position. There is no interpolant an SV_VertexID triangle could
//	supply for that without re-deriving m_texgen per pixel, i.e. without moving
//	the corpus' own transform back into engine code. R5 therefore draws R4's
//	geometry: the du_sphere / du_cone / du_sphere_part meshes (already compiled
//	into this project for r5_debug_render) under the light's own xform_calc
//	world matrix, which r5_light_volume_geom_ensure below builds. The
//	three engine-owned inputs that reach the corpus, all uploaded by reflected
//	NAME (a table built by reflection carries no R4 binder - see
//	phase_combine_final's own note): m_WVP (world*view*projection for this
//	light's volume), m_texgen (u_compute_texgen_screen: the 0.5/-0.5/+0.5
//	texel-adjust matrix times m_WVP) and m_texgen_J (u_compute_texgen_jitter,
//	only read when USE_SJITTER compiles in).

//	VOLUMETRIC LIGHT CONE.
//	Contract: this pass draws the corpus pass pair named "accum_volumetric",
//	vertex and pixel, resolved through the shader VFS. The renderer supplies
//	only what it owes that pair - slice geometry, per-light constants, resource
//	aliases, sampler semantics, render state. No lighting, shadow or
//	attenuation formula is expressed here: whichever bodies the VFS resolves
//	are authoritative, including overrides that read a different set of names.
//	Everything is therefore bound by reflected NAME and skipped when absent,
//	never by register and never on the assumption of a known body.
//	Invariants this pass must hold:
//	The volume is positioned AT THE LIGHT. Slice corners land inside the
//	light's own camera-space bounds, so a light far from the eye still has a
//	cone. A camera-anchored substitute silently loses every light further away
//	than its own radius.
//	The SUM is tonemapped, not each light. This pass writes raw additive HDR
//	into the volumetric accumulator and the combine applies the curve once,
//	because tonemap(a)+tonemap(b) != tonemap(a+b).
//	Scene depth is attached and tested, never written. A body that resolves
//	occlusion through the depth test alone - rather than by reading the
//	position target - must still be occluded by the world.
//	A light contributes exactly once per sample. A point light's sub-volumes
//	are separated by their own light frusta, handed to the vertex body as clip
//	planes; no two of them may light the same sample.
//	The image bound under s_smap is the one the m_shadow transform uploaded
//	beside it was built from. A mismatch is a wrong shadow rather than a
//	missing one.

//	The slice volume the vertex body consumes: one quad per slice over the
//	unit cube, corners (0,0,t) (0,1,t) (1,0,t) (1,1,t) with t stepping 0..1
//	across the slice count, six indices per quad in the order 0,1,2,2,1,3.
//	Declared POSITION/FLOAT3, which is the input the vertex body takes; the
//	unit cube IS the whole stream and the light's own bounds arrive as a
//	constant, so this buffer is built once and never rewritten.
//
//	Invariant: t is a NORMALISED slice ordinate over R5_VOLUMETRIC_SLICES,
//	which is the denominator the light's authored-quality arm normalises
//	intensity by. It is a contract shared with the vertex body: changing it
//	alone changes slice spacing and with it the weight every slice carries.
//
//	Capacity is separate from that denominator and larger, because the
//	distance-faded arm selects its count against its own, higher budget. The
//	buffer is sized to the largest count either arm can select, so no
//	selected count is ever clamped or renormalised - the draw uses the count
//	and the fraction exactly as chosen.

//	Built on first use rather than at device creation: the shader compiler is
//	not guaranteed up that early, and a failure here must degrade this pass
//	alone, never the device.
static BOOL r5_vol_slice_geom_ensure()
{
	if (g_vol_slice_tried)
		return g_vol_slice_ready;
	g_vol_slice_tried = TRUE;

	static D3DVERTEXELEMENT9 layout[] = {
		{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
		D3DDECL_END(),
	};
	//	T spans 0..1 across R5_VOLUMETRIC_SLICES, and the slices beyond that
	//	continue the same spacing rather than rescaling it: a draw asking for
	//	more than the base count is asking for a longer run of the same
	//	ordinate, which is what its own larger budget means.
	Fvector verts[R5_VOLUMETRIC_SLICE_CAPACITY * 4];
	const float dt = 1.f / float(R5_VOLUMETRIC_SLICES - 1);
	for (u32 i = 0; i < R5_VOLUMETRIC_SLICE_CAPACITY; ++i)
	{
		const float t = float(i) * dt;
		verts[i * 4 + 0].set(0.f, 0.f, t);
		verts[i * 4 + 1].set(0.f, 1.f, t);
		verts[i * 4 + 2].set(1.f, 0.f, t);
		verts[i * 4 + 3].set(1.f, 1.f, t);
	}
	u16 idx[R5_VOLUMETRIC_SLICE_CAPACITY * 6];
	for (u32 i = 0; i < R5_VOLUMETRIC_SLICE_CAPACITY; ++i)
	{
		const u16 base = u16(i * 4);
		idx[i * 6 + 0] = base;
		idx[i * 6 + 1] = u16(base + 1);
		idx[i * 6 + 2] = u16(base + 2);
		idx[i * 6 + 3] = u16(base + 2);
		idx[i * 6 + 4] = u16(base + 1);
		idx[i * 6 + 5] = u16(base + 3);
	}
	if (FAILED(dx10BufferUtils::CreateVertexBuffer(&g_vol_slice_vb, verts, u32(sizeof(verts)))) ||
	    FAILED(dx10BufferUtils::CreateIndexBuffer(&g_vol_slice_ib, idx, u32(sizeof(idx)))))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK vol spot: volumetric slice buffer creation failed");
		return FALSE;
	}
	g_vol_slice_geom.create(layout, g_vol_slice_vb, g_vol_slice_ib);
	if (!g_vol_slice_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK vol spot: volumetric slice geometry creation failed");
		return FALSE;
	}
	g_vol_slice_ready = TRUE;
	return TRUE;
}

static void r5_vol_slice_geom_destroy()
{
	g_vol_slice_geom.destroy();
	_RELEASE(g_vol_slice_vb);
	_RELEASE(g_vol_slice_ib);
	g_vol_slice_ready = FALSE;
	g_vol_slice_tried = FALSE;
}


//	R4's material response table: diffuse in R against dot(L,N), specular in G
//	against dot(H,N), one slice per material index. A pure function of the
//	index and never an authored asset, so it is generated on the CPU under
//	R4's own registry alias and R4's own extents.
//
//	It MUST be a volume. The corpus declares Texture3D s_material, and a flat
//	view bound to that slot is rejected and replaced by the transparent-black
//	stand-in - which zeroes the WHOLE table, diffuse response included, not
//	just the specular term.
static ref_texture g_material_lut;

//	Idempotent. Callers invoke this only when their own mounted table reflects
//	s_material, so a closure that never samples the table never allocates it.
BOOL r5_material_lut_ensure()
{
	if (g_material_lut)
		return TRUE;

	const u32 w = TEX_material_LdotN, h = TEX_material_LdotH, d = TEX_material_Count;
	xr_vector<u8> data;
	data.resize(size_t(w) * h * d * 2);
	for (u32 slice = 0; slice < d; ++slice)
	{
		for (u32 y = 0; y < h; ++y)
		{
			for (u32 x = 0; x < w; ++x)
			{
				const float ld = float(x) / float(w - 1);
				float ls = (float(y) / float(h - 1) + EPS_S) * powf(ld, 1.f / 32.f);
				float fd = 0.f, fs = 0.f;
				switch (slice)
				{
				case 0: fd = powf(ld, 0.75f); fs = powf(ls, 16.f) * 0.5f; break;
				case 1: fd = powf(ld, 0.90f); fs = powf(ls, 24.f); break;
				case 2: fd = ld; fs = powf(ls * 1.01f, 128.f); break;
				default:
					{
						const float s0 = _abs(1.f - _abs(0.05f * _sin(33.f * ld) + ld - ls));
						const float s1 = _abs(1.f - _abs(0.05f * _cos(33.f * ld * ls) + ld - ls));
						const float s2 = _abs(1.f - _abs(ld - ls));
						fd = ld;
						fs = powf(_max(_max(s0, s1), s2), 24.f) * powf(ld, 1.f / 7.f);
					}
					break;
				}
				s32 _d = clampr(iFloor(fd * 255.5f), 0, 255);
				s32 _s = clampr(iFloor(fs * 255.5f), 0, 255);
				//	The saturated corner texel every slice carries. Deliberate,
				//	not a consequence of the formulae above.
				if (y == h - 1 && x == w - 1)
				{
					_d = 255;
					_s = 255;
				}
				//	Slice-major, and the two bytes written explicitly: R is
				//	diffuse, G is specular, which is the order the corpus
				//	swizzle expects to find them in.
				u8* p = &data[(size_t(slice) * h * w + size_t(y) * w + x) * 2];
				p[0] = u8(_d);
				p[1] = u8(_s);
			}
		}
	}

	VK_TextureRegistry::Desc desc;
	desc.width = w;
	desc.height = h;
	desc.depth = d;
	desc.mips = 1;
	desc.layers = 1;
	desc.format = VK_FORMAT_R8G8_UNORM;
	VkImage img = TexturesVK.Create(r2_material, desc, &data[0], data.size());
	if (VK_NULL_HANDLE == img)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK material: %ux%ux%u LUT creation failed, every lit pass that samples "
		    "s_material reads the black stand-in", w, h, d);
		return FALSE;
	}
	g_material_lut.create(r2_material);
	g_material_lut->surface_set((ID3DBaseTexture*)img);
	//	Surface_set took its own reference; drop the creation one so teardown
	//	actually retires the image.
	TexturesVK.Release(img);
	return TRUE;
}

//	R4's smp_material state: linear min/mag, no mip filter, clamped U and V,
//	WRAPPED W. W addresses the material index, and the flora index sits
//	outside the four slices, so the wrap is what lands it back on slice 0 -
//	a clamped W would pin it to the metal slice instead.
void r5_prog_smp_material(R_constant_table& table, SimulatorStates& code)
{
	const R_constant* M = table.get("smp_material");
	if (!M)
		return;
	const u32 slot = u32(M->samp.index);
	code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
	code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
	code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
}

//	The sun shadow pass's own jitter table, distinct from the AO and
//	screen-space families: same generation shape, its own registry name, so
//	one pass regenerating its noise cannot disturb another's.
static ref_texture g_sun_jitter;

//	R4's whole noise table, not just the slot the stock body samples: R4
//	binds jitter0..jitter4 and jitterMipped into every element that asks for
//	jitter, so the renderer must supply all of them or an override reaching
//	for another slot silently reads a stand-in. The bind step takes whatever
//	the reflection actually asks for. The last index is the HBAO
//	direction/distance texture: different format and different fill from the
//	first four.
static ref_texture g_ssao_jitter[TEX_jitter_count];
static ref_texture g_ssao_jitter_mipped;
BOOL r5_sun_jitter_ensure()
{
	if (g_sun_jitter)
		return TRUE;
	//	R4_rendertarget.cpp verbatim, including the exact color_rgba(sA.x,
	//	sA.y, sB.y, sB.x) byte order: shadow.h's J0.xy/ J0.wz swizzle only
	//	recovers the intended two 2D offset vectors if the R8G8B8A8 view of
	//	this packing matches R4's bit-for-bit.
	const u32 size = 64;
	struct Pair { int x, y; };
	auto generate_jitter = [](u32* dest, u32 elem_count)
	{
		const int cmax = 8;
		svector<Pair, cmax> samples;
		int guarded = 0;
		while (samples.size() < elem_count * 2)
		{
			Pair test;
			test.x = ::Random.randI(0, 256);
			test.y = ::Random.randI(0, 256);
			BOOL valid = TRUE;
			for (u32 t = 0; t < samples.size(); t++)
			{
				int dist = _abs(test.x - samples[t].x) + _abs(test.y - samples[t].y);
				if (dist < 32)
				{
					valid = FALSE;
					break;
				}
			}
			if (valid)
			{
				samples.push_back(test);
				guarded = 0;
			}
			else if (++guarded >= 1024)
			{
				samples.push_back(test);
				guarded = 0;
			}
		}
		for (u32 it = 0; it < elem_count; ++it, ++dest)
			*dest = color_rgba(samples[2 * it].x, samples[2 * it].y,
			                  samples[2 * it + 1].y, samples[2 * it + 1].x);
	};
	xr_vector<u32> data;
	data.resize(size * size);
	for (u32 base = 0; base < size * size; base += 4)
	{
		const u32 count = (size * size - base < 4) ? (size * size - base) : 4;
		generate_jitter(&data[base], count);
	}
	const void* mips[1] = { &data[0] };
	VkImage img = TexturesVK.Create2D("$user$sun_jitter_0", size, size,
	                                  VK_FORMAT_R8G8B8A8_SNORM, 1, mips);
	if (VK_NULL_HANDLE == img)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK composite: sun jitter texture creation failed");
		return FALSE;
	}
	g_sun_jitter.create("$user$sun_jitter_0");
	g_sun_jitter->surface_set((ID3DBaseTexture*)img);
	TexturesVK.Release(img);
	return TRUE;
}

//	R4's moving cloud projection for the sun term, built from the frame's wind
//	direction and velocity. R4 keeps one wind-drift accumulator per
//	accumulation site (accum_direct / accum_direct_cascade) and advances it
//	by 0.005*w_speed*dt every call; the cascade site is called once per
//	cascade, so its clouds drift at the full authored rate, not a fraction
//	of it. This is R5's only such builder: `advance=true` (once per cascade
//	call) advances the accumulator and rebuilds the projection; `advance=false`
//	hands the scene combine whatever the cascade loop already built this
//	frame, unadvanced, since both must sample the same clouds in the same
//	frame.
const Fmatrix& r5_sun_clouds_xform(bool advance)
{
	static Fmatrix s_xform = Fidentity;
	static float s_shift = 0.f;
	if (!advance)
		return s_xform;
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return s_xform;

	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fmatrix inv_view;
	inv_view.invert(Device.mView);
	Fmatrix m_xform;
	//	R4 builds this projection from the adapted sun direction, not from the
	//	environment vector - the cloud shadow has to travel along the same sun
	//	the lighting and the cascades use.
	Fvector direction = RImplementation.GetSunDirection();
	const float w_dir = E.wind_direction;
	float w_speed = E.wind_velocity * 0.001f;
	clamp(w_speed, 0.1f, 1.0f);
	Fvector normal;
	normal.setHP(-w_dir, 0.f);
	s_shift -= 0.005f * w_speed * Device.fTimeDelta;
	Fvector position;
	position.set(0.f, 0.f, 0.f);
	m_xform.build_camera_dir(position, direction, normal);
	Fvector localnormal;
	m_xform.transform_dir(localnormal, normal);
	localnormal.normalize();
	s_xform.mul(m_xform, inv_view);
	m_xform.scale(0.002f, 0.002f, 1.f);
	s_xform.mulA_44(m_xform);
	m_xform.translate(localnormal.mul(s_shift));
	s_xform.mulA_44(m_xform);
	return s_xform;
}

//	The min/max shadow reduction pass: its own pipeline, reflection, resource
//	list and lifecycle, on the same discipline as the occlusion statics above.
static R_constant_table g_minmax_table;
static VkShaderModule g_minmax_ps = VK_NULL_HANDLE;
static vkState* g_minmax_state = nullptr;
static STextureList* g_minmax_tex = nullptr;
//	The same reduction's input list bound to the far cascade, for the volumetric
//	sun when the cascades are not ssfx_core-sized (see phase_volumetric_sun).
static STextureList* g_minmax_tex_far = nullptr;
//	The mounted two-coordinate vertex stub this element pairs with. It declares
//	a real vertex stream, so the pass needs R4's own quad geometry beside it.
//	Stride is 36 bytes.
static SVS* g_minmax_vs = nullptr;
static ref_geom g_minmax_geom;

//	Four fixed physical shadow-map sizes, and the rung a requested size
//	rounds UP to. Rounding up never coarsens the density the size
//	calculation asked for; it only quantises it, which is what lets a
//	bucket switch be a pointer repoint instead of a reallocation.
static const u32 s_smap_bucket_sizes[4] = {768, 1024, 1280, 1536};

static u32 r5_smap_bucket_index(u32 size)
{
	for (u32 i = 0; i < 3; ++i)
		if (size <= s_smap_bucket_sizes[i])
			return i;
	return 3;
}

//	SMAP_size for the compiles raised inside the scope, read by
//	r5_build_shader_defines (r5_stubs.cpp). 0 keeps the configured o.smapsize.
extern u32 g_r5_smap_size_override;
struct R5SmapSizeScope
{
	u32 prev;
	explicit R5SmapSizeScope(u32 size) : prev(g_r5_smap_size_override) { g_r5_smap_size_override = size; }
	~R5SmapSizeScope() { g_r5_smap_size_override = prev; }
	R5SmapSizeScope(const R5SmapSizeScope&) = delete;
	R5SmapSizeScope& operator=(const R5SmapSizeScope&) = delete;
};

//	Whether the min/max reduction is used THIS frame. Gated on the mode,
//	on shafts being enabled with a non-trivial intensity, and for the
//	autodetect mode on screen area against the vendor's own threshold.
static bool r5_use_minmax_sm_this_frame(u32 mode)
{
	//	Both consumers this reduction exists for are wired: scene_shadow()'s
	//	near-cascade cheap_reject early-out (rt_smap_minmax's own header
	//	comment, r5_rendertarget.h) and phase_volumetric_sun's g_vol_sun_minmax
	//	variant selection (this file, its own comment). R4 drives both off
	//	the SAME per-frame use_minmax_sm_this_frame() decision - one console
	//	option, one frame-wide verdict, every consumer sees it together - so
	//	this stays a single shared gate rather than a per-consumer one; a
	//	feature R5 does not have is never a reason to diverge from what R4
	//	itself couples. `mode` below resolves the SAME MMSM_ON/AUTO/
	//	AUTODETECT option R4's own dx10_minmax_sm-driven decision reads.

	const bool need_shafts = g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv &&
	    (0 != ps_sunshafts_mode) && (g_pGamePersistent->Environment().CurrentEnv->m_fSunShaftsIntensity > 0.0001f);
	switch (mode)
	{
	case CRender::MMSM_ON:
		return true;
	case CRender::MMSM_AUTO:
		return need_shafts;
	case CRender::MMSM_AUTODETECT:
	{
		const u32 vendor = HWVK.physical_device_props.vendorID;
		const u32 threshold = (0x1002 == vendor) ? (1600u * 1200u) : (1280u * 1024u);
		const u32 area = Device.dwWidth * Device.dwHeight;
		return (area >= threshold) && need_shafts;
	}
	default:
		return false;
	}
}


//////////////////////////////////////////////////////////////////////////
//	Pairs the mounted min/max reduction body with the mounted two-coordinate
//	vertex stub and binds the near cascade's raw depth as its only input,
//	lazily on first use.
//
//	The body reduces that depth to one value per quarter-resolution texel: a
//	fitted-plane depth when every gathered quad agrees on one plane, or a
//	negative sentinel otherwise, which the cheap-reject consumer reads
//	directly. It addresses the map through the shadow-map size define, so that
//	define must be emitted for this compile like any other.
BOOL CRenderTarget::minmax_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted stub, not a synthetic triangle: its passthrough and its
	//	colour swizzle are the corpus's own and must not be reproduced here.
	g_minmax_vs = r5_corpus_vs("stub_notransform_2uv", "r5_smap_minmax_vs", g_minmax_table,
	                           g_minmax_vs);
	if (!g_minmax_vs)
		return FALSE;
	g_minmax_ps = r5_pp_corpus_compile("create_minmax_sm", g_minmax_table, "r5_smap_minmax");
	if (VK_NULL_HANDLE == g_minmax_ps)
		return FALSE;

	//	Point sampling is required, not preferred: the gather arithmetic in the
	//	mounted body assumes raw stored depth, unfiltered.
	if (!r5_pp_fixed_function_state(g_minmax_table, "smp_nofilter", g_minmax_state))
		return FALSE;
	if (!g_minmax_state)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: pipeline state creation failed");
		return FALSE;
	}

	//	The stream the mounted stub's input declares, plus the shared quad index
	//	buffer its indexed draw walks.
	g_minmax_geom.create(FVF::F_TL2uv, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_minmax_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: geometry creation failed");
		return FALSE;
	}

	R_constant* C = g_minmax_table.get("s_smap");
	if (!C)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: 's_smap' missing from reflection");
		return FALSE;
	}
	g_minmax_tex = xr_new<STextureList>();
	g_minmax_tex->push_back(std::make_pair(u32(C->samp.index), rt_smap[0]->pTexture));
	g_minmax_tex_far = xr_new<STextureList>();
	g_minmax_tex_far->push_back(std::make_pair(u32(C->samp.index), rt_smap[R5_SMAP_CASCADES - 1]->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK minmax SM: ready (%ux%u)",
	    SmapCascadeSize(0) / 4, SmapCascadeSize(0) / 4);
	return TRUE;
}

//	Reduces the shadow map bound in `src` into `minmax`. Opens its own RT scope
//	and does not restore the previous attachments; the caller's next pass sets
//	its own.
static void r5_minmax_reduce(ref_rt& minmax, STextureList* src)
{
	//	R4's own vertex fill for this pass, including the first vertex's literal
	//	zero where the others carry the depth epsilon, and the opaque white this
	//	body never reads but the stub still swizzles.
	u32 Offset = 0;
	const float d_Z = EPS_S, d_W = 1.f;
	const u32 C = color_rgba(255, 255, 255, 255);
	Fvector2 t0, t1;
	t1.set(0.f, 0.f);
	FVF::TL2uv* pv = (FVF::TL2uv*)RCache.Vertex.Lock(4, g_minmax_geom.stride(), Offset);
	t0.set(0.f, 1.f);
	pv->set(-1.f, -1.f, 0.f, d_W, C, t0, t1);
	pv++;
	t0.set(0.f, 0.f);
	pv->set(-1.f, 1.f, d_Z, d_W, C, t0, t1);
	pv++;
	t0.set(1.f, 1.f);
	pv->set(1.f, -1.f, d_Z, d_W, C, t0, t1);
	pv++;
	t0.set(1.f, 0.f);
	pv->set(1.f, 1.f, d_Z, d_W, C, t0, t1);
	pv++;
	RCache.Vertex.Unlock(4, g_minmax_geom.stride());

	r5_set_single_RT(minmax->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("smap minmax build", 0.f);

	RCache.set_States(g_minmax_state);
	//	Geometry BEFORE the vertex shader: a mounted stub carries a non-empty
	//	input signature, and the pipeline pairs it against the bound declaration.
	RCache.set_Geometry(g_minmax_geom);
	RCache.set_VS(g_minmax_vs);
	RCache.set_PS((ID3DPixelShader*)g_minmax_ps, "r5_smap_minmax");
	RCache.set_Constants(&g_minmax_table);
	RCache.set_Textures(src);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

//	Builds this frame's min/max reduction, immediately before the pass that
//	samples it. Two ordering requirements: the near cascade's depth must
//	already be rendered, and the reduction must exist before the shadow lookup
//	reads it. Runs only when the reduction is enabled for this frame.
void CRenderTarget::phase_smap_minmax_build()
{
	m_smap_minmax_generated = FALSE;
	if (!rt_smap_minmax || !rt_smap[0])
		return;
	if (!r5_use_minmax_sm_this_frame(r5_minmax_sm_mode()))
		return;
	if (!m_minmax_ready)
	{
		if (m_minmax_failed)
			return;
		m_minmax_ready = minmax_init();
		if (!m_minmax_ready)
		{
			m_minmax_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: setup failed, near cascade stays on the fixed 4-tap path");
			return;
		}
	}

	r5_minmax_reduce(rt_smap_minmax, g_minmax_tex);
	m_smap_minmax_generated = TRUE;
}

//	One mounted accumulation ELEMENT: the shared light-volume vertex shader
//	plus that element's own mounted pixel body, both reflected into the pass's
//	SINGLE table. They must share it - the vertex stage's transform block and
//	the pixel stage's material read resolve the same names, and a merged table
//	is what lets one upload reach both stages.
//	smap_buckets: the shadow-sampling form. SMAP_size is the texel grid the
//	body samples the map on, so each element is compiled once per bucket size
//	and a draw takes the variant matching the map it binds - a 768 map read
//	through a 2048 define is addressed on the wrong grid. The variants reflect
//	the same names into the one table; re-merging a name already present is
//	idempotent (vkConstantTable.cpp), so the slots every variant shares hold.
static BOOL r5_accum_pass_compile(R5AccumPass& pass, LPCSTR ps_name, LPCSTR debug_name,
                                  bool smap_buckets = false)
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	pass.dbg = debug_name;
	pass.vs = r5_corpus_vs("accum_volume", debug_name, pass.table, pass.vs);
	if (!pass.vs)
		return FALSE;
	if (!smap_buckets)
	{
		pass.ps = r5_pp_corpus_compile(ps_name, pass.table, debug_name);
		return VK_NULL_HANDLE != pass.ps;
	}
	for (u32 b = 0; b < 4; ++b)
	{
		R5SmapSizeScope smap(s_smap_bucket_sizes[b]);
		pass.ps_bucket[b] = r5_pp_corpus_compile(ps_name, pass.table, debug_name);
		if (VK_NULL_HANDLE == pass.ps_bucket[b])
			return FALSE;
	}
	return TRUE;
}

//	R4's two containment elements, both mounted, both required.
//
//	The mask is blender_light_mask.cpp's SE_MASK_POINT / SE_MASK_SPOT: those two
//	slots compile the IDENTICAL pass - accum_mask.vs over dumb.ps with every
//	colour channel masked off - so ONE pass object serves point, spot and every
//	face of a decomposed point light here. The two R4 slots differ only in the
//	cull and stencil program their draw site sets, and that lives in
//	r5_accum_mask_volume.
//
//	The marker reset is blender_light_occq.cpp's element 2, the one R4's
//	reset_light_marker draws when a frame runs out of marker values.
//
//	Neither is best effort. A missing mask means every local light shades
//	whatever its hull rasterises, and a missing reset means the marker sequence
//	cannot restart inside a frame - both are silent wrong lighting, so this
//	fails accum_init and takes the whole local-light path down with a logged
//	reason instead.
static BOOL r5_accum_mask_init()
{
	g_accum_mask.dbg = "r5_accum_mask";
	g_accum_mask.vs = r5_corpus_vs("accum_mask", g_accum_mask.dbg, g_accum_mask.table,
	                               g_accum_mask.vs);
	if (!g_accum_mask.vs)
		return FALSE;
	g_accum_mask.ps = r5_pp_corpus_compile("dumb", g_accum_mask.table, g_accum_mask.dbg);
	if (VK_NULL_HANDLE == g_accum_mask.ps)
		return FALSE;
	{
		//	Depth TESTED, depth never written: the mask decides containment
		//	from the depth the base pass left, and LESSEQUAL is what R4's
		//	r_Pass(..., ztest TRUE, zwrite FALSE) records for this element.
		//	Colour off is R4's r_ColorWriteEnable(false, false, false, false) -
		//	the pass exists to write stencil and nothing else.
		//	Func, ref, both masks and the ops are programmed per draw: the two
		//	passes over one hull differ in exactly those fields.
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, TRUE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_CW);
		code.set_RS(D3DRS_COLORWRITEENABLE, 0);
		g_accum_mask.state = vkState::Create(code);
		if (!g_accum_mask.state)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", g_accum_mask.dbg);
			return FALSE;
		}
	}
	//	Dumb.ps samples nothing, but the bind still wants a list of this pass's
	//	own: an empty one retires the previous pass's slots instead of leaving
	//	them live under this pipeline.
	xr_delete(g_accum_mask.tex[0]);
	g_accum_mask.tex[0] = xr_new<STextureList>();

	//	The reset draws R4's full-screen quad, so it needs the screen stream
	//	every other stub_notransform_t pass in this file uses.
	if (!r5_screen_geom_ensure())
		return FALSE;
	g_accum_marker_clear.dbg = "r5_accum_marker_clear";
	g_accum_marker_clear.vs = r5_corpus_vs("stub_notransform_t", g_accum_marker_clear.dbg,
	                                       g_accum_marker_clear.table, g_accum_marker_clear.vs);
	if (!g_accum_marker_clear.vs)
		return FALSE;
	g_accum_marker_clear.ps = r5_pp_corpus_compile("dumb", g_accum_marker_clear.table,
	                                               g_accum_marker_clear.dbg);
	if (VK_NULL_HANDLE == g_accum_marker_clear.ps)
		return FALSE;
	{
		//	R4's element-2 state (CBlender_light_occq's case 2): no depth test,
		//	no cull, no colour, stencil ALWAYS with ZERO on every outcome. R4
		//	programs TWO write masks there - 0x7E when o.dx10_msaa is set, 0xFE
		//	otherwise - and R5 pins o.dx10_msaa FALSE (r5_setup_shader_options,
		//	r5_stubs.cpp: no multisample attachment and no per-sample pipeline
		//	variants exist here), so the 0xFE arm is the one being reproduced:
		//	every bit but bit 0 goes to zero, geometry keeps its "this is a
		//	surface" bit and every marker in the buffer is retired. An MSAA
		//	implementation has to follow R4 back to 0x7E, which spares bit 7 as
		//	well. Recorded in the state rather than per draw because R4 records
		//	it in the blender.
		//	Deliberately NO D3DRS_STENCILREF. R4's blender emits none, and
		//	set_States only overwrites the backend's reference when the state
		//	records one - that sentinel is how R5 reproduces R4's "leave the
		//	reference inherited". Recording 0x00 here would instead force the
		//	backend to zero for every later pass whose own blender records no
		//	reference, which is a divergence from R4 rather than a safeguard.
		//	Nothing reads the reference on this path anyway: the compare is
		//	ALWAYS, and the mask pass that runs next sets its own.
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
		code.set_RS(D3DRS_STENCILMASK, 0x00);
		code.set_RS(D3DRS_STENCILWRITEMASK, 0xFE);
		code.set_RS(D3DRS_STENCILFAIL, D3DSTENCILOP_ZERO);
		code.set_RS(D3DRS_STENCILPASS, D3DSTENCILOP_ZERO);
		code.set_RS(D3DRS_STENCILZFAIL, D3DSTENCILOP_ZERO);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_COLORWRITEENABLE, 0);
		g_accum_marker_clear.state = vkState::Create(code);
		if (!g_accum_marker_clear.state)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", g_accum_marker_clear.dbg);
			return FALSE;
		}
	}
	xr_delete(g_accum_marker_clear.tex[0]);
	g_accum_marker_clear.tex[0] = xr_new<STextureList>();
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_smap_begin(u32 cascade)
{
	if (cascade >= R5_SMAP_CASCADES || !rt_smap[cascade])
		return;

	//	Zero colour attachments: the shadow elements write no colour, only depth,
	//	and unbound slots in the set are a validation error unless every shader in
	//	the pipeline also writes no colour. Four explicit nulls is what makes sure
	//	the PSO key carries that count so the pipeline built here matches.
	r5_set_single_RT(nullptr, rt_smap[cascade]->pZRT);
	RenderScopeVK.ClearNextOpen("smap begin", 0.f);
	//	A depth-only pass: the shadow map IS the depth attachment, so it has to
	//	start clear each time this phase opens.
	RenderScopeVK.ClearDepthNextOpen("smap begin");
}

//	The rain twin: same depth-only shape, its own target.
void CRenderTarget::phase_rain_smap_begin()
{
	if (!rt_rain_smap)
		return;
	r5_set_single_RT(nullptr, rt_rain_smap->pZRT);
	RenderScopeVK.ClearNextOpen("rain smap begin", 0.f);
	RenderScopeVK.ClearDepthNextOpen("rain smap begin");
}

//	The spot-light twin: same depth-only shape, called once PER SHADOWED LIGHT
//	(see CRender::render_spot_smap), so the clear-on-open below fires that many
//	times a frame - correct, since the one target is being reused from scratch
//	for a different light's occluders each time. See r5_rendertarget.h's
//	declaration comment for the bucket-cache mechanism and why a bucket switch
//	below is a pointer repoint (plus, spot only, a texture-table rebind) rather
//	than a destroy()+create().
void CRenderTarget::ensure_spot_smap_size(u32 size)
{
	if (!rt_spot_smap)
		return;
	const u32 bucket = r5_smap_bucket_index(size);
	ref_rt& cached = rt_spot_smap_bucket[bucket];
	if (!cached)
	{
		const u32 bsize = s_smap_bucket_sizes[bucket];
		string64 nm;
		xr_sprintf(nm, "$user$spot_smap_%u", bsize);
		cached.create(nm, bsize, bsize, D3DFMT_D32F_LOCKABLE);
		if (!cached)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK targets: spot shadow map bucket %ux%u failed; retaining current %ux%u map",
				bsize, bsize, rt_spot_smap->dwWidth, rt_spot_smap->dwHeight);
			return;
		}
		//	Census: a genuine GPU allocation, not a repoint - see r5.cpp's
		//	own '* VK smap' report (CRender::Render's phase census block)
		//	for why this must read 0 once every bucket a scene actually
		//	uses has been touched once.
		++g_r5_smap_resizes;
	}
	if (rt_spot_smap._get() == cached._get())
		return;
	rt_spot_smap = cached;
	//	Re-point every table entry accum_init/vol_spot_init snapshotted against
	//	the OLD pTexture object the repoint above just replaced: there is no
	//	per-frame per-light rebind of these two tables, so nothing else in this
	//	file refreshes them.
	for (u32 i = 0; i < 2; ++i)
	{
		if (g_accum_sp_shadowed.tex[i] && R5_ACCUM_NO_SLOT != g_accum_sp_shadowed.slot_smap)
		{
			for (auto& kv : *g_accum_sp_shadowed.tex[i])
				if (kv.first == g_accum_sp_shadowed.slot_smap)
					kv.second = rt_spot_smap->pTexture;
		}
		//	g_accum_sp_normal holds its own copy of the same s_smap binding
		//	(accum_init) for R4's SE_L_NORMAL case - repointed identically so
		//	a NORMAL-selected light does not sample the retired texture.
		if (g_accum_sp_normal.tex[i] && R5_ACCUM_NO_SLOT != g_accum_sp_normal.slot_smap)
		{
			for (auto& kv : *g_accum_sp_normal.tex[i])
				if (kv.first == g_accum_sp_normal.slot_smap)
					kv.second = rt_spot_smap->pTexture;
		}
		if (g_vol_spot_tex[i])
		{
			for (auto& kv : *g_vol_spot_tex[i])
				if (kv.first == g_vol_spot_smap_slot)
					kv.second = rt_spot_smap->pTexture;
		}
		if (g_vol_lv_tex[i])
		{
			for (auto& kv : *g_vol_lv_tex[i])
				if (kv.first == g_vol_lv_smap_slot)
					kv.second = rt_spot_smap->pTexture;
		}
	}
}

//	Same mechanism, per rt_point_smap[face]'s own rt_point_smap_bucket
//	[face][] cache (one independent set of four buckets PER FACE, since up
//	to six different-sized point-light faces can each want a different
//	bucket within the same frame) - see r5_rendertarget.h's own comment
//	for why no texture-table re-point is needed here.
void CRenderTarget::ensure_point_smap_size(u32 face, u32 size)
{
	if (face >= 6 || !rt_point_smap[face])
		return;
	const u32 bucket = r5_smap_bucket_index(size);
	ref_rt& cached = rt_point_smap_bucket[face][bucket];
	if (!cached)
	{
		const u32 bsize = s_smap_bucket_sizes[bucket];
		string64 nm;
		xr_sprintf(nm, "$user$point_smap_%u_%u", face, bsize);
		cached.create(nm, bsize, bsize, D3DFMT_D32F_LOCKABLE);
		if (!cached)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK targets: point shadow map[%u] bucket %ux%u failed; retaining current %ux%u map",
				face, bsize, bsize, rt_point_smap[face]->dwWidth, rt_point_smap[face]->dwHeight);
			return;
		}
		++g_r5_smap_resizes;
	}
	if (rt_point_smap[face]._get() != cached._get())
		rt_point_smap[face] = cached;
}

void CRenderTarget::phase_spot_smap_begin()
{
	if (!rt_spot_smap)
		return;
	r5_set_single_RT(nullptr, rt_spot_smap->pZRT);
	//	DEPTH clear only. This scope binds NO colour attachment, and an armed
	//	colour clear must never reach the next scope that has one: that is
	//	phase_accumulate reopening rt_Accumulator the moment render_spot_smap
	//	returns, and a clear there would wipe every light accumulated so far
	//	(an almost entirely black frame with only forward-drawn particles left).
	//	VK_RenderScope::Set drops every armed latch at a non-null open, so the
	//	open below consumes nothing but this depth clear.
	RenderScopeVK.ClearDepthNextOpen("spot smap begin");
}

//	Point twin of phase_spot_smap_begin above - same depth-only, clear-every-
//	call shape, same reason (an armed colour clear must not survive into
//	rt_Accumulator's reopen). 'face' is a face index 0..5 into rt_point_smap[]
//	- opens once per face per shadowing point light this frame (rt_point_smap's
//	own comment), not once per face of a single frame-wide owner.
void CRenderTarget::phase_point_smap_begin(u32 face)
{
	if (face >= 6 || !rt_point_smap[face])
		return;
	r5_set_single_RT(nullptr, rt_point_smap[face]->pZRT);
	RenderScopeVK.ClearDepthNextOpen("point smap begin");
}

//	dxdebug diagnostic for the black-shadowed-light failure: this file's spot
//	path (g_AccumSpotPS::spot_shadow, CRender::build_spot_xform,
//	render_spot_smap) matches the KNOWN-GOOD sun path (build_sun_xform,
//	render_scene_smap) structurally - same perspective-vs-ortho shape both
//	derived from build_camera_dir + mul(P,V), identical suv = sc.xy*(0.5,-0.5)+0.5
//	and zref = sc.z-bias math, identical SamplerComparisonState recipe
//	(LINEAR/CLAMP/COMPARISONFUNC LESS_EQUAL, composite_init vs accum_init),
//	identical ClearDepthNextOpen/LOAD scope handling. What static reading cannot
//	settle is whether the depth map actually HOLDS what the accumulate pass's
//	compare expects at runtime. This probes a point 0.3m in front of the light
//	along its own axis - too close to the fixture for any real static occluder to
//	sit between it and the light, so a healthy map/compare pair MUST read LIT
//	there. Twin of r5_exposure_readback just above: same tick-latency buffered
//	copy, same reason (no fence stall, honest layout bookkeeping via
//	RenderScopeVK::End). 2 slots: [0] near-field (0.3m from the light), [1]
//	far-field (85% of the light's range). Perspective shadow maps store depth
//	non-linearly, so the flat post-divide bias the compare applies protects near
//	and far unevenly - probing both ends is how a range-dependent bias problem
//	(one slot LIT, the other OCCLUDED) is told apart from a wholesale UV/axis
//	convention bug (both slots wrong the same way).
static VkBuffer s_spot_probe_buf = VK_NULL_HANDLE;
static VmaAllocation s_spot_probe_alloc = VK_NULL_HANDLE;
static void* s_spot_probe_map = nullptr;
static BOOL s_spot_probe_primed[2] = {FALSE, FALSE};
static float s_spot_probe_zref[2] = {0.f, 0.f};
static float s_spot_probe_suv_x[2] = {0.f, 0.f}, s_spot_probe_suv_y[2] = {0.f, 0.f};
//	Identity of whichever light's copy is CURRENTLY in flight for this slot -
//	saved when the copy is queued below, printed one call later alongside
//	'stored' (see the primed report's comment): the throttle that gates calls
//	to this function is shared across every shadowed light in the scene, so
//	without this the "stored-depth" printed here could silently be describing
//	a different light than the one named in the same line.
static Fvector s_spot_probe_light_pos[2];
static u32 s_spot_probe_light_ordinal[2] = {0, 0};
static u32 s_spot_probe_casters_considered[2] = {0, 0}, s_spot_probe_casters_drawn[2] = {0, 0};

void r5_spot_shadow_probe_shutdown()
{
	if (s_spot_probe_buf)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, s_spot_probe_buf, s_spot_probe_alloc);
		s_spot_probe_buf = VK_NULL_HANDLE;
		s_spot_probe_alloc = VK_NULL_HANDLE;
		s_spot_probe_map = nullptr;
		s_spot_probe_primed[0] = s_spot_probe_primed[1] = FALSE;
	}
}

//	Smap_px is rt_spot_smap's own size, passed by the caller rather than
//	hardcoded here. slot = near-field probe (0.3m from the light), 1 = far-field
//	(85% of L->get_range()). Call once per slot per light; each slot keeps its
//	own readback state so the two don't clobber each other's 1-tick-latency copy.
//	light_ordinal/casters_considered/casters_drawn: this light's own place in
//	THIS frame's shadow census (n_smap_rendered so far, and the c/d locals
//	render_spot_smap just filled in for it) - the caller's frame-wide totals
//	(n_smap_considered/n_smap_draws) sum every shadowed light, so pairing those
//	with a single probed light's result would compare two different lights'
//	data. WHOLE-MAP statistics for the light that just rendered, as opposed to
//	the two fixed texels r5_spot_shadow_probe samples. Two texels cannot
//	distinguish "the map is fine" from "the map is a wall of near depth", and
//	that distinction is the whole question when a light intermittently
//	contributes nothing: a map filled with geometry close to the light shadows
//	everything the light would otherwise reach, which reads on screen as the
//	light vanishing for a frame rather than as a shadow moving. Recorded at the
//	same call site as the probe, so it captures the map of the light that just
//	rendered it - NOT whatever the last shadowed light of the frame left
//	behind, which is all a composite-time read (the mode-14 visualiser) can
//	ever show. One tick of latency and one 1 MB host copy a second, -dxdebug
//	only.
static VkBuffer s_smap_stat_buf = VK_NULL_HANDLE;
static VmaAllocation s_smap_stat_alloc = VK_NULL_HANDLE;
static void* s_smap_stat_map = nullptr;
static BOOL s_smap_stat_primed = FALSE;
static u32 s_smap_stat_px = 0;
static Fvector s_smap_stat_light_pos = {0.f, 0.f, 0.f};
static u32 s_smap_stat_ordinal = 0, s_smap_stat_drawn = 0;

void r5_spot_map_stats_shutdown()
{
	if (s_smap_stat_buf)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, s_smap_stat_buf, s_smap_stat_alloc);
		s_smap_stat_buf = VK_NULL_HANDLE;
		s_smap_stat_alloc = VK_NULL_HANDLE;
		s_smap_stat_map = nullptr;
		s_smap_stat_primed = FALSE;
	}
}

static void r5_spot_map_stats(CLight_R5* L, VkImage smap_img, VkImageAspectFlags smap_aspect, u32 smap_px,
                              u32 light_ordinal, u32 casters_drawn)
{
	//	Fixed at the largest bucket (s_smap_bucket_sizes[3] == SMAP_adapt_max
	//	== 1536, defined earlier in this file) rather than sized to whichever
	//	smap_px the FIRST call happened to see: the bucket cache
	//	(ensure_spot_smap_size's own comment) makes smap_px legitimately vary call
	//	to call, so a first-call-sized buffer guarded by `s_smap_stat_px !=
	//	smap_px -> return` would disable this instrument whenever a light's
	//	bucket differed from the first-ever call's. The buffer is always big
	//	enough for any bucket; only the COPY REGION below varies with the real
	//	smap_px, so no per-call size guard is needed at all.
	if (VK_NULL_HANDLE == smap_img || !smap_px || smap_px > s_smap_bucket_sizes[3])
		return;
	if (!s_smap_stat_buf)
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = VkDeviceSize(s_smap_bucket_sizes[3]) * s_smap_bucket_sizes[3] * 4;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci{};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info{};
		if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &s_smap_stat_buf, &s_smap_stat_alloc, &info))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK spot map stats: readback buffer creation failed, instrument disabled");
			s_smap_stat_buf = VK_NULL_HANDLE;
			return;
		}
		s_smap_stat_map = info.pMappedData;
	}

	//	Previous tick's copy, described by s_smap_stat_px - ITS OWN size
	//	(set at the tail of this function below), not this call's smap_px:
	//	the light that queued last tick's copy may have used a different
	//	bucket than the light making THIS call.
	if (s_smap_stat_primed && s_smap_stat_map)
	{
		const float* d = (const float*)s_smap_stat_map;
		const u32 n = s_smap_stat_px * s_smap_stat_px;
		u32 empty = 0, near_q = 0;
		float dmin = 1.f, sum = 0.f;
		for (u32 i = 0; i < n; ++i)
		{
			const float v = d[i];
			sum += v;
			if (v >= 1.f)
				++empty;
			else
			{
				if (v < dmin)
					dmin = v;
				//	Below ~0.98 NDC on this frustum is roughly the nearest fifth
				//	of the light's range - a caster that close, over a large
				//	share of the map, is what blacks the light out.
				if (v < 0.98f)
					++near_q;
			}
		}
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot map: light @ (%.2f %.2f %.2f) slot #%u, %u casters drawn | empty %.1f%% | "
		    "near(<0.98) %.1f%% | min %.5f | mean %.5f",
		    s_smap_stat_light_pos.x, s_smap_stat_light_pos.y, s_smap_stat_light_pos.z, s_smap_stat_ordinal,
		    s_smap_stat_drawn, 100.f * float(empty) / float(n), 100.f * float(near_q) / float(n), dmin,
		    sum / float(n));
	}

	VkCommandBuffer cmd = FrameLoopVK.frames[FrameLoopVK.frame_index].cmd;
	if (VK_NULL_HANDLE == cmd)
		return;
	if (RenderScopeVK.IsOpen())
		RenderScopeVK.End(cmd);

	//	Barrier subresourceRange must name every aspect the image has
	//	(VUID-VkImageMemoryBarrier2-image-03320): DEPTH|STENCIL when the map
	//	fell back to a combined format, DEPTH alone for D32_SFLOAT - the caller
	//	passes the real one. Only depth is read back below either way.
	r5_readback_barrier(cmd, smap_img, smap_aspect, TRUE);

	VkBufferImageCopy region{};
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	region.imageExtent = {smap_px, smap_px, 1};
	vkCmdCopyImageToBuffer(cmd, smap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_smap_stat_buf, 1, &region);

	r5_readback_barrier(cmd, smap_img, smap_aspect, FALSE);

	s_smap_stat_px = smap_px;
	s_smap_stat_light_pos = L->get_position();
	s_smap_stat_ordinal = light_ordinal;
	s_smap_stat_drawn = casters_drawn;
	s_smap_stat_primed = TRUE;
}

static void r5_spot_shadow_probe(CLight_R5* L, const Fmatrix& light_vp, VkImage smap_img,
                                  VkImageAspectFlags smap_aspect, u32 smap_px, u32 slot,
                                  u32 light_ordinal, u32 casters_considered, u32 casters_drawn)
{
	if (VK_NULL_HANDLE == smap_img || !smap_px || slot > 1)
		return;
	if (!s_spot_probe_buf)
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = 8; // 2 slots * 4 bytes (R32F texel)
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci{};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info{};
		if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &s_spot_probe_buf, &s_spot_probe_alloc, &info))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK spot shadow probe: readback buffer creation failed, instrument disabled");
			s_spot_probe_buf = VK_NULL_HANDLE;
			return;
		}
		s_spot_probe_map = info.pMappedData;
	}

	//	Previous tick's copy first, against THIS tick's freshly computed
	//	suv/zref - the probe point is fixed relative to the light (0.3m along
	//	its axis), so one frame of drift is sub-millimetre unless the light
	//	itself is moving fast.
	if (s_spot_probe_primed[slot] && s_spot_probe_map)
	{
		const float stored = ((const float*)s_spot_probe_map)[slot];
		//	Identity/counts here are the light that QUEUED this copy last
		//	call (saved below when primed was set), not necessarily the L
		//	passed in THIS call - the GPU copy has a tick of latency, so
		//	'stored' is always reporting on the previous invocation's light.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot shadow probe[%s]: light @ (%.2f %.2f %.2f), render order #%u this frame, "
		    "casters considered=%u drawn=%u: suv %.4f %.4f zref %.5f stored-depth %.5f -> %s",
		    slot ? "far" : "near", s_spot_probe_light_pos[slot].x, s_spot_probe_light_pos[slot].y,
		    s_spot_probe_light_pos[slot].z, s_spot_probe_light_ordinal[slot],
		    s_spot_probe_casters_considered[slot], s_spot_probe_casters_drawn[slot], s_spot_probe_suv_x[slot],
		    s_spot_probe_suv_y[slot], s_spot_probe_zref[slot], stored,
		    (s_spot_probe_zref[slot] <= stored) ? "LIT (compare passes)" : "OCCLUDED (compare fails)");
	}

	//	CPU twin of spot_shadow()'s own math (g_AccumSpotPS, this file):
	//	Fmatrix::transform(Fvector4&, const Fvector4&) is the row-vector dest =
	//	v*M form CFrustum::CreateFromMatrix already relies on to match what
	//	these same xform matrices produce on the GPU - not re-derived by hand
	//	here for exactly that reason. zref below mirrors R5_SPOT_SHADOW_FN's
	//	zref exactly (ps_r2_ls_depth_scale/_bias, R4's own cvars) - this is the
	//	RAW hard-compare margin at the probed texel, the same number the
	//	shader's single SampleCmpLevelZero tap would test; it does NOT simulate
	//	R4's blocker-search early-out, which can still report the shader's
	//	actual per-pixel result as LIT even when this raw margin alone reads
	//	OCCLUDED.
	const float dist = slot ? _max(L->get_range(), 1.f) * 0.85f : 0.3f;
	Fvector wp;
	wp.mad(L->get_position(), L->get_direction(), dist);
	Fvector4 wp4, clip;
	wp4.set(wp.x, wp.y, wp.z, 1.f);
	light_vp.transform(clip, wp4);
	if (clip.w <= 0.f)
	{
		s_spot_probe_primed[slot] = FALSE;
		return;
	}
	const float scz = clip.z / clip.w;
	s_spot_probe_suv_x[slot] = (clip.x / clip.w) * 0.5f + 0.5f;
	s_spot_probe_suv_y[slot] = (clip.y / clip.w) * -0.5f + 0.5f;
	s_spot_probe_zref[slot] = scz * ps_r2_ls_depth_scale + ps_r2_ls_depth_bias;

	if (s_spot_probe_suv_x[slot] < 0.f || s_spot_probe_suv_x[slot] > 1.f ||
	    s_spot_probe_suv_y[slot] < 0.f || s_spot_probe_suv_y[slot] > 1.f || scz < 0.f || scz > 1.f)
	{
		//	Same fall-through spot_shadow() itself takes - report it rather than
		//	sampling garbage, since it means the probe point (and by
		//	construction, everything near the light) isn't even landing in the
		//	map's own frustum: a build_spot_xform/render_spot_smap mismatch,
		//	not a compare-direction problem.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot shadow probe[%s]: light @ (%.2f %.2f %.2f), render order #%u this frame, "
		    "probe point outside light frustum (suv %.4f %.4f sc.z %.4f) - shadow map framing itself is "
		    "suspect, not just the compare",
		    slot ? "far" : "near", L->get_position().x, L->get_position().y, L->get_position().z, light_ordinal,
		    s_spot_probe_suv_x[slot], s_spot_probe_suv_y[slot], scz);
		s_spot_probe_primed[slot] = FALSE;
		return;
	}

	VkCommandBuffer cmd = FrameLoopVK.frames[FrameLoopVK.frame_index].cmd;
	if (VK_NULL_HANDLE == cmd)
	{
		s_spot_probe_primed[slot] = FALSE;
		return;
	}
	if (RenderScopeVK.IsOpen())
		RenderScopeVK.End(cmd);

	//	Barrier subresourceRange must name every aspect the image has
	//	(VUID-VkImageMemoryBarrier2-image-03320) - see r5_spot_map_stats. Only
	//	depth is read back below either way.
	r5_readback_barrier(cmd, smap_img, smap_aspect, TRUE);

	VkBufferImageCopy region{};
	region.bufferOffset = slot * 4;
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	const u32 px = clampr(u32(s_spot_probe_suv_x[slot] * float(smap_px)), 0u, smap_px - 1);
	const u32 py = clampr(u32(s_spot_probe_suv_y[slot] * float(smap_px)), 0u, smap_px - 1);
	region.imageOffset = {int32_t(px), int32_t(py), 0};
	region.imageExtent = {1, 1, 1};
	vkCmdCopyImageToBuffer(cmd, smap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_spot_probe_buf, 1, &region);

	r5_readback_barrier(cmd, smap_img, smap_aspect, FALSE);

	//	Save who this copy belongs to - read back and printed one call from
	//	now, alongside 'stored' (see the primed report above).
	s_spot_probe_light_pos[slot] = L->get_position();
	s_spot_probe_light_ordinal[slot] = light_ordinal;
	s_spot_probe_casters_considered[slot] = casters_considered;
	s_spot_probe_casters_drawn[slot] = casters_drawn;
	s_spot_probe_primed[slot] = TRUE;
}

//	First writer of rt_vol_spot this frame clears it; later writers load. The
//	scope is opened here (with the caller's depth attachment, so the writer's
//	own bind reuses it) because the clear is a load op that only happens when
//	the scope opens.
void CRenderTarget::ensure_vol_spot_ready_for_write(ID3DDepthStencilView* zb)
{
	if (m_vol_spot_written_this_frame)
		return;
	m_vol_spot_written_this_frame = TRUE;
	r5_set_single_RT(rt_vol_spot->pRT, zb);
	RenderScopeVK.ClearNextOpen("vol spot", 0.f);
	RCache.set_RT_apply();
}

//	The shadow and lighting constants derived from the CAMERA and the SUN
//	rather than from the weather, uploaded for whichever consumer declares
//	them. Called from phase_composite.
//	Call it AFTER the caller's own set_Constants: RCache.set_c(LPCSTR,...)
//	resolves the name against the CURRENTLY BOUND table (R_Backend.h) and
//	silently writes nothing - or writes the wrong pass's block - when no table
//	or the previous pass's table is bound.
//	Smap_size (the near cascade's edge, the one the single texel constants
//	below describe) and the cascade targets are passed rather than reached for
//	through RImplementation.Target because the call site is a CRenderTarget
//	member holding them already, and a free function keeps the block out of
//	the header.
void r5_set_scene_shadow_constants(u32 smap_size, ref_rt* smap, BOOL minmax_generated)
{
	//	Unconditional: fog rebuilds the view ray from this to get the radial
	//	distance, so it is not only the shadow path that needs it.
	RCache.set_c("c_proj", 1.f / Device.mProject._11, 1.f / Device.mProject._22, 0.f, 0.f);
	//	Unconditional: the ambient rotates the G-buffer normal into world space to
	//	sample the sky cubes, so this is needed on every path, not just shadows.
	Fmatrix inv_view;
	inv_view.invert(Device.mView);
	RCache.set_c("m_inv_view", inv_view);
	//	Always send a matrix for every cascade even when it drew nothing.
	//	The shader walks all three unconditionally; skipping a matrix
	//	leaves the previous frame's value live in the buffer, which can
	//	land the pixel in [0,1] UV and select the cascade anyway - then
	//	sample the ClearNextOpen(0.f) depth and produce fully-black shadow,
	//	never falling through. An all-zero matrix produces sp.w == 0, which
	//	fails the sp.w > 0 gate. The mask still controls bias + s_smap.
	Fmatrix zero;
	ZeroMemory(&zero, sizeof(zero));
	const u32 smask = RImplementation.m_smap_active_mask;
	//	m_shadow/1/2 read m_sun_compare_xform, NOT m_sun_xform -
	//	the receiver-side depth remap + tsm-bias (build_sun_xform, r5.cpp) live
	//	only on the compare copy, exactly where R4 keeps them (accum_direct's
	//	own m_shadow, never the raw combine render_scene_smap rasterizes
	//	rt_smap with).
	RCache.set_c("m_shadow",
	    (smap[0] && (smask & (1 << 0)))
	        ? RImplementation.m_sun_compare_xform[0] : zero);
	RCache.set_c("m_shadow1",
	    (smap[1] && (smask & (1 << 1)))
	        ? RImplementation.m_sun_compare_xform[1] : zero);
	RCache.set_c("m_shadow2",
	    (smap[2] && (smask & (1 << 2)))
	        ? RImplementation.m_sun_compare_xform[2] : zero);
	//	R4's far-cascade edge fade reads view_shadow_proj, built by
	//	transform_dir-ing the VIEW-space forward (0,0,1) through the SAME
	//	m_shadow the pixel shader samples with - and R4's m_shadow has its UV
	//	bake (m_TexelAdjust's 0.5/-0.5 diagonal) folded in, so transform_dir
	//	(translation-stripped) still carries that scale. R5's m_shadow2 has NO
	//	such bake - scene_shadow's own suv = sc.xy * float2(0.5, -0.5) + 0.5
	//	does it in the shader - so the same 0.5/-0.5 is applied here
	//	explicitly, on the WORLD-space forward (R5's wp is world-space, not
	//	R4's view-space; m_shadow2 maps world -> light-clip, unlike R4's view
	//	-> light-clip), to land in the linear space scene_shadow's tc_f (built
	//	from suv) lives in. Reads m_sun_compare_xform too for consistency with
	//	the m_shadow2 bound above, though its Z-only remap cannot change the
	//	X/Y this extracts ('s depth_remap scales the Z COLUMN alone).
	float fade_x = 0.f, fade_y = 0.f;
	if (smap[2] && (smask & (1 << 2)))
	{
		Fvector3 view_dir_shadow;
		RImplementation.m_sun_compare_xform[2].transform_dir(view_dir_shadow, Device.vCameraDirection);
		const float vx = view_dir_shadow.x * 0.5f;
		const float vy = view_dir_shadow.y * -0.5f;
		const float len = _sqrt(vx * vx + vy * vy);
		if (len > EPS_S)
		{
			fade_x = vx / len;
			fade_y = vy / len;
		}
	}
	RCache.set_c("c_shadow_fade", fade_x, fade_y, 0.f, 0.f);
	//	Set unconditionally, ahead of the smask early-return just below - this
	//	file's own stale-ring discipline (see the comment on L_sun_color's
	//	disabled path in phase_composite): a skipped set_c leaves the PREVIOUS
	//	pass's value live in the ring, not a neutral 0. minmax_generated is
	//	FALSE whenever rt_smap_minmax does not exist or this frame's mode
	//	resolved off, so scene_shadow()'s cheap_reject gate reads 0.0 and takes
	//	the original 4-tap path in both of those cases.
	RCache.set_c("c_minmax", minmax_generated ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (!smask)
	{
		RCache.set_c("c_shadow", 0.f, 0.f, 0.f, 0.f);
		return;
	}
	//	.z is the sun shadow jitter radius: R4's own `scale` constant from
	//	r3/shadow.h's sun shadow test, 0.7/SMAP_size - NOT shadow_hw's
	//	unrelated 0.6 KERNEL (a different R4 function, which this renderer
	//	never used). Passed as a constant because the embedded composite never
	//	sees the game's SMAP_size define.
	//	.w is shadow.h's SMAP_size/4.0 jitter-texture tiling factor, same
	//	reason - see the shadow lookup's own jitter coordinate.
	const float smap_texel = smap_size ? (0.7f / float(smap_size)) : 0.f;
	const float smap_jitter_tile = smap_size ? (float(smap_size) / 4.f) : 0.f;
	RCache.set_c("c_shadow", 1.f, 0.0015f, smap_texel, smap_jitter_tile);
	//	Per-cascade depth bias, derived from R4's. R4 (R_sun.cpp init_cacades):
	//	cascade.bias = size * -2.5e-6, with size = ps_ssfx_shadow_cascades (20/40/160
	//	by default) - and THAT value is what accum_direct_cascade receives directly,
	//	already in the cascade's own normalised ortho-depth units (R4 never divides
	//	it by anything else). `sf[c]` (m_smap_far) IS R4's own `dist + size` exactly,
	//	dist being the light's fixed 500 m pull-back (GetSunPosition), so this
	//	expression's `(500+size)/sf[c]` term cancels to ~1 (dist is within float
	//	precision of the literal 500 below) and `bias(c)` converges on R4's own
	//	`size * 2.5e-6` bit-for-bit. It is kept as this expression rather than
	//	collapsed to that literal so moving -ssfx_shadow_cascades or
	//	GetSunPosition's pull-back constant still moves both renderers together. A
	//	bias that is too large detaches contact shadows from their casters -
	//	peter-panning under trees and fence posts, worst in the near cascade.
	const float* sf = RImplementation.m_smap_far;
	const float* sr = RImplementation.m_smap_radius;
	auto bias = [&](u32 c) -> float
	{
		const float size = 2.f * sr[c];               // R4's `size`, R5 stores the radius
		return size * 2.5e-6f * (500.f + size) / _max(sf[c], 1.f);
	};
	//	.w is shadow.h's k = 0.5/SMAP_size half-texel offset the jitter taps add
	//	on top of the base coordinate - see the shadow lookup's own tap offsets.
	const float smap_half_texel = smap_size ? (0.5f / float(smap_size)) : 0.f;
	RCache.set_c("c_shadow_bias", bias(0), bias(1), bias(2), smap_half_texel);
}

//////////////////////////////////////////////////////////////////////////

//////////////////////////////////////////////////////////////////////////
//	Stands up the mounted R4 accumulation pipelines, including reflected/GI.
//	Called lazily on the first frame that asks for accumulation; idempotent.
BOOL CRenderTarget::accum_init()
{
	if (m_accum_ready)
		return TRUE;

	if (!rt_Accumulator)
		return FALSE;

	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted light-volume vertex shader draws real hulls, so without
	//	these buffers there is nothing to draw at all: a hard requirement, not
	//	a degrade.
	if (!r5_light_volume_geom_ensure())
		return FALSE;

	//	The four elements R4 selects between, and the mounted logical name each
	//	one resolves to. R4 keys the choice on light type and whether that
	//	light is shadowing this frame; the draw sites below must reproduce that
	//	choice exactly, because these are four independent compiles and no two
	//	of them agree on a slot layout.
	//
	//	Every shadowing spot here is R4's FULLSIZE case by construction: R4
	//	takes it whenever a light's shadow tile IS the whole map, and this
	//	renderer gives each light a full dedicated target used serially rather
	//	than a tile in an atlas. The sub-rect lightmap transform that the
	//	NORMAL element exists to apply therefore has nothing to correct, and
	//	the fullsize element's cookie projection is already the right matrix.
	//
	//	The translucent element is deliberately not compiled: R4 selects it on
	//	a per-light flag produced by its forward-shadow capture, and this
	//	renderer's light type carries no such distinction.
	if (!r5_accum_pass_compile(g_accum_pt_unshadowed, "accum_omni_unshadowed_nomsaa",
	                           "r5_accum_point_unshadowed"))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_pt_shadowed, "accum_omni_normal_nomsaa",
	                           "r5_accum_point_shadowed", true))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_pt_transluent, "accum_omni_transluent_nomsaa",
	                           "r5_accum_point_transluent", true))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_unshadowed, "accum_spot_unshadowed_nomsaa",
	                           "r5_accum_spot_unshadowed"))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_shadowed, "accum_spot_fullsize_nomsaa",
	                           "r5_accum_spot_shadowed", true))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_normal, "accum_spot_normal_nomsaa",
	                           "r5_accum_spot_normal", true))
		return FALSE;

		// Compile the mounted reflected element as an independent VS/PS reflection pair.
	if (!r5_accum_pass_compile(g_accum_reflected, "accum_indirect_nomsaa", "r5_accum_reflected"))
		return FALSE;

	//	R4's stencil volume mask and its marker reset, the two elements that
	//	confine every local light below. Required: without them a light shades
	//	whatever its hull rasterises.
	if (!r5_accum_mask_init())
		return FALSE;

	//	One recipe, but a SEPARATE state object per pass: sampler slots come out
	//	of each element's own reflection and two elements do not agree on them.
	//
	//	Back-face culling is required, not cosmetic. Rasterising the BACK faces
	//	of a light hull keeps the draw alive when the camera sits inside the
	//	volume and the front faces would be clipped away by the near plane;
	//	culling nothing would rasterise both hull sheets and shade every
	//	covered pixel twice.
	//
	//	Depth TEST off and depth never written, exactly R4's accumulation
	//	elements (blender_light_point / blender_light_spot record ztest FALSE,
	//	zwrite FALSE). What confines the light is not the hull's rasterisation
	//	but the STENCIL marker r5_accum_mask_volume wrote over the receivers
	//	lying between the hull's two surfaces; the draw site programs the EQUAL
	//	test against that marker AFTER this state is bound, which is why the
	//	recorded state leaves the stencil test off - a draw that never gates
	//	falls back to hull coverage rather than to an uninitialised stencil
	//	program.
	//
	//	Additive on RGB *and* alpha. The mounted bodies return alpha 0, so
	//	summing alpha adds zeros; it is set explicitly because this API's
	//	default is ONE/ZERO, which would make the accumulator's alpha mean
	//	"last light drawn" instead of a sum. `dest` exists for the one element
	//	whose destination factor depends on the accumulator's own format.
	//
	//	Each sampler is programmed only when THIS element's reflection carries
	//	it: a declaration no reachable path samples is dropped by the compiler,
	//	so a comparison sampler is legitimately absent from an unshadowed
	//	element and a cookie sampler from a point one.
	auto build_state = [](R5AccumPass& pass, D3DBLEND dest = D3DBLEND_ONE) -> BOOL
	{
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_CW);
		code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLEND, dest);
		code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);

		struct SampSpec { LPCSTR name; u32 filter; u32 mip; u32 addr; };
		static const SampSpec bank[] = {
			{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
			{"smp_base", D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
			//	R4's recorded semantics for this name: point min/mag and NO
			//	mip filter, wrapped because the table tiles across the screen.
			//	The noise is a sample table, not an image - filtering it
			//	blends unrelated offset pairs into one tap.
			{"smp_jitter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_WRAP},
		};
		for (const SampSpec& s : bank)
		{
			const R_constant* c = pass.table.get(s.name);
			if (!c)
				continue;
			const u32 slot = u32(c->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, s.filter);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.filter);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, s.addr);
		}
		//	Smp_material is deliberately NOT in the bank above: that loop
		//	programs all three address modes from one field, and this sampler's
		//	W must wrap while its U and V clamp.
		r5_prog_smp_material(pass.table, code);
		//	Shadow.h's SamplerComparisonState - the same four-call recipe
		//	composite_init programs for the sun cascades.
		if (const R_constant* c = pass.table.get("smp_smap"))
		{
			const u32 slot = u32(c->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
		}
		pass.state = vkState::Create(code);
		if (!pass.state)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", pass.dbg);
		return nullptr != pass.state;
	};

	//	The G-buffer pair every element samples through gbuffer_load_data,
	//	plus the per-element optional slots. bind_req fails the init when a
	//	name the element provably samples is missing - that means the compiled
	//	body is not the one this code was written against. bind_opt records
	//	the slot only when present.
	auto bind_req = [](R5AccumPass& pass, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: '%s' missing from %s reflection", name, pass.dbg);
			return FALSE;
		}
		for (STextureList* list : pass.tex)
			list->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	auto bind_opt = [](R5AccumPass& pass, LPCSTR name, const ref_texture& tex, u32& out_slot)
	{
		R_constant* C = pass.table.get(name);
		if (!C)
			return;
		out_slot = u32(C->samp.index);
		for (STextureList* list : pass.tex)
			list->push_back(std::make_pair(out_slot, tex));
	};

	//	rt_ssfx_sss_tmp only exists when o.ssfx_sss; the placeholder's content
	//	is irrelevant because sss_id stays -1 for every light whenever the
	//	producer never ran, and Vulkan only requires SOME valid binding for a
	//	statically-referenced slot.
	const ref_texture& sss_tex = rt_ssfx_sss_tmp ? rt_ssfx_sss_tmp->pTexture : rt_Position->pTexture;
	u32 sink = R5_ACCUM_NO_SLOT;
	//	The material LUT is a volume created on reflection demand: a closure
	//	whose lighting model does not sample the table declares no slot and
	//	must not pay for it. Asked once, ahead of the per-element binds, so
	//	every element that does declare it gets the same image. NOT a gate:
	//	the helper logs its own failure and every bind below is guarded on
	//	g_material_lut, so a LUT that cannot be created costs the material
	//	response - the slot falls to the black stand-in - and never costs
	//	every local light in the level. Same decision sun_accum_init makes
	//	for the same resource.
	if (g_accum_pt_unshadowed.table.get("s_material") ||
	    g_accum_pt_shadowed.table.get("s_material") ||
	    g_accum_pt_transluent.table.get("s_material") ||
	    g_accum_sp_unshadowed.table.get("s_material") ||
	    g_accum_sp_shadowed.table.get("s_material") ||
	    g_accum_sp_normal.table.get("s_material") ||
	    g_accum_reflected.table.get("s_material"))
		r5_material_lut_ensure();
	//	R4's noise table, which jitter(C) binds into every shadowed point and
	//	spot element. Built before the binds below so a closure declaring a
	//	jitter slot has real content for it; a failure costs jitter quality,
	//	not the light, so the result is not a gate.
	r5_ssao_jitter_ensure();
	for (R5AccumPass* p : {&g_accum_pt_unshadowed, &g_accum_pt_shadowed, &g_accum_pt_transluent,
	                       &g_accum_sp_unshadowed, &g_accum_sp_shadowed, &g_accum_sp_normal})
	{
		R5AccumPass& pass = *p;
		pass.tex[0] = xr_new<STextureList>();
		pass.tex[1] = xr_new<STextureList>();
		//	Safe to read rt_Color here: phase_accumulate renders into
		//	rt_Accumulator, so the G-buffer is a plain shader resource for the
		//	whole pass.
		if (!bind_req(pass, "s_position", rt_Position) || !bind_req(pass, "s_diffuse", rt_Color))
			return FALSE;
		if (!build_state(pass))
			return FALSE;
		//	s_lmap - the projected spot cookie (USE_LMAP). Placeholder now,
		//	repointed per light by phase_accumulate. Absent from the point
		//	elements, which carry no USE_LMAP.
		bind_opt(pass, "s_lmap", rt_Position->pTexture, pass.slot_lmap);
		//	s_ssfx_sss - SSFX_SSS's per-light mask atlas, R4's own
		//	r2_RT_ssfx_sss_tmp under the same name (blender_light_point.cpp /
		//	blender_light_spot.cpp).
		bind_opt(pass, "s_ssfx_sss", sss_tex, sink);
		//	s_material - R4 registers its material LUT on every accumulation
		//	element. Bound only when this element's own closure reflects the
		//	name; the LUT itself was created on that same demand above.
		if (g_material_lut)
			bind_opt(pass, "s_material", g_material_lut, sink);
		//	The whole numbered table plus the mipped slot, exactly R4's
		//	jitter(C) registration list. Which of them a body samples depends
		//	on the include closure the VFS resolved, so each is bound only
		//	when this element reflects it - and only when the table itself
		//	exists, because an empty reference would bind the black stand-in
		//	under a name the shader believes carries real offsets.
		for (u32 j = 0; j < TEX_jitter_count; ++j)
		{
			if (!g_ssao_jitter[j])
				continue;
			string32 jname;
			xr_sprintf(jname, sizeof(jname), "jitter%u", j);
			bind_opt(pass, jname, g_ssao_jitter[j], sink);
		}
		if (g_ssao_jitter_mipped)
			bind_opt(pass, "jitterMipped", g_ssao_jitter_mipped, sink);
	}

	//	s_smap - shadow.h's depth map, one target per light on R5 (no atlas).
	//	Spot reads rt_spot_smap; a point light's per-face draw reads
	//	rt_point_smap[face], so face 0 goes in as the placeholder and
	//	phase_accumulate repoints it per face. Absent from the unshadowed
	//	elements by construction, so only the shadowed pair is queried, and a
	//	miss there degrades that light type to unshadowed rather than failing
	//	the frame.
	if (rt_spot_smap)
	{
		bind_opt(g_accum_sp_shadowed, "s_smap", rt_spot_smap->pTexture,
		         g_accum_sp_shadowed.slot_smap);
		bind_opt(g_accum_sp_normal, "s_smap", rt_spot_smap->pTexture,
		         g_accum_sp_normal.slot_smap);
		m_spot_smap_ok = (R5_ACCUM_NO_SLOT != g_accum_sp_shadowed.slot_smap) &&
		                 (R5_ACCUM_NO_SLOT != g_accum_sp_normal.slot_smap);
		if (!m_spot_smap_ok)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: 's_smap' missing from the shadowed spot reflection, spot lights stay unshadowed");
	}
	else
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK accum: spot shadow target unavailable, spot lights stay unshadowed");

	if (rt_point_smap[0])
	{
		bind_opt(g_accum_pt_shadowed, "s_smap", rt_point_smap[0]->pTexture,
		         g_accum_pt_shadowed.slot_smap);
		bind_opt(g_accum_pt_transluent, "s_smap", rt_point_smap[0]->pTexture,
		         g_accum_pt_transluent.slot_smap);
		m_point_smap_ok = (R5_ACCUM_NO_SLOT != g_accum_pt_shadowed.slot_smap) &&
		                  (R5_ACCUM_NO_SLOT != g_accum_pt_transluent.slot_smap);
		if (!m_point_smap_ok)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: 's_smap' missing from the shadowed point reflection, point lights stay unshadowed");
	}
	else
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK accum: point shadow target unavailable, point lights stay unshadowed");

	//	Bind every reflected R4 alias; placeholders keep unavailable aliases
	//	valid without selecting or emulating a shader body.
	g_accum_reflected.tex[0] = xr_new<STextureList>();
	g_accum_reflected.tex[1] = xr_new<STextureList>();
	if (!bind_req(g_accum_reflected, "s_position", rt_Position) ||
	    !bind_req(g_accum_reflected, "s_diffuse", rt_Color) ||
	    !build_state(g_accum_reflected, RImplementation.o.fp16_blend ? D3DBLEND_ONE : D3DBLEND_ZERO))
		return FALSE;
	u32 refl_unused_slot = R5_ACCUM_NO_SLOT;
	if (g_material_lut)
		bind_opt(g_accum_reflected, "s_material", g_material_lut, refl_unused_slot);
	bind_opt(g_accum_reflected, "s_accumulator", r5_white_texture(), refl_unused_slot);

	m_accum_ready = TRUE;
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK accum: ready, mounted point+spot over R4 light volumes%s%s",
	    m_spot_smap_ok ? ", spot shadows" : "", m_point_smap_ok ? ", point shadows" : "");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	MOUNTED DIRECT SUN ACCUMULATION.
//
//	R4's cascade sun as R4 runs it: one mounted vertex body over a per-cascade
//	frustum hull, one mounted pixel body per cascade class, and a stencil mask
//	that admits the geometry pixels the sun may light.
//
//	The cascade partition is STENCIL, not shader. The mask writes a marker on
//	admitted pixels; each cascade tests for that marker and the finer cascades
//	retire it on pass, so no pixel is lit twice and every pixel is lit by the
//	finest cascade covering it. Cascade order is therefore load bearing. The
//	mounted element carries NO blend: the sun REPLACES the accumulator, which
//	is why it must be the frame's first writer into it.
struct R5SunPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	//	One list per cascade this pass serves: a texture list is rebound only
	//	when its POINTER changes, so two cascades drawn back to back through
	//	one module must present pointer-distinct lists, or the second keeps the
	//	first cascade's shadow image.
	STextureList* tex[R5_SMAP_CASCADES] = {};
	LPCSTR dbg = nullptr;
};
//	Serves the two finest cascades - R4 shares one element between them.
static R5SunPass g_sun_near;
//	Finest cascade only, and optional: an install whose corpus has no min/max
//	body takes the plain one every frame, a coarser shadow test rather than a
//	missing one.
static R5SunPass g_sun_near_minmax;
//	The coarsest cascade: its own body, and the only one sampling its shadow
//	map through a white border so everything outside that map reads lit.
static R5SunPass g_sun_far;
//	The stencil mask. Without it every cascade's test rejects every pixel and
//	the sun contributes nothing.
static R5SunPass g_sun_mask;

//	The cascade hull: POSITION-only float4, the mounted vertex entry's own
//	signature. Vertices are per-cascade through the shared dynamic stream; the
//	index content is invariant, so it lives in an IMMUTABLE buffer, because the
//	dynamic index stream hands back slice-relative offsets that cannot be
//	addressed from index zero.
static ref_geom g_sun_hull_geom;
static ID3DIndexBuffer* g_sun_hull_ib = nullptr;
//	The mask quad, over the shared dynamic stream and the shared quad indices.
static ref_geom g_sun_mask_geom;

//	R4's first light marker. The sun is the frame's first light, so this is the
//	value the mask writes and every cascade tests against.
enum { R5_SUN_MARKER = 5 };

//	R4's frustum-box corners and face table. The last four triangles are
//	degenerate by construction and rasterise nothing; they are kept so the
//	drawn primitive count matches.
static const Fvector3 g_sun_hull_corners[8] = {
	{-1.f, -1.f, 0.7f}, {-1.f, -1.f, 1.f}, {-1.f, 1.f, 1.f}, {-1.f, 1.f, 0.7f},
	{1.f, 1.f, 1.f}, {1.f, 1.f, 0.7f}, {1.f, -1.f, 1.f}, {1.f, -1.f, 0.7f},
};
static const u16 g_sun_hull_faces[16][3] = {
	{3, 2, 1}, {3, 1, 0}, {7, 6, 5}, {5, 6, 4},
	{3, 5, 2}, {4, 2, 5}, {1, 6, 7}, {7, 0, 1},
	{5, 3, 0}, {7, 5, 0}, {1, 4, 6}, {2, 4, 1},
	{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
};

//	R4's cascade extent, read live from the shared cvar so a retuned cascade
//	size reaches the bias below on the next frame.
static float r5_sun_cascade_size(u32 cascade)
{
	return (0 == cascade) ? ps_ssfx_shadow_cascades.x
	     : (1 == cascade) ? ps_ssfx_shadow_cascades.y
	                      : ps_ssfx_shadow_cascades.z;
}

//	The matrix a mounted sun body samples its cascade with: view space, through
//	world, into that cascade's shadow UV and compare depth. The UV half-scale
//	and half-offset belong to THIS matrix because the mounted lookup divides by
//	w and samples directly - so the partial compare transform the scene shadow
//	term uses is not interchangeable here, and would apply the depth scale and
//	bias a second time.
//
//	The coarsest cascade's receiver nudge is prepended, so it moves the compare
//	point before the projection runs rather than moving the projection.
static void r5_sun_shadow_xform(u32 cascade, const Fmatrix& inv_view,
                                const Fvector& sun_dir_view, Fmatrix& out)
{
	const float range = (0 == cascade) ? ps_r2_sun_depth_near_scale
	                                   : ps_r2_sun_depth_far_scale;
	const float bias = r5_sun_cascade_size(cascade) * -0.0000025f;
	const Fmatrix adjust = {
		0.5f, 0.f, 0.f, 0.f,
		0.f, -0.5f, 0.f, 0.f,
		0.f, 0.f, range, 0.f,
		0.5f, 0.5f, bias, 1.f
	};
	//	The xform the cascade's map was last drawn with, not this frame's fit:
	//	a cascade that skips its redraw is sampled with its saved matrix.
	Fmatrix project;
	project.mul(adjust, RImplementation.m_sun_map_xform[cascade]);
	out.mul(project, inv_view);
	if (R5_SMAP_CASCADES - 1 == cascade)
	{
		Fvector offset;
		offset.mul(sun_dir_view, ps_r2_sun_tsm_bias);
		Fmatrix translate;
		translate.translate(offset);
		out.mulB_44(translate);
	}
}

//	Stands up one mounted sun variant. `required` is FALSE for the min/max
//	twin. `border_smap` selects the coarsest cascade's lit-outside-the-map
//	border rule; every finer cascade clamps, because a finer cascade's edge is
//	covered by the next one out.
static BOOL r5_sun_variant(R5SunPass& pass, LPCSTR ps_name, LPCSTR dbg,
                           BOOL border_smap, BOOL required)
{
	pass.dbg = dbg;
	pass.vs = r5_corpus_vs("accum_sun", dbg, pass.table, pass.vs);
	if (!pass.vs)
		return !required;
	pass.ps = r5_pp_corpus_compile(ps_name, pass.table, dbg);
	if (VK_NULL_HANDLE == pass.ps)
		return !required;

	//	Depth tested with no write, stencil driving the cascade partition, and
	//	NO blending. Cull, depth function and every stencil field are
	//	overridden per draw, so only the enables and the blend decision are
	//	recorded here.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, TRUE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, TRUE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_CCW);
	if (!r5_pp_prog_samplers(pass.table, code, "smp_nofilter"))
		return !required;
	r5_prog_smp_material(pass.table, code);
	if (const R_constant* c = pass.table.get("smp_jitter"))
		r5_set_sampler(code, u32(c->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The depth comparison sampler is required: a sun body with no compare
	//	has nothing to test its shadow map against.
	const R_constant* smp_smap = pass.table.get("smp_smap");
	if (!smp_smap)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK sun accum: 'smp_smap' missing from %s reflection", dbg);
		return !required;
	}
	{
		const u32 slot = u32(smp_smap->samp.index);
		const u32 addr = border_smap ? D3DTADDRESS_BORDER : D3DTADDRESS_CLAMP;
		code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, addr);
		if (border_smap)
			code.set_SAMP(slot, D3DSAMP_BORDERCOLOR, 0xFFFFFFFFu);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
	}
	pass.state = vkState::Create(code);
	return nullptr != pass.state;
}

//	This pass's per-cascade resource lists. `first`/`count` name the cascades
//	this pass serves; each gets its own list so a rebind cannot be elided
//	between two cascades drawn through one module.
static BOOL r5_sun_bind(R5SunPass& pass, u32 first, u32 count, ref_rt* smap,
                        ref_rt& smap_minmax, ref_rt& position, ref_rt& albedo,
                        ref_rt& sss)
{
	auto req = [&pass](STextureList* list, LPCSTR name, const ref_texture& tex) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
			return TRUE;
		if (!tex)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK sun accum: '%s' declared by %s but its source is unavailable", name, pass.dbg);
			return FALSE;
		}
		list->push_back(std::make_pair(u32(C->samp.index), tex));
		return TRUE;
	};
	auto opt = [&pass](STextureList* list, LPCSTR name, const ref_texture& tex)
	{
		R_constant* C = pass.table.get(name);
		if (!C || !tex)
			return;
		list->push_back(std::make_pair(u32(C->samp.index), tex));
	};
	for (u32 c = first; c < first + count; ++c)
	{
		xr_delete(pass.tex[c]);
		pass.tex[c] = xr_new<STextureList>();
		STextureList* list = pass.tex[c];
		//	Safe to read the G-buffer here: this pass renders into the
		//	accumulator, so those targets are plain shader resources.
		if (!req(list, "s_position", position->pTexture) ||
		    !req(list, "s_diffuse", albedo->pTexture) ||
		    !req(list, "s_smap", smap[c] ? smap[c]->pTexture : ref_texture()))
			return FALSE;
		//	Declared by some closures and not others. The material table is
		//	created on reflection demand only.
		if (pass.table.get("s_material") && r5_material_lut_ensure())
			opt(list, "s_material", g_material_lut);
		opt(list, "s_lmap", g_sunmask);
		if (sss)
			opt(list, "s_ssfx_sss", sss->pTexture);
		if (smap_minmax)
			opt(list, "s_smap_minmax", smap_minmax->pTexture);
		//	Slot 0 is the sun's own noise table; the rest are the shared set.
		opt(list, "jitter0", g_sun_jitter);
		for (u32 j = 1; j < TEX_jitter_count; ++j)
		{
			string32 nm;
			xr_sprintf(nm, sizeof(nm), "jitter%u", j);
			opt(list, nm, g_ssao_jitter[j]);
		}
		opt(list, "jitterMipped", g_ssao_jitter_mipped);
		//	The target this pass WRITES. A closure that samples it would be
		//	reading its own colour attachment, so the reflected slot gets a
		//	neutral stand-in and the frame keeps drawing.
		if (pass.table.get("s_accumulator"))
			opt(list, "s_accumulator", r5_white_texture());
	}
	return TRUE;
}

BOOL CRenderTarget::sun_accum_init()
{
	if (m_sun_accum_ready)
		return TRUE;
	if (!rt_Accumulator || !rt_Depth || !rt_smap[R5_SMAP_CASCADES - 1] ||
	    !rt_Position || !rt_Color)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	r5_sun_jitter_ensure();
	r5_ssao_jitter_ensure();
	if (!g_sunmask)
		g_sunmask.create(r2_sunmask);

	if (!g_sun_hull_geom)
	{
		static D3DVERTEXELEMENT9 layout[] = {
			{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
			D3DDECL_END(),
		};
		if (FAILED(dx10BufferUtils::CreateIndexBuffer(&g_sun_hull_ib, &g_sun_hull_faces,
		                                              u32(sizeof(g_sun_hull_faces)))))
			return FALSE;
		g_sun_hull_geom.create(layout, RCache.Vertex.Buffer(), g_sun_hull_ib);
		if (!g_sun_hull_geom)
			return FALSE;
	}
	if (!g_sun_mask_geom)
	{
		g_sun_mask_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
		if (!g_sun_mask_geom)
			return FALSE;
	}

	if (!r5_sun_variant(g_sun_near, "accum_sun_near_nomsaa_nominmax",
	                    "r5_accum_sun_near", FALSE, TRUE) ||
	    !r5_sun_variant(g_sun_far, "accum_sun_far_nomsaa",
	                    "r5_accum_sun_far", TRUE, TRUE))
		return FALSE;
	//	Best effort, and silent when the corpus has no such body.
	r5_sun_variant(g_sun_near_minmax, "accum_sun_near_nomsaa_minmax",
	               "r5_accum_sun_near_minmax", FALSE, FALSE);

	//	The mask element: its own mounted pair, no depth test, colour writes
	//	off, stencil write only.
	g_sun_mask.dbg = "r5_accum_sun_mask";
	g_sun_mask.vs = r5_corpus_vs("stub_notransform_t", g_sun_mask.dbg,
	                             g_sun_mask.table, g_sun_mask.vs);
	if (!g_sun_mask.vs)
		return FALSE;
	g_sun_mask.ps = r5_pp_corpus_compile("accum_sun_mask_nomsaa", g_sun_mask.table,
	                                     g_sun_mask.dbg);
	if (VK_NULL_HANDLE == g_sun_mask.ps)
		return FALSE;
	{
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		//	Stencil only: the mask decides which pixels the cascades may light
		//	and contributes no colour of its own.
		code.set_RS(D3DRS_COLORWRITEENABLE, 0);
		if (!r5_pp_prog_samplers(g_sun_mask.table, code, "smp_nofilter"))
			return FALSE;
		g_sun_mask.state = vkState::Create(code);
		if (!g_sun_mask.state)
			return FALSE;
	}
	xr_delete(g_sun_mask.tex[0]);
	g_sun_mask.tex[0] = xr_new<STextureList>();
	{
		auto mask_bind = [](LPCSTR name, const ref_texture& tex) -> BOOL
		{
			R_constant* C = g_sun_mask.table.get(name);
			if (!C)
				return TRUE;
			if (!tex)
			{
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK sun accum: mask declares '%s' but its source is unavailable", name);
				return FALSE;
			}
			g_sun_mask.tex[0]->push_back(std::make_pair(u32(C->samp.index), tex));
			return TRUE;
		};
		if (!mask_bind("s_position", rt_Position->pTexture) ||
		    !mask_bind("s_diffuse", rt_Color->pTexture))
			return FALSE;
	}

	//	The two finest cascades share one module, so one list each.
	if (!r5_sun_bind(g_sun_near, 0, 2, rt_smap, rt_smap_minmax,
	                 rt_Position, rt_Color, rt_ssfx_sss) ||
	    !r5_sun_bind(g_sun_far, R5_SMAP_CASCADES - 1, 1, rt_smap, rt_smap_minmax,
	                 rt_Position, rt_Color, rt_ssfx_sss))
		return FALSE;
	if (VK_NULL_HANDLE != g_sun_near_minmax.ps &&
	    !r5_sun_bind(g_sun_near_minmax, 0, 1, rt_smap, rt_smap_minmax,
	                 rt_Position, rt_Color, rt_ssfx_sss))
		return FALSE;

	m_sun_accum_ready = TRUE;
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK sun accum: ready (minmax variant %s)",
	    (VK_NULL_HANDLE != g_sun_near_minmax.ps) ? "present" : "absent");
	return TRUE;
}

//	R4's stencil mask for the sun: marks the geometry pixels the mounted body
//	does not clip, so each cascade's test admits only marked pixels and the
//	partition below can retire them one cascade at a time. Once per frame,
//	before the finest cascade.
void CRenderTarget::sun_accum_mask(const Fvector& sun_dir_view, const Fvector& sun_color)
{
	const float w = float(Device.dwWidth), h = float(Device.dwHeight);
	const u32 C = color_rgba(255, 255, 255, 255);
	const float p0x = 0.5f / w, p0y = 0.5f / h;
	const float p1x = (w + 0.5f) / w, p1y = (h + 0.5f) / h;

	//	R4's quad in SCREEN PIXELS: the mounted stub maps them to clip space
	//	itself through screen_res.
	u32 offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_sun_mask_geom.stride(), offset);
	pv->set(EPS, h + EPS, EPS_S, 1.f, C, p0x, p1y); pv++;
	pv->set(EPS, EPS, EPS_S, 1.f, C, p0x, p0y); pv++;
	pv->set(w + EPS, h + EPS, EPS_S, 1.f, C, p1x, p1y); pv++;
	pv->set(w + EPS, EPS, EPS_S, 1.f, C, p1x, p0y); pv++;
	RCache.Vertex.Unlock(4, g_sun_mask_geom.stride());

	r5_set_pass(g_sun_mask.state, g_sun_mask.ps, g_sun_mask.dbg,
	            &g_sun_mask.table, g_sun_mask.tex[0]);
	RCache.set_c(m_const_names.screen_res, w, h, 1.f / w, 1.f / h);
	//	The mask's own light term: the sun direction scaled by the negative
	//	root of its perceived intensity, so the body's own clip threshold
	//	rejects back-facing and unlit pixels together.
	const float intensity = 0.3f * sun_color.x + 0.48f * sun_color.y + 0.22f * sun_color.z;
	Fvector dir = sun_dir_view;
	dir.normalize_safe();
	dir.mul(-_sqrt(_max(intensity, 0.f) + EPS));
	RCache.set_c(m_const_names.Ldynamic_dir, dir.x, dir.y, dir.z, 0.f);

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, R5_SUN_MARKER, 0x01, 0xff,
	                   D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
	RCache.set_Geometry(g_sun_mask_geom);
	RCache.set_VS(g_sun_mask.vs);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}

//	One cascade of the mounted sun. The hull is that cascade's own clip-space
//	frustum box, except on the coarsest cascade, which draws the PREVIOUS
//	cascade's box and shades what lies beyond it - that is how the coarsest
//	cascade reaches everything the finer ones do not cover.
void CRenderTarget::sun_accum_cascade(u32 cascade, const Fmatrix& inv_view,
                                      const Fvector& sun_dir_view, const Fvector& sun_color,
                                      const Fmatrix& clouds_xform)
{
	const BOOL coarsest = (R5_SMAP_CASCADES - 1 == cascade);
	R5SunPass& pass = (0 == cascade && m_smap_minmax_generated &&
	                   VK_NULL_HANDLE != g_sun_near_minmax.ps)
	                      ? g_sun_near_minmax
	                      : (coarsest ? g_sun_far : g_sun_near);
	if (VK_NULL_HANDLE == pass.ps || !pass.tex[cascade])
		return;

	//	The hull in world space: the box of the cascade whose footprint bounds
	//	this draw, pulled back through that cascade's own transform. This
	//	frame's fit (m_sun_xform), also for a cascade that keeps its map: the
	//	hull bounds what the sun lights, not what the map holds, as R4's
	//	cascade.xform does.
	const u32 hull_from = coarsest ? (cascade - 1) : cascade;
	Fmatrix hull_inv;
	hull_inv.invert(RImplementation.m_sun_xform[hull_from]);
	u32 offset = 0;
	Fvector4* pv = (Fvector4*)RCache.Vertex.Lock(8, g_sun_hull_geom.stride(), offset);
	for (const Fvector3& corner : g_sun_hull_corners)
	{
		Fvector wp;
		hull_inv.transform(wp, Fvector().set(corner.x, corner.y, corner.z));
		pv->set(wp.x, wp.y, wp.z, 1.f);
		pv++;
	}
	RCache.Vertex.Unlock(8, g_sun_hull_geom.stride());

	r5_set_pass(pass.state, pass.ps, pass.dbg, &pass.table, pass.tex[cascade]);
	r5_accum_set_corpus_constants();
	r5_set_accum_recon_constants(inv_view);

	//	The hull is already in world space, so the frame's own transform
	//	carries it to clip space - and the screen texgen has to come off that
	//	same product, or the body samples the G-buffer somewhere other than the
	//	pixel it is shading.
	RCache.set_c(m_const_names.m_WVP, Device.mFullTransform);
	Fmatrix texgen, texgen_j;
	r5_accum_texgen(Device.mFullTransform, texgen, texgen_j);
	RCache.set_c(m_const_names.m_texgen, texgen);
	RCache.set_c(m_const_names.m_texgen_J, texgen_j);

	//	The sun as a light: the VIEW-space direction the light TRAVELS, which is
	//	what the mounted light model takes, and the perceived intensity in the
	//	alpha channel that the closure derives its roughness terms from.
	RCache.set_c(m_const_names.Ldynamic_dir, sun_dir_view.x, sun_dir_view.y, sun_dir_view.z, 0.f);
	RCache.set_c(m_const_names.Ldynamic_color, sun_color.x, sun_color.y, sun_color.z,
	             u_diffuse2s(sun_color.x, sun_color.y, sun_color.z));
	Fmatrix m_shadow;
	r5_sun_shadow_xform(cascade, inv_view, sun_dir_view, m_shadow);
	RCache.set_c(m_const_names.m_shadow, m_shadow);
	RCache.set_c("m_sunmask", clouds_xform);
	//	Each cascade's own map edge when the cascades are sized individually, as
	//	R4 does; without ssfx_core every map has the base size the body's
	//	SMAP_size already carries. R4's cascade index is 1-based (sub_phase + 1),
	//	and the cascade order here is R4's near/middle/far.
	if (RImplementation.o.ssfx_core)
		RCache.set_c("m_SMAP_res", float(SmapCascadeSize(cascade)), 0.f, 0.f, 0.f);
	RCache.set_c("m_cascade_id", float(cascade + 1), 0.f, 0.f, 0.f);
	if (coarsest)
	{
		//	The in-map direction the coarsest cascade fades towards, so its
		//	edge fade only softens the boundary it actually owns.
		Fvector view_dir;
		view_dir.set(0.f, 0.f, 1.f);
		m_shadow.transform_dir(view_dir);
		Fvector4 proj;
		proj.set(view_dir.x, view_dir.y, 0.f, 0.f);
		proj.normalize();
		RCache.set_c("view_shadow_proj", proj);
	}

	//	The finer cascades depth-clip so their hull shades only what lies
	//	inside their slab; the coarsest is bounded by stencil alone unless
	//	depth culling is on, where it shades only what lies beyond the previous
	//	cascade's box.
	if (!coarsest)
		RCache.set_ZFunc(D3DCMP_GREATEREQUAL);
	else if (!ps_r2_ls_flags_ext.is(R2FLAGEXT_SUN_ZCULLING))
		RCache.set_ZFunc(D3DCMP_ALWAYS);
	else
		RCache.set_ZFunc(D3DCMP_LESS);

	//	A finer cascade retires the marker of every pixel it lights; the
	//	coarsest one runs last and writes nothing.
	const u32 write_mask = coarsest ? 0x00u : 0xFEu;
	const u32 on_pass = coarsest ? D3DSTENCILOP_KEEP : D3DSTENCILOP_ZERO;
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, R5_SUN_MARKER, 0xff, write_mask,
	                   D3DSTENCILOP_KEEP, on_pass, D3DSTENCILOP_KEEP);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_ColorWriteEnable();
	RCache.set_Geometry(g_sun_hull_geom);
	RCache.set_VS(pass.vs);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 8, 0, 16);
}

//	The whole sun contribution, inside the accumulator scope its caller opened
//	and cleared. Runs before any local light, because the mounted element
//	carries no blend and REPLACES what it finds.
void CRenderTarget::sun_accum()
{
	if (!RImplementation.m_bSUN || !rt_Accumulator || !rt_Depth)
		return;
	if (!m_sun_accum_ready)
	{
		if (m_sun_accum_failed)
			return;
		m_sun_accum_ready = sun_accum_init();
		if (!m_sun_accum_ready)
		{
			m_sun_accum_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK sun accum: setup failed, direct sun lighting disabled");
			return;
		}
	}
	//	The filtered arm this renderer has no target for: reported once, so a
	//	frame never silently claims the unfiltered picture is that arm's.
	if (RImplementation.o.sunfilter)
	{
		static bool reported = false;
		if (!reported)
		{
			reported = true;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK sun accum: filtered sun arm unavailable, running the unfiltered elements");
		}
	}
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return;

	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector sun_dir_view;
	//	The ADAPTED direction: the same vector build_sun_xform produced this
	//	frame's cascades from. A static sun biases the environment direction
	//	toward straight down before the shadow maps are rendered, so evaluating
	//	the lighting term against the raw direction would test every receiver
	//	against a shadow map built for a different sun.
	Device.mView.transform_dir(sun_dir_view, RImplementation.GetSunDirection());
	sun_dir_view.normalize_safe();
	Fvector sun_color;
	sun_color.set(E.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	              E.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	              E.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z);
	Fmatrix inv_view;
	inv_view.invert(Device.mView);

	sun_accum_mask(sun_dir_view, sun_color);
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		sun_accum_cascade(c, inv_view, sun_dir_view, sun_color, r5_sun_clouds_xform(true));
}

//	Retires all four mounted sun elements plus the hull and mask geometry.
//	Vertex handles are borrowed from the pool its own shutdown drains first, so
//	only the dangling pointers are cleared here.
void r5_sun_accum_shutdown()
{
	for (R5SunPass* p : {&g_sun_near, &g_sun_near_minmax, &g_sun_far, &g_sun_mask})
	{
		R5SunPass& pass = *p;
		r5_destroy_module(pass.ps);
		pass.table.clear();
		for (STextureList*& list : pass.tex)
			xr_delete(list);
		r5_release_state(pass.state);
		pass.vs = nullptr;
	}
	g_sun_hull_geom.destroy();
	_RELEASE(g_sun_hull_ib);
	g_sun_mask_geom.destroy();
}





//////////////////////////////////////////////////////////////////////////
//	Reflected GI is generated lazily for admitted point and spot lights.
//	Each qualifying bounce sample is rendered through the mounted reflected volume pass.
void CLight_R5::gi_generate(u32 slot) const
{
	VERIFY(slot < INDIRECT_SLOTS);
	xr_vector<Indirect>& out = m_indirect[slot];
	out.clear();
	//	xrRender_console.cpp's own registration - r2_gi/r2_gi_photons/
	//	r2_gi_clip/r2_gi_refl are live console commands (CMD3/CMD4
	//	calls, xrRender_console.cpp), and ps_r2_ls_flags.test(R2FLAG_GI)/
	//	ps_r2_GI_photons/ps_r2_GI_clip/ps_r2_GI_refl below are that same
	//	control surface, not new cvars.
	const int photons = ps_r2_ls_flags.test(R2FLAG_GI) ? ps_r2_GI_photons : 0;
	if (photons <= 0 || !g_pGameLevel)
		return;

	//	Thread_local, same idiom as r5_sectors.cpp's sector_detect_xrc for the
	//	identical reason (a reusable per-call-site CDB query scratch object,
	//	not shared renderer state).
	thread_local xrXRC gi_xrc;
	gi_xrc.ray_options(CDB::OPT_CULL | CDB::OPT_ONLYNEAREST);

	CRandom random;
	random.seed(0x12071980);

	CDB::MODEL* model = g_pGameLevel->ObjectSpace.GetStaticModel();
	CDB::TRI* tris = g_pGameLevel->ObjectSpace.GetStaticTris();
	Fvector* verts = g_pGameLevel->ObjectSpace.GetStaticVerts();

	//	R4's three arms, all three of them, selected by which set this is.
	//	A face slot is R4's OMNIPART arm verbatim: that face's axis as the cone
	//	axis and the PI_DIV_2 an omnipart child carries. Its cone term is
	//	numerically inert - float PI_DIV_2 lands just above pi/2, so tanf is
	//	-2.29e7 and randF(tanf) swamps the unit axis, leaving a uniform
	//	full-sphere direction - so the six sets come out equal to within
	//	0.02 deg. Reproduced arm-for-arm anyway: it consumes a third randF per
	//	sample and negates the sample, which the POINT arm does not, so
	//	substituting the POINT arm here would give a genuinely different photon
	//	set, not a re-derived one.
	for (int it = 0; it < photons * 8; ++it)
	{
		Fvector dir;
		if (INDIRECT_WHOLE != slot)
			dir.random_dir(r5_lv_face_axis[slot], PI_DIV_2, random);
		else if (SPOT == m_type)
			dir.random_dir(stored_direction, stored_cone, random);
		else
			dir.random_dir(random);
		dir.normalize();

		gi_xrc.ray_query(model, stored_position, dir, stored_range);
		if (!gi_xrc.r_count())
			continue;

		CDB::RESULT* R = gi_xrc.r_begin();
		CDB::TRI& T = tris[R->id];
		Fvector Tv[3] = {verts[T.verts[0]], verts[T.verts[1]], verts[T.verts[2]]};
		Fvector TN;
		TN.mknormal(Tv[0], Tv[1], Tv[2]);
		Fvector neg_dir;
		neg_dir.invert(dir);
		const float dot = TN.dotproduct(neg_dir);

		Indirect LI;
		LI.P.mad(stored_position, dir, R->range);
		LI.D.reflect(dir, TN);
		LI.E = dot * (1.f - R->range / stored_range);
		if (LI.E < ps_r2_GI_clip)
			continue;

		out.push_back(LI);
	}

	std::sort(out.begin(), out.end(),
	          [](const Indirect& a, const Indirect& b) { return a.E > b.E; });
	if (int(out.size()) > photons)
		out.erase(out.begin() + photons, out.end());

	if (!out.empty())
	{
		float total_E = 0.f;
		for (const Indirect& li : out)
			total_E += li.E;
		const float scale_E = ps_r2_GI_refl / total_E;
		for (Indirect& li : out)
			li.E *= scale_E;
	}
}

const xr_vector<CLight_R5::Indirect>& CLight_R5::gi_resolve_indirect(u32 slot) const
{
	VERIFY(slot < INDIRECT_SLOTS);
	const int photons = ps_r2_ls_flags.test(R2FLAG_GI) ? ps_r2_GI_photons : 0;
	//	A live r2_gi_photons edit invalidates every slot at once, the way R4's
	//	own regeneration is per-light rather than per-set.
	if (m_indirect_photon_budget != photons)
	{
		m_indirect_photon_budget = photons;
		m_indirect_built = 0;
	}
	const u32 bit = 1u << slot;
	if (0 == (m_indirect_built & bit))
	{
		gi_generate(slot);
		m_indirect_built |= bit;
	}
	return m_indirect[slot];
}

//	CRenderTarget::accum_reflected(light*)
//	(r4_rendertarget_accum_reflected.cpp), the draw for ONE already-generated
//	sample. posWS/dirWS/ color/range are LIGEN's own fields at the point R4
//	calls Target-> accum_reflected(&LIGEN) - this file's own r5_render_indirect
//	below computes them the identical way render_indirect does, one call site
//	up. Defined later in this file (the point/spot accumulate loop's own
//	helper); forward-declared here because r5_accum_reflected reuses it.
static BOOL r5_light_scissor(const Fvector& cVS, float radius, u32 W, u32 H, Irect& out);
static void r5_accum_reflected(const Fmatrix& inv_view, u32 width, u32 height, const Fvector& posWS,
                                const Fvector& dirWS, const Fvector& color, float range, u32& n_gi_reflected)
{
	if (VK_NULL_HANDLE == g_accum_reflected.ps)
		return;

	Fvector posVS, dirVS;
	Device.mView.transform_tiny(posVS, posWS);
	Device.mView.transform_dir(dirVS, dirWS);
	dirVS.normalize();
	if (posVS.z + range < 0.f)
		return;

	Irect rect{};
	const BOOL have_rect = r5_light_scissor(posVS, range, width, height, rect);
	if (have_rect)
	{
		if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1)
			return;
		RCache.set_Scissor(&rect, "r5_light_scissor(reflected)");
	}
	else
		RCache.set_Scissor(nullptr, "r5_light_scissor(reflected,none)");

	// Near-plane intersection selects the R4 volume face winding.
	Fvector4 plane;
	plane.set(-(Device.mFullTransform._14 + Device.mFullTransform._13),
	          -(Device.mFullTransform._24 + Device.mFullTransform._23),
	          -(Device.mFullTransform._34 + Device.mFullTransform._33),
	          -(Device.mFullTransform._44 + Device.mFullTransform._43));
	plane.mul(-1.f / _sqrt(_sqr(plane.x) + _sqr(plane.y) + _sqr(plane.z)));
	const BOOL near_intersect =
	    (plane.x * posWS.x + plane.y * posWS.y + plane.z * posWS.z + plane.w - range) <= 0.f;

	R5LightConstNames& N = RImplementation.Target->m_const_names;
	r5_set_pass(g_accum_reflected.state, g_accum_reflected.ps, g_accum_reflected.dbg,
	            &g_accum_reflected.table, g_accum_reflected.tex[0]);
	r5_set_accum_recon_constants(inv_view);
	r5_accum_set_corpus_constants();
	RCache.set_c(N.Ldynamic_pos, posVS.x, posVS.y, posVS.z, 1.f / (range * range));
	RCache.set_c(N.Ldynamic_color, color.x, color.y, color.z, u_diffuse2s(color.x, color.y, color.z));
	RCache.set_c(N.direction, dirVS.x, dirVS.y, dirVS.z, 0.f);

	//	A full sphere is invariant under the basis rotation, so no roll
	//	reference is passed and the fallback branch is taken on purpose.
	const Fvector axis = {0.f, 0.f, 1.f};
	const Fvector no_roll = {0.f, 0.f, 0.f};
	Fmatrix volume;
	r5_light_volume_xform(posWS, axis, no_roll, range, 0.f, R5_LV_SPHERE, volume);
	r5_accum_set_volume_xform(volume);
	RCache.set_CullMode(near_intersect ? CULL_CW : CULL_CCW);
	//	R4's gate for this pass, and the reason it is not the containment
	//	helper's: admit every pixel the base pass marked as a surface (bit 0
	//	set, so stencil >= 1) and reject sky, which stays 0. The comparison
	//	must be LESSEQUAL against 0x01, not EQUAL against a marker - a receiver
	//	may already hold an earlier light's marker and still owes this indirect
	//	sample its term. Write mask 0x00: the pass reads the stencil and never
	//	writes it, and there is no marker increment here. Left programmed on
	//	exit because R4 leaves it too; the next pass's set_States reseeds the
	//	whole stencil program from its own state block.
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	r5_accum_draw_volume(g_accum_reflected, R5_LV_SPHERE);
	++n_gi_reflected;
}

//	CRender::render_indirect(light*), the per-sample consumer. R4 calls it once
//	per light it ACCUMULATES, and a shadowed point light accumulates as six
//	OMNIPART children, so it runs once per admitted face with that face's own
//	set - see the caller.
static void r5_render_indirect(CLight_R5* L, u32 slot, const Fmatrix& inv_view, u32 width,
                                u32 height, u32& n_gi_reflected)
{
	if (!ps_r2_ls_flags.test(R2FLAG_GI))
		return;

	const xr_vector<CLight_R5::Indirect>& samples = L->gi_resolve_indirect(slot);
	if (samples.empty())
		return;

	const Fcolor& Lclr = L->get_color();
	const float LE = Lclr.intensity();
	for (const CLight_R5::Indirect& LI : samples)
	{
		const float LIE = LE * LI.E;
		if (LIE < ps_r2_GI_clip)
			continue;

		Fvector T;
		T.set(Lclr.r, Lclr.g, Lclr.b).mul(LI.E);

		//	R4's own linear-falloff-derived pseudo-range (lights_render.cpp's own
		//	comment: "approximate energy by linear falloff
		//	Emax/(1+x) = Emin"): Emax/(1+x) = Emin => x = (Emax-Emin)/Emin.
		const float Emax = LIE;
		const float Emin = 1.f / 255.f;
		const float x = (Emax - Emin) / Emin;
		if (x < 0.1f)
			continue;

		r5_accum_reflected(inv_view, width, height, LI.P, LI.D, T, x, n_gi_reflected);
	}
}

//Tonemap-and-add: R4's phase_combine_volumetric, drawing the MOUNTED
//r3\combine_volumetric.ps - the second half of the two-stage pipeline the
//volumetric cone pass documents above. It reads the raw HDR sum every
//volumetric spot light wrote into rt_vol_spot this frame (phase_accumulate's
//per-light loop), applies common_functions.h's tonemap ONCE against the sum
//(not once per light - see that pass's contract for why that matters), and
//the ONE/ONE blend combine_volumetric.s asks for adds the result into
//rt_scene (R4's rt_Generic_0, SV_Target0/`low`) and rt_bloom_src
//(rt_Generic_1, SV_Target1/`high`). The mounted body is MRT-ONLY: its `_out`
//declares both targets unconditionally and the corpus has no define that
//collapses it. The !m_bloom_ok arm therefore binds one attachment and the
//body's SV_Target1 lands nowhere - discarded, exactly as D3D discards R4's
//own second output when fewer RTVs are bound. That arm is only reachable
//when the bloom TARGET SET failed to allocate (Create's m_bloom_ok), a frame
//already degraded to the direct-swapchain composite. BOTH HALVES ARE
//MOUNTED. r3\combine_volumetric.s pairs combine_1.vs with
//combine_volumetric.ps, and this pass compiles exactly that pair through
//r5_corpus_vs / r5_pp_corpus_compile into one table; nothing engine-owned
//computes an interpolant here. THE TONEMAP SCALE IS A VERTEX-STAGE TEXTURE
//READ, R4's own. combine_1.vs does s_tonemap.Load(int3(0,0,0)).x and hands
//it to the pixel stage as tc0.w, which combine_volumetric.ps reads.
//s_tonemap therefore binds at its NATIVE reflected local t0 - no register
//pin - which is only correct because the per-stage resource windows separate
//it from the pixel stage's own t0 (s_vollight): binding = base(class) + 128 *
//stage_ordinal + local, so this VS t0 is 640 and that PS t0 is 512. Without
//those windows both would reflect to Vulkan binding 0, the layout would
//dedupe them into one, and the two push-descriptor writes would fight with
//last-one-wins (GetLayoutEntry's own comment, vkPipeline.cpp) - i.e. either
//the cones would read the exposure texel as their HDR sum or the exposure
//would read the HDR image. R4 has no metering-off fallback scale here:
//$user$tonemap IS rt_LUM_pool, and an unmetered frame reads the 127/255 value
//phase_frame_begin primes it with.
static VkShaderModule g_vol_spot_combine_ps = VK_NULL_HANDLE;
//	The MOUNTED r3\combine_1.vs, one handle into the r5_corpus_vs/
//	r5_adapter_vs pool (that pool's rule: the vertex reflection has to land
//	in THIS pass's table, so no module is shared with another pass).
static SVS* g_vol_spot_combine_vs = nullptr;
static vkState* g_vol_spot_combine_state = nullptr;
static R_constant_table g_vol_spot_combine_table;
//	Two lists, one per exposure-pool parity, the same shape the composite uses:
//	only s_tonemap differs between them, and here it is a VERTEX-stage
//	texture (its reflected index carries R5_RST_VERTEX, which is what
//	set_Textures routes on).
static STextureList* g_vol_spot_combine_tex[2] = {nullptr, nullptr};
//	The mounted combine_volumetric.ps's own optional reads - s_position for
//	its sky-discard depth tap and noise_tex for its dither - neither of
//	which the vertex/pixel pair above declares as required. Loaded/bound
//	bind-if-present, this file's established idiom (see g_final_noise_1's
//	own corpus_tex loop): an absent slot leaves the read on R5's 1x1
//	transparent-black stand-in and costs only that term, never the pass.
static ref_texture g_vol_spot_combine_noise;

//	The tonemap-and-add pass over the volumetric accumulator owns its own
//	readiness, deliberately not either producer's: the accumulator is shared
//	by the light cones and the sun march, and whichever of them is available
//	on a given install must be composited. Tying this to one producer's latch
//	silently discards the other's output.
static BOOL g_vol_combine_ready = FALSE;
static BOOL g_vol_combine_failed = FALSE;

//	Sets up the volumetric spot cone pass - see the volumetric cone contract above for
//	why it exists and what it does. Called lazily from phase_accumulate,
//	AFTER accum_init has already succeeded (the call site only reaches this
//	once m_accum_ready is TRUE), so rt_Accumulator/rt_Position/rt_spot_smap
//	are already known good; this only has its own shader/state/target to
//	stand up. Unlike accum_init, a failure here is NOT fatal to the frame -
//	surface lighting keeps working, only the cones are missing - so the
//	call site treats FALSE as "leave volumetric off", not as a reason to
//	abandon accumulation.
//	Retires the cone accumulate pass AND the shared combine pass - their
//	modules, state, texture lists and slice geometry - plus the combine's
//	latches. Every device object here must go before the device does.
void r5_vol_spot_shutdown()
{
	for (VkShaderModule& m : g_vol_spot_ps_bucket)
		r5_destroy_module(m);
	g_vol_spot_table.clear();
	xr_delete(g_vol_spot_tex[0]);
	xr_delete(g_vol_spot_tex[1]);
	r5_release_state(g_vol_spot_state);
	//	Handle into the shared vertex-module pool, which its own shutdown
	//	drains first; only the dangling pointer is left to clear here.
	g_vol_spot_vs = nullptr;
	r5_vol_slice_geom_destroy();

	r5_destroy_module(g_vol_spot_combine_ps);
	g_vol_spot_combine_table.clear();
	for (STextureList*& list : g_vol_spot_combine_tex)
		xr_delete(list);
	g_vol_spot_combine_noise = 0;
	r5_release_state(g_vol_spot_combine_state);
	//	Handle into the pool r5_adapter_vs_shutdown drains - Destroy calls
	//	r5_composite_shutdown BEFORE this, so the SVS is already
	//	gone and only the dangling pointer is left to clear.
	g_vol_spot_combine_vs = nullptr;
	//	Latches, not resources: cleared here so a device rebuild stands the
	//	combine back up instead of inheriting the old device's verdict.
	g_vol_combine_ready = FALSE;
	g_vol_combine_failed = FALSE;
	//	The texture lists that held it are gone above, so this drops the last ref.
	g_vol_spot_lmap.destroy();
}

//	Retires the accum_volumetric_lv pass: modules, state, lists, table. Also the
//	failure path of vol_lv_init, so a half-built pass never lingers.
void r5_vol_lv_shutdown()
{
	for (VkShaderModule& m : g_vol_lv_ps_bucket)
		r5_destroy_module(m);
	g_vol_lv_table.clear();
	xr_delete(g_vol_lv_tex[0]);
	xr_delete(g_vol_lv_tex[1]);
	r5_release_state(g_vol_lv_state);
	//	Handle into the shared vertex-module pool - see r5_vol_spot_shutdown.
	g_vol_lv_vs = nullptr;
	g_vol_lv_tex_cur = 0;
	g_vol_lv_smap_slot = 0;
}

//	`position` is passed in rather than read off rt_Position directly: this is a
//	file-static helper, not a CRenderTarget member, so the owning target has to
//	arrive as an argument like `scene`/`vol`/`lum` already do.
static BOOL r5_vol_combine_init(ref_rt& scene, ref_rt& vol, ref_rt (&lum)[2], ref_rt& position)
{
	if (g_vol_combine_ready)
		return TRUE;
	//	A hard failure latches so the compile is not retried every frame; a
	//	merely absent target does not, because Create may yet supply it.
	if (g_vol_combine_failed)
		return FALSE;
	if (!scene || !vol)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	auto build = [&scene, &vol, &lum, &position]() -> BOOL
	{
		//	The MOUNTED pair combine_volumetric.s names, both reflected into one
		//	table - the vertex stage's s_tonemap and the pixel stage's s_vollight
		//	have to share it, and parse_vk merges the two stages' views of a name.
		//	`reuse` handed back so a re-init recycles this pass's pool slot rather
		//	than spending a second one (r5_corpus_vs's own header).
		g_vol_spot_combine_vs = r5_corpus_vs("combine_1", "r5_combine_vol_spot_vs",
		                                     g_vol_spot_combine_table, g_vol_spot_combine_vs);
		if (!g_vol_spot_combine_vs)
			return FALSE;
		g_vol_spot_combine_ps = r5_pp_corpus_compile("combine_volumetric", g_vol_spot_combine_table,
		                                             "r5_combine_vol_spot");
		if (VK_NULL_HANDLE == g_vol_spot_combine_ps)
			return FALSE;
		//	The shared screen-space quad, ensured here rather than in Create
		//	for the same reason g_final_geom is: it is only meaningful once the
		//	mounted VS that consumes it compiled.
		if (!r5_screen_geom_ensure())
			return FALSE;
		SimulatorStates combine_code;
		combine_code.set_RS(D3DRS_ZENABLE, FALSE);
		combine_code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		combine_code.set_RS(D3DRS_STENCILENABLE, FALSE);
		combine_code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		combine_code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		//	Combine_volumetric.s again: `blend (true,blend.one,blend.one)`.
		combine_code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		combine_code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
		combine_code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO);
		combine_code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
		//	Combine_volumetric.s's `dx10sampler("smp_nofilter")`, bind-if-
		//	present rather than required: the STOCK mounted body addresses
		//	s_vollight through.Load(int3(...)) alone, so DXC reflects no
		//	sampler out of it at all and r5_pp_prog_samplers' "no bank sampler
		//	is a hard error" rule does not apply. A corpus body that DOES
		//	sample gets the CLAMP/POINT recipe common_samplers.h names for that
		//	slot.
		if (const R_constant* smp = g_vol_spot_combine_table.get("smp_nofilter"))
			r5_set_sampler(combine_code, u32(smp->samp.index), D3DTEXF_POINT);
		g_vol_spot_combine_state = vkState::Create(combine_code);
		if (!g_vol_spot_combine_state)
			return FALSE;
		//	Two lists, one per exposure-pool parity - volumetric_sun_init's own
		//	shape, restated a second time in this file for the same reason.
		for (u32 parity = 0; parity < 2; ++parity)
		{
			auto cbind = [&parity](LPCSTR name, ref_rt& rt) -> BOOL
			{
				R_constant* C = g_vol_spot_combine_table.get(name);
				if (!C)
				{
					VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol combine: '%s' missing from reflection", name);
					return FALSE;
				}
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
				return TRUE;
			};
			//	s_vollight is the name combine_volumetric.ps declares and
			//	combine_volumetric.s points at $user$generic2, which IS the accumulator
			//	(r2_RT_generic2).
			if (!cbind("s_vollight", vol))
				return FALSE;
			//	VERTEX-stage bind at combine_1.vs's own native local t0 - the
			//	reflected index carries R5_RST_VERTEX, which is what routes it to
			//	textures_vs[] and what keeps it clear of s_vollight's pixel-stage
			//	t0 under the per-stage binding windows. The one source of the
			//	tonemap scale, and still bind-if-present: a missing pool leaves
			//	the slot on the engine's stand-in and costs the exposure, not the
			//	frame.
			if (lum[parity] && !cbind("s_tonemap", lum[parity]))
				return FALSE;
			//	s_position, bind-if-present: combine_volumetric.ps's own
			//	optional `s_position.Sample(...).z` sky-discard read. Missing
			//	it leaves the slot on the transparent-black stand-in, whose z
			//	always reads 0 - `_depth < 0.001` then evaluates true for
			//	EVERY pixel and the discard multiplier is always 1.0, so a
			//	sky pixel that should drop out of the volumetric contribution
			//	never does. This affects only the volumetric-fog additive term,
			//	not the SURFACE colour any G-buffer visual carries into the combine.
			auto bind_if = [&parity](LPCSTR name, ref_rt& rt)
			{
				R_constant* C = g_vol_spot_combine_table.get(name);
				if (!C || !rt)
					return;
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
			};
			bind_if("s_position", position);
			//	noise_tex, the SAME corpus asset the final combine loads under
			//	s_noise_1 (g_final_noise_1's own comment) - dithers the
			//	tonemapped result. Loaded once, cached, and bound only if the
			//	compiled body actually declares the name; the file check below
			//	decides WHICH texture lands there, never WHETHER the slot gets
			//	bound - a reflected slot is always genuinely bound, so it
			//	never reaches vkDraw.cpp's "declared by the shader but the
			//	blender bound no texture there" report. The asset
			//	(gamedata\textures\shaders\noise\noise_tex.dds) is absent from this
			//	install's merged VFS - not a late-load race, so it is not expected to
			//	appear on a later call. R4 has the identical gap: r3\combine_volumetric.ps
			//	is the SAME shared file for both renderers, and DX11 resolves
			//	a missing corpus texture to its own null-SRV stand-in exactly
			//	as R5's generic fallback does - the black
			//	stand-in below reproduces that content explicitly rather than
			//	changing it.
			if (const R_constant* C = g_vol_spot_combine_table.get("noise_tex"))
			{
				string_path fn;
				const bool real_asset = !!g_vol_spot_combine_noise ||
				                        FS.exist(fn, "$game_textures$", "shaders\\noise\\noise_tex", ".dds");
				if (real_asset && !g_vol_spot_combine_noise)
					g_vol_spot_combine_noise.create("shaders\\noise\\noise_tex");
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				const ref_texture& bound = real_asset ? g_vol_spot_combine_noise : r5_black_texture();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), bound));
				if (RenderDebug::Enabled() && 0 == parity)
				{
					static bool s_noise_tex_logged = false;
					if (!s_noise_tex_logged)
					{
						s_noise_tex_logged = true;
						VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
						    "VK vol combine: noise_tex %s",
						    real_asset ? "bound to shaders\\noise\\noise_tex"
						               : "shaders\\noise\\noise_tex.dds not found in $game_textures$ (R4 has the "
						                 "same gap on this install) - bound to the explicit 1x1 black stand-in, "
						                 "dither term reads as 0 same as the generic per-draw fallback would give");
					}
				}
			}
		}
		return TRUE;
	};
	if (!build())
	{
		g_vol_combine_failed = TRUE;
		return FALSE;
	}

	g_vol_combine_ready = TRUE;
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol combine: ready");
	return TRUE;
}

BOOL CRenderTarget::vol_spot_init()
{
	if (m_vol_spot_ready)
		return TRUE;

	if (!rt_vol_spot || !rt_spot_smap)
		return FALSE;

	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted pair, both reflected into one table: the vertex stage's
	//	volume bounds and clip planes and the pixel stage's light constants
	//	are addressed by the same names from one call site. `reuse` hands the
	//	pool slot back so a re-init recycles it instead of spending another.
	g_vol_spot_vs = r5_corpus_vs("accum_volumetric", "r5_vol_spot_vs", g_vol_spot_table,
	                             g_vol_spot_vs);
	if (!g_vol_spot_vs)
		return FALSE;
	for (u32 b = 0; b < 4; ++b)
	{
		R5SmapSizeScope smap(s_smap_bucket_sizes[b]);
		g_vol_spot_ps_bucket[b] = r5_pp_corpus_compile("accum_volumetric", g_vol_spot_table, "r5_vol_spot");
		if (VK_NULL_HANDLE == g_vol_spot_ps_bucket[b])
			return FALSE;
	}
	if (!r5_vol_slice_geom_ensure())
		return FALSE;

	//	Depth TESTED but not written, additive, unculled: the slices are
	//	camera-facing quads drawn in arbitrary order, and a body that resolves
	//	occlusion by depth test alone depends on the test being live.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, TRUE);
	code.set_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
	//	Colour only - the accumulator's alpha belongs to whoever else writes
	//	it, and this pass has nothing to say there.
	code.set_RS(D3DRS_COLORWRITEENABLE,
	            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	//	Bank samplers by name, each at its own reflected slot. Which of them a
	//	body actually declares is the body's business: an override may reach
	//	the position target through a point sampler, the cookie through a
	//	tiling one, or neither.
	if (!r5_pp_prog_samplers(g_vol_spot_table, code, nullptr))
		return FALSE;
	if (const R_constant* J = g_vol_spot_table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The shadow comparison sampler. Required: a volumetric body that
	//	declares no depth compare at all has no shadow term, and this pass is
	//	only ever reached for lights that cast one.
	const R_constant* smp_smap = g_vol_spot_table.get("smp_smap");
	if (!smp_smap)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol spot: 'smp_smap' missing from reflection");
		return FALSE;
	}
	{
		const u32 slot = u32(smp_smap->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
	}
	g_vol_spot_state = vkState::Create(code);
	if (!g_vol_spot_state)
		return FALSE;

	g_vol_spot_tex[0] = xr_new<STextureList>();
	g_vol_spot_tex[1] = xr_new<STextureList>();
	//	Bound only when the resolved body declares the name. A volumetric body
	//	that resolves occlusion purely through the depth test never samples
	//	the position target, and one without a cookie term never samples
	//	s_lmap; neither absence is an error.
	auto bind_opt = [](LPCSTR name, const ref_texture& tex)
	{
		R_constant* C = g_vol_spot_table.get(name);
		if (!C)
			return;
		for (STextureList* list : g_vol_spot_tex)
			list->push_back(std::make_pair(u32(C->samp.index), tex));
	};
	bind_opt("s_position", rt_Position->pTexture);
	//	The pass's fixed cookie, resolved through the ordinary texture
	//	registry so an override of that asset is honoured.
	if (!g_vol_spot_lmap)
		g_vol_spot_lmap.create("lights\\lights_spot01");
	bind_opt("s_lmap", g_vol_spot_lmap);
	//	Required: the shadow image the per-draw m_shadow matrix is built
	//	against. Its slot is remembered because the draw site repoints it -
	//	spot map, or the map of the sub-volume being drawn.
	{
		R_constant* C = g_vol_spot_table.get("s_smap");
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol spot: 's_smap' missing from reflection");
			return FALSE;
		}
		g_vol_spot_smap_slot = u32(C->samp.index);
		g_vol_spot_tex[0]->push_back(std::make_pair(g_vol_spot_smap_slot, rt_spot_smap->pTexture));
		g_vol_spot_tex[1]->push_back(std::make_pair(g_vol_spot_smap_slot, rt_spot_smap->pTexture));
	}

	//	The cone needs the combine too, so a cone-ready install still stands
	//	the combine up at the same moment it always did.
	if (!r5_vol_combine_init(rt_scene, rt_vol_spot, rt_LUM_pool, rt_Position))
		return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol spot: ready");
	return TRUE;
}

//	Sets up the accum_volumetric_lv pass - see g_vol_lv_table's comment. Called
//	lazily from phase_accumulate the first frame pfx_volumetric_mode is 1, after
//	vol_spot_init (it accumulates into the same target and is combined by the
//	same phase_volumetric_spot), and latched on failure like every best-effort
//	pass here: a FALSE return leaves the slice pass in charge.
//
//	R4 binds only s_position, s_smap and three samplers for this element and
//	renders with no depth test, no stencil, additive ONE/ONE, CULL_CW - the
//	hull's back faces, so the march ends at the far side of the volume when the
//	scene is deeper than it.
BOOL CRenderTarget::vol_lv_init()
{
	if (m_vol_lv_ready)
		return TRUE;
	if (!m_vol_spot_ready || !rt_vol_spot || !rt_spot_smap || !rt_Position)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	auto build = [this]() -> BOOL
	{
		g_vol_lv_vs = r5_corpus_vs("pfx_volumetric_light", "r5_vol_lv_vs", g_vol_lv_table, g_vol_lv_vs);
		if (!g_vol_lv_vs)
			return FALSE;
		for (u32 b = 0; b < 4; ++b)
		{
			R5SmapSizeScope smap(s_smap_bucket_sizes[b]);
			g_vol_lv_ps_bucket[b] = r5_pp_corpus_compile("pfx_volumetric_light", g_vol_lv_table, "r5_vol_lv");
			if (VK_NULL_HANDLE == g_vol_lv_ps_bucket[b])
				return FALSE;
		}

		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_CW);
		code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
		code.set_RS(D3DRS_COLORWRITEENABLE,
		            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
		if (!r5_pp_prog_samplers(g_vol_lv_table, code, nullptr))
			return FALSE;
		//	R4's smp_smap: the depth comparison the eight taps rely on.
		const R_constant* smp_smap = g_vol_lv_table.get("smp_smap");
		if (!smp_smap)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK vol lv: 'smp_smap' missing from reflection");
			return FALSE;
		}
		{
			const u32 slot = u32(smp_smap->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
		}
		g_vol_lv_state = vkState::Create(code);
		if (!g_vol_lv_state)
			return FALSE;

		g_vol_lv_tex[0] = xr_new<STextureList>();
		g_vol_lv_tex[1] = xr_new<STextureList>();
		if (R_constant* C = g_vol_lv_table.get("s_position"))
			for (STextureList* list : g_vol_lv_tex)
				list->push_back(std::make_pair(u32(C->samp.index), rt_Position->pTexture));
		R_constant* C = g_vol_lv_table.get("s_smap");
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK vol lv: 's_smap' missing from reflection");
			return FALSE;
		}
		g_vol_lv_smap_slot = u32(C->samp.index);
		g_vol_lv_tex[0]->push_back(std::make_pair(g_vol_lv_smap_slot, rt_spot_smap->pTexture));
		g_vol_lv_tex[1]->push_back(std::make_pair(g_vol_lv_smap_slot, rt_spot_smap->pTexture));
		return TRUE;
	};
	if (!build())
	{
		r5_vol_lv_shutdown();
		return FALSE;
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol lv: ready");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	Sets up the ambient-occlusion shader, state and textures: compile the
//	mounted bodies, build the persistent STextureList, create the vkState.
//	Called lazily from phase_ssao on the first frame that asks for it;
//	idempotent. The jitter noise is generated procedurally here, the way R4
//	builds its own jitter textures at device creation.

//	Console strength knob for ambient occlusion. Declared here because the
//	only consumer is the AO pass, and it reaches the shader by name: a body
//	that does not declare it simply never sees it.
extern float ps_r__ssao_strength;

static R_constant_table g_ssao_table;
static VkShaderModule g_ssao_ps = VK_NULL_HANDLE;
static vkState* g_ssao_state = nullptr;
//	One list per exposure-pool parity. The mounted vertex stage reads
//	s_tonemap itself, so the pass's resource set genuinely differs between
//	the two pool entries, and set_Textures rebinds on list POINTER identity -
//	mutating one list in place would leave the second parity sampling the
//	first's exposure. The HDAO arm declares no s_tonemap and fills [0] only.
static STextureList* g_ssao_tex[2] = {nullptr, nullptr};
//	The mounted vertex shader for this pass, owning its own pool slot: the
//	vertex reflection MUST land in this pass's table, so no module is shared
//	with another pass even when both compile the same corpus file.
static SVS* g_ssao_vs = nullptr;
static BOOL g_ssao_jitter_ready = FALSE;
//	HDAO-ultra's compute variant. A compute pipeline and a compute-stage
//	reflection cannot share a module, table or resource list with the pixel
//	statics above, so it owns its own of each.
static VkShaderModule g_ssao_cs = VK_NULL_HANDLE;
static STextureList* g_ssao_cs_tex = nullptr;
static R_constant_table g_ssao_cs_table;

//	R4's depth-downsample element: one mounted vertex body and one mounted
//	pixel body reflected into a single table, with its own state and its own
//	pool slot. Nothing here is shared with the AO statics above - a different
//	element means a different reflection, and a shared table would give one
//	pass the other's register assignment.
static R_constant_table g_halfdepth_table;
static VkShaderModule g_halfdepth_ps = VK_NULL_HANDLE;
static SVS* g_halfdepth_vs = nullptr;
static vkState* g_halfdepth_state = nullptr;
//	One list per exposure-pool parity, the same reason the AO pass keeps two:
//	the mounted vertex stage reads the exposure texture itself, so the two
//	pool entries are genuinely different resource sets.
static STextureList* g_halfdepth_tex[2] = {nullptr, nullptr};



//	Builds R4's noise table under R4's own registry aliases, so a mounted body
//	that asks for any jitter slot gets R4's content rather than a stand-in.
//	Contract per slot: jitter 0.. TEX_jitter_count-2 - TEX_jitter square,
//	R8G8B8A8_SNORM. One rejection-sampled set per TEXEL supplies one channel-
//	pair quad to EVERY one of these textures at that texel, which is what makes
//	the slots decorrelated instead of shifted copies of each other. jitter
//	TEX_jitter_count-1 - TEX_jitter square, R32G32B32A32_SFLOAT, (cos a, sin a,
//	dist, 0) with the angle quantised into the current quality's direction
//	count. This is the HBAO ray jitter. jitterMipped - mip 0 identical to
//	jitter 0, every further mip a POINT decimation of it. Point, not box: the
//	consumer wants raw sample pairs at a coarser stride, and averaging them
//	would destroy the separation the rejection sampler just paid for.
//	Idempotent, and a failure leaves the set unusable rather than partially
//	registered.
BOOL r5_ssao_jitter_ensure()
{
	if (g_ssao_jitter_ready)
		return TRUE;

	const u32 size = TEX_jitter;
	const u32 texels = size * size;
	const u32 packed_count = TEX_jitter_count - 1;

	//	Rejection-sampled pairs, mutually separated in L1. The sample set is
	//	per-call and small: a set spanning the whole texture cannot satisfy
	//	the separation bound at this density, so its rejection loop would
	//	never terminate. The attempt cap keeps a pathological RNG from
	//	spinning - an unseparated sample costs noise quality, never the frame.
	auto generate_jitter = [](u32* dest, u32 elem_count)
	{
		const int cmax = 8;
		svector<Ivector2, cmax> samples;
		u32 guarded = 0;
		while (samples.size() < elem_count * 2)
		{
			Ivector2 test;
			test.set(::Random.randI(0, 256), ::Random.randI(0, 256));
			BOOL valid = TRUE;
			for (u32 t = 0; t < samples.size(); t++)
			{
				const int dist = _abs(test.x - samples[t].x) + _abs(test.y - samples[t].y);
				if (dist < 32)
				{
					valid = FALSE;
					break;
				}
			}
			if (valid || ++guarded >= 1024)
			{
				if (!valid)
				{
					static bool logged = false;
					if (!logged)
					{
						logged = true;
						VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
						    "VK AO: jitter rejection sampler hit its attempt cap; accepted an unseparated sample");
					}
				}
				samples.push_back(test);
				guarded = 0;
			}
		}
		for (u32 it = 0; it < elem_count; it++, dest++)
			*dest = color_rgba(samples[2 * it].x, samples[2 * it].y,
			                   samples[2 * it + 1].y, samples[2 * it + 1].x);
	};

	//	Heaped: TEX_jitter_count-1 full textures will not sit on the stack.
	xr_vector<u32> packed;
	packed.resize(size_t(packed_count) * texels);
	for (u32 texel = 0; texel < texels; ++texel)
	{
		u32 quad[TEX_jitter_count - 1];
		generate_jitter(quad, packed_count);
		for (u32 it = 0; it < packed_count; ++it)
			packed[size_t(it) * texels + texel] = quad[it];
	}

	auto publish = [](ref_texture& out, LPCSTR name, u32 w, u32 h, VkFormat fmt,
	                  u32 mip_count, const void* const* mips) -> BOOL
	{
		VkImage img = TexturesVK.Create2D(name, w, h, fmt, mip_count, mips);
		if (VK_NULL_HANDLE == img)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: '%s' creation failed", name);
			return FALSE;
		}
		out.create(name);
		out->surface_set((ID3DBaseTexture*)img);
		TexturesVK.Release(img);
		return TRUE;
	};

	for (u32 it = 0; it < packed_count; ++it)
	{
		string_path name;
		xr_sprintf(name, sizeof(name), "%s%d", r2_jitter, it);
		const void* mips[1] = {&packed[size_t(it) * texels]};
		if (!publish(g_ssao_jitter[it], name, size, size, VK_FORMAT_R8G8B8A8_SNORM, 1, mips))
			return FALSE;
	}

	//	Direction count per quality level, which is what quantises the angle.
	//	Anything past the highest tabulated level keeps that level's count.
	{
		float num_dir = 1.f;
		switch (ps_r_ssao)
		{
		case 1: num_dir = 4.f; break;
		case 2: num_dir = 6.f; break;
		default: num_dir = 8.f; break;
		}
		xr_vector<Fvector4> hbao;
		hbao.resize(texels);
		for (u32 texel = 0; texel < texels; ++texel)
		{
			const float angle = 2.f * PI * ::Random.randF(0.f, 1.f) / num_dir;
			hbao[texel].set(_cos(angle), _sin(angle), ::Random.randF(0.f, 1.f), 0.f);
		}
		string_path name;
		xr_sprintf(name, sizeof(name), "%s%d", r2_jitter, packed_count);
		const void* mips[1] = {&hbao[0]};
		if (!publish(g_ssao_jitter[packed_count], name, size, size,
		             VK_FORMAT_R32G32B32A32_SFLOAT, 1, mips))
			return FALSE;
	}

	//	Full mip chain over slot 0's content, decimated by point selection.
	{
		u32 mip_count = 1;
		for (u32 d = size; d > 1; d >>= 1)
			++mip_count;
		xr_vector<u32> chain;
		xr_vector<const void*> mips;
		size_t total = 0;
		for (u32 m = 0, d = size; m < mip_count; ++m, d = (d > 1 ? d >> 1 : 1))
			total += size_t(d) * d;
		chain.resize(total);
		mips.resize(mip_count);
		size_t at = 0;
		for (u32 m = 0, d = size; m < mip_count; ++m, d = (d > 1 ? d >> 1 : 1))
		{
			mips[m] = &chain[at];
			const u32 step = size / d;
			for (u32 y = 0; y < d; ++y)
				for (u32 x = 0; x < d; ++x)
					chain[at + size_t(y) * d + x] = packed[size_t(y * step) * size + x * step];
			at += size_t(d) * d;
		}
		if (!publish(g_ssao_jitter_mipped, r2_jitter_mipped, size, size,
		             VK_FORMAT_R8G8B8A8_SNORM, mip_count, &mips[0]))
			return FALSE;
	}

	g_ssao_jitter_ready = TRUE;
	return TRUE;
}

//	Compiles one stage of the mounted ssao pass with the engine's own option/
//	quality define set.
//
//	The one deliberate deviation: the stock corpus implements this pass's
//	quality define only up to its highest pixel-path level, while the console
//	can select a level beyond that for the compute AO family. A body that does
//	not implement the requested level fails to compile, so the requested level
//	is tried first - an override that DOES implement it must win - and only a
//	failure retries at the highest level the caller names as implementable.
//	Nothing else about the define set is touched.
static BOOL r5_ssao_corpus_stage(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                                 R_constant_table& table, VkShaderModule& out_module,
                                 VK_StageReflection& out_stage, u32 quality_cap)
{
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	//	A failed r5_corpus_shader_load leaves out_module null (it destroys a
	//	module that reflected badly itself), so the retry needs no cleanup.
	if (r5_corpus_shader_load(name, ext, target, stage, defines, out_module, table, out_stage))
		return TRUE;

	shared_str capped;
	{
		string32 tmp;
		xr_sprintf(tmp, sizeof(tmp), "%d", quality_cap);
		capped = tmp;
	}
	BOOL lowered = FALSE;
	for (auto& def : defines)
		if (0 == xr_strcmp(def.first.c_str(), "SSAO_QUALITY") &&
		    0 != xr_strcmp(def.second.c_str(), capped.c_str()))
		{
			def.second = capped;
			lowered = TRUE;
		}
	if (!lowered)
		return FALSE;

	VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
	    "VK AO: %s%s does not implement SSAO_QUALITY %u - retrying at %u",
	    name, ext, clampr(ps_r_ssao, 0u, 9u), quality_cap);
	return r5_corpus_shader_load(name, ext, target, stage, defines, out_module, table, out_stage) ? TRUE : FALSE;
}

BOOL CRenderTarget::ssao_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;


	VK_StageReflection ps_stage;
	//	Mode 2: HDAO. Ultra is the only HDAO pass this renderer runs, because it
	//	is the only one the corpus exposes as an entry point. Below it the AO
	//	term is computed inside the scene composite from the same define set, so
	//	there is nothing to build here and nothing to fail.
	if (m_ssao_mode == 2)
	{
		if (!m_ssao_ultra)
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK AO: hdao below ultra needs no pass - the composite owns the term");
			return TRUE;
		}

		//	The PLAIN define set, deliberately not the quality-capping helper:
		//	this kernel exists only at the above-3 level, and lowering the
		//	quality define would silently compile the write-1.0 arm instead.
		xr_vector<std::pair<shared_str, shared_str>> defines;
		string_path variant;
		r5_build_shader_defines(defines, variant);

		VK_StageReflection cs_stage;
		if (!r5_corpus_shader_load("ssao_hdao", ".cs", "cs_5_0", RC_dest_compute, defines,
		                           g_ssao_cs, g_ssao_cs_table, cs_stage))
		{
			//	There is no raster arm under this mode: the mode-1 vertex and
			//	pixel bodies are compiled by the block below, which mode 2
			//	never reaches. Losing the kernel therefore costs the whole AO
			//	pass, and saying otherwise would send phase_ssao into a draw
			//	with no vertex module.
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: mounted hdao compute unavailable - no AO pass this session");
			return FALSE;
		}

		//	Both the sampled G-buffer and the storage output are named by
		//	reflection, never by a guessed register. The two indices differ
		//	because a resource index carries its class; asserting it keeps a
		//	regression there from degrading silently into one overwritten slot.
		R_constant* Cpos = g_ssao_cs_table.get("s_position");
		R_constant* Cout = g_ssao_cs_table.get("g_ResultTexture");
		if (!Cpos || !Cout)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: hdao-ultra reflection missing '%s' - no AO pass this session",
			    !Cpos ? "s_position" : "g_ResultTexture");
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			return FALSE;
		}
		VERIFY(Cpos->samp.index != Cout->samp.index);

		g_ssao_cs_tex = xr_new<STextureList>();
		g_ssao_cs_tex->push_back(std::make_pair(u32(Cpos->samp.index), rt_Position->pTexture));
		g_ssao_cs_tex->push_back(std::make_pair(u32(Cout->samp.index), rt_ssao->pTexture));

		//	A mounted kernel gathers through the corpus point sampler, so the
		//	dispatch needs a state carrying it.
		SimulatorStates code;
		if (!r5_pp_prog_samplers(g_ssao_cs_table, code, "smp_nofilter"))
		{
			xr_delete(g_ssao_cs_tex);
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: hdao-ultra sampler not reflected - no AO pass this session");
			return FALSE;
		}
		g_ssao_state = vkState::Create(code);

		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK AO: hdao ready (quality ultra, mounted compute)");
		return TRUE;
	}

	//	Mode 1: R4's ssao-calc element, mounted. R4 pairs the ssao-calc pixel
	//	body with the combine vertex body and feeds it R4's own quad stream, so
	//	both stages are compiled from the VFS here. Both reflect into ONE
	//	table: the vertex stage samples the exposure texture itself, and a
	//	merged table is what lets a single texture list carry both stages'
	//	bindings.
	if (!r5_ssao_jitter_ensure())
		return FALSE;

	//	Handle passed back as `reuse` so a re-init recycles this pass's pool
	//	slot instead of spending another.
	g_ssao_vs = r5_corpus_vs("combine_1", "r5_ssao_vs", g_ssao_table, g_ssao_vs);
	if (!g_ssao_vs)
		return FALSE;

	if (!r5_ssao_corpus_stage("ssao_calc_nomsaa", ".ps", "ps_5_0", RC_dest_pixel, g_ssao_table,
	                          g_ssao_ps, ps_stage, 3))
		return FALSE;

	//	The shared screen-space quad stream. Named here rather than with the
	//	render targets because it names the dynamic vertex buffer, which is not
	//	guaranteed up that early.
	if (!r5_screen_geom_ensure())
		return FALSE;

	//	R4's element state for this pass: depth test and depth write off, no
	//	blend, no culling. R4's element also carries a stencil test, but R4's
	//	own ssao phase binds NO depth-stencil attachment, so that test can
	//	never apply. This pass binds none either, and says so explicitly
	//	rather than leaving a stencil recipe nothing can honour.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	Every shared-bank sampler the compiled body actually reflected, each at
	//	the filter/address semantics its NAME carries in the corpus. Which of
	//	them a body samples depends on the include closure the VFS resolved, so
	//	none is required individually - but a body that reflected no sampler at
	//	all would draw through pipeline defaults, and that is a hard failure.
	//	smp_jitter is the one name that MUST wrap: its texture tiles across the
	//	screen instead of covering it once.
	{
		struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
		static const SampSpec bank[] = {
			{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_point", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_jitter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_WRAP},
			{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
			{"smp_base", D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
		};
		u32 programmed = 0;
		for (const SampSpec& s : bank)
		{
			const R_constant* C = g_ssao_table.get(s.name);
			if (!C)
				continue;
			const u32 slot = u32(C->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
			++programmed;
		}
		//	Smp_material carries a wrapped W and is programmed by its own
		//	helper: this loop sets U and V only, so leaving the name in the
		//	bank above would silently drop the wrap R4's recorder sets.
		r5_prog_smp_material(g_ssao_table, code);
		if (!programmed && r5_table_declares_sampler(g_ssao_table))
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: mounted ssao body reflected no known sampler");
			return FALSE;
		}
	}
	g_ssao_state = vkState::Create(code);
	if (!g_ssao_state)
		return FALSE;

	//	R4's resource map for this element, bound at reflected indices and only
	//	for names the compiled body kept. Every slot other than the G-buffer is
	//	bind-if-present on purpose: which of them a body reads depends on the
	//	include closure the VFS resolved, and a name this renderer cannot
	//	satisfy must cost that slot, never the pass.
	for (STextureList*& list : g_ssao_tex)
	{
		xr_delete(list);
		list = xr_new<STextureList>();
	}
	auto bind_both = [](LPCSTR name, const ref_texture& tex) -> BOOL
	{
		const R_constant* C = g_ssao_table.get(name);
		if (!C || !tex)
			return FALSE;
		for (STextureList* list : g_ssao_tex)
			list->push_back(std::make_pair(u32(C->samp.index), tex));
		return TRUE;
	};
	if (!rt_Position || !bind_both("s_position", rt_Position->pTexture))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK AO: 's_position' missing from the mounted ssao reflection");
		return FALSE;
	}
	if (rt_Color)
		bind_both("s_diffuse", rt_Color->pTexture);
	if (rt_Accumulator)
		bind_both("s_accumulator", rt_Accumulator->pTexture);
	for (u32 it = 0; it < TEX_jitter_count; ++it)
	{
		string32 jname;
		xr_sprintf(jname, sizeof(jname), "jitter%d", it);
		bind_both(jname, g_ssao_jitter[it]);
	}
	bind_both("jitterMipped", g_ssao_jitter_mipped);
	//	The downsampled depth the sibling pass in this same slot fills. Bound
	//	when the option that creates it is on; when it is off the target does not
	//	exist and a body compiled to read the name lands on the unbound-slot
	//	stand-in, which is what R4 produces in that configuration - said once
	//	rather than left to look like a missing feature.
	if (rt_half_depth)
		bind_both("s_half_depth", rt_half_depth->pTexture);
	else if (g_ssao_table.get("s_half_depth"))
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "VK AO: mounted ssao body reads s_half_depth but the opt-data option is "
		    "off - reads the stand-in, R4's own behaviour in this configuration");
	//	Exposure: the only slot that differs between the two lists, and a
	//	vertex-stage read. Missing metering leaves it on the pool's primed
	//	value rather than failing the pass.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		const R_constant* C = g_ssao_table.get("s_tonemap");
		if (C && rt_LUM_pool[parity])
			g_ssao_tex[parity]->push_back(
			    std::make_pair(u32(C->samp.index), rt_LUM_pool[parity]->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK AO: ssao ready (mounted, quality %u)", ps_r_ssao);
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4'S LOCAL-LIGHT VOLUME CONTAINMENT.
//
//	R4 does not let a light hull's rasterisation decide which receivers a local
//	light may shade. It MARKS the contained ones in the stencil first
//	(r4_rendertarget_accum_point.cpp / _accum_spot.cpp - "similar to Carmack's
//	reverse, but assumes convex, non intersecting objects"), then admits the
//	accumulate draw only where that mark survived. Without it a receiver the
//	hull merely covers on screen - the wall behind the volume, the floor in
//	front of it, the sky - takes accumulator writes R4 rejects.
//
//	One marker value per accumulated VOLUME - a spot's cone, an unshadowed
//	point's sphere, or one OMNIPART face of a shadowed point, which is R4's own
//	unit of accumulation - and that is why no stencil clear is needed between
//	them: the second mask pass puts every pixel it does not own back
//	to 0x01. The marker is always ODD because bit 0 is the G-buffer's "this
//	pixel is a surface" bit and the first mask pass compares through mask 0x01
//	alone - so sky, which never carries bit 0, can never be marked whatever the
//	depth buffer says there.
//	R4 seeds dwLightMarkerID at 5 (CRenderTarget::reset_light_marker,
//	r4_rendertarget.cpp), steps it by 2 per increment_light_marker and wraps
//	back to the seed past 255, or past 127 under dx10_msaa. The SUN spends two
//	of those steps - one in CRender::Render between render_sun_cascades and
//	accum_direct_blend, one at the tail of accum_direct_blend itself - but BOTH
//	are gated: CRender::Render runs that whole block under its local bSUN
//	(R2FLAG_SUN, a sun colour above EPS, not r4_dev, and o.sunstatic forcing it
//	FALSE), and accum_direct_blend has no other caller. So R4's first local
//	marker is 9 on a sun frame and 5 when the sun is gated off. R5's
//	R5_LIGHT_MARKER_FIRST is 7 unconditionally - it does not vary its base with
//	the sun - so it equals NEITHER R4 case, and that is fine. What has to hold
//	is the ordering, not the number: every value the sequence issues sits above
//	R5_SUN_MARKER, so no local volume can ever match the sun's own. Markers do
//	NOT only increase within a frame - r5_accum_mask_volume wraps the sequence
//	back to R5_LIGHT_MARKER_FIRST once the range is spent - and what keeps a
//	restarted value from matching a live one is r5_accum_marker_clear, which
//	retires every marker in the buffer before each wrap. Odd values, +2
//	per accumulated volume, one step consumed per volume (R4 increments in
//	accum_point/accum_spot too). Nothing may key off an absolute marker value.
//	The sequence itself lives on the render target
//	(CRenderTarget::m_light_marker), not here: it is per-frame mutable state of
//	one target, and every helper below takes it by reference.
enum { R5_LIGHT_MARKER_STEP = 2, R5_LIGHT_MARKER_MAX = 255,
       R5_LIGHT_MARKER_FIRST = R5_SUN_MARKER + R5_LIGHT_MARKER_STEP };

//	R4's reset_light_marker(true), and its element: blender_light_occq's
//	element 2 over a full-screen quad, zeroing every stencil bit but bit 0.
//	Reached only when one frame's lights have consumed the whole marker range;
//	every marker still in the buffer is retired so the sequence can restart
//	without a stale value matching a later light's gate.
//
//	`light_rect` is the caller's own per-light scissor, or null when it runs
//	unscissored. It has to come OFF for this draw and back on after: the whole
//	point is to retire markers across the WHOLE target, and every marker
//	outside the current light's rect is exactly the one a clipped clear would
//	leave behind. R4 needs no such dance - its per-light scissor path is dead
//	code, so its own clear is always full-screen.
static void r5_accum_marker_clear(Irect* light_rect)
{
	RCache.set_Scissor(nullptr, "r5_accum_marker_clear");
	r5_set_pass(g_accum_marker_clear.state, g_accum_marker_clear.ps, g_accum_marker_clear.dbg,
	            &g_accum_marker_clear.table, g_accum_marker_clear.tex[0]);
	RCache.set_VS(g_accum_marker_clear.vs);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(255, 255, 255, 255));
	RCache.set_Scissor(light_rect, "r5_accum_marker_clear(restore)");
}

//	Once per frame, where R4's phase_accumulator resets it.
static void r5_accum_marker_reset(u32& marker_seq)
{
	marker_seq = R5_LIGHT_MARKER_FIRST;
}

//	R4's two-pass stencil mask for ONE light volume, and the marker value the
//	caller must then gate its accumulate draw with.
//
//	Both passes draw the SAME hull with colour off and the depth test on:
//	  back faces  - the hull's FAR surface. Where it fails the depth test the
//	                receiver lies in front of it, so the receiver is not behind
//	                the volume: zfail REPLACE writes this light's marker, and
//	                compare mask 0x01 admits only surfaces.
//	  front faces - the hull's NEAR surface. Where it fails the depth test the
//	                receiver lies in front of the volume too: zfail REPLACE
//	                puts 0x01 back.
//	What is left holding the marker is exactly the receivers BETWEEN the two
//	hull surfaces - the ones actually inside the volume along the view ray.
//
//	One marker per accumulated volume, which is R4's own lifecycle: a shadowed
//	point light is six OMNIPART children in R4's light package
//	(xrRender/lights_render.cpp), each accumulated by its own accum_spot call,
//	and every accum_point / accum_spot ends in increment_light_marker.
//	`light_rect` is only forwarded to the marker reset below - see its own
//	comment for why that one draw must escape the caller's scissor.
static u32 r5_accum_mask_volume(u32& marker_seq, Irect* light_rect,
                                const Fmatrix& volume_xform, u32 shape)
{
	if (marker_seq > R5_LIGHT_MARKER_MAX)
	{
		r5_accum_marker_clear(light_rect);
		r5_accum_marker_reset(marker_seq);
	}
	const u32 marker = marker_seq;
	marker_seq += R5_LIGHT_MARKER_STEP;

	r5_set_pass(g_accum_mask.state, g_accum_mask.ps, g_accum_mask.dbg,
	            &g_accum_mask.table, g_accum_mask.tex[0]);
	//	accum_mask.vs transforms the hull and reads nothing else. The upload
	//	has to follow the bind above: set_c resolves the name against whichever
	//	table is currently bound (see r5_set_accum_recon_constants' own note).
	r5_accum_volume_xforms(volume_xform);
	Fmatrix wvp;
	wvp.mul(Device.mFullTransform, volume_xform);
	RCache.set_c(RImplementation.Target->m_const_names.m_WVP, wvp);

	RCache.set_CullMode(CULL_CW); // back faces
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, marker, 0x01, 0xff, D3DSTENCILOP_KEEP,
	                   D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE);
	r5_accum_draw_volume(g_accum_mask, shape);

	RCache.set_CullMode(CULL_CCW); // front faces
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0xff, D3DSTENCILOP_KEEP,
	                   D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE);
	r5_accum_draw_volume(g_accum_mask, shape);
	//	Cull and the stencil program are left where the second pass put them;
	//	the accumulate draw's own set_States reseeds both from its state block
	//	before r5_accum_draw_volume programs the gate.
	return marker;
}

//////////////////////////////////////////////////////////////////////////
//	Accumulates every active dynamic light into rt_Accumulator, one full-screen
//	draw per light. Runs after the G-buffer base pass and before the composite,
//	so the composite's own lighting sees the summed result.
//	Every shadowing spot renders fresh depth into rt_spot_smap and accumulates
//	shadowed - no cap, no ranking, R4 parity. Project a view-space sphere onto
//	the framebuffer and return its pixel rect. FALSE means the sphere cannot be
//	bounded - the eye sits inside it, or it crosses the near plane, where one
//	tangent falls behind the eye and the perspective divide stops producing a
//	bound - and the caller must draw the light fullscreen.
//	This is the Vulkan answer to R4's stencil light volumes (the Carmack's-
//	reverse mask pair accum_point wraps around a sphere mesh). The accumulation
//	shader already rejects out-of-range fragments per pixel, so the only job
//	here is to stop rasterising the ones it was going to reject anyway; the
//	rect must never be SMALLER than the lit region - too large merely costs
//	time, too small clips light off the side of the pool.
static BOOL r5_light_scissor(const Fvector& cVS, float radius, u32 W, u32 H, Irect& out)
{
	if (cVS.square_magnitude() <= radius * radius)
		return FALSE; // the eye is inside the sphere: every pixel is a candidate
	if (cVS.z - radius <= VIEWPORT_NEAR)
		return FALSE; // the silhouette crosses the near plane

	//	One axis at a time. The silhouette's extremes are where the two lines
	//	through the eye tangent to the sphere touch it: the eye->centre vector
	//	rotated by +-asin(r/d) and scaled to the tangent length t. Both tangent
	//	points lie ON the sphere, whose nearest z cleared the near plane above,
	//	so neither divisor can vanish.
	//	Returns FALSE when this axis has no finite bound - see below.
	auto axis = [radius](float c, float z, float scale, float& lo, float& hi)
	{
		const float t = _sqrt(c * c + z * z - radius * radius);
		//	The divisors are the tangent lines' z components, and neither is
		//	guaranteed non-zero: although the nearest z clears the near plane, as the
		//	light moves off to the side |c| grows against z and one divisor passes
		//	through zero and changes sign - geometrically, that tangent has become
		//	parallel to the view axis and its silhouette edge runs to infinity in
		//	projection. Past the sign flip the interval is not merely swapped (min/max
		//	would cover that) but wrong, so it would clamp to an empty rect and the
		//	caller would drop the light ENTIRELY (a campfire that switches off when the
		//	player turns far enough that it sits near the edge of view, and back on
		//	when they turn back).
		const float dena = z * t + c * radius;
		const float denb = z * t - c * radius;
		if (dena <= EPS_S || denb <= EPS_S)
			return false;
		const float a = (c * t - z * radius) / dena;
		const float b = (c * t + z * radius) / denb;
		lo = _min(a, b) * scale;
		hi = _max(a, b) * scale;
		return true;
	};

	float x0, x1, y0, y1;
	//	An unbounded axis means "no useful bound", NOT "no pixels": the light
	//	still lights whatever is on screen. Fall back to no scissor, which is
	//	the same conservative answer the two early-outs above give.
	if (!axis(cVS.x, cVS.z, Device.mProject._11, x0, x1))
		return FALSE;
	if (!axis(cVS.y, cVS.z, Device.mProject._22, y0, y1))
		return FALSE;

	//	NDC to framebuffer pixels. The scissor rect is always framebuffer space
	//	with y counted down from the top edge - the negative-height viewport
	//	flips the rasteriser, not this - so the rect's TOP comes from the
	//	LARGER ndc y. Outward rounding keeps the bound conservative.
	const int px0 = iFloor((x0 * 0.5f + 0.5f) * float(W));
	const int px1 = iCeil((x1 * 0.5f + 0.5f) * float(W));
	const int py0 = iFloor((0.5f - y1 * 0.5f) * float(H));
	const int py1 = iCeil((0.5f - y0 * 0.5f) * float(H));

	//	Every side gets BOTH bounds, not just the one the "obvious" clamp
	//	(_max(pxN,0)/_min(pxN,int(W)), one bound per side) needs. That clamp assumes
	//	a tangent's pixel coordinate can only run off the screen on ITS OWN side
	//	(left edge goes negative, right edge overshoots W). axis()'s own comment
	//	records the case it misses: near the sign flip in dena/denb the tangent is
	//	numerically unstable, not merely off-screen, and a/b can spike to an
	//	arbitrary magnitude on EITHER side before the EPS_S guard trips. An
	//	unclamped x1 (or y1) then reaches RCache.set_Scissor still holding that
	//	spike, survives the device-pixel rescale in vkDraw.cpp, and lands at
	//	vkCmdSetScissor as an offset thousands of pixels outside the render
	//	target - negative when the rescale multiply overflows s32, VUID-
	//	vkCmdSetScissor-x-00595 either way. Clamping every side to the full
	//	[0,W]/[0,H] range is the same conservative answer the two early-outs above
	//	already give for the eye-inside-sphere and crosses-near-plane cases: a rect
	//	that saturates to the whole target is never SMALLER than the lit region,
	//	just wider than it needs to be.
	out.x1 = _max(_min(px0, int(W)), 0);
	out.x2 = _max(_min(px1, int(W)), 0);
	out.y1 = _max(_min(py0, int(H)), 0);
	out.y2 = _max(_min(py1, int(H)), 0);
	return TRUE;
}

//	R4's light::vis_prepare() occlusion test, ported to async Vulkan
//	occlusion queries. Modes 1 and 2 issue queries and keep state identically; it
//	changes nothing that is rendered itself - the mode-1 GATE lives in
//	phase_accumulate / smap_static_prefetch (CRender::light_occq_visible), which
//	read this function's verdicts. It never consults the gate: a face the gate
//	skips is still queried every frame (a hidden face re-arms to frame + 1), which
//	is the only way it can become visible again.
//
//	WHERE: CRender::Render calls this right after render_scene_particles_gbuffer()
//	(the last opaque scene draw), before gbuffer_prehud_snapshot() and the HUD, so
//	the depth the hulls test against holds the whole world and the weapon never
//	occludes a light. It lives in this file because g_accum_mask, g_lv_geom,
//	r5_light_volume_xform and r5_accum_set_volume_xform are file-statics.
//
//	WHAT: for every face phase_accumulate would render a SHADOWED map for, draw
//	the face's bounding hull with the accum_mask.vs + dumb.ps pass (colour write 0,
//	Z test on, Z write off, LESSEQUAL - its own state block, so no
//	set_ColorWriteEnable override is raised) between a Begin/End occlusion query.
//	Results are harvested two frames later by CRender::occq_apply_harvest.
//
//	ELIGIBILITY mirrors phase_accumulate so a face that would not be rendered is
//	never queried (a would-hide count then means 'would hide AFTER the other
//	culls'). Same rejects, same order, same inputs:
//	  active; POINT or SPOT; shadowed exactly as the point/spot branches decide
//	  it (m_*_smap_ok && is_shadowing()) -
//	  is_shadowing() already contains the LOD admission gate (is_shadowing is
//	  LOD > min, the drop is LOD <= min, disjoint), so the LOD reject needs no
//	  second test; light_visible_from_sectors; fog distance from the registration
//	  sphere (fail closed without an environment); behind-camera z; the
//	  off-screen scissor rect; and for point faces the point_face_camera_culled
//	  under the same non-volumetric / non-HUD conditions.
//	Exempt (always visible, never queried): HUD-mode lights (their position is in
//	HUD space until the accumulate bracket's hud_to_world_apply, so they are
//	skipped before ANY position-dependent test), lights whose owner cleared
//	get_occq_mode() (R4's flags.bOccq), the player torch, and volumetric lights
//	(their cone pass samples the face maps, so a gate must never hide them). NOTE
//	set_volumetric forces EVERY light volumetric when ps_ssfx_volumetric.x > 0
//	(r5.h), which then leaves nothing eligible.
//
//	SCHEDULE and STATE: R4's, per face. A face tests when Device.dwFrame >=
//	frame2test. The camera-inside rule is light_vis.cpp:59 verbatim (distance to the
//	registration sphere <= R*1.01 + safe_area + R*0.1, safe_area as light_vis.cpp:
//	38-46): such a face is visible, not queried, re-checked in 1..3 frames. The
//	sphere is the face sphere for point faces and the cone's enclosing sphere for
//	spots (r5_light_spatial_sphere, the registration spheres R4 reads). Spot +
//	shadow + volumetric would draw stencil-off in R4; volumetric is exempt here so
//	that case never reaches a draw. Stencil is otherwise R4's LESSEQUAL 0x01 0xff
//	0x00, cull CCW (camera outside the volume by construction).
//	A face is re-armed at issue time so the 2-frame latency does not re-query it:
//	visible faces wait 3 frames (the harvest overwrites it with R4's 10..20), a
//	face with a hidden streak is re-tested every frame.
//
//	STALENESS: a not-visible face with no result for more than
//	R5_OCCQ_STALE_FRAMES frames is reset to visible and may test at once - its hull
//	was off-screen or culled and never re-queried, so the old verdict is not
//	trustworthy. Done for every shadowed active face before any cull can skip it.
//
//	FAIL OPEN: no pool / no frame / slot full (R5_OCCQ_NONE) = no query. A hull
//	draw PrepareDrawVK refused (DrawStatsVK.draws did not move) reads 0 samples
//	for a draw that never happened, so its query is cancelled (HWVK.OccqCancel)
//	and harvests as Invalid, which leaves the face's state untouched.
//
//	BINDING: the four G-buffer colour targets plus rt_Depth are re-applied before
//	the first hull draw (VK_RenderScope::Set early-outs on an identical set, so it
//	is free while the scope is open; vk_submit_dispatch from the fluid sim can have
//	closed it and invalidated RCache's RT cache, which this then reopens with LOAD).
//	Bound lazily - frames with nothing to query touch no render state at all.
void CRenderTarget::phase_occq()
{
	//	SVP/scope frames never issue or flip state (the caller already skips them;
	//	re-stated so the function is safe on its own). m_accum_ready: accum_init -
	//	which builds g_accum_mask and the hull buffers - runs lazily inside
	//	phase_accumulate, AFTER this, so until it has run every light stays visible.
	if (!r__vk_light_occq || !Valid() || !m_accum_ready || RImplementation.m_svp_frame)
		return;
	R5VolumeXformScope restore_world;
	if (!HWVK.OccqAvailable() || !FrameLoopVK.m_frame_valid)
		return;
	const VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd || !rt_Depth || !rt_Position || !rt_Color || !rt_Heat || !rt_MotionVectors)
		return;

	const u32 frame = Device.dwFrame;
	const CEnvDescriptorMixer* fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;

	//	light_vis.cpp:38-46 verbatim.
	float safe_area = VIEWPORT_NEAR;
	{
		const float a0 = deg2rad(Device.fFOV * Device.fASPECT * 0.5f);
		const float a1 = deg2rad(Device.fFOV * 0.5f);
		const float x0 = VIEWPORT_NEAR / _cos(a0);
		const float x1 = VIEWPORT_NEAR / _cos(a1);
		const float c = _sqrt(x0 * x0 + x1 * x1);
		safe_area = _max(_max(VIEWPORT_NEAR, _max(x0, x1)), c);
	}

	//	Point-face camera frustum, built exactly as phase_accumulate builds it.
	CFrustum point_cull_cam;
	point_cull_cam.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);

	bool bound = false;
	bool scope_ok = true;
	const Fvector no_roll = {0.f, 0.f, 0.f};
	//	Diagnostics (-dxdebug only, CRender::occq_log_harvest): per-hull identity and what
	//	its draw bound. Pure reads of CPU state; nothing below changes a draw or a decision.
	const bool occq_dbg = RenderDebug::Enabled();
	u32 occq_ring_reads = 0;

	for (CLight_R5* L : RImplementation.v_all_lights)
	{
		if (!L->get_active())
			continue;
		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;
		//	HUD lights: position still in HUD space here (see above). R4 also keeps
		//	them visible unconditionally. No counter: nothing of theirs is tested.
		if (L->get_hud_mode() || !L->get_occq_mode())
			continue;

		const bool is_spot = IRender_Light::SPOT == type;
		//	The exact shadowed condition of phase_accumulate's two branches.
		const bool shadowed = is_spot ? (m_spot_smap_ok && L->is_shadowing())
		                              : (m_point_smap_ok && L->is_shadowing());
		if (!shadowed)
			continue; // R4 R2FLAG_EXP_DONT_TEST_UNSHADOWED: unshadowed lights are never tested
		const u32 nfaces = is_spot ? 1u : 6u;

		//	Staleness reset, before any cull below can make this light skip testing.
		for (u32 f = 0; f < nfaces; ++f)
		{
			CLight_R5::OccqFace& st = L->occq_face(f);
			if (!st.visible && frame - st.last_result_frame > R5_OCCQ_STALE_FRAMES)
			{
				st.visible = true;
				st.inv_streak = 0;
				st.frame2test = frame;
				st.last_result_frame = frame;
			}
		}

		//	phase_accumulate's cheap rejects, same order. LOD is implied by
		//	is_shadowing() above.
		if (!RImplementation.light_visible_from_sectors(L))
			continue;
		if (!fog_env)
			continue; // phase_accumulate fails closed without an environment
		{
			Fvector fog_sphere_P;
			float fog_sphere_R;
			L->registration_sphere(fog_sphere_P, fog_sphere_R);
			if (Device.vCameraPosition.distance_to_sqr(fog_sphere_P) > _sqr(fog_env->fog_distance))
				continue;
		}
		Fvector posVS;
		Device.mView.transform_tiny(posVS, L->get_position());
		const float effectiveRange = L->get_range() * 0.95f;
		if (posVS.z + effectiveRange < 0.f)
			continue;
		{
			Irect rect{};
			if (r5_light_scissor(posVS, effectiveRange, m_width, m_height, rect) &&
			    (rect.x2 <= rect.x1 || rect.y2 <= rect.y1))
				continue; // phase_accumulate's n_offscreen
		}

		//	Exempt: always visible, never queried.
		if (L->get_volumetric() || L->get_is_playerlight())
			continue;

		const Fvector& posWS = L->get_position();
		for (u32 f = 0; f < nfaces && scope_ok; ++f)
		{
			//	A face phase_accumulate camera-culls is never rendered. The light
			//	is non-volumetric and non-HUD here, i.e. cull-eligible.
			if (!is_spot && RImplementation.point_face_camera_culled(L, f, point_cull_cam))
				continue;

			CLight_R5::OccqFace& st = L->occq_face(f);
			if (frame < st.frame2test)
				continue; // a test is scheduled for later: keep the old verdict

			Fvector sphere_P;
			float sphere_R;
			if (is_spot)
				r5_light_spatial_sphere(R5_LV_CONE, posWS, L->get_direction(), L->get_range(), L->get_cone(),
				                        sphere_P, sphere_R);
			else
				r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f], L->get_range(), PI_DIV_2,
				                        sphere_P, sphere_R);
			//	light_vis.cpp:59.
			if (Device.vCameraPosition.distance_to(sphere_P) <= sphere_R * 1.01f + safe_area + sphere_R * 0.1f)
			{
				st.visible = true;
				st.inv_streak = 0;
				st.last_result_frame = frame;
				st.frame2test = frame + ::Random.randI(1, 3); // R4 delay_small_min/max
				continue;
			}

			if (!bound)
			{
				bound = true;
				//	The scope normally still holds the G-buffer set and this is a no-op
				//	re-bind. If a dispatch closed it, RCache's RT cache was
				//	invalidated by the dispatch; the explicit invalidate here makes
				//	the reopen unconditional even if that ever stops being true.
				const bool scope_was_open = RenderScopeVK.IsOpen();
				if (!scope_was_open)
					RCache.invalidate_RT();
				RCache.set_RT(rt_Position->pRT, 0);
				RCache.set_RT(rt_Color->pRT, 1);
				RCache.set_RT(rt_Heat->pRT, 2);
				RCache.set_RT(rt_MotionVectors->pRT, 3);
				RCache.set_ZB(rt_Depth->pZRT);
				RCache.set_RT_apply();
				RCache.set_Scissor(nullptr, "r5_occq");
				scope_ok = RenderScopeVK.IsOpen() ? true : false;
				if (!scope_ok)
					break; // a hull drawn outside a scope would be dropped and read as hidden
				if (occq_dbg)
				{
					//	First-hull draw state: is the depth the hulls test the scene's own, when was
					//	it last cleared, and what viewport/scissor the hull draws will see (H1, H2).
					CRender::OccqScopeProbe sp{};
					sp.frame = frame;
					sp.depth_view = u64((uintptr_t)RenderScopeVK.DepthView());
					sp.depth_image = u64((uintptr_t)RenderTargetsVK.ImageOf(RenderScopeVK.DepthView()));
					sp.scene_depth_image = u64((uintptr_t)RenderTargetsVK.ImageOf((VkImageView)rt_Depth->pZRT));
					sp.extent_w = RenderScopeVK.Extent().width;
					sp.extent_h = RenderScopeVK.Extent().height;
					sp.opens = RenderScopeVK.Opens();
					sp.depth_clear_frame = RenderScopeVK.LastDepthClearFrame();
					sp.depth_clear_opens = RenderScopeVK.LastDepthClearOpens();
					sp.depth_clear_who = RenderScopeVK.LastDepthClearWho();
					sp.open_cleared_depth = RenderScopeVK.OpenedWithDepthClear() ? true : false;
					sp.scope_was_open = scope_was_open;
					sp.scissor_enabled = RCache.m_scissor_enabled;
					sp.scissor = RCache.m_scissor;
					sp.vp_override_w = RCache.get_ViewportSizeOverride().x;
					sp.vp_override_h = RCache.get_ViewportSizeOverride().y;
					sp.depth_format = u32(RenderScopeVK.DepthFormat());
					RImplementation.occq_note_scope(sp);
				}
			}

			Fmatrix volume;
			u32 shape;
			if (is_spot)
			{
				shape = R5_LV_CONE;
				r5_light_volume_xform(posWS, L->get_direction(), L->get_right(), L->get_range(), L->get_cone(),
				                      R5_LV_CONE, volume);
			}
			else
			{
				shape = R5_LV_SPHERE_PART;
				r5_light_volume_xform(posWS, r5_lv_face_axis[f], no_roll, L->get_range(), PI_DIV_2,
				                      R5_LV_SPHERE_PART, volume);
			}

			const u32 idx = HWVK.OccqBegin(cmd);
			if (R5_OCCQ_NONE == idx)
				continue; // slot full / no frame: no information, fail open
			r5_set_pass(g_accum_mask.state, g_accum_mask.ps, g_accum_mask.dbg, &g_accum_mask.table,
			            g_accum_mask.tex[0]);
			r5_accum_volume_xforms(volume);
			Fmatrix wvp;
			wvp.mul(Device.mFullTransform, volume);
			RCache.set_c(m_const_names.m_WVP, wvp);
			RCache.set_CullMode(CULL_CCW);
			RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
			const u32 draws0 = DrawStatsVK.draws;
			r5_accum_draw_volume(g_accum_mask, shape);
			//	Right after the draw: the VS block's ring offset still names the slice this draw's
			//	descriptor bound. Ring bytes are read back (write-combined memory) for the first few
			//	hulls of the frame only.
			CRender::OccqIssueDiag diag{};
			if (occq_dbg)
			{
				diag.light_id = u32(uintptr_t(L) >> 4) & 0xFFFFFFu;
				diag.face = u8(f);
				diag.is_spot = is_spot ? 1 : 0;
				diag.dist = Device.vCameraPosition.distance_to(posWS);
				diag.range = L->get_range();
				//	The matrix in the byte layout VK_ConstantBufferShadow::set stores it (row r =
				//	column r of the engine matrix), hashed with the probe's FNV-1a.
				const float rows[16] = {wvp._11, wvp._21, wvp._31, wvp._41, wvp._12, wvp._22, wvp._32, wvp._42,
				                        wvp._13, wvp._23, wvp._33, wvp._43, wvp._14, wvp._24, wvp._34, wvp._44};
				auto fnv = [](const void* p, u32 n) {
					u32 h = 2166136261u;
					for (u32 i = 0; i < n; ++i)
						h = (h ^ static_cast<const u8*>(p)[i]) * 16777619u;
					return h;
				};
				diag.wvp_hash = fnv(rows, sizeof(rows));
				VK_ConstantProbe cp;
				vk_probe_constant(RCache.get_c(m_const_names.m_WVP), R_constants::BT_VertexBuffer, cp,
				                  occq_ring_reads < CRender::R5_OCCQ_DIAG_RING_READS);
				diag.ring_off = u32(-1);
				diag.where = '-';
				if (cp.found)
				{
					diag.flags |= CRender::OCCQ_D_PROBE;
					diag.ring_off = cp.ring_offset;
					diag.where = u8(cp.where[0] & ~0x20); // 'p','s','r','u','o','n' -> upper case
					//	A 3x4/2x4 reflection stores fewer rows than the 4x4 hashed above.
					if (cp.shadow_hash != fnv(rows, _min(cp.bytes, u32(sizeof(rows)))))
						diag.flags |= CRender::OCCQ_D_SHADOW_BAD;
					if (cp.ring_frame != frame)
						diag.flags |= CRender::OCCQ_D_STALE_FRAME;
					if (cp.ring_read)
					{
						++occq_ring_reads;
						diag.flags |= CRender::OCCQ_D_RING_READ;
						diag.ring_hash = cp.ring_hash;
						if (cp.ring_hash != cp.shadow_hash)
							diag.flags |= CRender::OCCQ_D_RING_BAD;
					}
				}
			}
			HWVK.OccqEnd(cmd, idx);
			if (DrawStatsVK.draws == draws0)
				HWVK.OccqCancel(idx); // PrepareDrawVK refused the draw: 0 samples would be a lie
			RImplementation.occq_record(idx, L, f, occq_dbg ? &diag : nullptr);
			//	Re-arm now so the harvest latency does not re-query this face meanwhile.
			st.frame2test = (st.visible && 0 == st.inv_streak) ? frame + 3 : frame + 1;
		}
	}
}

void CRenderTarget::phase_accumulate()
{
	m_vol_spot_written_this_frame = FALSE;
	if (!Valid() || !rt_Accumulator)
		return;
	R5VolumeXformScope restore_world;

	//	Bind the accumulator as the sole colour target WITH the scene
	//	depth-stencil (rt_Depth). Not every draw in this phase is
	//	stencil-gated: the sun cascades, the local-light containment mask and
	//	the reflected/GI draw all call set_Stencil, while the local volumetric
	//	cones draw with STENCILENABLE FALSE (vol_spot_init's state) and rely on
	//	the depth TEST alone. Both halves read the same attachment, and a scope
	//	is its attachment set, so rt_Depth must be attached at every draw in
	//	this scope or one group loses its gate and the other its occlusion. It
	//	is not attached once and left alone: every site in phase_accumulate
	//	that redirects the colour target
	//	elsewhere (the spot and point shadow walks, the
	//	spot shadow probe, the volumetric cones) re-binds rt_Accumulator WITH
	//	rt_Depth afterwards. A colour-only restore at any of those sites
	//	silently turns off every stencil and depth test in the rest of the
	//	phase. The accumulate bodies never SAMPLE depth; they unpack view
	//	position from rt_Position via s_position.
	//
	//	Ahead of the readiness gate below, and opened immediately rather than
	//	left for the first light draw to open. The clear is a load op, so it
	//	only happens when the scope actually opens - and the scope only opened
	//	when a light survived the culls. A frame with no dynamic lights, or one
	//	that returns early because accumulation is disabled, then kept the
	//	PREVIOUS frame's lighting in rt_Accumulator, and scene_lit in
	//	phase_composite samples s_accumulator unconditionally (composite_init
	//	binds it whenever rt_Accumulator exists) - stale light painted onto
	//	unlit surfaces. R4 has no such coupling: CRenderTarget::phase_accumulator
	//	clears rt_Accumulator once per frame under its dwAccumulatorClearMark
	//	gate, from a call site that runs regardless of light count
	//	(r4_R_render.cpp, DEFER_SELF_ILLUM). This is that contract: on every
	//	frame the composite samples the accumulator, its content starts at zero.
	//	The scene depth-stencil is attached for the whole phase. The sun's
	//	cascade partition is a stencil test against the markers the G-buffer
	//	pass and the sun mask wrote, and its finer cascades depth-clip against
	//	the scene depth; a depth-less scope silently forces both tests off.
	//	The local lights need it for the same two reasons: their containment
	//	mask tests this depth and writes their marker into this stencil.
	//	Only the colour clear is armed, so depth and stencil LOAD - the markers
	//	the base pass and the sun left are exactly what the mask compares
	//	against.
	//	Unlike rt_Accumulator below, rt_vol_spot is NOT cleared here: its
	//	writers clear it on first use (ensure_vol_spot_ready_for_write) and
	//	phase_volumetric_spot skips the combine on a frame none of them ran.
	//	Its other readers are gated on a writer having run this frame as well
	//	(the SSFX volumetric blur on m_ssfxvol_active_frame, which is only set
	//	by the cone writer). The buffer visualiser's raw view (mode 15) is the
	//	one reader with no such gate, and the generic2 alias is overwritten by
	//	the 3DSS reticle later in a frame, so that mode keeps the
	//	clear-every-frame contract. Opened ahead of the accumulate scope below,
	//	so the phase does not open rt_Accumulator, bounce to this target and
	//	reopen rt_Accumulator with the depth set.
	if (rt_vol_spot && 15 == r__vkdebug_gbuffer)
		ensure_vol_spot_ready_for_write(nullptr);

	r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
	RenderScopeVK.ClearNextOpen("accumulate", 0.f);
	RCache.set_RT_apply();
	m_accum_cleared_frame = TRUE; // R4's dwAccumulatorClearMark: this frame's clear is armed
	//	R4's phase_accumulator does this in the same place, for the same
	//	reason: the stencil was cleared with the depth buffer at frame start,
	//	so the per-light marker sequence restarts from its first value here.
	r5_accum_marker_reset(m_light_marker);

	if (!m_accum_ready)
	{
		//	Latched like SSAO and metering: a failed init must not retry -
		//	each retry recreated both accumulation shaders, once per frame.
		//	The scope above is already open and cleared by the time either of
		//	these returns, which is the whole point of doing it first.
		if (m_accum_failed)
			return;
		m_accum_ready = accum_init();
		if (!m_accum_ready)
		{
			m_accum_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK accum: setup failed, dynamic lights disabled");
			return;
		}
	}

	//	Volumetric cones are best-effort, not fatal: unlike m_accum_failed
	//	above, a setup failure here does not return - surface lighting keeps
	//	working, only the cones are missing. See vol_spot_init's own comment.
	if (!m_vol_spot_ready && !m_vol_spot_failed)
	{
		m_vol_spot_ready = vol_spot_init();
		if (!m_vol_spot_ready)
		{
			m_vol_spot_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol spot: setup failed, volumetric cones disabled");
		}
	}
	//	pfx_volumetric_mode can change live, so this is asked for every frame and
	//	built the first time it is 1. Best-effort like the cones above: the mode
	//	is a cvar the .peak volumetrics mod sets, and its pixel pair ships with
	//	that mod, so a missing pair is a reported fallback to the slice pass, not
	//	an error.
	if (1 == ps_pfx_volumetric_mode && m_vol_spot_ready && !m_vol_lv_ready && !m_vol_lv_failed)
	{
		m_vol_lv_ready = vol_lv_init();
		if (!m_vol_lv_ready)
		{
			m_vol_lv_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "pfx_volumetric_mode 1 requested - r3\\pfx_volumetric_light is unavailable or failed to "
			    "build (the .peak volumetrics mod provides it), lights keep accumulating through the "
			    "standard volumetric path");
		}
	}

	//	FIRST writer into the freshly cleared accumulator. The mounted sun
	//	element carries no blend and replaces what it finds, so every local
	//	light below has to come after it.
	sun_accum();

	//	Device.mView/mProject read here are the SAME bytes R4 reads at its own
	//	accum entry (r4_rendertarget_accum_spot.cpp; accum_point.cpp;
	//	accum_reflected.cpp, all `RCache.set_xform_view(Device.mView)` etc.) -
	//	both renderers read them after CCameraManager::ApplyDevice and
	//	device.cpp's once-per-frame Matrices block have already run, and
	//	nothing writes Device.mView again before or during CRender::Render().
	//	No camera-frame split between scene and lights exists here; verified
	//	against r4_R_render.cpp and r4_rendertarget_phase_scene.cpp (R4's scene
	//	pass never rebinds view/project itself, relying on RCache's own
	//	SetCacheXform cache from device.cpp instead - byte-identical to the
	//	value read here either way). Per-light view-space transforms below
	//	(posVS/dirVS) use the same Device.mView directly; the spot/point cookie
	//	and shadow projection (build_spot_xform, r5.cpp) is built from the
	//	LIGHT's own live position/direction, never from Device.mView, matching
	//	R4's own always-current unshadowed arm (see this file's comment below).
	//	c_proj/m_inv_view are TABLE-RELATIVE constants:
	//	RCache.set_c(LPCSTR,...) resolves the name against whichever ctable is
	//	CURRENTLY BOUND and either no-ops or writes into a foreign table
	//	otherwise. Nothing has bound an accumulation table yet at this point in
	//	the function - only set_VS above has run - so an upload HERE would
	//	stage into whatever table the PREVIOUS frame's last r5_set_pass left
	//	bound, never this frame's own R5AccumPass table or g_vol_spot_table.
	//	r5_set_accum_recon_constants uploads both from the local
	//	computed below, right after each of this loop's own r5_set_pass calls,
	//	matching R4's own order - RCache.set_Element binds the table FIRST,
	//	per-light constants follow. Device.mView does not change across this
	//	loop, so one inverse here is correct for every light.
	Fmatrix inv_view;
	inv_view.invert(Device.mView);

	//	N_behind is the coarse z-reject that predates the scissor bound;
	//	n_offscreen is the bound's OWN empty-rect skip. They are reported
	//	separately because a single number makes a missing-light report
	//	unattributable - the whole point of the census is to say which
	//	mechanism dropped a light. R4's per-light occlusion-query visibility
	//	test (light::vis_prepare()/vis_update(), xrRender/light_vis.cpp) is not
	//	a reject counted here: its port is phase_occq plus the r__vk_light_occq
	//	gate in the light loop below (CRender::light_occq_visible), with its own
	//	census (g_occq_*). Where R4 runs it, it is redundant with the per-pixel
	//	att<=0 reject g_AccumPointPS/g_AccumSpotPS already carry below - see
	//	CLight_R5::m_hom's comment (r5.h) for the full chain, and why the actual
	//	bleed-through-walls fix is R4's sector-limited shadow-map content gather
	//	(light::export_ -> lights_render.cpp), not this.
	u32 n_point = 0, n_spot = 0, n_shadowing = 0, n_behind = 0, n_bounded = 0, n_offscreen = 0;
	//	Camera frustum the six-face loop below tests each point-light face's
	//	wedge box against (CRender::point_face_camera_culled). Built HERE, from the
	//	current frame's Device.mFullTransform - the matrix r5_accum_set_volume_xform
	//	projects every wedge hull with - not from the once-per-frame ViewBase, with
	//	LRTB + far and NO near plane so a light straddling or behind the camera never
	//	pops.
	CFrustum point_cull_cam;
	point_cull_cam.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);
	//	There is no ranking or single-owner pre-pass for the shadow maps: every
	//	shadowing spot below gets its own fresh render this frame, so there is
	//	nothing to rank, grant, or evict.

	//	Likewise every shadowing point light below gets its own turn at
	//	rt_point_smap[6] (see point_shadow_active at its use site), the same
	//	reused-serially-per-light storage as spot's rt_spot_smap, so there is no
	//	ownership to pick. The main loop's existing n_behind/n_offscreen culls
	//	(above) gate every point light before it reaches point_shadow_active,
	//	exactly mirroring spot's own structure.

	//	See the tracking inside the loop for why these exist.
	float dbg_widest_range = 0.f, dbg_widest_cone = 0.f;
	float dbg_nearest_dist = 1e9f, dbg_nearest_range = 0.f, dbg_nearest_cone = 0.f;
	BOOL dbg_widest_spot = FALSE, dbg_nearest_spot = FALSE;
	//	Per-light spot shadow census: how many shadowing spots actually got a
	//	fresh depth pass this frame. Every spot light that reaches this point in
	//	the loop (i.e. survived the n_behind/n_offscreen culls above) renders, so
	//	n_smap_rendered is simply the spot-only share of n_shadowing; the only way
	//	a shadowing spot skips a render is !m_spot_smap_ok, a whole-subsystem init
	//	failure already reported separately at startup, not a per-light outcome
	//	worth a counter.
	u32 n_smap_rendered = 0, n_smap_considered = 0, n_smap_draws = 0;
	//	Admission: how many shadow-requesting lights (spot lights whole, point
	//	lights per-face) were dropped outright on a confirmed zero-caster
	//	capture - see render_spot_smap/render_point_smap's own admission
	//	comment (r5.cpp) for the full R4 re-derivation this counts against.
	//	No "degraded to unshadowed" counterpart exists: a required
	//	local map's own production never self-truncates, and a genuine
	//	allocation failure during one is a Debug.do_exit, not a silent
	//	admission outcome.
	u32 n_dropped_zero_caster = 0;
	//	Parity residual: how many lights the full admission drop below
	//	(r__dsgraph_render.cpp's gate, ported) removed from the frame entirely
	//	- see that call site's own comment for why this is a DIFFERENT count
	//	from n_shadowing.
	u32 n_lod_dropped = 0;
	//	Per-light census, -dxdebug only, throttled to one burst every 5 s -
	//	names WHICH lights rendered this frame, since the aggregate count
	//	alone cannot single out the torch from a wall lamp. Pointer is the
	//	identity key; position tells a stationary lamp from the moving
	//	headlamp across bursts.
	static u32 rank_census_logged = 0;
	const bool rank_census = RenderDebug::Enabled() && r5_throttled(rank_census_logged, 5000);
	//	One row per spot light rendered this frame, up to
	//	R5_SPOT_SMAP_CENSUS_ROWS - the per-light CPU/ring/caster breakdown.
	//	Fixed at the same 8
	//	VK_SpotSmapSlotName's own table caps at (vkRenderTarget.cpp) - a
	//	diagnostic table bound, NOT a rendering cap: a 9th-and-later shadowing
	//	spot in one frame still renders and accumulates fully, it just has no
	//	dedicated named GPU row or CPU/ ring breakdown row in this on-demand
	//	instrumentation. Row index is the same 0-based render-order ordinal
	//	VK_SpotSmapSlotName keys the GPU row by, captured below as census_slot
	//	= n_smap_rendered BEFORE that counter's own increment.
	static constexpr u32 R5_SPOT_SMAP_CENSUS_ROWS = 8;
	struct R5_SpotSmapSlotCensus
	{
		u64 cpu_ticks = 0;
		u64 ring_bytes = 0;
		u32 static_considered = 0, static_draws = 0, static_ssa_rejected = 0;
		u32 dynamic_considered = 0, dynamic_draws = 0;
		BOOL detail_ran = FALSE;
	};
	R5_SpotSmapSlotCensus spot_smap_census[R5_SPOT_SMAP_CENSUS_ROWS] = {};
	//	How many spot lights actually drew a volumetric cone this frame -
	//	needs 'shadowed' (the same prerequisite as the shadow
	//	census above) and CLight_R5::get_volumetric.
	u32 n_vol_spot = 0;
	//	Real subset of n_vol_spot: incremented ONLY inside the shadowed-cone
	//	draw branch below (is_spot && shadowed), never in the gate-passed-
	//	but-neither-branch-fired fallthrough n_vol_spot also counts - see
	//	that branch's own increment site for why this is a true subset,
	//	safe to subtract from n_vol_spot for a real degraded count.
	u32 n_vol_spot_shadowed_draws = 0;
	//	Breakdown of the volumetric-cone gate below (L->is_shadowing() &&
	//	m_vol_spot_ready && L->get_volumetric() &&
	//	ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS)) - n_vol_spot alone says
	//	how many cones drew, not which term dropped the rest.
	u32 n_vol_considered = 0, n_vol_shadowed = 0, n_vol_capable = 0;
	//	Point-volumetric-shadow parity: same shape as the spot counters above,
	//	minus a pre-draw 'shadowed' GATE term (neither light type's cone DRAW
	//	gate reads 'shadowed' - see the gate's own comment at the call site for
	//	why spot dropped it too) but WITH a post-draw shadowed-SAMPLE term
	//	point now genuinely has: n_vol_point_shadowed counts cones whose per-
	//	face point shadow maps (/rt_point_smap[6]) actually drove the march's
	//	spot_shadow() term, as opposed to the degraded unshadowed fallback.
	u32 n_vol_point = 0, n_vol_point_considered = 0, n_vol_point_capable = 0, n_vol_point_shadowed = 0;
	//	Colour-clear consumptions so far this frame. The accumulator and
	//	volumetric clears above have already been consumed; the light loop
	//	must add ZERO. Any additional clear means a clear armed elsewhere was
	//	consumed by a scope reopened inside the loop, discarding every light
	//	accumulated up to that point. That is invisible from the light counters,
	//	which report draws issued rather than draws retained.
	const u32 clears_before_loop = RenderScopeVK.ColorClearOpens();
	//	Light draws that landed somewhere other than rt_Accumulator - see the
	//	check at the surface Render() call.
	u32 n_wrong_rt = 0;
	//	Reflected/GI samples actually drawn this frame - R4's own census line
	//	has no direct counterpart (its overlay never broke reflected out
	//	separately), so this is a separate counter, printed below as its own
	//	line.
	u32 n_gi_reflected = 0;
	//	R4's fog-distance reject (Light_DB.cpp add_light) - a light beyond
	//	the environment's fog distance never reaches export_() on R4 and so
	//	never accumulates. Counted here, not folded into n_lod_dropped: a
	//	different R4 gate, a different rejection reason.
	u32 n_fog_rejected = 0;
	//	Null env alone, separate from n_fog_rejected - exposes the
	//	null-env path for a future fail-open/fail-closed decision without
	//	changing today's fail-closed policy (every light is still rejected
	//	below when fog_env is null).
	u32 n_fog_env_null = 0;
	//	Squared, same units as the compare below, and -1 when the gate saw no
	//	candidate at all so the census can print n/a instead of a false 0 m.
	float f_fog_farthest_sq = -1.f;
	//	How many lights actually REACHED the fog compare, so a zero drop can
	//	be read against a real denominator rather than an assumed one.
	u32 n_fog_candidates = 0;
	//	R4 reads CurrentEnv unguarded in that same gate and would crash
	//	without one; R5 fails CLOSED instead, same shape as
	//	UpdateStaticLightFeed's identical guard (r5.cpp) - no environment
	//	means this gate rejects every light it sees this frame, never admits
	//	every distance.
	const CEnvDescriptorMixer* fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;
	//	R4's OTHER admission-line term (this block's own comment above the
	//	get_LOD() gate) - counted separately from n_lod_dropped, the same
	//	reason n_fog_rejected stays separate from both: a different R4
	//	rejection reason, not the same gate.
	u32 n_sector_rejected = 0;
	//	Population that reached and PASSED the sector gate, so a zero
	//	rejection count can be read against a real denominator rather than
	//	an assumed one - same discipline as n_fog_candidates above.
	u32 n_sector_admitted = 0;
	//	The five-branch census (r5_sectors.cpp) is frame-scoped like the
	//	counters above, but lives in a different translation unit - reset
	//	here explicitly rather than relying on a local declaration.
	g_sector_admission_trivial = 0;
	g_sector_admission_seed_unresolved = 0;
	g_sector_admission_walk_empty = 0;
	g_sector_admission_visible = 0;
	g_sector_admission_not_visible = 0;

	for (CLight_R5* L : RImplementation.v_all_lights)
	{
		if (!L->get_active())
			continue;

		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;

		//	Parity residual (r5.h's is_shadowing() comment): R4's admission
		//	gate (r__dsgraph_render.cpp, `L->get_LOD() > ps_r2_shadow_lod_min
		//	&& L->has_light_visible_from_sectors(*this)`) drops a rejected
		//	light from RImplementation.Lights ENTIRELY, before it is ever
		//	classified shadowed/unshadowed - it casts no shadow AND contributes
		//	no unshadowed light either. This block is only the get_LOD() half
		//	of that AND; the has_light_visible_from_sectors half is the
		//	separate CRender::light_visible_from_sectors gate immediately
		//	below (r5_sectors.cpp), counted on its own rather than folded in
		//	here.
		//	get_LOD() short-circuits to 1.f for a non-shadow-casting light
		//	(r5.h), and ps_r2_shadow_lod_min's range is [0,1] with a 0.02
		//	default - so with any ordinary cvar value this test can only ever
		//	reject a light with its own shadow flag set, exactly mirroring R4
		//	(light::get_LOD(), light.cpp, has the identical `if
		//	(!flags.bShadow) return 1` short- circuit). get_shadow() (r5.h),
		//	not is_shadowing(), is the term to read here: is_shadowing() also
		//	folds g_r5_noshadows, but R4's own -noshadows/-r4_dev suppression
		//	clears flags.bShadow at LOAD time, which makes get_LOD() return 1
		//	unconditionally for every light and so makes THIS gate a no-op
		//	under -noshadows too - folding g_r5_noshadows into the term below
		//	as well keeps that no-op behaviour instead of starting to drop
		//	lights -noshadows never would on R4.
		if (L->get_shadow() && !g_r5_noshadows && L->get_LOD() <= ps_r2_shadow_lod_min)
		{
			++n_lod_dropped;
			continue;
		}

		//	R4's has_light_visible_from_sectors half of the same admission
		//	line the get_LOD() gate above ports - ported as
		//	CRender::light_visible_from_sectors (r5_sectors.cpp); see that
		//	definition for the fail-open rules and the exact R4 citation.
		if (!RImplementation.light_visible_from_sectors(L))
		{
			++n_sector_rejected;
			continue;
		}
		++n_sector_admitted;

		//	R4's fog-distance reject (Light_DB.cpp add_light), metered from
		//	this light's own registration-sphere centre exactly as that gate
		//	is - a cone's enclosing sphere can sit a whole radius down the
		//	beam from the light, so metering from raw position rejects a
		//	spot dozens of metres too early or too late.
		if (!fog_env)
		{
			++n_fog_rejected;
			++n_fog_env_null;
			continue;
		}
		{
			Fvector fog_sphere_P;
			float fog_sphere_R;
			L->registration_sphere(fog_sphere_P, fog_sphere_R);
			const float fog_dist_sq = Device.vCameraPosition.distance_to_sqr(fog_sphere_P);
			++n_fog_candidates;
			//	Farthest candidate the gate actually SAW, admitted or not, so
			//	a zero rejection count can be told apart from a gate that
			//	never fires: a run whose farthest light sits well inside
			//	fog_distance proves nothing about the comparison itself.
			if (fog_dist_sq > f_fog_farthest_sq)
				f_fog_farthest_sq = fog_dist_sq;
			if (fog_dist_sq > _sqr(fog_env->fog_distance))
			{
				++n_fog_rejected;
				continue;
			}
		}

		//	Transform position and direction into view space, exactly
		//	as R4 does in accum_point (r4_rendertarget_accum_point.cpp)
		//	and accum_spot. The shader works in view-space coordinates.
		Fvector posVS, dirVS;
		Device.mView.transform_tiny(posVS, L->get_position());
		const float effectiveRange = L->get_range() * 0.95f;
		const float invRangeSq = 1.f / (effectiveRange * effectiveRange);

		//	Widest and nearest light of the frame, for the census below. A
		//	light that floods the whole screen does it by having an enormous
		//	range (att = saturate(1 - distSq*invRangeSq) never falls off) or,
		//	for a spot, a cone wide enough that cone_falloff saturates - and
		//	neither is visible from the counters, which only say a light was
		//	DRAWN. Tracked here because this is the one place both values are
		//	in hand before any reject runs.
		if (effectiveRange > dbg_widest_range)
		{
			dbg_widest_range = effectiveRange;
			dbg_widest_spot = (type == IRender_Light::SPOT);
			dbg_widest_cone = L->get_cone();
		}
		//	The torch rides the camera, so 'nearest' finds it without needing
		//	any way to identify it.
		const float dbg_d = posVS.magnitude();
		if (dbg_d < dbg_nearest_dist)
		{
			dbg_nearest_dist = dbg_d;
			dbg_nearest_range = effectiveRange;
			dbg_nearest_spot = (type == IRender_Light::SPOT);
			dbg_nearest_cone = L->get_cone();
		}

		//	Point check: is the light sphere visible at all? If the
		//	sphere centre is behind the camera and farther than its
		//	radius, no pixel will be lit. This is a coarse reject: the
		//	shader still does per-pixel range checks on every fragment.
		//	R4 has a dsgraph Bounds check (r4.h) that R5 lacks;
		//	this one-line gate catches most offscreen lights at low
		//	cost.
		if (posVS.z + effectiveRange < 0.f)
		{
			++n_behind;
			continue;
		}

		//	Bound the draw to the light's screen rect. R4 gets this from a
		//	stencil volume; under Vulkan one dynamic-state call buys the same
		//	saving, because the scissor is already dynamic on every pipeline.
		//	An empty rect means the sphere projected to nothing on screen - the
		//	fine half of the coarse z-reject above.
		//	`rect` is zero-initialised and `have_rect` records whether
		//	r5_light_scissor actually populated it: r5_light_scissor leaves `rect`
		//	unwritten on its early-return branches (eye inside the sphere,
		//	silhouette crossing the near plane, an unbounded axis). The downstream
		//	reads (the smap-walk and vol-spot RT restores below) must not re-test
		//	the rect's own fields (`rect.x2 > rect.x1 && rect.y2 > rect.y1`) as a
		//	proxy for that - on an unwritten rect they read uninitialised stack
		//	memory, the SAME memory the surrounding float locals (posVS, dirVS,
		//	light_vp) just occupied, so it decodes as plausible small floats
		//	instead of visibly-wrong garbage. Whether the leftover bit pattern
		//	happened to satisfy the test would decide whether that light's next
		//	draw got vkCmdSetScissor'd with float bits reinterpreted as a
		//	device-pixel rect. get_is_playerlight() (the headlamp) is usually the
		//	light closest to the eye, so it is the most likely to take the
		//	eye-inside-sphere early-out, which makes the symptom state-dependent
		//	rather than a steady per-frame count.
		Irect rect{};
		const BOOL have_rect = r5_light_scissor(posVS, effectiveRange, m_width, m_height, rect);
		if (have_rect)
		{
			if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1)
			{
				++n_offscreen;
				continue;
			}
			RCache.set_Scissor(&rect, "r5_light_scissor");
			++n_bounded;
		}
		else
			RCache.set_Scissor(nullptr, "r5_light_scissor(none)");

		//	Count shadowing lights: they still accumulate unshadowed
		//	below, but the log reports the gap.
		if (L->is_shadowing())
			++n_shadowing;

		const BOOL is_spot = (type == IRender_Light::SPOT);
		//	Hoisted out of the is_spot block below so they still exist after it
		//	closes: the volumetric draw (after the common Render() call at the
		//	bottom of the loop) needs shadowed/light_vp/cos_half/ cone_inv for
		//	exactly the light the surface pass just used them for, not re-
		//	derived.
		BOOL shadowed = FALSE;
		//	Which of the three sites that write `shadowed` produced this
		//	frame's value, for the flip record far below. A string literal set
		//	where the decision is made, never re-derived at the record: when
		//	every gate input is identical across a flip, the site is the only
		//	thing left that can explain it. Ungated - one pointer store per
		//	light, and gating it on RenderDebug::Enabled() would make the first record
		//	after a console toggle report a stale site.
		LPCSTR shadowed_site = "gate_not_entered";
		//	R4 bForward_Shadows for this spot (render_spot_smap's own
		//	out_transluent comment, r5.h) - selects SE_L_TRANSLUENT at the
		//	accumulate pass pick below.
		BOOL spot_transluent = FALSE;
		//	Identity, not uninitialized: the unshadowed-no-cookie path never
		//	OVERWRITES this but still uploads it, and the shader gates every
		//	read on its own shadow/cookie enables, so the VALUE is never
		//	consumed on that path. Uploading uninitialized stack bytes would
		//	be UB and would put garbage floats in the constant ring.
		Fmatrix light_vp = Fidentity;
		float cos_half = 1.f, cone_inv = 0.f;
		//	The point branch below issues its OWN per-face draw for
		//	every rendered face, and its own per-draw rt_Accumulator landing
		//	check with them. This flag tells the single shared check below the
		//	if/else to skip itself when that loop already ran one per face.
		BOOL point_faces_checked = FALSE;
		//	Point-volumetric-shadow parity: hoisted out of the point branch
		//	below for the same reason shadowed/light_vp/cos_half/cone_inv
		//	above are - the shared volumetric draw after the branch needs
		//	this SAME light's own per-face point shadow state (which faces
		//	actually rendered this frame, and their build_point_xform
		//	matrices) to shadow its cone, not a freshly-zeroed default.
		BOOL point_shadow_active = FALSE;
		Fmatrix face_xform[6];
		BOOL face_rendered[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		//	Admission: per-face analogue of the spot admission below - R4
		//	admits each OMNIPART sub-light (this face's own equivalent)
		//	independently, see render_point_smap's own comment (r5.cpp) for the
		//	full citation. face_admitted FALSE drops this face's draw entirely
		//	(confirmed zero caster, non-volumetric - its wedge goes dark this
		//	frame, matching R4). No degraded/truncated counterpart exists any
		//	more: this face's own map never self-truncates, and a genuine
		//	allocation failure during its production is a Debug.do_exit
		//	(render_point_smap's own comment), not a state this loop observes.
		BOOL face_admitted[6] = {TRUE, TRUE, TRUE, TRUE, TRUE, TRUE};
		//	R4 bForward_Shadows for this face (render_point_smap's own
		//	out_transluent comment, r5.h) - selects SE_L_TRANSLUENT at the
		//	per-face accumulate draw below instead of SE_L_NORMAL/FULLSIZE.
		BOOL face_transluent[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		//	Set by the accumulate loop below for each face that actually ISSUED
		//	its wedge draw. R4 fires render_indirect once per child it
		//	accumulates and never for a child it dropped, so this - not
		//	face_rendered, which only says the capture ran - is the per-face GI
		//	draw list.
		BOOL face_accumulated[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		bool point_any_face = false;
		//	Faces the camera cull skipped this light (never submitted to
		//	render_point_smap, so face_rendered stays FALSE for them) and the
		//	whole-light verdict. Kept apart from failed faces - a face whose
		//	render_point_smap call returned rendered == FALSE - because the two
		//	mean opposite things for the degrade guard below.
		BOOL face_cam_culled[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		BOOL point_light_all_culled = FALSE;
		if (is_spot)
		{
			Device.mView.transform_dir(dirVS, L->get_direction());
			dirVS.normalize_safe();
			const float half_cone = L->get_cone() * 0.5f;
			cos_half = cosf(half_cone);
			//	Fixed smoothstep band outside the cone. R4 uses a
			//	spot texture; this approximates it.
			const float cos_falloff = cosf(half_cone * 1.05f);
			cone_inv = 1.f / (cos_half - cos_falloff + 1e-6f);

			//	Depth pass FIRST, before this light's own state/constants are
			//	set below: render_spot_smap draws level statics through a
			//	completely different pipeline and RT scope, so anything set
			//	here ahead of it would just be overwritten before this light's
			//	own RCache.Render ever sees it. Every shadowing spot renders -
			//	there is no slot-ranking gate that could hand a place to
			//	arbitrary neighbours - so the torch, the only light in the scene
			//	with get_volumetric(), can never lose its slot and have its
			//	volumetric beam appear and vanish with what else is in view.
			if (L->is_shadowing() && !rt_spot_smap)
				Debug.do_exit("VK: required spot shadow map is unavailable.");
			//	Occlusion gate (r__vk_light_occq 1): a shadowed spot whose stored
			//	occlusion verdict is not visible renders neither its shadow map nor
			//	its accumulation - the same `continue` the zero-caster admission
			//	below takes, one step earlier so no caster walk is spent. Reached
			//	only for non-volumetric lights (light_occq_visible exempts
			//	volumetric, HUD and torch lights), so the volumetric cone that
			//	follows this branch can never be skipped by it; the zero-caster
			//	rule below is untouched. phase_occq still queries this spot next
			//	frame, which is how it un-hides.
			if (m_spot_smap_ok && L->is_shadowing() && !RImplementation.light_occq_visible(L, 0))
				continue;
			if (m_spot_smap_ok && L->is_shadowing())
			{
				R5_PHASE(R5P_smap_spot);
				//	No scissor during the shadow walk - it is a light-space
				//	depth pass over the WHOLE spot-smap target, not a
				//	screen-space one, and the rect above still describes
				//	THIS light's screen bound for the accumulate draw below.
				RCache.set_Scissor(nullptr, "r5_light_scissor(smap walk)");
				u32 c = 0, d = 0;
				BOOL any_casters = FALSE, transluent = FALSE;
				//	This light's own render-order ordinal, 0-based, captured
				//	BEFORE n_smap_rendered's own increment below - the row
				//	every per-light number in this block is keyed by, including
				//	the GPU row SetPassName arms just below. All of it
				//	-dxdebug-gated per the instrumentation's own scope: a
				//	release frame pays none of it, not even the QPC/ring reads.
				//	rt_spot_smap is a single target, so census_slot (render order) is the
				//	only index this block needs.
				const u32 census_slot = n_smap_rendered;
				u64 census_t0 = 0, census_ring0 = 0;
				if (RenderDebug::Enabled())
				{
					census_t0 = CPU::QPC();
					census_ring0 = u64(ConstantRingVK.cursor);
					if (census_slot < R5_SPOT_SMAP_CENSUS_ROWS)
						RenderScopeVK.SetPassName(VK_SpotSmapSlotName(census_slot));
				}
				RImplementation.render_spot_smap(L, light_vp, c, d, any_casters, transluent);
				spot_transluent = transluent;
				n_smap_considered += c;
				n_smap_draws += d;
				shadowed = TRUE;
				shadowed_site = "smap_rendered";
				++n_smap_rendered;
				if (rank_census)
					VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot rank: L=%p pos=(%.1f,%.1f,%.1f) vol=%d RENDERED (uncapped)",
					    L, VPUSH(L->get_position()), L->get_volumetric() ? 1 : 0);

				//	Render_spot_smap's own scope replaced this one - reopen it
				//	exactly as the top of this function did, LOADING rather
				//	than clearing (phase_scene_begin's contract: every later
				//	switch inside a phase loads), so every light accumulated
				//	earlier in this loop survives.
				//	The scene depth-stencil comes back with it: the mask passes
				//	that confine this light read that depth and write their
				//	marker into that stencil.
				r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();
				if (have_rect)
					RCache.set_Scissor(&rect, "r5_light_scissor(smap restore)");
				//	And the VERTEX shader, which the caster walk replaced with a
				//	static-geometry one through RCache.set_Element. This function
				//	binds g_comp_vs ONCE before the light loop and r5_set_pass
				//	sets only the pixel shader, so without this restore every
				//	light after the first shadowed one ran its full-screen
				//	triangle through a VS expecting real vertex input and
				//	rasterised nothing. Such a light still counts as drawn
				//	everywhere it is measured - correct target, correct blend, no
				//	clear, no validation error - which is why the census read
				//	healthy while rt_Accumulator went dark, and why the survivors
				//	were exactly the lights enumerated ahead of the first
				//	shadowed spot.

				//	dxdebug only, throttled to ~1/s: see r5_spot_shadow_probe's
				//	own comment (above r5_set_scene_shadow_constants) for what
				//	this settles. rt_spot_smap is back in
				//	SHADER_READ_ONLY_OPTIMAL at this point - the reopen above
				//	just closed the depth-write scope that held it.
				if (RenderDebug::Enabled())
				{
					static u32 next_probe = 0;
					if (r5_throttled(next_probe, 1000))
					{
						VkImage smap_img = (VkImage)rt_spot_smap->pTexture->surface_get_raw();
						const VkImageAspectFlags smap_aspect =
							RenderTargetsVK.AspectOf((VkImageView)rt_spot_smap->pZRT);
						//	N_smap_rendered/c/d: THIS light's own ordinal and
						//	caster counts, not the frame-wide
						//	n_smap_considered/n_smap_draws - see
						//	r5_spot_shadow_probe's comment for why that
						//	distinction matters here. Cycle which slot gets
						//	measured: the throttle fires once a second and the
						//	FIRST shadowed light reaches it every time, so a
						//	single static target would only ever sample slot #1 -
						//	the head-mounted torch, the light least likely to be
						//	embedded in geometry - and lights 2 and 3 would stay
						//	invisible to this instrument, though they are the only
						//	candidates a composite-time map view ever shows as
						//	near-filled. One buffer, so one light per tick, rotating.
						static u32 stat_turn = 0;
						//	rt_spot_smap's real bound size, not a flat 1024 -
						//	the bucket cache (ensure_spot_smap_size's own
						//	comment) means the bound target can legitimately be
						//	768/1024/1280/1536, and a flat 1024 readback against
						//	a 768 image is an out-of-bounds vkCmdCopyImageToBuffer
						//	(imageOffset.x 0 + extent.width 1024 > subresource
						//	width 768, VUID-vkCmdCopyImageToBuffer-imageSubresource-07971).
						const u32 smap_px = rt_spot_smap->dwWidth;
						if (n_smap_rendered == (stat_turn % R5_SPOT_SMAP_CENSUS_ROWS) + 1)
						{
							r5_spot_map_stats(L, smap_img, smap_aspect, smap_px, n_smap_rendered, d);
							++stat_turn;
						}
						r5_spot_shadow_probe(L, light_vp, smap_img, smap_aspect, smap_px, 0, n_smap_rendered, c, d); // near
						r5_spot_shadow_probe(L, light_vp, smap_img, smap_aspect, smap_px, 1, n_smap_rendered, c, d); // far
					}

					//	The probes record their readback OUTSIDE any rendering scope -
					//	barriers are illegal inside one - and leave it CLOSED. Nothing
					//	between here and this light's accumulation draw changes a render
					//	target, so without this re-open that draw reaches the backend with
					//	no scope and is silently skipped (vkDraw.cpp reports it once as
					//	"draw reached the backend with no rendering scope open"), and the
					//	light contributes nothing for that frame.
					//	That would be an INSTRUMENT-induced flicker: once per probe interval,
					//	on whichever light the probe sampled, visible only under -dxdebug.
					//	invalidate_RT first: the targets here are the SAME ones already
					//	staged, so set_RT raises no change flag and set_RT_apply returns
					//	without re-opening anything. Re-staging alone is a no-op.
					RCache.invalidate_RT();
					r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
					RCache.set_RT_apply();
					if (have_rect)
						RCache.set_Scissor(&rect, "r5_light_scissor(probe restore)");
				}

				//	This slot's row, filled AFTER the dxdebug probe block above
				//	so the CPU/ring window matches R5P_smap_spot's own full
				//	extent, not just render_spot_smap's call.
				//	static/dynamic/detail read from r5.cpp's own externs
				//	(declared near this file's top) - they are reset and
				//	refilled by render_spot_smap every call, so this is THIS
				//	light's breakdown, not a running total.
				if (RenderDebug::Enabled() && census_slot < R5_SPOT_SMAP_CENSUS_ROWS)
				{
					R5_SpotSmapSlotCensus& census = spot_smap_census[census_slot];
					census.cpu_ticks = CPU::QPC() - census_t0;
					census.ring_bytes = u64(ConstantRingVK.cursor) - census_ring0;
					census.static_considered = g_spot_smap_static_considered;
					census.static_draws = g_spot_smap_static_draws;
					census.static_ssa_rejected = g_spot_smap_static_ssa_rejected;
					census.dynamic_considered = g_spot_smap_dynamic_considered;
					census.dynamic_draws = g_spot_smap_dynamic_draws;
					census.detail_ran = g_spot_smap_detail_ran ? TRUE : FALSE;
				}

				//	Admission, re-derived from xrRender/lights_render.cpp - see
				//	render_spot_smap's own comment, r5.cpp, for the full R4
				//	citation. R4's own admission rule: a shadowed light whose
				//	capture (static OR dynamic, grass/detail excluded - R4
				//	decides admission BEFORE its grass draw) came back
				//	genuinely empty is never pushed into L_spot_s and therefore
				//	never reaches accum_spot() at all that frame: dropped, not
				//	accumulated unshadowed. The volumetric exception is R4's
				//	else-if - a volumetric light still joins L_spot_s (and
				//	therefore still marches its cone) even with zero casters,
				//	so it is excluded here and falls through to the normal
				//	shadowed path with its now-empty (cleared-to-far) map.
				//	There is no third, truncated-capture case any more:
				//	render_spot_smap's own map never self-truncates, so
				//	`shadowed` set TRUE above already reflects a genuinely
				//	complete capture by the time this gate runs.
				if (!any_casters && !L->get_volumetric())
				{
					++n_dropped_zero_caster;
					continue;
				}

				//	Paired torch evidence lane (R4's spot walk logs the matching record,
				//	xrRenderPC_R4/lights_render.cpp). get_is_playerlight() is TRUE for exactly
				//	the actor's own torch/flashlight (Torch.cpp/Flashlight.cpp
				//	call set_is_playerlight(true) on load), so this never
				//	fires for an NPC's light. Placed AFTER the admission gate
				//	above so `shadowed` already carries this frame's FINAL
				//	value, not a pre-gate one - a fully-dropped empty-caster
				//	walk's `continue` (this line never reached that frame) is
				//	a real R4-admission outcome, not a stale snapshot. Shared
				//	base fields, in R4's order:
				//	active/type/shadowed/range/cone/virtual_size/cookie/pos/
				//	dir/right/smap_size/static+dynamic+detail counts. R5-only
				//	tail: first_candidate
				//	is 'n/a' - neither render_smap_static nor r5_render_smap_
				//	dynamic currently reports which caster it visited first,
				//	and this line does not invent one; probe is 'n/a' for
				//	the same reason - r5_spot_shadow_probe's readback lives
				//	in its own file-local statics on its own throttle cadence
				//	and is not cross-referenced here rather than guessed at.
				//
				//	Per-light episode, keyed on the light: a wall-clock
				//	throttle shared by every player light would let a torch and
				//	a flashlight admitted in the same second yield a single
				//	record, and the second light's admission outcome would never
				//	be written down. The tuple below
				//	is the DISCRETE half of the record - the fields whose
				//	change is the event worth a line; range/cone/pos/dir/right
				//	move every frame and are payload, sampled at the frame the
				//	transition is recorded.
				if (RenderDebug::Enabled() && L->get_is_playerlight())
				{
					struct R5TorchEpisode
					{
						u32 last_seen = 0;
						LPCSTR cookie = nullptr;
						u32 smap_size = 0;
						bool valid = false; // false == nothing recorded yet
						bool shadowed = false;
						bool detail = false;
						bool ignore_object = false;
					};
					//	Render-thread only. Swept of lights absent for
					//	R5_TORCH_EPISODE_STALE frames when a new one is
					//	inserted, so a level change cannot leave rows behind.
					static const u32 R5_TORCH_EPISODE_STALE = 600;
					static xr_map<const CLight_R5*, R5TorchEpisode> s_torch_episodes;
					const ref_texture& cookie = L->get_texture();
					//	shared_str dedups by content, so this pointer names
					//	WHICH cookie asset the light carries.
					LPCSTR cookie_name = cookie ? cookie->cName.c_str() : "none";
					const u32 smap_size = rt_spot_smap ? rt_spot_smap->dwWidth : 0;
					const bool detail = g_spot_smap_detail_ran ? true : false;
					const bool ignore_object = L->get_ignore_object() ? true : false;
					auto found = s_torch_episodes.find(L);
					if (found == s_torch_episodes.end())
					{
						for (auto it = s_torch_episodes.begin(); it != s_torch_episodes.end();)
						{
							if (it->second.last_seen + R5_TORCH_EPISODE_STALE < Device.dwFrame)
								it = s_torch_episodes.erase(it);
							else
								++it;
						}
						found = s_torch_episodes.insert(std::make_pair((const CLight_R5*)L, R5TorchEpisode())).first;
					}
					R5TorchEpisode& ep = found->second;
					ep.last_seen = Device.dwFrame;
					if (!ep.valid || ep.cookie != cookie_name || ep.smap_size != smap_size ||
					    ep.shadowed != (shadowed ? true : false) ||
					    ep.detail != detail || ep.ignore_object != ignore_object)
					{
						ep.valid = true;
						ep.cookie = cookie_name;
						ep.smap_size = smap_size;
						ep.shadowed = shadowed ? true : false;
						ep.detail = detail;
						ep.ignore_object = ignore_object;
						const Fvector& pos = L->get_position();
						const Fvector& dir = L->get_direction();
						const Fvector& right = L->get_right();
						VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK torch: active=1 type=spot shadowed=%d range=%.2f cone=%.1f virtual_size=%.3f "
						    "cookie='%s' pos=(%.2f %.2f %.2f) dir=(%.3f %.3f %.3f) right=(%.3f %.3f %.3f) "
						    "smap_size=%u static=%u/%u dyn=%u/%u detail=%d | "
						    "r5_only: light=%p frame=%u first_candidate=n/a ignore_object=%s probe=n/a",
						    shadowed ? 1 : 0, L->get_range(), rad2deg(L->get_cone()), L->get_virtual_size(),
						    cookie_name,
						    pos.x, pos.y, pos.z, dir.x, dir.y, dir.z, right.x, right.y, right.z,
						    smap_size,
						    g_spot_smap_static_considered, g_spot_smap_static_draws,
						    g_spot_smap_dynamic_considered, g_spot_smap_dynamic_draws,
						    detail ? 1 : 0,
						    (const void*)L, Device.dwFrame,
						    ignore_object ? "set" : "null");
					}
				}
			}

			//	Pick and mutate this light's texture-list slot BEFORE binding
			//	it. r5_set_pass -> RCache.set_Textures pointer-compares against
			//	the LAST bound list (R_Backend_Runtime.cpp) and skips the
			//	rebind if it is the SAME pointer as last time; mutating a
			//	single shared list's s_lmap entry AFTER that call would leave
			//	consecutive shadowed/textured spots all showing the FIRST
			//	one's texture, since the second light's set_Textures call is
			//	a no-op against its own prior pointer. Two lists, alternated
			//	per light, keep every consecutive pair pointer-distinct so
			//	the rebind actually happens - see the R5AccumPass::tex
			//	declaration above for the full reasoning and why this is a
			//	smaller fallback than a per-texture-name map.
			//	default cookie R4's s_accum_spot - the shader every spot with
			//	no CUSTOM texture draws through (light::set_texture(""),
			//	light.cpp, destroys L->s_spot back to nullptr, so accum_spot's
			//	own shader-select, r4_rendertarget_accum_spot.cpp, falls to
			//	s_accum_spot/s_accum_point) - is itself compiled WITH a texture
			//	parameter: r4_rendertarget.cpp
			//	`s_accum_spot.create(b_accum_spot, "r2\\accum_spot_s",
			//	"lights\\lights_spot01")`. R4 therefore samples a projected
			//	cookie for EVERY spot, custom-textured or not - "no texture
			//	set" was never R5's analytic-smoothstep case on R4, only a
			//	genuine resource failure is. A file-scope ref created on first
			//	use (released with the other textures): every spot shares the ONE default,
			//	unlike the per-light m_texture CLight_R5 owns.
			if (g_default_spot_cookie_dirty)
			{
				g_default_spot_cookie.create("lights\\lights_spot01");
				g_default_spot_cookie_dirty = false;
			}
			//	Cookie source: this light's own cookie when it has one, else
			//	the default cookie above for a light that never configured
			//	any. R4's bind path waits for the load
			//	(SH_Texture.h wait_for_loading), and
			//	blocking mid-accumulate is not acceptable here. R4 never
			//	substitutes one light's cookie for another's, so neither does
			//	this: a custom cookie that is not yet resident falls to white,
			//	the multiplicative identity for the mounted USE_LMAP fetch,
			//	which leaves the beam shaped by the du_cone volume alone. Eager
			//	creation in CLight_R5::set_texture is what keeps that frame
			//	from arising; this is the floor, not a second cookie.
			//	Binding the unresident ref itself is what must never happen:
			//	it reaches the 1x1 transparent-black fallback SRV (vkDraw.cpp
			//	descriptor path), which multiplies the whole [0,1] cookie
			//	window to zero - a straight-edged dark quad no shadow bias can
			//	lift, sitting inside the omni-lit pool.
			const bool has_custom_texture = L->get_texture();
			const ref_texture& lmap_source = has_custom_texture ? L->get_texture() : g_default_spot_cookie;
			const bool lmap_bound = lmap_source && lmap_source->surface_get_for_bind();
			//	R4 samples the projected cookie for EVERY
			//	spot with a texture, shadowed AND unshadowed - the deployed
			//	accum_spot_unshadowed.ps is simply '#define USE_LMAP' +
			//	accum_base.ps (no USE_SHADOW), and R4's own CPU side aliases
			//	m_Shadow=m_Lmap for its unshadowed arm
			//	(r4_rendertarget_accum_spot.cpp) so that shared 'm_shadow'
			//	register still carries a valid, CURRENT-transform lightmap
			//	projection every frame (r4_rendertarget_accum_spot.cpp rebuilds
			//	both matrices from the light's live transform every draw, never
			//	a stale one). has_custom_texture/lmap_source above do not
			//	require 'shadowed', so a light that reaches here still FALSE
			//	(never shadowing this frame, or shadowing but dropped by the
			//	caster-admission gate above) has no valid light_vp from
			//	render_spot_smap's out-param:
			//	build one fresh from the light's CURRENT transform, matching
			//	R4's own always-current unshadowed arm, so the cookie UV below
			//	is never garbage. Gated on lmap_bound (not just
			//	has_custom_texture) so an untextured-and-defaultless or
			//	unresident-texture spot never pays for a transform it will not
			//	use.
			if (lmap_bound && !shadowed)
			{
				CFrustum unused_frustum;
				RImplementation.build_spot_xform(L, light_vp, unused_frustum);
			}
			//	The mounted element R4 would select for this light -
			//	SE_L_TRANSLUENT first (spot's own R4 shader is IDENTICAL to
			//	SE_L_FULLSIZE's - see g_accum_sp_shadowed's own declaration
			//	comment), then FULLSIZE vs NORMAL on this light's OWN resolved
			//	bucket (r5_compute_smap_size/ensure_spot_smap_size, already
			//	ran inside render_spot_smap above) against R5_SMAP_ADAPT_MAX -
			//	R5's per-light-ceiling analogue of R4's shared-atlas
			//	`L->X.S.size == o.smapsize` fullsize test (see
			//	R5_SMAP_ADAPT_MAX's own comment, r5.h, for why R5 compares a
			//	different quantity to the same ceiling).
			const bool spot_fullsize = shadowed && rt_spot_smap &&
			    rt_spot_smap->dwWidth >= R5_SMAP_ADAPT_MAX;
			R5AccumPass& pass = !shadowed                          ? g_accum_sp_unshadowed
			                    : (spot_transluent || spot_fullsize) ? g_accum_sp_shadowed
			                                                        : g_accum_sp_normal;
			STextureList* sp_tex = pass.tex[pass.cur];
			pass.cur ^= 1;
			//	s_lmap - the projected cookie, read unconditionally by both
			//	mounted spot elements (USE_LMAP). See r5_white_texture for why
			//	an unresident cookie lands on white rather than on the
			//	rt_Position placeholder accum_init binds.
			if (R5_ACCUM_NO_SLOT != pass.slot_lmap)
			{
				for (auto& kv : *sp_tex)
				{
					if (kv.first != pass.slot_lmap)
						continue;
					kv.second = lmap_bound ? lmap_source : r5_white_texture();
					break;
				}
			}
			//	Per-light cookie episode record, keyed on the light and
			//	emitted only when THAT light's episode tuple changes, so a
			//	steady beam costs one line per transition and no light can be
			//	shadowed out by a neighbour's record.
			//
			//	bound: which surface actually reached s_lmap on this draw -
			//	'surface' for lmap_source, 'white_standin' for
			//	r5_white_texture(). cookie names the asset lmap_source
			//	resolved to, which is the DEFAULT cookie whenever this
			//	light's own is not resident - so cookie and requested=custom
			//	can legitimately disagree.
			//	surface_source: the PROVENANCE of those bytes as recorded by
			//	the LOADER itself - the resolver in vkSH_Texture.cpp stores its
			//	outcome on the created image through
			//	VK_TextureRegistry::SetSourceProvenance - never re-derived
			//	here, because the renderer's white-stand-in decision above is
			//	a different claim from the loader's file substitution.
			//	'requested_asset': the bytes came from the cookie name this
			//	light asked for. 'loader_standin': the loader read a file of
			//	its own choosing instead - the editor's red-text
			//	not-existing texture, or a neutral dummy bump.
			//	'unknown': there is nothing to ask. On a white_standin frame
			//	that is STRUCTURAL - no surface is bound, so no image carries
			//	a provenance record - not a plumbing gap; it also covers a
			//	bound surface no file resolution ever produced.
			//	first_standin_bind / first_requested_asset_bind: Device.dwFrame
			//	of this light's FIRST observation of each of the two bind kinds,
			//	'n/a' until it happens. Frame stamps that date a transition, not
			//	counters - exactly one of the two advances on any draw that
			//	reaches here.
			//	pass: the element selected for this light above, which is what
			//	decides whether s_lmap is sampled with a shadow term at all.
			if (RenderDebug::Enabled())
			{
				struct R5CookieEpisode
				{
					u32 last_seen = 0;
					u32 first_standin = 0;
					u32 first_asset = 0;
					LPCSTR pass = nullptr;      // nullptr == nothing recorded yet
					LPCSTR requested = nullptr; // shared_str body of the requested cookie name
					bool standin = false;
					//	Last observed value of the accumulate site's own
					//	`shadowed`, of every input it is derived from, and of
					//	the site that produced it - the PREVIOUS half of the
					//	flip record's previous->current pairs. Lifetime is
					//	this map's own R5_COOKIE_EPISODE_STALE sweep below:
					//	a dead light's row is erased with the rest of its
					//	episode, so there is no separate per-light state to
					//	manage. shadowed_valid false == nothing observed yet;
					//	a first sighting is not a flip.
					bool shadowed = false;
					bool shadowed_valid = false;
					LPCSTR shadowed_site = nullptr; // nullptr == nothing recorded yet
					bool gate_shadow = false;
					bool gate_noshadows = false;
					bool gate_smap_ok = false;
					float gate_lod = 0.f;
					float gate_lod_min = 0.f;
				};
				//	Render-thread only, like every other census in this file.
				//	Entries are dropped once a light has been absent for
				//	R5_COOKIE_EPISODE_STALE frames, so a level change cannot
				//	leave this holding one row per light of every level ever
				//	loaded; the sweep runs only when a new light is inserted.
				static const u32 R5_COOKIE_EPISODE_STALE = 600;
				static xr_map<const CLight_R5*, R5CookieEpisode> s_cookie_episodes;
				const bool standin = !lmap_bound;
				//	shared_str dedups by content, so this pointer identifies
				//	WHICH asset the light asked for - a light swapped from one
				//	custom cookie to another is a transition, not a steady
				//	state, and comparing a custom/default flag would miss it.
				LPCSTR requested = lmap_source ? lmap_source->cName.c_str() : "none";
				auto found = s_cookie_episodes.find(L);
				if (found == s_cookie_episodes.end())
				{
					for (auto it = s_cookie_episodes.begin(); it != s_cookie_episodes.end();)
					{
						if (it->second.last_seen + R5_COOKIE_EPISODE_STALE < Device.dwFrame)
							it = s_cookie_episodes.erase(it);
						else
							++it;
					}
					found = s_cookie_episodes.insert(std::make_pair((const CLight_R5*)L, R5CookieEpisode())).first;
				}
				R5CookieEpisode& ep = found->second;
				ep.last_seen = Device.dwFrame;
				if (standin)
				{
					if (!ep.first_standin)
						ep.first_standin = Device.dwFrame;
				}
				else if (!ep.first_asset)
					ep.first_asset = Device.dwFrame;
				if (!ep.pass || ep.pass != pass.dbg || ep.standin != standin ||
				    ep.requested != requested)
				{
					ep.pass = pass.dbg;
					ep.standin = standin;
					ep.requested = requested;
					string32 first_standin_txt, first_asset_txt;
					if (ep.first_standin)
						xr_sprintf(first_standin_txt, sizeof(first_standin_txt), "%u", ep.first_standin);
					else
						xr_strcpy(first_standin_txt, "n/a");
					if (ep.first_asset)
						xr_sprintf(first_asset_txt, sizeof(first_asset_txt), "%u", ep.first_asset);
					else
						xr_strcpy(first_asset_txt, "n/a");
					//	Resolved only on an emitted line, off the surface
					//	lmap_bound above already proved, so a steady beam
					//	pays nothing. The registry answers Unknown for a
					//	handle it holds no live record for, so a lookup miss
					//	cannot read as a positive provenance claim.
					LPCSTR surface_source = "unknown";
					if (lmap_bound)
					{
						switch (TexturesVK.SourceProvenance((VkImage)lmap_source->surface_get_raw()))
						{
						case VK_TextureRegistry::ESourceProvenance::RequestedAsset:
							surface_source = "requested_asset";
							break;
						case VK_TextureRegistry::ESourceProvenance::LoaderStandIn:
							surface_source = "loader_standin";
							break;
						default:
							break;
						}
					}
					VkLog(ELogCategory::Resource,
					    standin ? ELogSeverity::Warning : ELogSeverity::Info,
					    EVkLogVisibility::DedicatedOnly,
					    "VK spot cookie: light=%p frame=%u bound=%s surface_source=%s "
					    "cookie='%s' requested=%s pass=%s first_standin_bind=%s "
					    "first_requested_asset_bind=%s",
					    (const void*)L, Device.dwFrame,
					    standin ? "white_standin" : "surface",
					    surface_source,
					    requested,
					    has_custom_texture ? "custom" : "default",
					    pass.dbg ? pass.dbg : "n/a",
					    first_standin_txt, first_asset_txt);
				}
				//	A cookie stand-in frame and a change of accumulate
				//	element are two independent causes of a one-frame
				//	artefact, and the record above reports only the first, so
				//	the two are indistinguishable in a log without this line.
				//	It names the CHANGED input, not just the flipped outcome:
				//	every term `shadowed` is derived from is printed as
				//	previous->current. CLight_R5::is_shadowing() (r5.h) is
				//	m_shadow && !g_r5_noshadows && get_LOD() >
				//	ps_r2_shadow_lod_min, which this site ANDs with
				//	m_spot_smap_ok and drops the light entirely on a genuinely
				//	empty non-volumetric capture - so `shadowed` here is the
				//	FINAL value this draw used, never is_shadowing() alone.
				//	site is the load-bearing field when the inputs do not
				//	move: several of them are configuration-time constants,
				//	so a flip with an unchanged input set is a change of
				//	CODE PATH, and only the site names it.
				//	pos identifies WHICH lamp a row belongs to. One value,
				//	not a pair - get_position() returns stored_position
				//	itself, so a previous/current pos would print the same
				//	vector twice.
				//	On change only, and only for a light that reached this
				//	site - one the caster-admission gate above dropped is
				//	absent from the log that frame rather than reported as
				//	flipped.
				const bool spot_shadowed = !!shadowed;
				const bool gate_shadow = !!L->get_shadow();
				const bool gate_noshadows = !!g_r5_noshadows;
				const bool gate_smap_ok = !!m_spot_smap_ok;
				const float gate_lod = L->get_LOD();
				if (ep.shadowed_valid && ep.shadowed != spot_shadowed)
					VkLog(ELogCategory::Stats, ELogSeverity::Info,
					    EVkLogVisibility::DedicatedOnly,
					    "VK spot shadowed flip: light=%p frame=%u shadowed=%d->%d site=%s->%s "
					    "m_shadow=%d->%d noshadows=%d->%d lod=%.4f->%.4f "
					    "lod_min=%.4f->%.4f spot_smap_ok=%d->%d pos=(%.2f,%.2f,%.2f)",
					    (const void*)L, Device.dwFrame,
					    ep.shadowed ? 1 : 0, spot_shadowed ? 1 : 0,
					    ep.shadowed_site ? ep.shadowed_site : "n/a", shadowed_site,
					    ep.gate_shadow ? 1 : 0, gate_shadow ? 1 : 0,
					    ep.gate_noshadows ? 1 : 0, gate_noshadows ? 1 : 0,
					    ep.gate_lod, gate_lod,
					    ep.gate_lod_min, ps_r2_shadow_lod_min,
					    ep.gate_smap_ok ? 1 : 0, gate_smap_ok ? 1 : 0,
					    L->get_position().x, L->get_position().y, L->get_position().z);
				ep.shadowed = spot_shadowed;
				ep.shadowed_site = shadowed_site;
				ep.gate_shadow = gate_shadow;
				ep.gate_noshadows = gate_noshadows;
				ep.gate_smap_ok = gate_smap_ok;
				ep.gate_lod = gate_lod;
				ep.gate_lod_min = ps_r2_shadow_lod_min;
				ep.shadowed_valid = true;
			}
			//	No per-light s_smap rebind - rt_spot_smap is a single fixed
			//	target, bound once at accum_init.
			//	R4's own world/view/project triple for this light's cone, then
			//	draw_volume's SPOT arm. The light's roll goes in so the hull and
			//	the shadow projection above share one basis - a cone lit through
			//	a rolled cookie must be rolled the same way.
			//	Built ahead of the element bind so R4's stencil volume mask can
			//	draw this same cone first through its own pass and table; the
			//	accumulate draw below is admitted only where that mask left
			//	this light's marker.
			Fmatrix volume;
			r5_light_volume_xform(L->get_position(), L->get_direction(), L->get_right(),
			                      L->get_range(), L->get_cone(), R5_LV_CONE, volume);
			const u32 marker = r5_accum_mask_volume(m_light_marker,
			                                        have_rect ? &rect : nullptr,
			                                        volume, R5_LV_CONE);
			//	The bucket body for the map this light samples. rt_spot_smap is the
			//	bucket ensure_spot_smap_size repointed, so its width names the
			//	bucket exactly.
			VkShaderModule sp_ps = shadowed ? pass.ps_bucket[r5_smap_bucket_index(rt_spot_smap->dwWidth)]
			                                : pass.ps;
			r5_set_pass(pass.state, sp_ps, pass.dbg, &pass.table, sp_tex);
			r5_set_accum_recon_constants(inv_view);
			r5_accum_set_corpus_constants();
			RCache.set_c(m_const_names.Ldynamic_pos, posVS.x, posVS.y, posVS.z, invRangeSq);
			const Fcolor& clr = L->get_color();
			//	Parity residual: R4's distance-fade colour multiply
			//	(r4_rendertarget_accum_spot.cpp's `L_clr.mul(L->get_LOD())`),
			//	applied before the specular drive is derived from it, exactly
			//	as R4 computes L_spec from the ALREADY-faded L_clr one line
			//	later.
			const float lod = L->get_LOD();
			const float fr = clr.r * lod, fg = clr.g * lod, fb = clr.b * lod;
			//	R4's Ldynamic_color.w, u_diffuse2s of this light's colour -
			//	still load-bearing in the mounted closure: every calc_rough
			//	variant builds its exponent as
			//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w).
			RCache.set_c(m_const_names.Ldynamic_color, fr, fg, fb, u_diffuse2s(fr, fg, fb));
			//	Ldynamic_dir/Ldynamic_cone are NOT uploaded any more: the
			//	deleted embedded body computed an analytic smoothstep cone from
			//	them, and accum_base.ps has no cone term at all. A spot's cone
			//	is the du_cone volume the rasterizer bounds this draw to, times
			//	the projected cookie - which is how R4 shapes one.
			//	Local-light SSFX SSS consumer - R4's light::sss_id
			//	(blender_light_spot.cpp binds the atlas this slot selects
			//	into). -1 when the producer never assigned this light one.
			RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
			//	m_shadow (this target's inset compare) and m_lmap (R4's
			//	configured atlas size, full range, no inset) are separate
			//	reflected entries; a mounted body under USE_LMAPXFORM reads
			//	both. Unshadowed element: R4 aliases m_Shadow=m_Lmap since
			//	that light's atlas slot was never populated for a real
			//	compare - the full-range cookie matrix stands in for both
			//	names. Shadowed element keeps the real inset compare.
			{
				const float spot_smapsize = rt_spot_smap ? float(rt_spot_smap->dwWidth) : 1024.f;
				Fmatrix basis;
				basis.mul(light_vp, inv_view);
				Fmatrix m_shadow;
				r5_accum_shadow_xform(basis, spot_smapsize, m_shadow);
				Fmatrix m_lmap;
				r5_accum_lmap_xform(basis, float(RImplementation.o.smapsize), m_lmap);
				RCache.set_c(m_const_names.m_shadow, shadowed ? m_shadow : m_lmap);
				RCache.set_ca(m_const_names.m_lmap, 0, m_lmap._11, m_lmap._21, m_lmap._31, m_lmap._41);
				RCache.set_ca(m_const_names.m_lmap, 1, m_lmap._12, m_lmap._22, m_lmap._32, m_lmap._42);
			}
			r5_accum_set_volume_xform(volume);
			r5_accum_draw_volume(pass, R5_LV_CONE, marker);
			++n_spot;
		}
		else
		{
			//	Every shadowing POINT light gets its own caster walk - no
			//	single-owner pick. Depth pass FIRST,
			//	same ordering reason the SPOT branch's own comment gives -
			//	render_point_smap draws statics/dynamics through a completely
			//	different pipeline and RT scope, so anything set below it would
			//	just be overwritten before this light's own RCache.Render()
			//	ever sees it. point_shadow_active mirrors the exact condition
			//	the walk below runs under - used again below to pick six per-
			//	face accumulate draws instead of the usual one.
			if (L->is_shadowing() && !rt_point_smap[0])
				Debug.do_exit("VK: required point shadow map is unavailable.");
			point_shadow_active = (m_point_smap_ok && L->is_shadowing());
			u32 point_faces_considered = 0, point_faces_drawn = 0, point_faces_culled = 0;
			//	Static-only subtotal - see the two extern globals' own comment
			//	above for why this is not the same number as
			//	point_faces_considered/point_faces_drawn (those fold the
			//	dynamic walk's delta in too).
			u32 point_faces_static_considered = 0, point_faces_static_draws = 0;
			//	Per-face SSA-discard reject subtotal, summed the same way as
			//	static_considered/_draws above.
			u32 point_faces_static_ssa_rejected = 0;
			//	Census - how many of this light's six faces landed in each of
			//	the four fixed bucket sizes
			//	(s_smap_bucket_sizes/r5_smap_bucket_index above in this file),
			//	read from the ACTUAL bound target's dwWidth right after each
			//	face's ensure_point_smap_size call so a hysteresis-held-over
			//	size reads as its real physical bucket, not a recomputed guess.
			u32 point_bucket_hist[4] = {0, 0, 0, 0};
			//	Per-frame count of faces that actually issued a grass/detail
			//	draw this light, summed from g_point_smap_detail_ran in the
			//	per-face loop below.
			u32 point_faces_detail_drawn = 0;
			if (point_shadow_active)
			{
				R5_PHASE(R5P_smap_point);
				//	No scissor during the shadow walk, same reason the SPOT
				//	branch's own comment gives - this is a light-space depth
				//	pass over the whole target, not a screen-space one.
				RCache.set_Scissor(nullptr, "r5_light_scissor(point smap walk)");
				//	Volumetric and HUD lights are never camera-culled (their
				//	cone/slice pass samples the face maps and the HUD light's
				//	position is only valid inside its bracket); the rest are
				//	eligible.
				const bool cull_eligible = !L->get_volumetric() && !L->get_hud_mode();
				u32 point_faces_cam_culled = 0, point_faces_failed = 0;
				//	Faces the occlusion gate skipped this light. Kept apart
				//	from point_faces_cam_culled so the camera-cull census keeps its meaning;
				//	the all-skipped verdict below sums both.
				u32 point_faces_gated = 0;
				for (u32 f = 0; f < 6; ++f)
				{
					u32 c = 0, d = 0;
					BOOL any_casters = FALSE, transluent = FALSE;
					if (cull_eligible)
					{
						if (RImplementation.point_face_camera_culled(L, f, point_cull_cam))
						{
							//	Not submitted at all: no target bound, no scope opened,
							//	no caster walk. face_rendered[f] stays FALSE, so the
							//	accumulate and volumetric loops below skip this face
							//	exactly as they skip any unrendered one, and the
							//	per-light census below counts it in point_faces_culled.
							face_cam_culled[f] = TRUE;
							++point_faces_cam_culled;
							++point_faces_culled;
							continue;
						}
					}
					//	Occlusion gate (r__vk_light_occq 1): a face whose stored
					//	occlusion verdict is not visible is treated EXACTLY like the
					//	camera-culled face above - same flags and counters, so the
					//	accumulate loop, the GI per-face list, the volumetric loop and
					//	the all-skipped verdict below all see an unrendered, unfailed
					//	face (never `failed`, which would route an all-hidden light to
					//	the unshadowed degrade draw). Checked AFTER the camera cull so a
					//	camera-culled face is not also counted as gated. Volumetric and
					//	HUD lights never reach here as hidden (light_occq_visible
					//	exempts them), matching cull_eligible. phase_occq keeps
					//	querying this face, which is how it un-hides.
					if (!RImplementation.light_occq_visible(L, f))
					{
						face_cam_culled[f] = TRUE;
						++point_faces_gated;
						++point_faces_culled;
						continue;
					}
					RImplementation.render_point_smap(L, f, face_xform[f], c, d, face_rendered[f], any_casters,
					                                   transluent);
					face_transluent[f] = transluent;
					//	Face_rendered is the Tier-1-cull signal alone, NOT
					//	considered/draws - a camera-visible face with zero
					//	casters must still accumulate (its depth cleared to
					//	far-plane IS "nothing occludes"), so the accumulate
					//	loop below keys off face_rendered, and only the
					//	census/log below uses considered==0 as "culled".
					if (!face_rendered[f])
					{
						++point_faces_culled;
						++point_faces_failed;
					}
					point_faces_considered += c;
					point_faces_drawn += d;
					point_faces_static_considered += g_point_smap_static_considered;
					point_faces_static_draws += g_point_smap_static_draws;
					point_faces_static_ssa_rejected += g_point_smap_static_ssa_rejected;
					//	Bucket histogram - only when this face's
					//	render_point_smap call actually ran (face_rendered[f]),
					//	the same guard the static/dynamic subtotals above rely
					//	on implicitly (an early-out call leaves
					//	ensure_point_smap_size uncalled, so
					//	rt_point_smap[f]->dwWidth would read last frame's
					//	bucket, not this one's).
					if (face_rendered[f] && rt_point_smap[f])
						++point_bucket_hist[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)];
					//	This face's own detail-draw signal, captured right
					//	after render_point_smap before the next face's call
					//	overwrites the global.
					if (g_point_smap_detail_ran)
						++point_faces_detail_drawn;

					//	Admission: see face_admitted's own declaration comment
					//	above. No truncated/degraded case any more - this
					//	face's own map never self-truncates.
					if (!any_casters && !L->get_volumetric())
					{
						face_admitted[f] = FALSE;
						++n_dropped_zero_caster;
					}
				}

				//	Render_point_smap's own scope(s) replaced this one -
				//	reopened ONCE for all six faces, not once per face: nothing
				//	draws into rt_Accumulator between faces, so there is
				//	nothing for an intermediate reopen to protect. Same load-
				//	not-clear/VS-restore/scissor-restore trio the SPOT branch's
				//	own reopen documents in full above, the scene depth-stencil
				//	included: every face's mask pass tests that depth and writes
				//	its marker into that stencil.
				r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();
				if (have_rect)
					RCache.set_Scissor(&rect, "r5_light_scissor(point smap restore)");

				//	Every one of the six faces was camera-culled and none
				//	failed, so no face has anything to accumulate. This is NOT the
				//	degrade case below (zero rendered faces because of a budget
				//	drop or missing target): there the light is on screen and owes
				//	an unshadowed draw; here the whole sphere is out of view and
				//	owes nothing. With six faces each either culled, rendered or
				//	failed, "none rendered, none failed" can only mean all six
				//	culled, so point_faces_cam_culled == 6 is a consistency check
				//	on that arithmetic, not a second condition.
				//	Faces the occlusion gate skipped count as culled here.
				if (point_faces_cam_culled + point_faces_gated == 6 && point_faces_failed == 0)
					point_light_all_culled = TRUE;

				if (RenderDebug::Enabled())
				{
					static u32 next_face_probe = 0;
					if (r5_throttled(next_face_probe, 1000))
					//	Static/dynamic split mirrors the per-slot spot census
					//	line's own "static %u/%u | dynamic %u/%u" format below
					//	(VK smap slot) - dynamic here is the delta left after
					//	the static subtotal, same shape as
					//	g_spot_smap_dynamic_considered's own derivation.
					//	"ssa-rej" (per-face SSA-discard
					//	reject subtotal, see g_point_smap_static_ssa_rejected's
					//	own comment) and "buckets" (how many of this light's
					//	six faces landed in each of the four fixed physical
					//	sizes, s_smap_bucket_sizes above) let a reader see
					//	exactly which term moved, without guessing from smapP alone.
						VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK point smap: %u/6 faces camera-culled | static %u/%u (ssa-rej %u) | dynamic %u/%u | "
						    "total %u/%u | detail %u/6 | buckets 768:%u 1024:%u 1280:%u 1536:%u",
						    point_faces_culled, point_faces_static_considered, point_faces_static_draws,
						    point_faces_static_ssa_rejected, point_faces_considered - point_faces_static_considered,
						    point_faces_drawn - point_faces_static_draws, point_faces_considered,
						    point_faces_drawn, point_faces_detail_drawn, point_bucket_hist[0], point_bucket_hist[1],
						    point_bucket_hist[2], point_bucket_hist[3]);
				}
			}

			const Fcolor& clr = L->get_color();
			const Fvector& posWS = L->get_position();
			//	R4's distance-fade colour multiply for the SINGLE-draw arm
			//	below only (r4_rendertarget_accum_point.cpp's accum_point never
			//	calls get_LOD, and light::get_LOD short-circuits to 1 for a
			//	!bShadow light, so this is an exact no-op multiply for a
			//	genuinely unshadowed point light and a whole-light fade for the
			//	degrade path, which R4 has no analogue for). The six-face arm
			//	does NOT use this: R4 fades each OMNIPART child by ITS OWN
			//	sphere, so that loop derives its own value per face.
			const float lod = L->get_LOD();
			const float fr = clr.r * lod, fg = clr.g * lod, fb = clr.b * lod;
			//	Degrade-to-unshadowed guard (also covers the six-face path): if the
			//	light is nominally shadowed but ZERO faces actually rendered this
			//	frame (budget drop, missing target), fall through to the single
			//	unshadowed draw below instead of contributing nothing. R4's
			//	fail-open occlusion machinery never drops a visible light's
			//	whole contribution; neither may R5.
			point_any_face = false;
			for (u32 f = 0; f < 6; ++f)
				point_any_face |= !!face_rendered[f];
			if (point_shadow_active && point_any_face)
			{
				//	R4 does not
				//	shade a shadowed point light as one sphere with a per-pixel
				//	face select. lights_render.cpp splits it into six OMNIPART
				//	sub-lights (its vis-update loop walks
				//	L->m_parent->omnipart[0..5] and pushes each into
				//	LP.v_shadowed on its own), and accum_spot draws each as
				//	du_sphere_part - r4_rendertarget_draw_volume.cpp's OMNIPART
				//	arm - with s_accum_point selected instead of s_accum_spot.
				//	So the wedge partition is GEOMETRY: the rasteriser never
				//	hands a pixel to a face whose hull does not cover it. No
				//	per-face mask or per-face shadow constant is uploaded here
				//	because the mounted body needs none - it reads a SINGLE
				//	shadow transform and samples a SINGLE shadow map, once per
				//	draw, exactly like the spot arm above. Six draws still sum
				//	to one sphere's worth of light, because the six hulls are
				//	disjoint by construction. A blend-order hazard would need
				//	two DIFFERENT lights under a non-commutative op; disjoint
				//	coverage of one light has none.
				for (u32 f = 0; f < 6; ++f)
				{
					//	rt_point_smap[f] is non-null whenever face_rendered[f]
					//	is set (render_point_smap is what sets it, after its
					//	own ensure_point_smap_size), but this loop both
					//	dereferences the target and reads its bound size, so
					//	the guard is stated rather than assumed - the same
					//	null-tolerance the bucket histogram above already has.
					if (!face_rendered[f] || !face_admitted[f] || !rt_point_smap[f])
						continue;
					//	Every admitted face here is a genuinely complete capture -
					//	render_point_smap's own map production never self-
					//	truncates any more (its own end-of-function comment), so
					//	there is no partial-map/degraded case to route through an
					//	unshadowed element for.
					//	R4 SE_L_TRANSLUENT (blender_light_point.cpp): a real,
					//	distinct mounted PS for point - see face_transluent's
					//	own declaration comment above for the R4 derivation.
					//	NORMAL/FULLSIZE stay folded into g_accum_pt_shadowed:
					//	R4 compiles the IDENTICAL "accum_omni_normal_nomsaa"
					//	pass for both (same file), so there is no separate
					//	slot to pick between here.
					R5AccumPass& pass = face_transluent[f] ? g_accum_pt_transluent : g_accum_pt_shadowed;
					//	Same pointer-equality rebind trap hit for spot's cookie
					//	(CBackend::set_Textures early-outs on T == _T) -
					//	alternate lists so each of these consecutive draws
					//	actually rebinds s_smap to ITS OWN face instead of
					//	silently reusing face 0's texture.
					STextureList* pt_tex = pass.tex[pass.cur];
					pass.cur ^= 1;
					//	NO_SLOT on the unshadowed element picked just above -
					//	accum_omni_unshadowed_nomsaa never samples s_smap, so
					//	there is no entry to repoint and nothing to do.
					if (R5_ACCUM_NO_SLOT != pass.slot_smap)
					{
						for (auto& kv : *pt_tex)
						{
							if (kv.first != pass.slot_smap)
								continue;
							kv.second = rt_point_smap[f]->pTexture;
							break;
						}
					}
					//	This face's own light volume: light::xform_calc's
					//	OMNIPART arm, oriented on the face axis R4's
					//	omnipart[f]-> set_rotation feeds it. PI_DIV_2 is that
					//	same line's set_cone - unread for a sphere-part hull,
					//	passed so the call site states R4's value rather than a
					//	placeholder. The parent light's roll is deliberately NOT
					//	passed: this hull is a sphere wedge about a FIXED face
					//	axis, and rolling it would twist the face away from the
					//	shadow map built for that same axis.
					//	Built ahead of the element bind so R4's stencil volume
					//	mask can draw this same wedge first through its own pass
					//	and table. One marker per FACE, which is R4's own
					//	lifecycle: a shadowed point light is six OMNIPART
					//	children in R4's light package, each accumulated by its
					//	own accum_spot call, and each of those ends in
					//	increment_light_marker.
					Fmatrix volume;
					{
						const Fvector no_roll = {0.f, 0.f, 0.f};
						r5_light_volume_xform(posWS, r5_lv_face_axis[f], no_roll,
						                      L->get_range(), PI_DIV_2, R5_LV_SPHERE_PART, volume);
					}
					const u32 marker = r5_accum_mask_volume(m_light_marker,
					                                        have_rect ? &rect : nullptr,
					                                        volume, R5_LV_SPHERE_PART);
					r5_set_pass(pass.state, pass.ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
					            pass.dbg, &pass.table, pt_tex);
					r5_set_accum_recon_constants(inv_view);
					r5_accum_set_corpus_constants();
					RCache.set_c(m_const_names.Ldynamic_pos, posVS.x, posVS.y, posVS.z, invRangeSq);
					//	This face's own distance fade. R4 evaluates get_LOD on
					//	the OMNIPART CHILD that draws this wedge, and a child's
					//	registration sphere is face_sphere - radius
					//	range*M_SQRT1_2, centred that far along the face axis -
					//	not the parent's position/range sphere. A child always
					//	carries set_shadow(true), so get_LOD's !bShadow
					//	short-circuit never applies to a face.
					Fvector face_sphere_P;
					float face_sphere_R;
					r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f],
					                        L->get_range(), PI_DIV_2, face_sphere_P, face_sphere_R);
					const float face_lod = CLight_R5::lod_from_sphere(face_sphere_P, face_sphere_R);
					const float ffr = clr.r * face_lod, ffg = clr.g * face_lod,
					            ffb = clr.b * face_lod;
					//	R4's Ldynamic_color.w, u_diffuse2s of the ALREADY-faded
					//	colour - R4 derives L_spec from the faded L_clr the same
					//	way, one line after its own multiply. Still the roughpow
					//	drive every calc_rough variant reads, not an alpha
					//	specular output; see the single-draw arm below for the
					//	full note.
					RCache.set_c(m_const_names.Ldynamic_color, ffr, ffg, ffb, u_diffuse2s(ffr, ffg, ffb));
					//	Local-light SSFX SSS consumer - see the spot arm's
					//	own comment (phase_accumulate, above) for the full
					//	citation. Reuploaded every face like Ldynamic_pos/
					//	_color above: the slot does not change per face, but
					//	re-deriving it keeps this loop's upload shape uniform.
					RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
					//	Shadow.h's m_shadow for THIS face - the same view ->
					//	world -> light-view -> light-projection -> texel-adjust
					//	chain the spot arm builds, over this face's own
					//	build_point_xform product. R4 bakes fRange/fBias into
					//	that matrix for OMNIPARTs too, through the very same
					//	accum_spot() code path, so the depth bias and scale
					//	live inside r5_accum_shadow_xform rather than at this
					//	call site. Uploaded unconditionally - set_c by name is
					//	a no- op against the unshadowed element's table, which
					//	does not carry it.
					{
						Fmatrix basis;
						basis.mul(face_xform[f], inv_view);
						Fmatrix m_shadow;
						r5_accum_shadow_xform(basis, float(rt_point_smap[f]->dwWidth), m_shadow);
						RCache.set_c(m_const_names.m_shadow, m_shadow);
					}
					r5_accum_set_volume_xform(volume);
					r5_accum_draw_volume(pass, R5_LV_SPHERE_PART, marker);
					face_accumulated[f] = TRUE;
					if (RenderDebug::Enabled() && rt_Accumulator && RenderScopeVK.ColorView(0) != rt_Accumulator->pRT)
						++n_wrong_rt;
				}
				point_faces_checked = TRUE;
			}
			else if (point_light_all_culled)
			{
				//	Nothing to draw - see the verdict above. Specifically NOT
				//	the unshadowed single-sphere draw below, which would light
				//	through walls the (skipped) shadow maps exist to block. No
				//	draw was issued, so the landing check after this branch has
				//	nothing to verify.
				point_faces_checked = TRUE;
			}
			else
			{
				//	R4's accum_point (r4_rendertarget_accum_point.cpp): ONE
				//	du_sphere draw through SE_L_UNSHADOWED. Reached because
				//	this light never shadows (the common case), because there
				//	is no point-shadow target at all, or because every face was
				//	culled or dropped this frame - the degrade guard above.
				R5AccumPass& pass = g_accum_pt_unshadowed;
				//	One list, not the alternating pair the other three arms
				//	take: nothing mutates this element's bindings per light -
				//	no cookie, no shadow map, only the fixed G-buffer pair and
				//	the SSS atlas - so two consecutive unshadowed point lights
				//	genuinely want the same descriptor set. The mask pass drawn
				//	between two lights binds its own list, so set_Textures'
				//	pointer early-out no longer fires here - the single list is
				//	still the correct answer, it just costs one rebind per light
				//	instead of none, and it is never the trap it is for spot's
				//	cookie and point's per-face map.
				//	R4's own world/view/project triple for this light's sphere
				//	(light::xform_calc's POINT arm, light.cpp - the plain range
				//	scale), then draw_volume's POINT arm. Both the axis and the
				//	roll are immaterial for a full sphere: r5_light_volume_xform
				//	only ROTATES the hull, and a sphere is invariant under that.
				//	Both are passed explicitly rather than leaning on that
				//	function's own degenerate-input fallbacks.
				//	Built here, ahead of the element bind, because R4's stencil
				//	volume mask draws this same hull FIRST through its own pass
				//	and its own constant table; the accumulate draw below is
				//	then admitted only where that mask left this light's marker.
				Fmatrix volume;
				{
					const Fvector axis = {0.f, 0.f, 1.f};
					const Fvector no_roll = {0.f, 0.f, 0.f};
					r5_light_volume_xform(posWS, axis, no_roll, L->get_range(), 0.f,
					                      R5_LV_SPHERE, volume);
				}
				const u32 marker = r5_accum_mask_volume(m_light_marker,
				                                        have_rect ? &rect : nullptr,
				                                        volume, R5_LV_SPHERE);
				r5_set_pass(pass.state, pass.ps, pass.dbg, &pass.table, pass.tex[0]);
				r5_set_accum_recon_constants(inv_view);
				r5_accum_set_corpus_constants();
				RCache.set_c(m_const_names.Ldynamic_pos, posVS.x, posVS.y, posVS.z, invRangeSq);
				//	R4's Ldynamic_color.w, u_diffuse2s of this light's colour. It no
				//	longer drives an alpha specular output - that channel is gone -
				//	but it is still load-bearing: every calc_rough variant in the
				//	winning corpus builds its exponent as
				//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w).
				RCache.set_c(m_const_names.Ldynamic_color, fr, fg, fb, u_diffuse2s(fr, fg, fb));
				//	Local-light SSFX SSS consumer - see the spot arm's own
				//	comment (phase_accumulate, above) for the full citation.
				RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
				r5_accum_set_volume_xform(volume);
				r5_accum_draw_volume(pass, R5_LV_SPHERE, marker);
			}
			++n_point;
		}

		//	Every arm above draws its OWN light volume - spot's du_cone,
		//	point's du_sphere, or one du_sphere_part per admitted face - so
		//	no shared fullscreen draw follows the if/else.
		//
		//	Its landing check stays. Did that draw actually land in
		//	rt_Accumulator? The counters above say a draw was ISSUED; they
		//	cannot say where it went. If the scope opened on some other target
		//	- anything a shadow sub-pass left staged - the light is fully
		//	accounted for in the census and contributes nothing to the image,
		//	which is precisely the state the mode-10 captures show and no other
		//	counter can distinguish. The six-face loop above runs its own copy
		//	per draw, hence the flag.
		if (!point_faces_checked && RenderDebug::Enabled() && rt_Accumulator &&
		    RenderScopeVK.ColorView(0) != rt_Accumulator->pRT)
			++n_wrong_rt;



		//	R4's render_indirect(L) call. R4 fires it right after the accumulate
		//	draw for every light it accumulates - lights_render.cpp's
		//	shadowed-spot, unshadowed-point and unshadowed-spot arms - and its
		//	shadowed queue holds the six OMNIPART children of a shadowed point
		//	light, not the parent, so such a light gets one call per ADMITTED
		//	child, each reading that child's own photon set. Every other light
		//	gets exactly one call with its own set. Deliberately after the whole
		//	branch rather than interleaved into the face loop: the reflected draw
		//	sets its own scissor rect per sample, which would clobber this
		//	light's rect for the faces still to be drawn. The draws are additive
		//	into rt_Accumulator and nothing reads it here, so order between them
		//	carries no meaning. Gated inside r5_render_indirect on R2FLAG_GI, so
		//	this costs nothing when GI is off (the shipped default).
		//	A camera-culled face keeps its indirect call: GI photons are looked up
		//	per face slot and need no shadow map, and the face would have been
		//	accumulated (and so called) before the cull existed.
		bool point_gi_per_face = false;
		for (u32 f = 0; f < 6; ++f)
			point_gi_per_face |= (!!face_accumulated[f] || !!face_cam_culled[f]);
		if (point_gi_per_face)
		{
			for (u32 f = 0; f < 6; ++f)
				if (face_accumulated[f] || face_cam_culled[f])
					r5_render_indirect(L, f, inv_view, m_width, m_height, n_gi_reflected);
		}
		else
			r5_render_indirect(L, CLight_R5::INDIRECT_WHOLE, inv_view, m_width, m_height,
			                   n_gi_reflected);


		//	Volumetric cone, for both light types. The light's own opt-in is
		//	the only per-light gate: a shadow map is NOT a prerequisite for
		//	either type, because the shadow term is a multiplier inside the
		//	pass and never a condition on whether the volume draws.
		//
		//	The draw MUST happen here rather than in the combine phase.
		//	rt_spot_smap still holds THIS light's map at this point in the
		//	loop; the next iteration's render_spot_smap overwrites it.
		if (is_spot)
		{
			++n_vol_considered;
			if (shadowed)
				++n_vol_shadowed;
			if (L->get_volumetric())
				++n_vol_capable;
		}
		else
		{
			++n_vol_point_considered;
			if (L->get_volumetric())
				++n_vol_point_capable;
		}
		//	Admission, re-derived from R4 rather than assumed: R4 reaches its
		//	volumetric cone from exactly one place, the shadowed-spot block, so
		//	a light it never flagged shadowing gets no cone at all no matter
		//	how its volumetric flag is set. is_shadowing() is that term - a
		//	stable per-light configuration flag, NOT this frame's shadow
		//	outcome.
		//
		//	The distinction matters: gating on this
		//	frame's outcome couples the cone to whether the light won a shadow
		//	map, so a light that loses one mid-frame loses its entire shaft and
		//	gets it back when the camera turns away - a hard on/off with view
		//	angle that reads as a cull and is not one. A light that IS
		//	configured shadowing but captured nothing this frame must still
		//	draw its cone, unshadowed: the shadow term inside the pass already
		//	returns fully lit when no map was bound, which is what R4 does for
		//	its own zero-caster volumetric exception.
		if (L->is_shadowing() && m_vol_spot_ready && L->get_volumetric() &&
		    ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS))
		{
			R5_PHASE(R5P_vol_spot); // doubles as the point-cone timer - see r5.h's R5P_vol_spot comment
			//	R4's legacy distance fade (accum_spot, both SSFX arms), live
			//	whenever ps_ssfx_volumetric.x is positive. R4's input is
			//	L->vis.distance, which light::vis_update sets to
			//	Device.vCameraPosition.distance_to(spatial.sphere.P) - the
			//	camera's distance to the light's REGISTRATION-SPHERE CENTRE,
			//	not to its position. For a cone that centre sits up to a whole
			//	enclosing-sphere radius down the beam, so metering from the
			//	position fades a spot by tens of metres of the wrong distance.
			//	These lights carry no spatial node; CLight_R5::registration_sphere
			//	(r5.h) rebuilds the same sphere light::spatial_move would have
			//	registered. The falloff itself carries no is_spot term - that
			//	half serves both types unchanged.
			float intensity = L->get_volumetric_intensity();
			BOOL volumetric = TRUE;
			if (ps_ssfx_volumetric.x > 0.f)
			{
				Fvector vis_sphere_P;
				float vis_sphere_R;
				L->registration_sphere(vis_sphere_P, vis_sphere_R);
				const float dist = Device.vCameraPosition.distance_to(vis_sphere_P);
				const float falloff = ps_ssfx_volumetric.y -
				    std::min(std::max((dist - 20.f) * 0.01f, 0.f), 1.f) * ps_ssfx_volumetric.y;
				intensity = falloff;
				volumetric = falloff > 0.f;
			}
			if (volumetric)
			{
				//	The volumetric accumulator, with the scene depth attached
				//	so a body that relies on the depth test is occluded.
				ensure_vol_spot_ready_for_write(rt_Depth->pZRT);
				r5_set_single_RT(rt_vol_spot->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();

				//	pfx_volumetric_mode 1: R4's accum_volumetric_lv in place of the
				//	slice stack, for exactly the lights the slice pass would have
				//	drawn a shadowed volume for (a spot with its map, or the point
				//	faces that rendered one). The light's colour composes as R4's
				//	lv body composes it - colour * intensity * distance * LOD * 0.33,
				//	the 0.33 being its own comparability scale against the SSFX
				//	volumetric, with no slice-quality or dim term - and the LOD fade
				//	rides in Ldynamic_color.w, where the body reads it. A face's
				//	LOD is its own sphere's, as the slice pass takes it.
				if (1 == ps_pfx_volumetric_mode && m_vol_lv_ready &&
				    ((is_spot && shadowed) || (!is_spot && point_shadow_active && point_any_face)))
				{
					const Fcolor& lvc = L->get_color();
					const float lv_range = L->get_range();
					const float lv_dist = L->get_volumetric_distance();
					const float lv_att_R = lv_dist * lv_range * .95f;
					const float lv_att = (lv_att_R > EPS_S) ? 1.f / (lv_att_R * lv_att_R) : 0.f;
					const Fvector& lv_pos = L->get_position();
					Fvector lv_base;
					lv_base.set(lvc.r, lvc.g, lvc.b);
					lv_base.mul(intensity * lv_dist * 0.33f);
					u32 lv_draws = 0;
					if (is_spot)
					{
						STextureList* lv_tex = g_vol_lv_tex[g_vol_lv_tex_cur];
						g_vol_lv_tex_cur ^= 1;
						r5_set_pass(g_vol_lv_state,
						            g_vol_lv_ps_bucket[r5_smap_bucket_index(rt_spot_smap->dwWidth)],
						            "r5_vol_lv", &g_vol_lv_table, lv_tex);
						const float lv_lod = L->get_LOD();
						Fvector lv_clr = lv_base;
						lv_clr.mul(lv_lod);
						r5_vol_lv_draw(light_vp, float(rt_spot_smap->dwWidth), R5_LV_CONE, lv_pos,
						               L->get_direction(), L->get_right(), lv_range, L->get_cone(),
						               lv_att, lv_clr, lv_lod);
						++lv_draws;
					}
					else
					{
						const Fvector lv_no_roll = {0.f, 0.f, 0.f};
						for (u32 f = 0; f < 6; ++f)
						{
							if (!face_rendered[f] || !rt_point_smap[f])
								continue;
							//	Each face samples its OWN depth image, so each draw takes a
							//	pointer-distinct list - see g_vol_spot_tex.
							g_vol_lv_tex_cur ^= 1;
							STextureList* lv_tex = g_vol_lv_tex[g_vol_lv_tex_cur];
							for (auto& kv : *lv_tex)
							{
								if (kv.first != g_vol_lv_smap_slot)
									continue;
								kv.second = rt_point_smap[f]->pTexture;
								break;
							}
							r5_set_pass(g_vol_lv_state,
							            g_vol_lv_ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
							            "r5_vol_lv", &g_vol_lv_table, lv_tex);
							Fvector lv_sphere_P;
							float lv_sphere_R;
							r5_light_spatial_sphere(R5_LV_SPHERE_PART, lv_pos, r5_lv_face_axis[f], lv_range,
							                        PI_DIV_2, lv_sphere_P, lv_sphere_R);
							const float lv_lod = CLight_R5::lod_from_sphere(lv_sphere_P, lv_sphere_R);
							Fvector lv_clr = lv_base;
							lv_clr.mul(lv_lod);
							r5_vol_lv_draw(face_xform[f], float(rt_point_smap[f]->dwWidth), R5_LV_SPHERE_PART,
							               lv_pos, r5_lv_face_axis[f], lv_no_roll, lv_range, PI_DIV_2,
							               lv_att, lv_clr, lv_lod);
							++lv_draws;
						}
						//	Both lists go back to the spot map: the next light through
						//	this pass alternates onto one of them and must not inherit a
						//	face's image.
						for (u32 list_i = 0; list_i < 2; ++list_i)
							for (auto& kv : *g_vol_lv_tex[list_i])
								if (kv.first == g_vol_lv_smap_slot)
								{
									kv.second = rt_spot_smap->pTexture;
									break;
								}
					}
					//	The same restore and counting the slice path ends with: the
					//	accumulator and depth come back for the next light, the light's
					//	scissor is re-applied, and the SSFX combine's "a local cone drew
					//	this frame" latch reads these counters.
					r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
					RCache.set_RT_apply();
					if (have_rect)
						RCache.set_Scissor(&rect, "r5_light_scissor(vol restore)");
					if (lv_draws > 0)
					{
						if (is_spot)
						{
							++n_vol_spot;
							++n_vol_spot_shadowed_draws;
						}
						else
						{
							++n_vol_point;
							++n_vol_point_shadowed;
						}
					}
					continue;
				}

				//	Colour, quality and slice count, composed in the order the
				//	light's own volumetric settings apply. Two arms - the
				//	distance-faded one and the light's authored quality - each
				//	with its own slice budget and its own normalising
				//	denominator, so slice count trades resolution for cost
				//	without changing how bright the volume reads.
				const Fcolor& vclr = L->get_color();
				const float vol_distance = L->get_volumetric_distance();
				//	The light's distance fade for the SINGLE-volume arms below
				//	(shadowed spot, and the point fallback that draws one whole
				//	volume). A shadowed point light's sub-volumes do NOT use
				//	this: R4 runs accum_volumetric once per OMNIPART child, so
				//	each wedge fades by its own face sphere - see the per-face
				//	loop's own derivation.
				const float vol_lod = L->get_LOD();
				Fvector L_clr;
				L_clr.set(vclr.r, vclr.g, vclr.b);
				L_clr.mul(vol_distance);

				int slices = 0;
				float quality = 0.f;
				if (ps_ssfx_volumetric.x <= 0.f)
				{
					quality = L->get_volumetric_quality();
					slices = int(float(R5_VOLUMETRIC_SLICES) * quality);
					slices = _max(10, slices);
					quality = float(slices) / float(R5_VOLUMETRIC_SLICES);
					L_clr.mul(L->get_volumetric_intensity());
					L_clr.mul(1.f / quality);
				}
				else
				{
					//	The dim applies to a light whose volume is tiled by
					//	sub-volumes, and to the player's own lamp, which is
					//	modelled far brighter than its in-cone contribution
					//	should read at eye distance.
					const float dim = (!is_spot || L->get_is_playerlight()) ? 0.2f : 1.f;
					quality = ps_ssfx_volumetric.z;
					slices = int(24.f * quality);
					L_clr.mul(intensity * dim);
					L_clr.mul(1.f / quality);
					quality = float(slices) / float(R5_VOLUMETRIC_SLICE_BUDGET);
				}
				//	Composed WITHOUT the fade so the per-face loop can apply
				//	its own; the single-volume arms take the whole-light value
				//	immediately below.
				const Fvector L_clr_base = L_clr;
				L_clr.mul(vol_lod);
				const float L_spec = u_diffuse2s(L_clr);
				//	Buffer bound only. The slice geometry is sized to the
				//	largest count either arm above can select, so this never
				//	fires for any in-range setting; it exists so an
				//	out-of-range console value cannot index past the buffer.
				//	The count and the fraction the colour was normalised by are
				//	left exactly as selected.
				slices = _min(slices, int(R5_VOLUMETRIC_SLICE_CAPACITY));
				if (slices <= 0)
				{
					//	The volumetric accumulator and its depth attachment were
					//	bound above; the rest of the light loop expects the light
					//	accumulator, exactly as the tail of this block restores it.
					r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
					RCache.set_RT_apply();
					if (have_rect)
						RCache.set_Scissor(&rect, "r5_light_scissor(vol restore)");
					continue;
				}

				//	Attenuation reach: the light's own range, shortened by its
				//	volumetric distance and by the same margin the surface pass
				//	applies.
				const float att_R = vol_distance * L->get_range() * .95f;
				const float att_factor = (att_R > EPS_S) ? 1.f / (att_R * att_R) : 0.f;
				const Fvector& posWS = L->get_position();

				//	n_vol_point/n_vol_point_shadowed must only count a light
				//	that actually issued at least one real r5_vol_draw_slices
				//	call this iteration - point_shadow_active/point_any_face
				//	only say a face's capture ran, not that this face's own
				//	sub-volume draw below actually fired.
				u32 point_face_draws = 0;
				//	Symmetric point: n_vol_spot must only count a light whose
				//	cone ACTUALLY drew - the is_spot branch below can be
				//	entered with shadowed==FALSE (never shadow-configured, or
				//	dropped on a genuinely empty capture) and drop straight
				//	through to the common tail with no r5_vol_draw_slices call
				//	at all.
				bool spot_face_drawn = false;
				if (!is_spot && point_shadow_active && point_any_face)
				{
					for (u32 f = 0; f < 6; ++f)
					{
						if (!face_rendered[f] || !rt_point_smap[f])
							continue;
						//	Each sub-volume samples its OWN depth image, so
						//	each draw needs a pointer-distinct list.
						g_vol_spot_tex_cur ^= 1;
						STextureList* vol_pt_tex = g_vol_spot_tex[g_vol_spot_tex_cur];
						for (auto& kv : *vol_pt_tex)
						{
							if (kv.first != g_vol_spot_smap_slot)
								continue;
							kv.second = rt_point_smap[f]->pTexture;
							break;
						}
						r5_set_pass(g_vol_spot_state,
						            g_vol_spot_ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
						            "r5_vol_spot", &g_vol_spot_table, vol_pt_tex);
						Fvector sphere_P;
						float sphere_R;
						r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f],
						                        L->get_range(), PI_DIV_2, sphere_P, sphere_R);
						//	This sub-volume's own fade. R4 evaluates get_LOD on
						//	the OMNIPART child that draws this wedge, and that
						//	child's registration sphere is the face sphere
						//	already derived just above for the slice march, so
						//	one sphere drives both. Ldynamic_color.w stays
						//	u_diffuse2s of the ALREADY-faded colour, the
						//	roughpow drive the mounted closure reads - see the
						//	surface arm's own note.
						const float face_vol_lod =
						    CLight_R5::lod_from_sphere(sphere_P, sphere_R);
						Fvector face_L_clr = L_clr_base;
						face_L_clr.mul(face_vol_lod);
						const float face_L_spec = u_diffuse2s(face_L_clr);
						//	This wedge's OWN axis, in the same view space
						//	posVS is in and matching the face_xform[f] handed
						//	in beside it - not the parent light's aim, which
						//	would fall the whole decomposition off against one
						//	face's direction.
						Fvector face_dir_vs;
						Device.mView.transform_dir(face_dir_vs, r5_lv_face_axis[f]);
						face_dir_vs.normalize_safe();
						r5_vol_draw_slices(face_xform[f], inv_view,
						                   float(rt_point_smap[f]->dwWidth), posWS, sphere_P,
						                   sphere_R, vol_distance, quality, slices, posVS,
						                   face_dir_vs, att_factor, face_L_clr, face_L_spec);
						++point_face_draws;
					}
					//	Both lists go back to the spot map immediately: the
					//	next light through this pass alternates onto one of them
					//	and must not inherit a sub-volume's image.
					for (u32 list_i = 0; list_i < 2; ++list_i)
						for (auto& kv : *g_vol_spot_tex[list_i])
							if (kv.first == g_vol_spot_smap_slot)
							{
								kv.second = rt_spot_smap->pTexture;
								break;
							}
					if (point_face_draws > 0)
						++n_vol_point_shadowed;
				}
				else if (is_spot && shadowed)
				{
					STextureList* vol_sp_tex = g_vol_spot_tex[g_vol_spot_tex_cur];
					g_vol_spot_tex_cur ^= 1;
					r5_set_pass(g_vol_spot_state,
					            g_vol_spot_ps_bucket[r5_smap_bucket_index(rt_spot_smap->dwWidth)],
					            "r5_vol_spot", &g_vol_spot_table, vol_sp_tex);
					Fvector sphere_P;
					float sphere_R;
					r5_light_spatial_sphere(R5_LV_CONE, posWS, L->get_direction(),
					                        L->get_range(), L->get_cone(), sphere_P, sphere_R);
					//	The spot's own aim in view space, the space posVS is in.
					Fvector spot_dir_vs;
					Device.mView.transform_dir(spot_dir_vs, L->get_direction());
					spot_dir_vs.normalize_safe();
					r5_vol_draw_slices(light_vp, inv_view,
					                   rt_spot_smap ? float(rt_spot_smap->dwWidth) : 1024.f,
					                   posWS, sphere_P, sphere_R, vol_distance, quality, slices,
					                   posVS, spot_dir_vs, att_factor, L_clr, L_spec);
					++n_vol_spot_shadowed_draws;
					spot_face_drawn = true;
				}


				//	Back to the accumulator for the rest of the light loop -
				//	loads rather than clears, exactly the render_spot_smap
				//	return above, and for the same reason: earlier lights'
				//	contributions must survive. The scene depth-stencil comes
				//	back with it, unconditionally: the mask passes that confine
				//	the next light test depth and write the stencil marker, and
				//	a colour-only rebind here silently disables both.
				r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();
				if (have_rect)
					RCache.set_Scissor(&rect, "r5_light_scissor(vol restore)");
				if (is_spot && spot_face_drawn)
					++n_vol_spot;
				else if (!is_spot && point_face_draws > 0)
					++n_vol_point;
			}
		}
	}

	//	Leave scissoring off behind us. The emissive pass re-attaches depth and
	//	draws into this same scope, and the UI path sets its own rect - a stale
	//	light rect here would clip whichever ran next.
	RCache.set_Scissor(nullptr, "r5_light_scissor(loop end)");
	//	R4's SSFX combine runs only when at least one local volumetric light
	//	actually produced a cone this frame; sun-only frames skip it.
	m_ssfxvol_active_frame = (n_vol_spot || n_vol_point) ? Device.dwFrame : u32(-1);

	//	Periodic log, wall-clock throttled so it prints at most once
	//	per second and reflects in-game values rather than the menu.
	//	Format mirrors R4's line (r4_R_render.cpp) for A/B diffs.
	static u32 accum_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(accum_logged, 1000))
	{
		//	The two lights that can flood the screen, with the values that
		//	decide whether they do. A light lights everything when its range is
		//	large enough that saturate(1 - distSq*invRangeSq) never falls off,
		//	or - spots only - when its cone is wide enough that cone_falloff
		//	saturates; a POINT light has no cone test at all, so range is the
		//	whole story for it. The counters cannot show this: they say a light
		//	was drawn, not how far it reached. What the renderer was HANDED
		//	versus what it kept. The counters below only see lights that
		//	already cleared the get_active() and POINT/SPOT filters, so a short
		//	list and an over-eager filter are indistinguishable from them. This
		//	line decides which: either lights never reach R5, or R5 discards
		//	them.
		{
			u32 held = 0, inactive = 0, othertype = 0;
			for (CLight_R5* L : RImplementation.v_all_lights)
			{
				if (!L)
					continue;
				++held;
				if (!L->get_active())
					++inactive;
				else if (IRender_Light::POINT != L->get_type() && IRender_Light::SPOT != L->get_type())
					++othertype;
			}
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light list: %u held | %u inactive | %u neither point nor spot | %u reached the loop",
			    held, inactive, othertype, held - inactive - othertype);
		}

		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light extents: widest %s range %.1fm cone %.0fdeg | nearest %s dist %.2fm range %.1fm cone %.0fdeg",
		    dbg_widest_spot ? "spot" : "point", dbg_widest_range,
		    rad2deg(dbg_widest_cone),
		    dbg_nearest_spot ? "spot" : "point", dbg_nearest_dist,
		    dbg_nearest_range, rad2deg(dbg_nearest_cone));

		//	"total" mirrors the field added to R4's census so the two lines
		//	close the same accounting and abdiff.py can pair them directly.
		//	"casters" is the static+dynamic sum: (r5.cpp's
		//	r5_render_spot_smap_dynamic) folds the dynamic caster walk into
		//	these SAME n_smap_considered/n_smap_draws totals, so a "statics"
		//	label would tell a reader checking acceptance (a moving NPC and a
		//	static box both casting into the same spot light) that dynamics
		//	were not being counted. "casters" matches the term this file already
		//	uses for the identical static+dynamic sum (casters_considered/
		//	casters_drawn, r5_spot_shadow_probe's callers). The static/dynamic
		//	SPLIT is reported PER SLOT on the line below via r5.cpp's own externs,
		//	so no extra counter pair has to be threaded through render_spot_smap's
		//	signature (r5.h) to reach frame-wide totals here.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK lights: %u point, %u spot | %u shadowing | %u behind | %u offscreen | %u bounded | %u total | accum %s | smap %u shadowed (uncapped), %u casters, %u draws | vol %u spot + %u point",
		    n_point, n_spot, n_shadowing, n_behind, n_offscreen, n_bounded,
		    n_point + n_spot + n_behind + n_offscreen,
		    (!(m_accum_ready && g_accum_pt_unshadowed.ps != VK_NULL_HANDLE))
		        ? "OFF" : "scissored",
		    n_smap_rendered, n_smap_considered, n_smap_draws,
		    n_vol_spot, n_vol_point);

		//	Admission: dropped-zero-caster counts whole spot lights AND
		//	individual point-light faces whose capture confirmed no
		//	static/dynamic caster and were not volumetric - excluded from
		//	accumulation entirely this frame, matching R4's lights_render.cpp.
		//	No degraded-truncated counterpart any more: a required local map
		//	never self-truncates on its own ring budget.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light admission: %u dropped-zero-caster",
		    n_dropped_zero_caster);

		//	Parity residual: how many lights the
		//	full admission drop (this loop's own call-site comment) removed
		//	before they ever reached a shadow/unshadowed classification -
		//	a DIFFERENT count from n_shadowing (which only tallies lights
		//	that survived to accumulate).
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light LOD admission: %u dropped (get_LOD() <= r2_shadow_lod_min)",
		    n_lod_dropped);

		//	Same admission walk, the fog-distance gate's own rejection count
		//	(n_fog_rejected's own declaration comment) - a separate R4 reason
		//	from the LOD drop just above. The cutoff and the farthest
		//	candidate the gate SAW are printed beside it because the count
		//	alone cannot distinguish a working gate with nothing to reject
		//	from a gate that never compares: only a farthest candidate
		//	BEYOND the cutoff makes a zero meaningful. Both n/a when no
		//	environment or no candidate existed, never a false 0 m.
		string32 fog_far_txt, fog_cut_txt;
		if (f_fog_farthest_sq < 0.f)
			xr_strcpy(fog_far_txt, "n/a");
		else
			xr_sprintf(fog_far_txt, sizeof(fog_far_txt), "%.1fm", _sqrt(f_fog_farthest_sq));
		if (fog_env)
			xr_sprintf(fog_cut_txt, sizeof(fog_cut_txt), "%.1fm", fog_env->fog_distance);
		else
			xr_strcpy(fog_cut_txt, "n/a (no env)");
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light fog admission: %u dropped of %u candidates (%u null-env) | fog_distance %s | farthest candidate %s",
		    n_fog_rejected, n_fog_candidates, n_fog_env_null, fog_cut_txt, fog_far_txt);

		//	Same admission walk, the sector-visibility gate's own count
		//	(n_sector_rejected's own declaration comment) - R4's OTHER AND
		//	term on the LOD gate's own admission line, not the fog gate
		//	above. admitted+rejected should sum to the population that
		//	reached this point (n_lod_dropped's own denominator minus
		//	n_lod_dropped), the same n_fog_candidates-style cross-check the
		//	fog line above supports.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light sector admission: %u admitted, %u rejected (owner sector unreached this frame)",
		    n_sector_admitted, n_sector_rejected);

		//	The five-branch census (r5_sectors.cpp's own declaration
		//	comment). The sum must equal every call this gate received this
		//	frame - n_sector_admitted+n_sector_rejected, the same population
		//	the line above counts - so a zero in any one branch is decidable
		//	rather than assumed; "recon" prints OK only when the two sides
		//	agree, never silently.
		const u32 sector_branch_sum = g_sector_admission_trivial + g_sector_admission_seed_unresolved +
		    g_sector_admission_walk_empty + g_sector_admission_visible + g_sector_admission_not_visible;
		const u32 sector_calls_total = n_sector_admitted + n_sector_rejected;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light sector census: %u trivial, %u seed-unresolved, %u walk-empty, %u visible, %u not-visible | recon %s (%u vs %u)",
		    g_sector_admission_trivial, g_sector_admission_seed_unresolved, g_sector_admission_walk_empty,
		    g_sector_admission_visible, g_sector_admission_not_visible,
		    (sector_branch_sum == sector_calls_total) ? "OK" : "MISMATCH", sector_branch_sum, sector_calls_total);

		//	Reflected/GI bounce-light draws this frame. Zero whenever r2_gi is
		//	off (the shipped default) - that is the correct off-state, not a
		//	missing feature; the suffix names which of the two it is.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK GI: %u reflected lights accumulated%s", n_gi_reflected,
		    ps_r2_ls_flags.test(R2FLAG_GI) ? "" : " (r2_gi off)");

		//	One row per spot light rendered this frame, up to
		//	R5_SPOT_SMAP_CENSUS_ROWS - the per-light CPU/ring/caster breakdown.
		//	This loop is the periodic RenderDebug::Enabled() heartbeat.
		//	Every row IS a light that rendered; there is no cap to
		//	report against.
		for (u32 i = 0; i < n_smap_rendered && i < R5_SPOT_SMAP_CENSUS_ROWS; ++i)
		{
			const R5_SpotSmapSlotCensus& e = spot_smap_census[i];
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap slot %u: rendered | cpu %.3fms | ring %u B | static %u/%u (ssa-rej %u) | dynamic %u/%u | "
			    "detail %s",
			    i, double(e.cpu_ticks) * 1000.0 / double(CPU::qpc_freq), (u32)e.ring_bytes,
			    e.static_considered, e.static_draws, e.static_ssa_rejected, e.dynamic_considered, e.dynamic_draws,
			    e.detail_ran ? "yes" : "no");
		}

		//	See clears_before_loop. Zero is correct; any non-zero value is a
		//	wipe inside the loop, and "last=accum" names rt_Accumulator as the
		//	target that received it.
		//	The first volumetric cone opens rt_vol_spot with its lazy clear inside this loop; that is not a wipe.
		const u32 lazy_vol_spot_clear = (m_vol_spot_written_this_frame && 15 != r__vkdebug_gbuffer) ? 1u : 0u;
		const u32 clears_total = RenderScopeVK.ColorClearOpens() - clears_before_loop;
		const u32 clears_in_loop = clears_total >= lazy_vol_spot_clear ? clears_total - lazy_vol_spot_clear : 0u;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK accum clears: %u in loop (0 expected) | last=%s | %u draws off-target",
		    clears_in_loop,
		    (rt_Accumulator && RenderScopeVK.LastColorClearView() == rt_Accumulator->pRT)
		        ? "accum" : "other",
		    n_wrong_rt);

		//	Per-term breakdown of the volumetric-cone gate (L->is_shadowing() &&
		//	m_vol_spot_ready && L->get_volumetric() &&
		//	ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS), see the gate's own
		//	comment at the call site for the R4 re-derivation) - "VK lights:"
		//	above already gives n_vol_spot (cones drawn) but not which of the
		//	other terms is the reason the rest did not. n_vol_shadowed here is
		//	a DIFFERENT count from the gate's is_shadowing() term: it is how many
		//	considered lights had this FRAME's 'shadowed' (the walk actually
		//	admitted/retained) true, a strict subset of is_shadowing()==true.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol: %u spot | %u shadowed | %u get_volumetric | ready=%s | R2FLAG_VOLUMETRIC_LIGHTS=%s | %u cones drawn",
		    n_vol_considered, n_vol_shadowed, n_vol_capable,
		    m_vol_spot_ready ? "yes" : "no",
		    ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS) ? "set" : "CLEAR",
		    n_vol_spot);
		//	POINT's own breakdown, same shape as the spot line above minus
		//	the 'shadowed' GATE term (not part of either light type's draw gate -
		//	see the comment on the gate itself) - but WITH a shadowed SAMPLE term,
		//	split out post-draw instead: n_vol_point_shadowed counts cones that
		//	actually issued their per-face point-shadow draws
		//	(point_shadow_active && at least one face rendered this frame).
		//	No degraded-skipped count exists: a face's own map never
		//	self-truncates, so there is no partial-map case to skip.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol point: %u considered | %u get_volumetric | %u cones drawn (%u shadowed)",
		    n_vol_point_considered, n_vol_point_capable, n_vol_point, n_vol_point_shadowed);

		//	Paired local point/spot volumetric evidence lane (R4 logs the
		//	matching record in xrRenderPC_R4/r4_rendertarget_accum_spot.cpp's
		//	accum_volumetric/accum_volumetric_lv). Shared field order: spot then
		//	point, each considered/admitted/drawn/shadowed/degraded. considered =
		//	reached the volumetric gate at all; admitted = get_volumetric() TRUE
		//	(the light's own opt-in); drawn = shadowed, verified: the ONLY
		//	two r5_vol_draw_slices call sites in this file (point's per-face
		//	loop, spot's own branch) both live inside their type's own
		//	`shadowed`-gated branch - there is no third, unshadowed-fallback
		//	draw call anywhere in this function, so n_vol_spot/n_vol_point
		//	(the "cones drawn" counters two lines up) count a
		//	gate-passed-but-neither-branch-fired NO-OP too, not a real draw,
		//	and are NOT reused here for that reason. Both degraded fields
		//	stay n/a: neither type has an unshadowed-fallback draw call to
		//	source a count from (R4's own accum_volumetric_lv comment
		//	carries the matching n/a), and point's own per-face caster walk
		//	never self-truncates, so there is no partial-map case left
		//	to skip.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol local: spot considered=%u admitted=%u drawn=%u shadowed=%u degraded=n/a | "
		    "point considered=%u admitted=%u drawn=%u shadowed=%u degraded=n/a",
		    n_vol_considered, n_vol_capable, n_vol_spot_shadowed_draws, n_vol_spot_shadowed_draws,
		    n_vol_point_considered, n_vol_point_capable, n_vol_point_shadowed, n_vol_point_shadowed);
	}
}
//////////////////////////////////////////////////////////////////////////
//	R4's depth-downsample element, mounted whole: its own vertex body and its
//	own pixel body, both reflected into one table. The vertex stage is compiled
//	FIRST because the state block and the texture lists below are built from
//	that same table, and a table missing the vertex stage's names would program
//	the wrong slots.
BOOL CRenderTarget::halfdepth_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!r5_screen_geom_ensure())
		return FALSE;

	g_halfdepth_vs = r5_corpus_vs("combine_1", "r5_half_depth_vs", g_halfdepth_table, g_halfdepth_vs);
	if (!g_halfdepth_vs)
		return FALSE;
	//	The plain corpus compile, not the AO helper: that helper's quality-define
	//	retry exists for the AO body, and this one reads no quality define.
	g_halfdepth_ps = r5_pp_corpus_compile("depth_downs", g_halfdepth_table, "r5_half_depth");
	if (VK_NULL_HANDLE == g_halfdepth_ps)
		return FALSE;

	//	R4's element state: no depth test, no depth write, no stencil, no blend,
	//	no culling. It binds no depth-stencil attachment either, so the stencil
	//	recipe is stated as off rather than left to a default.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	The three sampler names R4 registers on THIS element, no more: a bank
	//	wider than the element would program slots the body never reflected.
	//	No jitter sampler - this element requests none.
	{
		struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
		static const SampSpec bank[] = {
			{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		};
		u32 programmed = 0;
		for (const SampSpec& s : bank)
		{
			const R_constant* C = g_halfdepth_table.get(s.name);
			if (!C)
				continue;
			const u32 slot = u32(C->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
			++programmed;
		}
		//	Smp_material wraps its W and is programmed by its own helper, which
		//	is why it is not in the bank above: that loop sets U and V only.
		r5_prog_smp_material(g_halfdepth_table, code);
		if (!programmed && r5_table_declares_sampler(g_halfdepth_table))
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK half-depth: mounted depth_downs body reflected no known sampler");
			return FALSE;
		}
	}
	g_halfdepth_state = vkState::Create(code);
	if (!g_halfdepth_state)
		return FALSE;

	//	Two lists, one per exposure parity. This pass is the PRODUCER of the
	//	downsampled depth, so it binds no such name itself - R4's element does
	//	not either.
	for (STextureList*& list : g_halfdepth_tex)
	{
		xr_delete(list);
		list = xr_new<STextureList>();
	}
	auto bind_both = [](LPCSTR name, const ref_texture& tex) -> BOOL
	{
		const R_constant* C = g_halfdepth_table.get(name);
		if (!C || !tex)
			return FALSE;
		for (STextureList* list : g_halfdepth_tex)
			list->push_back(std::make_pair(u32(C->samp.index), tex));
		return TRUE;
	};
	if (!rt_Position || !bind_both("s_position", rt_Position->pTexture))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK half-depth: 's_position' missing from the mounted depth_downs reflection");
		return FALSE;
	}
	//	Exposure, the one slot that differs between the two lists, and a
	//	vertex-stage read. Absent metering leaves it on the pool's primed value
	//	rather than failing the pass.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		const R_constant* C = g_halfdepth_table.get("s_tonemap");
		if (!C || !rt_LUM_pool[parity])
			continue;
		g_halfdepth_tex[parity]->push_back(
		    std::make_pair(u32(C->samp.index), rt_LUM_pool[parity]->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK half-depth: ready (%ux%u)", rt_half_depth->dwWidth, rt_half_depth->dwHeight);
	return TRUE;
}

//	Fills the downsampled depth from the G-buffer. Runs at the head of the AO
//	slot so both readers - the AO body in this same slot and the scene combine
//	later in the frame - see this frame's own values. The target's own extent is
//	the raster extent in this backend, so there is no viewport call: R4 shrinks
//	its viewport to match a target it created at full size, and this renderer
//	creates the target at the size it means to write.
void CRenderTarget::phase_downsamp()
{
	if (!Valid() || !rt_half_depth)
		return;
	if (!m_halfdepth_ready)
	{
		if (m_halfdepth_failed)
			return;
		m_halfdepth_ready = halfdepth_init();
		if (!m_halfdepth_ready)
		{
			m_halfdepth_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK half-depth: setup failed, s_half_depth stays on the stand-in");
			return;
		}
	}

	r5_set_single_RT(rt_half_depth->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("half depth begin", 0.f);

	const float hd_w = float(rt_half_depth->dwWidth);
	const float hd_h = float(rt_half_depth->dwHeight);
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);

	RCache.set_States(g_halfdepth_state);
	RCache.set_VS(g_halfdepth_vs);
	RCache.set_PS((ID3DPixelShader*)g_halfdepth_ps, "r5_half_depth");
	RCache.set_Constants(&g_halfdepth_table);
	RCache.set_Textures(g_halfdepth_tex[m_lum_cur ^ 1]);

	//	A table built by direct reflection carries no binders, so this pass
	//	uploads every global the mounted closure reads. screen_res stays FULL
	//	screen even when the target is half of it: the body's tap offsets are
	//	G-buffer texel steps, not steps in this target.
	RCache.set_c("m_v2w", Device.mInvView);
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("screen_res", sw, sh, 1.f / sw, 1.f / sh);
	//	R4's binder_pos_decompress_params formula, NOT 1.f/mProject._22 - see
	//	phase_ssao's own note just below in this file for why those two are
	//	exact sign negations of each other.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
	             (2.f * horz_tan) / sw, (2.f * vert_tan) / sh);
	//	"ssfx_jitter" needs no manual upload here - see
	//	r5_accum_set_corpus_constants' own note: r5_attach_standard_binders
	//	wires the DX/VK standard binder onto this table too, and
	//	set_Constants above already dispatched it before this draw.

	//	R4's quad for this element: the position's xy is ALREADY clip space and
	//	its zw carries the G-buffer coordinate, which is what the mounted vertex
	//	body forwards; the coordinate pair carries the noise tile, scaled by THIS
	//	target's extent over the noise texture's size. Corner order is the one
	//	the shared quad index buffer assumes. Colour is declared and unread.
	const float scale_X = hd_w / float(TEX_jitter);
	const float scale_Y = hd_h / float(TEX_jitter);
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, r5_shared_screen_geom().stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, scale_Y); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0u, scale_X, scale_Y); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0u, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, r5_shared_screen_geom().stride());

	//	Geometry before the draw: the mounted vertex body has a real input
	//	signature and the pipeline is built against the bound declaration.
	RCache.set_Geometry(r5_shared_screen_geom());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}



//	rt_ssao's identity: fully unoccluded. The composite samples this target as
//	s_occ for the whole session once it exists, and an existing-but-unwritten
//	target is undefined image memory that the composite's unbound-slot guard
//	cannot answer for - so a frame that will not draw AO still owes the target
//	its 1.0. Forced open with no draw, because a clear armed and never consumed
//	leaks into whichever scope opens next.
static void r5_ssao_clear_identity(ref_rt& rt_ssao)
{
	if (!rt_ssao)
		return;
	r5_set_single_RT(rt_ssao->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssao identity", 1.0f);
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	Ambient occlusion into rt_ssao. Runs after the base pass, which is what
//	makes the G-buffer complete, and before the composite, which consumes
//	the result; the exposure meter reads the composed image and so needs no
//	ordering of its own against this.
//
//	Layout is the scope machinery's job, not this function's: opening this
//	scope moves the G-buffer out to shader-read and rt_ssao to colour
//	attachment, and the next scope change moves rt_ssao back. The compute
//	family bypasses that entirely and writes rt_ssao as a storage image.
//
//	Cleared to 1.0 - no occlusion - so a frame in which this does not draw
//	still reads identity, and the composite's own guard turns an unbound
//	slot into 1.0 as well. Losing AO must cost AO, never the frame.
void CRenderTarget::phase_ssao()
{
	//	The console can express an AO configuration this device cannot adopt
	//	until it restarts, and silently dropping that request is worse than
	//	refusing it loudly. Read the console flags live rather than the
	//	cached shader options, because those are frozen at engine start and
	//	so can never disagree with themselves. Ahead of the rt_ssao early-out
	//	below, so an off-to-on request - where no target exists at all - is
	//	still caught.
	{
		const BOOL live_on = (ps_r_ssao != 0);
		const BOOL live_hdao = live_on && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HDAO);
		const BOOL live_hbao = live_on && !live_hdao && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO);
		//	R4's own derivation of the two gates that decide whether the
		//	classic pass runs at all, read LIVE here so a console change to
		//	either one is reported rather than silently deferred.
		const BOOL live_blur = live_on && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR);
		const BOOL live_opt = live_on && !live_hdao &&
		                      ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA);
		const u32 live_mode = !live_on ? 0
		                    : live_hdao ? 2
		                    : (live_hbao || live_opt || !live_blur) ? 0 : 1;
		const BOOL live_ultra = (live_mode == 2) && (ps_r_ssao > 3);
		if ((live_mode != m_ssao_mode || live_ultra != m_ssao_ultra) &&
		    r5_report_once("VK AO: console setting differs from the active target", 5))
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK AO: console AO setting no longer matches the active target - "
			    "off/on and quality/ultra apply at the next display restart; "
			    "switching between the SSAO and HDAO families needs a full engine "
			    "restart");
	}

	if (!Valid() || !rt_ssao)
		return;

	if (!m_ssao_ready)
	{
		//	Latched both ways: a persistent failure must not recompile and
		//	reprint every frame, and a target rebuild must retry cleanly.
		//	Either way the target still owes the composite its identity - the
		//	clear below the drawing path is never reached from here.
		if (m_ssao_failed)
		{
			r5_ssao_clear_identity(rt_ssao);
			return;
		}
		m_ssao_ready = ssao_init();
		if (!m_ssao_ready)
		{
			m_ssao_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: setup failed, ambient occlusion disabled");
			r5_ssao_clear_identity(rt_ssao);
			return;
		}
	}

	if (m_ssao_ultra)
	{
		//	Storage-image write, not a colour attachment, so none of the
		//	attachment/clear machinery below applies. The dispatch call closes
		//	whatever rendering scope was open and owns the layout transitions
		//	itself; no scope or barrier code belongs here.
		RCache.set_CS((ID3D11ComputeShader*)g_ssao_cs, "r5_hdao_ultra");
		RCache.set_States(g_ssao_state);
		RCache.set_Constants(&g_ssao_cs_table);
		RCache.set_Textures(g_ssao_cs_tex);
		RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
		             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));
		//	One group per output tile, ceil-divided so the edge tiles are
		//	covered; the kernel bounds-checks its own writes.
		const u32 gx = (Device.dwWidth + 31) / 32;
		const u32 gy = (Device.dwHeight + 31) / 32;
		RCache.Compute(gx, gy, 1);
		return;
	}

	r5_set_single_RT(rt_ssao->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssao begin", 1.0f);

	//	The raster extent is the bound target's, which is not always the
	//	screen: the mounted ssao family rasterises at half the screen on each
	//	axis. The G-buffer constants below stay full-screen regardless,
	//	because that is the space the G-buffer is in.
	const float ao_w = float(rt_ssao->dwWidth);
	const float ao_h = float(rt_ssao->dwHeight);
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);

	RCache.set_States(g_ssao_state);

	//	Mounted family: R4's own vertex body over R4's own quad stream.
	RCache.set_VS(g_ssao_vs);
	RCache.set_PS((ID3DPixelShader*)g_ssao_ps, "r5_ssao");
	RCache.set_Constants(&g_ssao_table);
	//	The finished exposure entry, not the one this frame's meter is still
	//	writing - the vertex stage samples it.
	RCache.set_Textures(g_ssao_tex[m_lum_cur ^ 1]);

	//	R4's field-of-view compensation on both kernel scalars: the tangent
	//	ratio against a fixed reference angle keeps the sampling radius the
	//	same angular size at any zoom level.
	const float ref_tan = tan(deg2rad(67.5f));
	const float fov_tan = tan(deg2rad(Device.fFOV));
	RCache.set_c("ssao_noise_tile_factor", 2.0f * ref_tan / fov_tan);
	RCache.set_c("ssao_kernel_size", 150.0f * ref_tan / fov_tan);
	//	Uploaded because R4 uploads them from its own AO phase. Neither is
	//	declared by the stock body; both stay, because a body reached through
	//	the VFS may declare either and an upload by name costs nothing when
	//	the name is absent.
	RCache.set_c("m_v2w", Device.mInvView);
	RCache.set_c("resolution", ao_w, ao_h, 1.f / ao_w, 1.f / ao_h);
	//	Console strength knob, same bind-by-name contract.
	RCache.set_c("ssao_strength", ps_r__ssao_strength);
	//	The engine-bound globals any mounted G-buffer consumer needs. R4
	//	supplies them through its blender's standard binders; a table built by
	//	direct reflection carries no binders at all, so this pass uploads them
	//	itself. All three describe the SCREEN, not this pass's smaller raster
	//	extent, because the mounted body scales its own screen-space position
	//	into G-buffer space and needs the G-buffer's units here.
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("screen_res", sw, sh, 1.f / sw, 1.f / sh);
	//	R4's binder_pos_decompress_params formula (r4.cpp/r5.cpp
	//	cl_pos_decompress_params) verbatim, NOT 1.f/mProject._22: those are
	//	exact negations of each other (build_projection_HAT, _matrix.h, sets
	//	_22 = +cot(fovY/2)), so the reciprocal formula would mirror gbd.P.xy for
	//	every AO-reconstructed pixel this pass feeds into s_occ, which combine_1.ps
	//	samples for its ambient occlusion term.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
	             (2.f * horz_tan) / sw, (2.f * vert_tan) / sh);
	//	"ssfx_jitter" needs no manual upload here - see
	//	r5_accum_set_corpus_constants' own note: r5_attach_standard_binders
	//	wires the DX/VK standard binder onto this table too, and
	//	set_Constants above already dispatched it before this draw.

	//	R4's quad: clip-space corners in.xy, the G-buffer texcoord in.zw, and
	//	the jitter texcoord tiled by the raster extent over the noise texture's
	//	own size. Corner order is LB, LT, RB, RT, which is the winding the
	//	shared quad index buffer assumes. The mounted vertex body passes .xy
	//	straight to clip space apart from flipping y, so these are normalised
	//	device coordinates and not pixels.
	const float scale_X = ao_w / float(TEX_jitter);
	const float scale_Y = ao_h / float(TEX_jitter);
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, r5_shared_screen_geom().stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0, 0.f, scale_Y); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0, scale_X, scale_Y); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, r5_shared_screen_geom().stride());

	//	Geometry before the draw: the mounted vertex body has a real input
	//	signature and the pipeline is built against the bound declaration.
	RCache.set_Geometry(r5_shared_screen_geom());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

//Sun shafts - R4's screen-space chain (rendertarget_phase_sunshafts.cpp plus
//ogse_sunshafts_{mask,blur,final}.ps). Five fullscreen passes: a sky mask,
//three radial blurs that ping-pong the pair, and one blend into the LDR
//scene. The mask and the three blurs source their formula from the MOUNTED
//corpus (r3\ogse_sunshafts_mask.ps, r3\ogse_sunshafts_blur.ps), compiled
//through the shared pp_stage_init/r5_pp_corpus_compile route every other
//post-process stage in this file uses. Both are fullscreen by
//construction: their PS entry takes v2p_ssss, which is R5's own fullscreen
//VSOut with the members in the other order - the same layout identity
//pp_stage_init's header already relies on for p_screen. Neither reads a
//G-buffer channel whose R5 packing differs from R4's (the mask reads
//rt_Position.z only, and sky there keeps its cleared z = 0, which is exactly
//the input is_not_sky's `step(SKY_EPS, depth)` expects), and neither samples
//the target it writes. Consequences of sourcing them, both intended: the
//blur's iteration count rides the SUN_SHAFTS_QUALITY compile define
//(25/35/45/55) instead of an R5 constant, so retuning r2_sun_shafts re-keys
//the shader cache rather than being free (as for every other corpus
//quality option in this engine); and SS_LENGTH, FARPLANE, SKY_EPS and
//the is_not_sky/normalize_depth helpers come from whichever
//anomaly_shaders.h / common_defines.h / common_functions.h the mod stack
//resolves, not from constants frozen here.
//The final blend sources its formula from the mounted corpus too, on the
//same pp_stage_init route. That body SAMPLES the LDR while producing the
//composed result, so the draw cannot target the LDR itself. R4 has the
//identical problem and solves it with a TOPOLOGY, not an algebra: it
//renders the element into a scratch target and copies that back over the
//LDR. R5 reproduces exactly that shape, borrowing rt_ssfx_generic_temp as
//the scratch - the same full-res A8R8G8B8 pairing R4 has between its own two
//generics - and the shared copy stage as the copy, which is the substitution
//the fog-scattering and motion-blur passes already make for R4's own scratch
//borrows. Nothing reads that scratch between the SSR pass and fog
//scattering, which is the window this pass occupies. An ONE/INVSRCCOLOR
//blend can reproduce the same arithmetic, but it is not the same pass: the
//mounted body owns the formula, and a renderer-side blend that happens to
//agree today silently diverges the moment an override changes it.

static VkShaderModule g_ss_mask_ps = VK_NULL_HANDLE;
static SVS* g_ss_mask_vs = nullptr;
static VkShaderModule g_ss_blur_ps = VK_NULL_HANDLE;
static SVS* g_ss_blur_vs = nullptr;
static VkShaderModule g_ss_final_ps = VK_NULL_HANDLE;
static SVS* g_ss_final_vs = nullptr;
static vkState* g_ss_mask_state = nullptr;
static vkState* g_ss_blur_state = nullptr;
static vkState* g_ss_final_state = nullptr;
static R_constant_table g_ss_mask_table;
static R_constant_table g_ss_blur_table;
static R_constant_table g_ss_final_table;
static STextureList* g_ss_mask_tex = nullptr;
static STextureList* g_ss_blur_tex[2] = {nullptr, nullptr};
static STextureList* g_ss_final_tex = nullptr;

//	The copy half of R4's scratch-then-copy topology. Own source lists rather
//	than the shared copy stage's own: CBackend::set_Textures early-outs on
//	list POINTER equality, so a list object shared with another pass whose
//	source differs would silently leave one of the two draws sampling the
//	other's texture.
static STextureList* g_ss_copy_from_scratch = nullptr;

BOOL CRenderTarget::sunshafts_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Corpus formulas, off $game_shaders$ - pp_stage_init pairs each pixel body
	//	with R4's own vertex body for this family and carries the standard R5
	//	define set (SUN_SHAFTS_QUALITY included) into both the compile and the
	//	cache key. No embedded fallback: a corpus file this install does not have
	//	fails the pass, exactly as it does for every other stage on this route.
	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_mask", "r5_sunshafts_mask", g_ss_mask_table, g_ss_mask_ps, g_ss_mask_vs))
		return FALSE;
	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_blur", "r5_sunshafts_blur", g_ss_blur_table, g_ss_blur_ps, g_ss_blur_vs))
		return FALSE;

	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_final", "r5_sunshafts_final", g_ss_final_table, g_ss_final_ps, g_ss_final_vs))
		return FALSE;
	//	The mounted body samples exclusively through smp_rtlinear, and R4's
	//	element 4 carries no blend - an opaque draw into the scratch.
	if (!r5_pp_fixed_function_state(g_ss_final_table, "smp_rtlinear", g_ss_final_state))
		return FALSE;

	//	The copy half needs the shared copy stage up. It is lazy and owned by
	//	the SSFX section, so stand it up here rather than assume an SSFX pass
	//	ran first - sun shafts do not depend on any SSFX option.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (!m_ssfx_copy_ready || !rt_ssfx_generic_temp)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK sunshafts: shared copy stage or scratch unavailable, final blend cannot land");
		return FALSE;
	}

	auto make_state = [](R_constant_table& table, LPCSTR sampler, u32 filter) -> vkState*
	{
		const R_constant* smp = table.get(sampler);
		if (!smp)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK sunshafts: '%s' missing from reflection", sampler);
			return nullptr;
		}
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		const u32 slot = u32(smp->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, filter);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, filter);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		//	All three address modes, always - a defaulted ADDRESSW is a
		//	known trap.
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
		return vkState::Create(code);
	};
	//	The mask's three neighbour taps are depth samples: point, never linear.
	g_ss_mask_state = make_state(g_ss_mask_table, "smp_nofilter", D3DTEXF_POINT);
	g_ss_blur_state = make_state(g_ss_blur_table, "smp_rtlinear", D3DTEXF_LINEAR);
	if (!g_ss_mask_state || !g_ss_blur_state)
		return FALSE;

	auto bind_rt = [](R_constant_table& table, STextureList*& list, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK sunshafts: '%s' missing from reflection", name);
			return FALSE;
		}
		if (!list)
			list = xr_new<STextureList>();
		list->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	if (!bind_rt(g_ss_mask_table, g_ss_mask_tex, "s_position", rt_Position))
		return FALSE;
	if (!bind_rt(g_ss_blur_table, g_ss_blur_tex[0], "s_sun_shafts", rt_sunshafts_0) ||
	    !bind_rt(g_ss_blur_table, g_ss_blur_tex[1], "s_sun_shafts", rt_sunshafts_1))
		return FALSE;
	//	R4's element 4 binds s_sun_shafts to the shaft buffer and s_image to
	//	the LDR. The corpus body reads both; the position target and the jitter
	//	R4 also binds there are dead in it and never reach reflection.
	if (!bind_rt(g_ss_final_table, g_ss_final_tex, "s_sun_shafts", rt_sunshafts_1) ||
	    !bind_rt(g_ss_final_table, g_ss_final_tex, "s_image", rt_scene))
		return FALSE;

	xr_delete(g_ss_copy_from_scratch);
	g_ss_copy_from_scratch = r5_ssfx_copy_list(rt_ssfx_generic_temp->pTexture);
	if (!g_ss_copy_from_scratch)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK sunshafts: copy-back source lists unavailable");
		return FALSE;
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sunshafts: screen-space chain ready");
	return TRUE;
}

void CRenderTarget::phase_sunshafts()
{
	if (!Valid() || !m_sunshafts_ok || r__vkdebug_gbuffer)
		return;
	//	R4 gates on both the mode and the weather (its combine calls the phase
	//	only for SCREEN_SPACE/COMBINE, and the phase itself early-outs on
	//	intensity). Dropping either turns five fullscreen passes into an
	//	invisible no-op, so both are kept.
	CEnvDescriptor& env = *g_pGamePersistent->Environment().CurrentEnv;
	//	Gate report, wall-clock throttled and printed BEFORE the gates so a
	//	null result is self-diagnosing. "No shafts" beside "intensity 0.0000"
	//	is the weather; "no shafts" beside a live intensity and a ready chain
	//	is a real defect. Without this the two are indistinguishable and cost
	//	a whole build-and-test cycle to tell apart.
	static u32 ss_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(ss_logged, 1000))
	{
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sunshafts: mode %u (needs 2 or 3), intensity %.4f (needs > 0.001), chain %s",
		    ps_sunshafts_mode, env.m_fSunShaftsIntensity,
		    m_sunshafts_ready ? "ready" : (m_sunshafts_failed ? "FAILED" : "not compiled yet"));
	}

	//	ps_sunshafts_mode is u32 and the R2SS_enumerators are int - cast so the
	//	comparison is not signed/unsigned.
	if (u32(R2SS_SCREEN_SPACE) != ps_sunshafts_mode && u32(R2SS_COMBINE_SUNSHAFTS) != ps_sunshafts_mode)
		return;
	if (env.m_fSunShaftsIntensity <= 0.001f)
		return;

	if (!m_sunshafts_ready)
	{
		if (m_sunshafts_failed)
			return;
		m_sunshafts_ready = sunshafts_init();
		if (!m_sunshafts_ready)
		{
			m_sunshafts_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK sunshafts: setup failed, sun shafts disabled");
			return;
		}
	}

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	//	R4's params verbatim: x exposure, y length, z the per-pass blur weight,
	//	w radius.
	Fvector4 params;
	params.set(env.m_fSunShaftsIntensity < 1.f ? env.m_fSunShaftsIntensity * 2.f : 1.f,
	           ps_r2_ss_sunshafts_length, 0.f, ps_r2_ss_sunshafts_radius);
	//	Quality rides on the SUN_SHAFTS_QUALITY compile define for all
	//	three stages, the way every other corpus quality option in this engine
	//	behaves: retuning the console token re-keys the shader cache instead of
	//	being free.

	auto set_common = [&](BOOL with_eye_dir)
	{
		RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
		//	The RAW travel direction, exactly what R4's binder_sun0_dir_w hands
		//	the shipped shader - the shafts' arithmetic depends on its sign.
		RCache.set_c("L_sun_dir_w", env.sun_dir.x, env.sun_dir.y, env.sun_dir.z, 0.f);
		RCache.set_c("eye_position", Device.vCameraPosition.x, Device.vCameraPosition.y,
		             Device.vCameraPosition.z, 1.f);
		if (with_eye_dir)
			RCache.set_c("eye_direction", Device.vCameraDirection.x, Device.vCameraDirection.y,
			             Device.vCameraDirection.z, 0.f);
		RCache.set_c("m_VP", Device.mFullTransform);
	};
	auto begin_pass = [&](ref_rt& dst, SVS* vs)
	{
		r5_set_single_RT(dst->pRT, nullptr);
		RCache.set_VS(vs);
	};

	//	1: the sky mask. R4 sets no c_sunshafts here and the shader reads none.
	begin_pass(rt_sunshafts_0, g_ss_mask_vs);
	r5_set_pass(g_ss_mask_state, g_ss_mask_ps, "r5_sunshafts_mask",
	            &g_ss_mask_table, g_ss_mask_tex);
	//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and
	//	no vertex colour - the mounted body applies the position offset itself.
	r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
	                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));

	//	2-4: three radial blurs ping-ponging the pair, R4's weights in order.
	//	Pass 0 reads _0 writes _1, pass 1 reads _1 writes _0, pass 2 reads _0
	//	writes _1 - so the final pass below reads _1.
	static const float weights[3] = {1.0f, 0.7f, 0.3f};
	for (u32 pass = 0; pass < 3; ++pass)
	{
		begin_pass((pass & 1) ? rt_sunshafts_0 : rt_sunshafts_1, g_ss_blur_vs);
		r5_set_pass(g_ss_blur_state, g_ss_blur_ps, "r5_sunshafts_blur",
		            &g_ss_blur_table, g_ss_blur_tex[pass & 1]);
		params.z = weights[pass];
		RCache.set_c("c_sunshafts", params);
		set_common(TRUE);
		//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and
		//	no vertex colour - the mounted body applies the position offset itself.
		r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
		                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));
	}

	//	5: R4's element 4 - an OPAQUE draw into the scratch. The corpus body
	//	samples s_image, so the LDR is an input here and cannot be the target.
	r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
	RCache.set_VS(g_ss_final_vs);
	r5_set_pass(g_ss_final_state, g_ss_final_ps, "r5_sunshafts_final",
	            &g_ss_final_table, g_ss_final_tex);
	params.z = 0.f;
	RCache.set_c("c_sunshafts", params);
	set_common(FALSE);
	//	Raw env sun colour, no lumscale: the engine applies the lumscale chain
	//	on R1 only and hands every later renderer the descriptor's sun colour
	//	as authored.
	RCache.set_c("L_sun_color", env.sun_color.x, env.sun_color.y, env.sun_color.z, 0.f);
	RCache.set_c("sun_shafts_intensity", env.m_fSunShaftsIntensity, env.m_fSunShaftsIntensity,
	             env.m_fSunShaftsIntensity, 0.f);
	//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and
	//	no vertex colour - the mounted body applies the position offset itself.
	r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
	                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));

	//	6: R4's copy back into the LDR.
	if (!r5_ssfx_copy_direct(rt_ssfx_generic_temp, rt_scene))
	{
		r5_set_single_RT(rt_scene->pRT, nullptr);
		r5_open_overwrite(rt_scene, "sunshafts copy back");
		r5_ssfx_copy_blit(g_ss_copy_from_scratch);
	}
}

//	VOLUMETRIC SUN SHAFTS.
//	Contract: this pass draws the corpus pass pair R4 selects for volumetric
//	sun shafts - the mounted sun vertex body with the volumetric-sun pixel body
//	or its min/max twin - resolved through the shader VFS. The renderer
//	supplies the screen quad, the constants, the resource aliases, the sampler
//	semantics and the state; the resolved bodies own every formula, including
//	the ray count, the jitter, the saturation remap and the fog fade. Nothing
//	here reproduces any of them.
//	Invariants this pass must hold:
//	The quad reaches the rasteriser as CLIP-SPACE geometry. Its corners are
//	written at +-1 and its z carries a clip-space depth, so the transform the
//	vertex body applies must be identity. The same body derives the pass's
//	screen texgen from that same product, so both halves stay consistent only
//	if the identity is uploaded to both.
//	The march samples the COARSEST sun cascade. The ray runs the full view
//	distance; a near cascade would leave most of it off the map.
//	The shadow transform maps VIEW space, because that is the space the corpus
//	hands its own body after reconstructing position from the G-buffer.
//	Output is raw additive radiance into the volumetric accumulator, not a
//	tonemapped colour. The volumetric combine applies the curve once, over the
//	sum of every volumetric producer in the frame, so this pass MUST run before
//	that combine.
//	Variant selection is per frame, never per install: the min/max body is used
//	exactly on the frames that reduction was actually built, and the plain body
//	on every other frame. An install where the min/max body does not resolve
//	keeps the plain one for every frame.

//	One variant. Vertex and pixel stages share a table because they share
//	names; each variant compiles its own vertex module so that its vertex
//	reflection lands in its own table.
struct R5VolSunPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	STextureList* tex = nullptr;
};
static R5VolSunPass g_vol_sun;
//	Optional. When it fails to compile the pass runs the plain variant on
//	every frame, which is a coarser shadow test, never a missing one.
static R5VolSunPass g_vol_sun_minmax;
//	The screen quad, over the shared dynamic vertex stream and the shared
//	quad index buffer. Declared POSITION rather than a transformed-position
//	usage: that is the input the corpus vertex body takes, and the layout
//	builder matches declarations to shader inputs by semantic name.
static ref_geom g_vol_sun_geom;
//	The mounted ssfx_volumetric_combine stage. Owned by the SSFX volumetric
//	blur section below (ssfxvolcombine_init / r5_ssfxvolblur_shutdown);
//	declared here because phase_volumetric_spot, earlier in this file, is
//	its consumer.
VkShaderModule g_ssfxvolcombine_ps = VK_NULL_HANDLE;
SVS* g_ssfxvolcombine_vs = nullptr;
vkState* g_ssfxvolcombine_state = nullptr;
static R_constant_table g_ssfxvolcombine_table;
STextureList* g_ssfxvolcombine_tex = nullptr;

//	Every device object this pass owns has to go before the device does. The
//	vertex handles are pool entries that the pool's own shutdown drains, so
//	only the dangling pointers are cleared here. The geometry wraps the
//	shared dynamic stream and index buffer, which the device teardown frees,
//	so the reference must not outlive it either.
void r5_volsun_shutdown()
{
	for (R5VolSunPass* pass : {&g_vol_sun, &g_vol_sun_minmax})
	{
		r5_destroy_module(pass->ps);
		pass->table.clear();
		xr_delete(pass->tex);
		r5_release_state(pass->state);
		pass->vs = nullptr;
	}
	g_vol_sun_geom.destroy();
}


//	Mandatory, not tidiness: without it three VkShaderModules leak per
//	vid_restart, and because the texture lists would survive while
//	m_sunshafts_ready resets with the new CRenderTarget, sunshafts_init's
//	bind_rt APPENDS to them - one stale duplicate descriptor pair per restart,
//	each naming a destroyed target that resolves to the stand-in.
void r5_sunshafts_shutdown()
{
	r5_destroy_module(g_ss_mask_ps);
	g_ss_mask_vs = nullptr;
	r5_destroy_module(g_ss_blur_ps);
	g_ss_blur_vs = nullptr;
	r5_destroy_module(g_ss_final_ps);
	g_ss_final_vs = nullptr;
	g_ss_mask_table.clear();
	g_ss_blur_table.clear();
	g_ss_final_table.clear();
	xr_delete(g_ss_mask_tex);
	for (STextureList*& list : g_ss_blur_tex)
		xr_delete(list);
	xr_delete(g_ss_final_tex);
	r5_release_state(g_ss_mask_state);
	r5_release_state(g_ss_blur_state);
	r5_release_state(g_ss_final_state);
	xr_delete(g_ss_copy_from_scratch);
}

//	Stands up one variant. `required` is FALSE for the min/max twin: an
//	install whose corpus has no such body is not a broken install, it is one
//	that always takes the plain path.
static BOOL r5_vol_sun_variant(R5VolSunPass& pass, LPCSTR ps_name, LPCSTR dbg,
                               ref_rt& smap_far, ref_rt& smap_minmax, ref_rt& position,
                               const ref_texture& jitter, BOOL required)
{
	pass.vs = r5_corpus_vs("accum_sun", dbg, pass.table, pass.vs);
	if (!pass.vs)
		return !required;
	pass.ps = r5_pp_corpus_compile(ps_name, pass.table, dbg);
	if (VK_NULL_HANDLE == pass.ps)
		return !required;

	//	No depth attachment and no depth test: the march resolves its own
	//	occlusion from the position target. Additive, because this pass is one
	//	contributor to a sum. Back-face culled, as R4 asks for this draw.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_CCW);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
	//	Bank samplers at their own reflected slots; which of them the resolved
	//	body declares is the body's business.
	if (!r5_pp_prog_samplers(pass.table, code, nullptr))
		return !required;
	if (const R_constant* J = pass.table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The shadow comparison sampler, programmed when the body kept it. A body
	//	that resolves its own depth compare (the mounted atmospherics march
	//	Gathers s_smap through smp_nofilter and only reaches SampleCmp in an
	//	edge-tap branch its defines compile out) never reflects smp_smap, and
	//	DXC drops the name with it: absent is a legitimate body, not a broken
	//	install. The s_smap check below is the real gate on a depth source.
	if (const R_constant* smp_smap = pass.table.get("smp_smap"))
	{
		const u32 slot = u32(smp_smap->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
	}
	pass.state = vkState::Create(code);
	if (!pass.state)
		return !required;

	xr_delete(pass.tex);
	pass.tex = xr_new<STextureList>();
	auto bind_opt = [&pass](LPCSTR name, const ref_texture& tex)
	{
		R_constant* C = pass.table.get(name);
		if (!C || !tex)
			return;
		pass.tex->push_back(std::make_pair(u32(C->samp.index), tex));
	};
	//	The shadow image is the one input this pass cannot do without.
	R_constant* C_smap = pass.table.get("s_smap");
	if (!C_smap || !smap_far)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK volumetric shafts: 's_smap' unavailable for %s", dbg);
		return !required;
	}
	pass.tex->push_back(std::make_pair(u32(C_smap->samp.index), smap_far->pTexture));
	//	The rest are declared by some bodies and not others.
	if (position)
		bind_opt("s_position", position->pTexture);
	if (smap_minmax)
		bind_opt("s_smap_minmax", smap_minmax->pTexture);
	bind_opt("jitter0", jitter);
	return TRUE;
}

BOOL CRenderTarget::volumetric_sun_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!rt_smap[2] || !rt_vol_spot)
		return FALSE;

	//	The quad this pass draws. Position is four floats because the corpus
	//	vertex entry takes a float4; the two texture coordinate sets and the
	//	colour are declared because the shared vertex struct carries them, and
	//	a body that ignores one simply never reflects it.
	if (!g_vol_sun_geom)
	{
		static D3DVERTEXELEMENT9 layout[] = {
			{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
			{0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
			{0, 20, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
			{0, 28, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1},
			D3DDECL_END(),
		};
		g_vol_sun_geom.create(layout, RCache.Vertex.Buffer(), RCache.QuadIB);
		if (!g_vol_sun_geom)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK volumetric shafts: quad geometry creation failed");
			return FALSE;
		}
	}

	r5_sun_jitter_ensure();
	if (!r5_vol_sun_variant(g_vol_sun, "accum_volumetric_sun_nomsaa", "r5_volumetric_sun",
	                        rt_smap[2], rt_smap_minmax, rt_Position, g_sun_jitter, TRUE))
		return FALSE;
	//	Best effort, and silent when absent - but never attempted at all when
	//	the mode resolves OFF for this session: rt_smap_minmax itself is
	//	never created in that case (its own Create()-time gate, this file),
	//	so a compiled-but-unusable minmax body would only be dead weight.
	//	MMSM_OFF is a session-level verdict here, same one rt_smap_minmax's
	//	own Create() gate reads - NOT the per-frame r5_use_minmax_sm_this_
	//	frame() decision below, which still runs every frame regardless.
	if (CRender::MMSM_OFF != r5_minmax_sm_mode())
		r5_vol_sun_variant(g_vol_sun_minmax, "accum_volumetric_sun_nomsaa_minmax",
		                   "r5_volumetric_sun_minmax", rt_smap[2], rt_smap_minmax, rt_Position,
		                   g_sun_jitter, FALSE);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK volumetric shafts: ready (minmax variant %s)",
	    (VK_NULL_HANDLE != g_vol_sun_minmax.ps) ? "present" : "absent");
	return TRUE;
}

//	R4's own gate: the mode has to be one of the two that select a marched
//	shaft, the quality knob has to be non-zero, the far cascade has to exist
//	and the sun has to be enabled. Zero intensity integrates to black over
//	every sample, so it is skipped for cost alone.
void CRenderTarget::phase_volumetric_sun()
{
	if (!Valid() || !rt_vol_spot || !rt_Position || r__vkdebug_gbuffer)
		return;
	if (u32(R2SS_VOLUMETRIC) != ps_sunshafts_mode && u32(R2SS_COMBINE_SUNSHAFTS) != ps_sunshafts_mode)
		return;
	if (0 == ps_r_sun_shafts)
		return;
	if (!rt_smap[2] || !RImplementation.m_bSUN)
		return;
	const auto& env = *g_pGamePersistent->Environment().CurrentEnv;
	if (env.m_fSunShaftsIntensity <= 0.001f)
		return;

	if (!m_volsun_ready)
	{
		if (m_volsun_failed)
			return;
		m_volsun_ready = volumetric_sun_init();
		if (!m_volsun_ready)
		{
			m_volsun_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK volumetric shafts: setup failed, volumetric mode disabled");
			return;
		}
	}

	//	Without ssfx_core R4 draws every cascade into one shared map and reduces it
	//	after each, so the far cascade's shafts (accum_direct_volumetric runs
	//	right after the far cascade) read a reduction of the FAR map. This
	//	renderer keeps three maps and reduced the near one, so the reduction the
	//	body samples would not describe the map it is paired with. Redo it from
	//	the far map; every other reader of the reduction has already run. With
	//	ssfx_core R4's reduction comes from cascade 0 and is paired with the far
	//	map, exactly as here, so nothing changes. All maps share one size without
	//	ssfx_core, so the reduction target fits.
	if (!RImplementation.o.ssfx_core && m_smap_minmax_generated && VK_NULL_HANDLE != g_vol_sun_minmax.ps &&
	    g_minmax_tex_far)
		r5_minmax_reduce(rt_smap_minmax, g_minmax_tex_far);

	//	Variant selection: the min/max body only has something to read on a
	//	frame whose reduction was actually built.
	R5VolSunPass& pass = (m_smap_minmax_generated && VK_NULL_HANDLE != g_vol_sun_minmax.ps)
	                         ? g_vol_sun_minmax
	                         : g_vol_sun;
	const bool mounted_combine =
	    m_ssfxvolcombine_ready && m_ssfxvol_active_frame == Device.dwFrame;
	//	One selection, used by both the bind here and the evidence lane's
	//	target_rt field further down, so the log cannot name a target this
	//	frame never bound. The mounted combine arm produces the sun term into
	//	the dedicated scratch - phase_ssfx_volumetric_blur cleared it before
	//	this producer - and leaves the loaded accumulator for its own later
	//	sum; sun-only and body-absent frames march into that accumulator
	//	directly.
	ref_rt& sun_target = mounted_combine ? rt_ssfx_accum : rt_vol_spot;
	if (!mounted_combine)
		ensure_vol_spot_ready_for_write(nullptr);
	r5_set_single_RT(sun_target->pRT, nullptr);
	RCache.set_RT_apply();

	//	The quad, in clip space. The jitter tiling factor rides the second
	//	texture coordinate set, which is where the shared vertex struct puts
	//	it and where a body that tiles noise across the screen looks for it.
	u32 offset = 0;
	const u32 C = color_rgba(255, 255, 255, 255);
	const float scale_X = float(Device.dwWidth) / float(TEX_jitter);
	const float d_Z = EPS_S, d_W = 1.f;
	FVF::TL2uv* pv = (FVF::TL2uv*)RCache.Vertex.Lock(4, g_vol_sun_geom->vb_stride, offset);
	pv->set(-1.f, -1.f, d_Z, d_W, C, 0.f, 1.f, 0.f, scale_X); pv++;
	pv->set(-1.f, 1.f, d_Z, d_W, C, 0.f, 0.f, 0.f, 0.f); pv++;
	pv->set(1.f, -1.f, d_Z, d_W, C, 1.f, 1.f, scale_X, scale_X); pv++;
	pv->set(1.f, 1.f, d_Z, d_W, C, 1.f, 0.f, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_vol_sun_geom->vb_stride);

	RCache.set_States(pass.state);
	RCache.set_VS(pass.vs);
	RCache.set_PS((ID3DPixelShader*)pass.ps, "r5_volumetric_sun");
	RCache.set_Constants(&pass.table);
	RCache.set_Textures(pass.tex);
	RCache.set_Geometry(g_vol_sun_geom);

	//	Identity transform and the screen texgen derived from it. The quad is
	//	already in clip space, so anything else would rasterise it as a patch
	//	of world geometry, and the texgen has to come off the same product or
	//	the body would sample the G-buffer somewhere other than the pixel it
	//	is shading.
	RCache.set_c("m_WVP", Fidentity);
	const Fmatrix texgen = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.5f, 0.5f, 0.0f, 1.0f
	};
	RCache.set_c("m_texgen", texgen);

	//	VIEW space to the FAR CASCADE's shadow UV + compare depth: the SAME
	//	matrix the far hull samples rt_smap[2] with. R4 passes accum_direct's
	//	mShadow straight into accum_direct_volumetric (r4_rendertarget_accum_
	//	direct.cpp:1280) - one matrix for both consumers of one map. The PARTIAL
	//	compare transform (m_sun_compare_xform[2] * inv_view) that
	//	r5_sun_shadow_xform's own comment says is not interchangeable lacks the
	//	clip->UV half-scale/half-offset, so using it would sample the cascade at 2x
	//	stretched, vertically mirrored UVs (a 0.498 max element diff - the 0.5
	//	offset - and the v column at 2x with its sign flipped): occluders would
	//	land on the wrong view-ray depths and the shafts would detach from the sun.
	Fmatrix inv_view, m_shadow;
	inv_view.invert(Device.mView);
	Fvector sun_dir_view_for_xform;
	Device.mView.transform_dir(sun_dir_view_for_xform, RImplementation.GetSunDirection());
	sun_dir_view_for_xform.normalize_safe();
	r5_sun_shadow_xform(R5_SMAP_CASCADES - 1, inv_view, sun_dir_view_for_xform, m_shadow);
	RCache.set_c("m_shadow", m_shadow);

	//	The sun as a light: view-space travel direction, and the same adapted
	//	colour the rest of the frame's sun terms use.
	Fvector sun_v;
	Device.mView.transform_dir(sun_v, RImplementation.GetSunDirection());
	sun_v.normalize_safe();
	RCache.set_c("Ldynamic_dir", sun_v.x, sun_v.y, sun_v.z, 0.f);
	//	Held in a local because the paired R4 log line reports the value that is
	//	UPLOADED. R4's side prints Lights.sun_adapted's colour, which is this
	//	same lumscale chain already applied (Light_DB.cpp); printing the raw
	//	descriptor colour here would make a correct upload read 2.2x dark against
	//	R4.
	const Fvector sun_c_adapted = {
	    env.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	    env.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	    env.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z};
	RCache.set_c("Ldynamic_color", sun_c_adapted.x, sun_c_adapted.y, sun_c_adapted.z, 0.f);
	RCache.set_c("sun_shafts_intensity", env.m_fSunShaftsIntensity, env.m_fSunShaftsIntensity,
	             env.m_fSunShaftsIntensity, 0.f);

	//	The span the marched cascade covers, from the eye to the sun's own far
	//	limit. Declared by some bodies and read by others.
	{
		extern float OLES_SUN_LIMIT_27_01_07;
		RCache.set_c("volume_range", 0.f, OLES_SUN_LIMIT_27_01_07, 0.f, 0.f);
	}

	//	Distance fog, in the packing the shared binder uses, so the body's own
	//	fade reaches the same answer the rest of the frame does.
	{
		const float n = env.fog_near, f = env.fog_far;
		const float r = (f > n) ? 1.f / (f - n) : 0.f;
		RCache.set_c("fog_params", -n * r, n, f, r);
	}

	//	Screen size, position decompression and the jitter offset the
	//	G-buffer reconstruction needs.
	r5_accum_set_corpus_constants();

	//	Paired volumetric-sun evidence lane (R4 logs the matching record in
	//	xrRenderPC_R4/r4_rendertarget_accum_direct.cpp's accum_direct_volumetric).
	//	Shared prefix/field order: fog + SSFX
	//	scattering gate, then sun active/variant/slices/target/src/intensity/
	//	dir/color. slices=n/a on BOTH sides: this is a full-screen raymarched
	//	quad (2 tris, `RCache.Render` just below), not R4's sliced-geometry
	//	local-light path (r4_rendertarget_accum_spot_geom.cpp's
	//	VOLUMETRIC_SLICES) - R4's own accum_direct_volumetric draws the same
	//	shape, no slice count to report on either renderer for the sun arm.
	//	The r5_only tail is deliberately unpaired. R4's sun target is
	//	invariant - its own phase binds rt_Generic_2 in both branches - while
	//	R5 alternates between two full-resolution targets whose reported dims
	//	are therefore identical, so the name is the only field that can
	//	discriminate them. It sits after every shared field, leaving the
	//	paired prefix diffable line-for-line.
	if (RenderDebug::Enabled())
	{
		static u32 s_volsun_next = 0;
		if (r5_throttled(s_volsun_next, 1000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol sun: fog_near=%.1f fog_far=%.1f fog_density=%.3f ssfx_fog=%s ssfx_fog_height=%.1f "
			    "scattering=%.3f height_fog_gate=n/a | active=1 variant=%s slices=n/a target=%ux%u src=%ux%u "
			    "intensity=%.3f sundir=(%.3f %.3f %.3f) suncolor=(%.3f %.3f %.3f) | "
			    "r5_only: target_rt=%s",
			    env.fog_near, env.fog_far, env.fog_density, RImplementation.o.ssfx_fog ? "on" : "off",
			    ps_ssfx_fog.x, ps_ssfx_fog_scattering,
			    (&pass == &g_vol_sun_minmax) ? "minmax" : "normal",
			    sun_target ? sun_target->dwWidth : 0, sun_target ? sun_target->dwHeight : 0,
			    rt_smap[2] ? rt_smap[2]->dwWidth : 0, rt_smap[2] ? rt_smap[2]->dwHeight : 0,
			    env.m_fSunShaftsIntensity, sun_v.x, sun_v.y, sun_v.z,
			    env.sun_color.x, env.sun_color.y, env.sun_color.z,
			    (&sun_target == &rt_ssfx_accum) ? "rt_ssfx_accum" : "rt_vol_spot");
	}

	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}


//	Tonemaps the completed volumetric sum once and adds it to the scene. The
//	mounted SSFX path first sums the sun scratch and blurred local term into
//	rt_vol_spot; the legacy path has both producers write that target directly.
//	The curve is not linear, so the SUM has to be tonemapped, not each
//	producer's share.
void CRenderTarget::phase_volumetric_spot()
{
	if (!Valid() || r__vkdebug_gbuffer)
		return;

	//	The fluid raycast draw call site - the one place this file issues it.
	//	Unconditional ahead of the accumulator gate below: that names a
	//	DIFFERENT feature, and gating fluid on it would silence every fog
	//	volume on any install or frame where volumetric lighting happens to be
	//	unavailable. r5_fluid_draw() carries its own o.volumetricfog / volume-
	//	count / sim-ready gates and checks rt_scene itself.
	r5_fluid_draw();
	const bool mounted_combine =
	    m_ssfxvolcombine_ready && m_ssfxvol_active_frame == Device.dwFrame;
	if (mounted_combine)
	{
		r5_set_single_RT(rt_vol_spot->pRT, nullptr);
		RCache.set_RT_apply();
		RCache.set_VS(g_ssfxvolcombine_vs);
		r5_set_pass(g_ssfxvolcombine_state, g_ssfxvolcombine_ps,
		            "r5_ssfx_volumetric_combine", &g_ssfxvolcombine_table,
		            g_ssfxvolcombine_tex);
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
		                    color_rgba(0, 0, 0, 255));
	}

	//	Nothing wrote the accumulator this frame, so there is nothing to add -
	//	and it holds a previous frame's contents, not zeros. A mounted combine
	//	frame always has a writer: m_ssfxvol_active_frame is set only by the
	//	cone writer, which cleared rt_vol_spot first.
	if (!m_vol_spot_written_this_frame)
		return;
	if (!r5_vol_combine_init(rt_scene, rt_vol_spot, rt_LUM_pool, rt_Position))
		return;

	if (VK_NULL_HANDLE == g_vol_spot_combine_ps || !g_vol_spot_combine_vs ||
	    !r5_shared_screen_geom())
		return;

	//	MRT low+high, R4's own unconditional pairing. The mounted body always
	//	writes both, so the !m_bloom_ok arm loses `high` to a missing
	//	attachment rather than to a second compiled shape.
	if (m_bloom_ok)
		r5_set_dual_RT(rt_scene->pRT, rt_bloom_src->pRT, nullptr);
	else
		r5_set_single_RT(rt_scene->pRT, nullptr);
	//	The MOUNTED r3\combine_1.vs, not g_comp_vs: it consumes a real
	//	POSITIONT/TEXCOORD0 vertex stream and reads s_tonemap itself.
	RCache.set_VS(g_vol_spot_combine_vs);
	RCache.set_States(g_vol_spot_combine_state);
	RCache.set_PS((ID3DPixelShader*)g_vol_spot_combine_ps, "r5_combine_vol_spot");
	RCache.set_Constants(&g_vol_spot_combine_table);
	//	[m_lum_cur ^ 1], the SAME entry phase_composite reads. The flip
	//	happens in phase_luminance (see its closing comment), which is nested
	//	inside phase_bloom, which runs AFTER this pass. So at this point m_lum_cur
	//	still names the entry phase_luminance is about to overwrite later in this
	//	same frame: a scale two frames old, racing its own write. That would expose
	//	the shaft with a different scale than the frame it is added to, and because
	//	only the shaft takes this second lookup, the shaft alone would flicker while
	//	the scene it sits in stayed steady.
	//	The list carries BOTH stages' textures: s_vollight (pixel t0) and
	//	s_tonemap (vertex t0).
	RCache.set_Textures(g_vol_spot_combine_tex[m_lum_cur ^ 1]);
	//	The mounted PIXEL body's only constant: it Loads s_vollight at
	//	int3(tc0.xy * screen_res.xy, 0). Same (w, h, 1/w, 1/h) convention every
	//	other pass in this file uploads, and rt_vol_spot is created at exactly
	//	m_width/m_height == Device's. combine_1.vs reads no constant at all -
	//	its transform is pure P.
	RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
	             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));

	//	R4's own four vertices, r4_rendertarget_phase_combine.cpp verbatim -
	//	FVF::TL::set(x, y, z, w, color, u, v), so P.xy is ALREADY clip space
	//	(combine_1.vs only flips y) and P.zw carries tc0, which is why the
	//	numbers repeat in the uv slot: combine_1.vs writes tc0 = P.zw and tcJ =
	//	uv, and this pass's PS declares only tc0. Colour is 0 and read by
	//	nothing - combine_volumetric.ps's `_input` declares no COLOR - but the
	//	element stays in the declaration exactly as it does on R4.
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, r5_shared_screen_geom().stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, 1.f); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0u, 1.f, 1.f); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0u, 1.f, 0.f); pv++;
	RCache.Vertex.Unlock(4, r5_shared_screen_geom().stride());

	//	R4 wraps this draw in set_ColorWriteEnable(RED|GREEN|BLUE) (restored)
	//	so the destination alpha survives a body that writes alpha 0 to both
	//	targets. The state this pass creates expresses the same thing in the
	//	blend instead - SRCBLENDALPHA ZERO / DESTBLENDALPHA ONE, i.e. dest*1 +
	//	src*0 - which is why no mask is set here.
	RCache.set_Geometry(r5_shared_screen_geom());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	//	combine_ran answers the one question the target's image cannot: whether
	//	the mounted SSFX combine draw actually issued, or the frame simply had
	//	nothing to combine. Both halves of the ratio are counted HERE, at the
	//	report, so numerator and denominator cover the same population - the
	//	frames that reached this census, i.e. got past the accumulator-empty
	//	and combine-state early returns above - and the window is reset on
	//	emit, so the pair is per-window, not whole-run.
	static u32 s_volspot_mrt_next = 0;
	static u32 s_combine_frames = 0;
	static u32 s_combine_ran = 0;
	if (RenderDebug::Enabled())
	{
		++s_combine_frames;
		if (mounted_combine)
			++s_combine_ran;
		if (r5_throttled(s_volspot_mrt_next, 5000))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol-spot combine: MRT high %s (m_bloom_ok %s) | combine_ran %u/%u frames reaching this census",
			    m_bloom_ok ? "active -> rt_bloom_src" : "SKIPPED",
			    m_bloom_ok ? "yes" : "no", s_combine_ran, s_combine_frames);
			s_combine_frames = 0;
			s_combine_ran = 0;
		}
	}
}

//////////////////////////////////////////////////////////////////////////
//	The DEFER_RAIN set. Compile the three passes, program their states, and
//	resolve the flowing-water map. Fails as a unit; failure costs wetness
//	alone (the latch pattern every other pass uses).

//	Rain pass state: one mounted pixel module, one mounted vertex module, one
//	reflection, one state and one resource list per element. Separate tables
//	are required, not tidy - see rain_init() for why one shared vertex handle
//	would starve two of the three.
static VkShaderModule g_rain_patch_ps = VK_NULL_HANDLE;
static VkShaderModule g_rain_applyn_ps = VK_NULL_HANDLE;
static VkShaderModule g_rain_applyg_ps = VK_NULL_HANDLE;
static SVS* g_rain_patch_vs = nullptr;
static SVS* g_rain_applyn_vs = nullptr;
static SVS* g_rain_applyg_vs = nullptr;
static vkState* g_rain_patch_state = nullptr;
static vkState* g_rain_applyn_state = nullptr;
static vkState* g_rain_applyg_state = nullptr;
static R_constant_table g_rain_patch_table;
static R_constant_table g_rain_applyn_table;
static R_constant_table g_rain_applyg_table;
static STextureList* g_rain_patch_tex = nullptr;
static STextureList* g_rain_applyn_tex = nullptr;
static STextureList* g_rain_applyg_tex = nullptr;
//	R4's own quad stream for this family, shared by the three elements.
static ref_geom g_rain_geom;
//	Registry assets under their own logical names, created once and never
//	repointed. Their presence steers nothing.
static ref_texture g_waterfall;
static ref_texture g_watervol;
//	The 2D stand-in for s_water on packs whose rain patch declares it Texture2D without the ripple target.
static ref_texture g_waterbump2d;


BOOL CRenderTarget::rain_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	//	The noise table the mounted bodies may sample; built before the binds
	//	below so an element declaring a jitter slot has real content for it.
	if (!r5_ssao_jitter_ensure())
		return FALSE;

	//	The sunmask provider is created HERE rather than relied on from another
	//	pass's init, so a first rainy frame arriving before that pass ran does
	//	not latch rain off for the session over a provider that was merely not
	//	yet made.
	if (!g_sunmask)
		g_sunmask.create(r2_sunmask);

	//	One mounted vertex module PER element even though all three compile the
	//	same logical stub: the compile merges that stub's vertex constants into
	//	the consumer's own table, so sharing one handle would leave two of the
	//	three tables without them. An override that adds a vertex constant has
	//	to reach its own element.
	g_rain_patch_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_patch_vs",
	                               g_rain_patch_table, g_rain_patch_vs);
	g_rain_applyn_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_apply_n_vs",
	                                g_rain_applyn_table, g_rain_applyn_vs);
	g_rain_applyg_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_apply_g_vs",
	                                g_rain_applyg_table, g_rain_applyg_vs);
	if (!g_rain_patch_vs || !g_rain_applyn_vs || !g_rain_applyg_vs)
		return FALSE;
	//	SMAP_size is the rain shelter map's own grid (s_smap). With no shelter
	//	map (m_rain_smap_size 0) the scope is a no-op and the configured size
	//	stands, which nothing samples.
	{
		R5SmapSizeScope smap(m_rain_smap_size);
		g_rain_patch_ps = r5_pp_corpus_compile("rain_patch_normal_nomsaa", g_rain_patch_table,
		                                       "r5_rain_patch");
		g_rain_applyn_ps = r5_pp_corpus_compile("rain_apply_normal_nomsaa", g_rain_applyn_table,
		                                        "r5_rain_apply_n");
		g_rain_applyg_ps = r5_pp_corpus_compile("rain_apply_gloss_nomsaa", g_rain_applyg_table,
		                                        "r5_rain_apply_g");
	}
	if (VK_NULL_HANDLE == g_rain_patch_ps || VK_NULL_HANDLE == g_rain_applyn_ps ||
	    VK_NULL_HANDLE == g_rain_applyg_ps)
		return FALSE;

	//	The material LUT, created only if one of the three elements actually
	//	reflects it. Demanded here rather than before the compiles above,
	//	because the reflection that answers the question is what those compiles
	//	produce. A closure that never samples the table costs nothing.
	if (g_rain_patch_table.get("s_material") || g_rain_applyn_table.get("s_material") ||
	    g_rain_applyg_table.get("s_material"))
	{
		if (!r5_material_lut_ensure())
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK rain: material LUT unavailable");
			return FALSE;
		}
	}

	//	R4's own stream for this family, shared by all three elements: the
	//	declaration and stride are identical, so one reference serves.
	g_rain_geom.create(FVF::F_TL2uv, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_rain_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK rain: quad geometry creation failed");
		return FALSE;
	}

	//	Registry assets under their own logical names, resolved by the VFS like
	//	any other asset. Created unconditionally and never inspected: whether a
	//	body samples either one is the body's business, and their presence must
	//	not steer any renderer decision.
	if (!g_waterfall)
		g_waterfall.create("water\\water_flowing_nmap");
	if (!g_watervol)
		g_watervol.create("water\\water_SBumpVolume");
	if (!g_waterbump2d)
		g_waterbump2d.create("fx\\water_sbumpvolume");

	//	Depth, stencil and cull are identical for all three elements: depth
	//	TESTED with an inverted compare and NOT written, stencil comparing bit
	//	0 against 1 and writing nothing, no culling. That state is what selects
	//	live G-buffer pixels, so no body needs a coverage test of its own.
	auto base_state = [](SimulatorStates& code)
	{
		code.set_RS(D3DRS_ZENABLE, TRUE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_ZFUNC, D3DCMP_GREATER);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHATESTENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
		code.set_RS(D3DRS_STENCILREF, 0x01);
		code.set_RS(D3DRS_STENCILMASK, 0x01);
		code.set_RS(D3DRS_STENCILWRITEMASK, 0x00);
	};
	//	Every reflected standard sampler, each at its own reflected slot. Which
	//	ones an element declares is that element's business; the shadow
	//	comparison sampler additionally needs its compare mode, which the
	//	generic bank cannot express.
	auto prog_samplers = [](R_constant_table& table, SimulatorStates& code) -> BOOL
	{
		if (!r5_pp_prog_samplers(table, code, nullptr))
			return FALSE;
		//	The generic bank carries no material recipe, and this sampler's W
		//	must wrap where its U and V clamp, so it is programmed by the
		//	shared helper rather than by the bank.
		r5_prog_smp_material(table, code);
		//	The generic recipe already supplies this sampler's filtering and
		//	its U and V wrap. The third coordinate addresses animated volume
		//	time, so it must wrap rather than clamp or the animation freezes
		//	at the end of the volume.
		if (const R_constant* B = table.get("smp_base"))
			code.set_SAMP(u32(B->samp.index), D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
		if (const R_constant* J = table.get("smp_jitter"))
			r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
		if (const R_constant* S = table.get("smp_smap"))
		{
			const u32 slot = u32(S->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
		}
		return TRUE;
	};

	//	The patch element writes the scratch with no blending.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		if (!prog_samplers(g_rain_patch_table, code))
			return FALSE;
		g_rain_patch_state = vkState::Create(code);
	}
	//	The normal element writes RED and GREEN only - the two channels the
	//	position target carries a normal in - and does not blend.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN);
		if (!prog_samplers(g_rain_applyn_table, code))
			return FALSE;
		g_rain_applyn_state = vkState::Create(code);
	}
	//	The gloss element multiplies the destination by its own output on RGB
	//	and leaves alpha summed, writing every channel. The factors are the
	//	contract; no renderer-side clamp or formula belongs here.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ZERO);
		code.set_RS(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
		code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
		if (!prog_samplers(g_rain_applyg_table, code))
			return FALSE;
		g_rain_applyg_state = vkState::Create(code);
	}
	if (!g_rain_patch_state || !g_rain_applyn_state || !g_rain_applyg_state)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK rain: pipeline state creation failed");
		return FALSE;
	}

	//	Resource aliases, bound BY REFLECTION: an element gets a binding for a
	//	name only if it declares one. That is what lets an arbitrary override
	//	read a different subset without any renderer knowledge of which body
	//	resolved. A name absent from a table is skipped, never defaulted.
	struct Alias { LPCSTR name; CTexture* tex; };
	const Alias aliases[] = {
		{"s_position", rt_Position ? rt_Position->pTexture._get() : nullptr},
		{"s_diffuse", rt_Color ? rt_Color->pTexture._get() : nullptr},
		{"s_accumulator", rt_rain_patch ? rt_rain_patch->pTexture._get() : nullptr},
		{"s_patched_normal", rt_rain_patch ? rt_rain_patch->pTexture._get() : nullptr},
		{"s_material", g_material_lut._get()},
		{"s_lmap", g_sunmask._get()},
		{"s_smap", rt_rain_smap ? rt_rain_smap->pTexture._get() : nullptr},
		{"s_water", nullptr}, // per table: see water_for()
		{"s_waterFall", g_waterfall._get()},
		{"s_hud_mask", rt_MotionVectors ? rt_MotionVectors->pTexture._get() : nullptr},
		{"jitterMipped", g_ssao_jitter_mipped._get()},
	};
	//	s_water is a different resource per shader family, told apart by the
	//	dimension the body declared (R4, dx10RainBlender.cpp, binds
	//	$user$ssfx_rain_ripples for it on SSS24): a 2D slot takes the ripple
	//	target when the water-data module owns it, else the 2D bump map; any
	//	other dimension takes the bump volume.
	auto water_for = [](const R_constant& C) -> CTexture*
	{
		if (C.vk_dim != R_constant::VK_DIM_2D)
			return g_watervol._get();
		if (CTexture* ripples = r5_ssfx_rain_ripples_texture())
			return ripples;
		return g_waterbump2d._get();
	};
	//	`skip_alias` names one alias this element must NOT receive even though
	//	it declares it. Exactly one element needs it: apply-normal WRITES
	//	rt_Position while its own closure declares s_position against the same
	//	image. R4 is in that state too - dx10RainBlender's case 2 declares
	//	s_position and draw_rain binds rt_Position as the render target for
	//	that draw - and D3D resolves the read/write conflict by unbinding the
	//	view, so R4's apply-normal body reads zero there. Reproducing that by
	//	leaving the slot unbound lands the same zero through the descriptor
	//	fallback, and avoids sampling an image that is simultaneously a colour
	//	attachment, which is undefined here without an explicit feedback-loop
	//	layout. The other two elements read a real position: patch-normal
	//	writes rt_rain_patch and apply-gloss writes rt_Color, so neither
	//	conflicts.
	auto bind_table = [&aliases, &water_for](R_constant_table& table, STextureList*& list,
	                                        LPCSTR skip_alias = nullptr) -> BOOL
	{
		xr_delete(list);
		list = xr_new<STextureList>();
		for (const Alias& a : aliases)
		{
			const R_constant* C = table.get(a.name);
			if (!C)
				continue;
			if (skip_alias && 0 == xr_strcmp(a.name, skip_alias))
				continue;
			CTexture* const tex = 0 == xr_strcmp(a.name, "s_water") ? water_for(*C) : a.tex;
			if (!tex)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK rain: '%s' is declared but its source is unavailable", a.name);
				return FALSE;
			}
			list->push_back(std::make_pair(u32(C->samp.index), ref_texture(tex)));
		}
		//	The numbered noise slots, same rule: only what is declared.
		for (u32 j = 0; j < TEX_jitter_count; ++j)
		{
			string32 jname;
			xr_sprintf(jname, sizeof(jname), "jitter%d", j);
			const R_constant* C = table.get(jname);
			if (!C || !g_ssao_jitter[j])
				continue;
			list->push_back(std::make_pair(u32(C->samp.index), g_ssao_jitter[j]));
		}
		return TRUE;
	};
	if (!bind_table(g_rain_patch_table, g_rain_patch_tex) ||
	    !bind_table(g_rain_applyn_table, g_rain_applyn_tex, "s_position") ||
	    !bind_table(g_rain_applyg_table, g_rain_applyg_tex))
		return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK rain: mounted wet-surface set ready");
	return TRUE;
}


//	R4's deferred wet-surface block, gated the same way and run at the same
//	point in the frame: after the scene phase's last G-buffer writer and
//	before sky, distort and accumulate, so occlusion and lighting consume the
//	wet normals and gloss.
//
//	Three mounted elements in an immutable order - patch into the scratch,
//	apply the normal, apply the gloss - each an indexed quad with scene depth
//	attached. Coverage is the depth and stencil state, not a shader test: an
//	inverted depth compare plus stencil bit 0 selects exactly the G-buffer
//	pixels R4 selects.
void CRenderTarget::phase_rain()
{
	if (!Valid() || !rt_rain_patch || !rt_Depth)
		return;
	if (!ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
		return;
	//	R4's own selector: rain density when the gloss method is the base one,
	//	otherwise the accumulated wetness. Drives the gate only; the bodies
	//	read the environment's rain density either way (draw_rain).
	const float density = (ps_ssfx_gloss_method == 0)
	                           ? g_pGamePersistent->Environment().CurrentEnv->rain_density
	                           : g_pGamePersistent->Environment().wetness_factor;
	if (density < EPS_L)
		return;
	const float env_rain_density = g_pGamePersistent->Environment().CurrentEnv->rain_density;
	if (!m_rain_ready)
	{
		if (m_rain_failed)
			return;
		m_rain_ready = rain_init();
		if (!m_rain_ready)
		{
			m_rain_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK rain: setup failed, wet surfaces disabled");
			return;
		}
	}

	//	R4's own per-frame constants for this family. The light direction and
	//	the two world axes arrive in VIEW space; the shadow transform is
	//	texture-space and is applied to a view-space position, which is why the
	//	inverse view is folded into it here rather than in a body.
	//	The rain direction MUST be the axis the rain depth target was
	//	rendered along, or the shadow transform below and the direction the
	//	body shades with describe different lights. That target is a
	//	straight-down ortho over the wet range, so the direction is straight
	//	down; this renderer has no separate authored rain vector to read.
	Fvector L_dir, W_dirX, W_dirZ;
	Device.mView.transform_dir(L_dir, Fvector().set(0.f, -1.f, 0.f));
	L_dir.normalize_safe();
	Device.mView.transform_dir(W_dirX, Fvector().set(1.f, 0.f, 0.f));
	W_dirX.normalize_safe();
	Device.mView.transform_dir(W_dirZ, Fvector().set(0.f, 0.f, 1.f));
	W_dirZ.normalize_safe();

	const float smapsize = float(m_rain_smap_size ? m_rain_smap_size : 1);
	const float texel_offset = .5f / smapsize;
	//	R4's receiver bias is -0.0001 of clip depth over a 3000 m ortho depth span
	//	(three times r4_R_rain.cpp's 1000 m offset), 0.3 m in the world. The rain
	//	map here spans far less, so the same world bias is a larger clip fraction:
	//	take the span from the rain transform itself (the rain axis is straight
	//	down) rather than repeating the constant that built it.
	Fvector rain_axis;
	RImplementation.m_rain_xform.transform_dir(rain_axis, Fvector().set(0.f, -1.f, 0.f));
	const float rain_span = 1.f / _max(_abs(rain_axis.z), EPS_S);
	const float rain_bias = -0.0001f * 3000.f / rain_span;
	const Fmatrix texel_adjust = {
		.5f, 0.f, 0.f, 0.f,
		0.f, -.5f, 0.f, 0.f,
		0.f, 0.f, 1.f, 0.f,
		.5f + texel_offset, .5f + texel_offset, rain_bias, 1.f
	};
	Fmatrix m_shadow;
	m_shadow.mul(texel_adjust, RImplementation.m_rain_xform);
	//	R4 order: (adjust*rain)*InvView, not InvView*(adjust*rain) - mulB_44
	//	post-multiplies the CURRENT m_shadow (adjust*rain) by InvView, where
	//	mulA_44 would have pre-multiplied it instead.
	m_shadow.mulB_44(Device.mInvView);

	//	R4's quad, verbatim: clip-space corners, the depth of a point the rain
	//	range out along the view axis so the inverted depth compare keeps the
	//	near field, and the noise tiling factor on the second coordinate set.
	const float rain_far = (ps_ssfx_gloss_method == 0) ? ps_r3_dyn_wet_surf_far : 250.f;
	Fvector center_pt;
	center_pt.mad(Device.vCameraPosition, Device.vCameraDirection, rain_far);
	Device.mFullTransform.transform(center_pt);
	const float d_Z = center_pt.z;
	const float d_W = 1.f;
	const u32 C = color_rgba(255, 255, 255, 255);
	const float scale_X = float(Device.dwWidth) / float(TEX_jitter);

	u32 offset = 0;
	FVF::TL2uv* pv = (FVF::TL2uv*)RCache.Vertex.Lock(4, g_rain_geom.stride(), offset);
	pv->set(-1.f, -1.f, d_Z, d_W, C, 0.f, 1.f, 0.f, scale_X); pv++;
	pv->set(-1.f, 1.f, d_Z, d_W, C, 0.f, 0.f, 0.f, 0.f); pv++;
	pv->set(1.f, -1.f, d_Z, d_W, C, 1.f, 1.f, scale_X, scale_X); pv++;
	pv->set(1.f, 1.f, d_Z, d_W, C, 1.f, 0.f, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_rain_geom.stride());

	//	Uploaded per element, because each element owns its own table and an
	//	upload only reaches the table that is currently bound. A name a body
	//	does not declare is a no-op, which is the whole point of binding by
	//	name: an override decides what it reads.
	auto common_constants = [&]()
	{
		RCache.set_c("Ldynamic_dir", L_dir.x, L_dir.y, L_dir.z, 0.f);
		RCache.set_c("WorldX", W_dirX.x, W_dirX.y, W_dirX.z, 0.f);
		RCache.set_c("WorldZ", W_dirZ.x, W_dirZ.y, W_dirZ.z, 0.f);
		RCache.set_c("m_shadow", m_shadow);
		RCache.set_c("m_sunmask", Device.mInvView);
		RCache.set_c("RainDensity", env_rain_density, 0.f, 0.f, 0.f);
		RCache.set_c("RainFallof", ps_r3_dyn_wet_surf_near, ps_r3_dyn_wet_surf_far, 0.f, 0.f);
	};

	//	Geometry before the vertex shader: a mounted stub carries a real input
	//	signature and the pipeline is built against the bound declaration.
	auto draw_element = [&](ref_rt& target, vkState* state, SVS* vs, VkShaderModule ps,
	                        LPCSTR dbg, R_constant_table& table, STextureList* tex)
	{
		r5_set_single_RT(target->pRT, rt_Depth->pZRT);
		RCache.set_States(state);
		RCache.set_Geometry(g_rain_geom);
		RCache.set_VS(vs);
		RCache.set_PS((ID3DPixelShader*)ps, dbg);
		RCache.set_Constants(&table);
		RCache.set_Textures(tex);
		common_constants();
		RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
	};

	draw_element(rt_rain_patch, g_rain_patch_state, g_rain_patch_vs, g_rain_patch_ps,
	             "r5_rain_patch", g_rain_patch_table, g_rain_patch_tex);
	draw_element(rt_Position, g_rain_applyn_state, g_rain_applyn_vs, g_rain_applyn_ps,
	             "r5_rain_apply_n", g_rain_applyn_table, g_rain_applyn_tex);
	draw_element(rt_Color, g_rain_applyg_state, g_rain_applyg_vs, g_rain_applyg_ps,
	             "r5_rain_apply_g", g_rain_applyg_table, g_rain_applyg_tex);
}

//	Chunk of r5_composite_shutdown, called from it at the same point in the order.
void r5_accum_release_textures()
{
	g_sunmask = 0;
	g_sun_jitter = 0;
	g_material_lut = 0;
	g_default_spot_cookie = 0;
	g_default_spot_cookie_dirty = true;
}

//	Chunk of r5_composite_shutdown, called from it at the same point in the order.
void r5_accum_release_lights()
{
	//	The mounted accumulation elements, the stencil volume mask that confines
	//	them, and the light-volume hulls they all draw.
	for (R5AccumPass* pass : {&g_accum_pt_unshadowed, &g_accum_pt_shadowed, &g_accum_pt_transluent,
	                          &g_accum_sp_unshadowed, &g_accum_sp_shadowed, &g_accum_sp_normal,
	                          &g_accum_reflected, &g_accum_mask, &g_accum_marker_clear})
	{
		r5_destroy_module(pass->ps);
		for (VkShaderModule& m : pass->ps_bucket)
			r5_destroy_module(m);
		pass->vs = nullptr;
		r5_release_state(pass->state);
		pass->table.clear();
		for (STextureList*& list : pass->tex)
			xr_delete(list);
		pass->cur = 0;
		pass->slot_lmap = R5_ACCUM_NO_SLOT;
		pass->slot_smap = R5_ACCUM_NO_SLOT;
	}
	r5_light_volume_geom_destroy();

	//	The depth-downsample element retires with the AO family it serves. The
	//	vertex handle points into the pool already drained above, so only the
	//	dangling pointer is cleared here; a surviving pixel module would be a
	//	validation error at device teardown.
	r5_destroy_module(g_halfdepth_ps);
	g_halfdepth_table.clear();
	for (STextureList*& list : g_halfdepth_tex)
		xr_delete(list);
	r5_release_state(g_halfdepth_state);
	g_halfdepth_vs = nullptr;

	r5_destroy_module(g_ssao_ps);
	g_ssao_table.clear();
	for (STextureList*& list : g_ssao_tex)
		xr_delete(list);
	r5_release_state(g_ssao_state);
	g_ssao_vs = nullptr;
	for (ref_texture& t : g_ssao_jitter)
		t = 0;
	g_ssao_jitter_mipped = 0;
	g_ssao_jitter_ready = FALSE;
	r5_destroy_module(g_ssao_cs);
	g_ssao_cs_table.clear();
	xr_delete(g_ssao_cs_tex);

	r5_destroy_module(g_minmax_ps);
	g_minmax_table.clear();
	xr_delete(g_minmax_tex);
	xr_delete(g_minmax_tex_far);
	r5_release_state(g_minmax_state);
	g_minmax_vs = nullptr;
	g_minmax_geom.destroy();

}

//	Chunk of r5_composite_shutdown, called from it at the same point in the order.
void r5_accum_release_rain()
{
	for (VkShaderModule* m : {&g_rain_patch_ps, &g_rain_applyn_ps, &g_rain_applyg_ps})
		r5_destroy_module(*m);
	g_rain_patch_table.clear();
	g_rain_applyn_table.clear();
	g_rain_applyg_table.clear();
	xr_delete(g_rain_patch_tex);
	xr_delete(g_rain_applyn_tex);
	xr_delete(g_rain_applyg_tex);
	r5_release_state(g_rain_patch_state);
	r5_release_state(g_rain_applyn_state);
	r5_release_state(g_rain_applyg_state);
	g_waterfall = 0;
	g_watervol = 0;
	g_waterbump2d = 0;
	g_rain_patch_vs = nullptr;
	g_rain_applyn_vs = nullptr;
	g_rain_applyg_vs = nullptr;
	g_rain_geom.destroy();
}

ref_texture& r5_shared_sunmask()
{
	return g_sunmask;
}

ref_texture& r5_shared_material_lut()
{
	return g_material_lut;
}

ref_texture& r5_shared_sun_jitter()
{
	return g_sun_jitter;
}

ref_texture& r5_shared_ssao_jitter(u32 index)
{
	return g_ssao_jitter[index];
}

ref_texture& r5_shared_ssao_jitter_mipped()
{
	return g_ssao_jitter_mipped;
}

R_constant_table& r5_shared_ssfxvolcombine_table()
{
	return g_ssfxvolcombine_table;
}
