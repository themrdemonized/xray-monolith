//	r5_rendertarget_accum.cpp - CRenderTarget's light accumulation and shadow passes: accumulation
//	elements, light volumes, spot/point/sun accumulation, shadow-map sizing, min/max shadow
//	reduction, SSAO/half-depth, volumetric sun/spot, sunshafts, occlusion queries and rain. Each
//	pass keeps its shader/state/table statics here; declarations shared with the other
//	r5_rendertarget*.cpp files are in r5_rendertarget_internal.h.

#include "stdafx.h"

#include "../xrRender/dxEnvironmentRender.h"
#include "r5.h"
#include "../xrRender/FBasicVisual.h"
#include "r5_rendertarget.h"
#include "r5_rt_ops.h"
#include "r5_console.h"
#include "r5_bus_passes.h"
#include "r5_hdr10.h"
#include "r5_ssfx_scope.h"
#include "r5_ssfx_special_pos.h"
#include "r5_ssfx_terrain.h"
#include "r5_ssfx_water_data.h"
#include "r5_ui3d_atlas.h"
#include "../xrRender/FVF.h" // FVF::TL / FVF::F_TL
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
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
#include "../xrRenderPC_R4/SMAP_Allocator.h" // R4's first-fit atlas packer, used verbatim for the spot atlas
#include "r5_fluid.h"
#include "r5_engine_interface.h" // r5_build_shader_defines
#include "r5_corpus_shader.h"
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe scale clamps (AO / IL / SSR build)
#include "r5_pass_util.h" // r5_fullscreen_vs_hlsl
//	R4's light-volume mesh tables (draw_volume)
#include "../xrRender/du_sphere.h"
#include "../xrRender/du_cone.h"
#include "../xrRender/du_sphere_part.h"
#include "../xrRenderDX10/dx10BufferUtils.h"
#include "r5_rendertarget_internal.h"

//	The moving cloud/dust mask: a plain registry asset, created once and never repointed.
static ref_texture g_sunmask;
//	The cookie every spot light without its own texture projects. File scope so
//	r5_accum_release_textures can drop it: a function-local static would keep the registry
//	texture alive past device teardown and never re-create it after a device rebuild.
static ref_texture g_default_spot_cookie;
static bool g_default_spot_cookie_dirty = true;


//	One pass per R4 shader ELEMENT, never one per light type. R4's unshadowed and
//	normal/fullsize elements are separate mounted files, so each carries its own reflection
//	and MUST own its own constant table: a shared table would resolve one element's names
//	against another's layout.
//	vs   - this pass's own compile of the mounted light-volume vertex shader, never shared
//	       with a sibling pass: a constant upload is dispatched by destination stage, the
//	       volume transform block is read by both stages of the pair, and the vertex
//	       reflection has to resolve inside THIS table. The SPIR-V is identical across
//	       elements, so only the first compile is paid.
//	tex[2] - alternated once per draw. Binding is skipped when the list POINTER is unchanged,
//	       so a list mutated in place between draws would keep the first draw's binding; two
//	       consecutive lights, or two faces of one point light, must never present the same
//	       pointer.
//	slot_* - the reflected sampler slots a draw rewrites per light or face: the projected
//	       cookie and that draw's own shadow depth. R5_ACCUM_NO_SLOT means the compiled body
//	       samples that name on no reachable path (expected for shadow depth in an unshadowed
//	       element) and there is nothing to rebind.
enum { R5_ACCUM_NO_SLOT = 0xffffffffu };
struct R5AccumPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	//	Point shadow-sampling elements only: one body per s_smap_bucket_sizes rung, indexed by
	//	r5_smap_bucket_index of the face map the draw binds. ps stays VK_NULL_HANDLE there. The spot
	//	elements sample the one atlas and use ps.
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
//	R4's SE_L_NORMAL for spot (an atlas tile smaller than the atlas): a different mounted PS from
//	g_accum_sp_shadowed's SE_L_FULLSIZE ("accum_spot_normal_nomsaa" vs "_fullsize_nomsaa",
//	blender_light_spot.cpp). Point has no such slot: R4's SE_L_NORMAL and SE_L_FULLSIZE compile
//	the same "accum_omni_normal_nomsaa" pass (blender_light_point.cpp), so g_accum_pt_shadowed
//	serves both.
static R5AccumPass g_accum_sp_normal;
//	R4's SE_L_TRANSLUENT for point: "accum_omni_transluent_nomsaa", distinct from point's
//	NORMAL/FULLSIZE (blender_light_point.cpp). Spot has no such slot: its SE_L_TRANSLUENT compiles
//	the same "accum_spot_fullsize_nomsaa" pass as SE_L_FULLSIZE, so g_accum_sp_shadowed serves both.
static R5AccumPass g_accum_pt_transluent;
//	The reflected/indirect element; the paired list lets reflection bind every alias an override resolves.
static R5AccumPass g_accum_reflected;
//	R4's stencil volume mask (blender_light_mask.cpp, SE_MASK_POINT and SE_MASK_SPOT): the
//	colour-less, depth-tested pass that marks the receivers a local light contains, so the
//	accumulate draw is gated on that marker instead of hull coverage alone. Both R4 slots compile
//	the same accum_mask/dumb pass, so one object serves point, spot and every face of a
//	decomposed point light (r5_accum_mask_init).
static R5AccumPass g_accum_mask;
//	R4's out-of-markers reset (blender_light_occq.cpp element 2, reset_light_marker): the
//	full-screen quad that zeroes every stencil bit but bit 0 so one frame's marker sequence can restart.
static R5AccumPass g_accum_marker_clear;

//	R4's three light-volume hulls and the light class each serves: point and reflected a sphere,
//	spot a cone, a shadowed point FACE a sphere part. The POSITION-only declaration is what the
//	mounted vertex shader's single float4 input requires; the missing w arrives as 1.0 from
//	Vulkan's attribute component defaults, as D3D does for a FLOAT3 element feeding a float4.
enum { R5_LV_SPHERE = 0, R5_LV_CONE = 1, R5_LV_SPHERE_PART = 2, R5_LV_COUNT = 3 };
static ID3DVertexBuffer* g_lv_vb[R5_LV_COUNT] = {nullptr, nullptr, nullptr};
static ID3DIndexBuffer* g_lv_ib[R5_LV_COUNT] = {nullptr, nullptr, nullptr};
static ref_geom g_lv_geom[R5_LV_COUNT];
static BOOL g_lv_ready = FALSE, g_lv_tried = FALSE;
//	Indexed like the arrays above, so a draw site names one constant per shape.
static const u32 g_lv_vcount[R5_LV_COUNT] = {DU_SPHERE_NUMVERTEX, DU_CONE_NUMVERTEX,
                                             DU_SPHERE_PART_NUMVERTEX};
static const u32 g_lv_fcount[R5_LV_COUNT] = {DU_SPHERE_NUMFACES, DU_CONE_NUMFACES,
                                             DU_SPHERE_PART_NUMFACES};

//	Built on the first frame that accumulates and torn down with the accumulation shaders. It
//	must stay lazy: target creation runs before the shader compiler is guaranteed up, and a
//	failure here has to degrade the pass, not the device.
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
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: light-volume '%s' buffer creation failed", src[k].name);
			return FALSE;
		}
		g_lv_geom[k].create(layout, g_lv_vb[k], g_lv_ib[k]);
		if (!g_lv_geom[k])
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

//	The six point-light face axes in the +X,-X,+Y,-Y,+Z,-Z order every per-face structure uses
//	(per-face shadow targets, capture transforms, per-face hulls). They must all agree, or a draw
//	lights the wrong wedge. The capture side keeps its own copy, so this side states its own.
static const Fvector r5_lv_face_axis[6] = {
	{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f},
	{0.f, 1.f, 0.f}, {0.f, -1.f, 0.f},
	{0.f, 0.f, 1.f}, {0.f, 0.f, -1.f},
};

//	The two texgen matrices a mounted accumulation body projects its clip position with. The
//	screen form maps the volume's clip position into the [0,1] space the body divides by w; the
//	jitter twin also tiles by screen extent over jitter extent and is read only by the jittered
//	variant. `wvp` must be world*view*projection for THIS light's volume.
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
	//	Scale OVERWRITES into a pure scale matrix, so the tile term is built in its own local.
	Fmatrix tile;
	tile.scale(float(Device.dwWidth) / float(TEX_jitter),
	           float(Device.dwHeight) / float(TEX_jitter), 1.f);
	out_jitter.mulA_44(tile);
}

//	World, view and projection for a light-volume draw, set on RCache's xform state. The mounted
//	accum_mask.vs / accum_volume.vs transform the hull through atmos_light_volume(), which reads
//	m_WV and m_P as well as m_WVP, all fed by the standard binders out of RCache.xforms (as R4
//	sets all three before every volume draw). With m_WVP alone, m_WV keeps whatever the last
//	scene or shadow draw left (a smap pass leaves world = identity), the shader's
//	near-uniform-scale branch draws every hull as a unit sphere at the world origin, and no
//	local light lights a pixel. Call AFTER the pass bind that makes this pass's table current.
static void r5_accum_volume_xforms(const Fmatrix& volume)
{
	RCache.set_xform_world(volume);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
}

//	Resets RCache's world transform to identity when a light-volume phase ends, on every exit path.
struct R5VolumeXformScope
{
	~R5VolumeXformScope() { RCache.set_xform_world(Fidentity); }
};

//	The volume-transform half of a light's per-draw constants: the world*view*projection the
//	mounted vertex shader consumes plus the texgens derived from it. A table built by reflection
//	has no automatic binder, so each is uploaded by reflected name; call this AFTER the pass bind
//	that makes this pass's table current, or the upload lands in a foreign table.
//
//	`xform` is the volume's WORLD matrix; mFullTransform is view*projection (X-Ray applies B
//	then A), so multiplying by `xform` applies the light transform first.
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
	//	Present only in the jittered variant; an upload by name is a no-op against a table without it.
	RCache.set_c(N.m_texgen_J, texgen_j);
}

//	The mounted closure's remaining globals, uploaded by reflected name (no automatic binder):
//	  screen_res / pos_decompression_params - rebuild a VIEW-space position from the G-buffer;
//	    a body reading them unset shades against a collapsed depth reconstruction.
//	  ssfx_shadow_bias - the normal-offset term of the shadow tap, packed x, y, 0, 0.
//	"ssfx_jitter" is not set here: r5_attach_standard_binders (via r5_corpus_shader_load) wires it to
//	the standard binder (Blender_Recorder_StandartBinding.cpp) and set_Constants dispatches it
//	before this call; a manual set_c would overwrite the real value with a stale one.
static void r5_accum_set_corpus_constants()
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	const float w = float(Device.dwWidth), h = float(Device.dwHeight);
	RCache.set_c(N.screen_res, w, h, 1.f / w, 1.f / h);
	//	R4's binder_pos_decompress_params formula (cl_pos_decompress_params), NOT
	//	1.f/Device.mProject._22: build_projection_HAT sets _22 = +cot(fovY/2), the exact
	//	negation of R4's VertTan = -tan(fovY/2), so reciprocating it flips BOTH
	//	pos_decompression_params.xy and .zw. They cancel to leave gbd.P.xy
	//	(gbuffer_stage.h) mirrored for every accumulation draw that uses it, corrupting
	//	light-to-surface direction and cone/cookie tests for every LOCAL light (the sun, being
	//	direction-only, is unaffected; the player's headlamp is not).
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c(N.pos_decompression_params, horz_tan, vert_tan,
	             (2.f * horz_tan) / w, (2.f * vert_tan) / h);
	//	Debug-gated 1 Hz tripwire for the sign regression above: vert_tan is always negative
	//	and horz_tan always positive for a positive aspect, so a bad value is vert_tan >= 0 or
	//	horz_tan <= 0 (both components flipping together).
	static u32 pdp_logged = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(pdp_logged, 1000))
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK accum recon: pos_decompression_params horz %.4f vert %.4f (expect horz > 0, vert < 0) | fov %.2f aspect %.3f | screen %.0fx%.0f",
		    horz_tan, vert_tan, Device.fFOV, Device.fASPECT, w, h);
	extern Fvector3 ps_ssfx_shadow_bias;
	RCache.set_c(N.ssfx_shadow_bias, ps_ssfx_shadow_bias.x, ps_ssfx_shadow_bias.y, 0.f, 0.f);
}

//	The geometry decision for one accumulation draw: an indexed triangle list over the named
//	hull's full vertex and face count through this pass's own volume vertex shader. Call LAST,
//	after the per-light constants it consumes.
//
//	`stencil_ref` is the marker r5_accum_mask_volume left on the receivers this hull contains:
//	the draw is admitted only where the stencil still holds it (R4's gate for a local light,
//	D3DCMP_EQUAL against dwLightMarkerID). Zero programs no gate: the caller either wants the
//	state block's own stencil program (test off) or issued its own set_Stencil, as the
//	reflected/GI draw does (R4 gates that one LESSEQUAL against 0x01 to admit any surface and
//	reject sky). R4's spot arm uses LESSEQUAL; EQUAL admits the same pixels because the marker
//	sequence only increases between wraps and r5_accum_mask_volume's wrap retires every marker
//	(r5_accum_marker_clear, bits 1-7) before restarting, so no stencil value above the one
//	being drawn exists.
static void r5_accum_draw_volume(const R5AccumPass& pass, u32 shape, u32 stencil_ref = 0)
{
	if (stencil_ref)
		RCache.set_Stencil(TRUE, D3DCMP_EQUAL, stencil_ref, 0xff, 0x00);
	RCache.set_VS(pass.vs);
	RCache.set_Geometry(g_lv_geom[shape]);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, g_lv_vcount[shape], 0, g_lv_fcount[shape]);
}

//	The light volume's world transform: an orthonormal basis from the volume's axis, then the
//	per-shape scale. `dir` is the axis (a spot's direction, or the FACE axis for one wedge of a
//	point light); `cone` is read only by the cone shape. A sphere is invariant under rotation, so
//	its axis only has to be non-degenerate.
//
//	`right` is the light's roll reference, so a cone hull is oriented as its shadow projection
//	is. Roll-invariant hulls (a full sphere, one wedge of a point light) pass a zero vector to
//	select the world-up fallback.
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

//	Shadow-compare texel adjust over a caller-supplied light-clip*inv_view basis. A one-texel
//	inset (size-2 scale, pos+1 origin) keeps a PCF tap at the cone edge inside the caster
//	pass's render; fTexelOffs is the separate half-texel centre. `atlas` is the edge of the
//	texture the compare samples and `tile` the light's rectangle in it (a whole-target map
//	passes {0, 0, edge}).
static void r5_accum_shadow_xform(const Fmatrix& basis, float atlas, const R5SmapRect& tile, Fmatrix& out)
{
	const float view_dim = (float(tile.size) - 2.f) / atlas;
	const float view_sx = float(tile.x + 1u) / atlas;
	const float view_sy = float(tile.y + 1u) / atlas;
	const float fTexelOffs = 0.5f / atlas;
	const Fmatrix adjust = {
		view_dim / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -view_dim / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, ps_r2_ls_depth_scale, 0.0f,
		view_dim / 2.f + view_sx + fTexelOffs, view_dim / 2.f + view_sy + fTexelOffs, ps_r2_ls_depth_bias, 1.0f
	};
	out.mul(adjust, basis);
}

//	The tile of a map that is a whole target of `edge` texels (a point face): the xform then
//	reduces to the whole-target compare.
static R5SmapRect r5_whole_map_tile(u32 edge)
{
	R5SmapRect tile;
	tile.size = edge;
	return tile;
}

//	Cookie (m_lmap) full-range projection: the same basis and depth scale/bias as the compare
//	above but no atlas inset (view_dim=1, no origin term). `smapsize` is R4's CONFIGURED atlas
//	resolution (RImplementation.o.smapsize), not the light's shadow target: the cookie is a
//	separate fixed asset, so its half-texel sizes against the value R4 uses for this term.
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

//	The slice volume the mounted vertex body consumes, and its capacity. The normalised slice
//	ordinate is a contract with that body: changing the base count alone changes slice spacing and
//	the weight every slice carries. Capacity is deliberately larger, so no selected count is ever
//	clamped or renormalised.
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
//	One body per bucket size for point faces, and a fifth (R5_VOL_ATLAS_PS) compiled at the atlas
//	edge for the spot atlas.
enum { R5_VOL_ATLAS_PS = 4 };
static VkShaderModule g_vol_spot_ps_bucket[R5_VOL_ATLAS_PS + 1] = {};
static vkState* g_vol_spot_state = nullptr;
//	The projected cookie the cone is modulated by: the pass's own fixed texture, not the
//	per-light one the surface pass takes (the volumetric shader is created with a single cookie).
static ref_texture g_vol_spot_lmap;
//	Two lists, alternated per draw: a list is rebound only when its POINTER changes, so one
//	mutated in place between consecutive draws leaves the second on the first's binding. Every
//	draw that repoints the shadow image (each sub-volume of a point light) needs a
//	pointer-distinct list.
static STextureList* g_vol_spot_tex[2] = {nullptr, nullptr};
static u32 g_vol_spot_tex_cur = 0;
static u32 g_vol_spot_smap_slot = 0;

//	pfx_volumetric_mode 1 - R4's accum_volumetric_lv pass (the .peak volumetric-light variant):
//	the shadowed light's own hull drawn once with an eight-tap march in the pixel body, instead
//	of the slice stack above. One mounted pair (r3\pfx_volumetric_light.vs/.ps, R4's combine
//	element 5), one reflection, one state, and the same two-list alternation as the cone pass.
//	The pair ships with the mod that selects this mode, so an install without it keeps the slice pass.
static R_constant_table g_vol_lv_table;
static SVS* g_vol_lv_vs = nullptr;
static VkShaderModule g_vol_lv_ps_bucket[R5_VOL_ATLAS_PS + 1] = {};
static vkState* g_vol_lv_state = nullptr;
static STextureList* g_vol_lv_tex[2] = {nullptr, nullptr};
static u32 g_vol_lv_tex_cur = 0;
static u32 g_vol_lv_smap_slot = 0;

//	The light's registration sphere, from which the camera-space volume bounds derive. These
//	lights have no spatial-database node, so it is recomputed from the stored light state.
//
//	`dir` is the light's direction for a cone, and the sub-volume AXIS for one face of a point
//	light. `shape` is the selector the volume hull is chosen by, so a draw cannot combine one
//	sphere rule with a different hull.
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

//	Everything one cone draw needs that only the renderer can know, then the draw. Call after
//	the pass is bound.
//
//	`light_vp` is THIS volume's world -> light-clip transform: the spot's own, or the face's for
//	one sub-volume of a point light. `sphere_*` is that volume's registration sphere,
//	`vol_distance` shortens it along the light's reach, `quality` is the slice-count fraction the
//	caller normalised intensity by, and `slices` is the count drawn. `L_dir_vs` is the volume's own
//	axis in view space (spot aim, or face axis) and must agree with `light_vp`; the body reads it
//	as Ldynamic_dir for the cone falloff along each slice.
//
//	Invariant: the shadow compare transform, the cookie projection and the clip planes all derive
//	from the SAME light_vp, and the caller binds the matching depth image, so they never describe
//	different frusta; that is what makes a point light's sub-volumes tile rather than overlap.
//	`atlas`/`tile` locate the light's map in the bound depth image (see r5_accum_shadow_xform).
static void r5_vol_draw_slices(const Fmatrix& light_vp, const Fmatrix& inv_view, float atlas,
                               const R5SmapRect& tile, const Fvector& lpos, const Fvector& sphere_P, float sphere_R,
                               float vol_distance, float quality, int slices,
                               const Fvector& L_pos_vs, const Fvector& L_dir_vs, float att_factor,
                               const Fvector& L_clr, float L_spec)
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	//	Shadow compare (this light's map) and cookie (R4's configured atlas size) are
	//	separate transforms. Both callers reach this from an already-shadowed arm, so no
	//	unshadowed alias is needed.
	Fmatrix basis;
	basis.mul(light_vp, inv_view);
	Fmatrix m_shadow;
	r5_accum_shadow_xform(basis, atlas, tile, m_shadow);
	RCache.set_c(N.m_shadow, m_shadow);
	Fmatrix m_lmap;
	r5_accum_lmap_xform(basis, float(RImplementation.o.smapsize), m_lmap);
	RCache.set_ca(N.m_lmap, 0, m_lmap._11, m_lmap._21, m_lmap._31, m_lmap._41);
	RCache.set_ca(N.m_lmap, 1, m_lmap._12, m_lmap._22, m_lmap._32, m_lmap._42);

	//	Camera-space bounds of the shortened volume. The far z is stretched by 1/quality so a
	//	reduced slice count still spans the whole volume (fewer, thicker slices, not a
	//	truncated cone).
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

	//	This volume's clip frustum, in clip space and inward-facing, for the vertex body to emit
	//	as clip distances. The far plane is pulled in by the factor the bounds were shortened by,
	//	so the clipped and sliced volumes keep the same shape.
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
	//	View-space TRAVEL direction of this volume's axis, in the space Ldynamic_pos is in; the
	//	body negates it itself, as the surface accumulation arm does.
	RCache.set_c(N.Ldynamic_dir, L_dir_vs.x, L_dir_vs.y, L_dir_vs.z, 0.f);
	RCache.set_c(N.Ldynamic_color, L_clr.x, L_clr.y, L_clr.z, L_spec);
	//	The vertex body builds slices in camera space, so the projection alone reaches clip space.
	RCache.set_c(N.m_P, Device.mProject);
	const float sw = float(Device.dwWidth), sh = float(Device.dwHeight);
	RCache.set_c(N.screen_res, sw, sh, 1.f / sw, 1.f / sh);

	RCache.set_VS(g_vol_spot_vs);
	RCache.set_Geometry(g_vol_slice_geom);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, u32(slices) * 4, 0, u32(slices) * 2);
}

//	One accum_volumetric_lv draw, with R4's constants in R4's spaces: position and axis in WORLD
//	space, and the shadow transform taking a world position (the light-clip transform goes straight
//	under the texel adjust with no inv_view; the body rebuilds the world position through m_inv_V
//	and eye_position). `shape`/`axis`/`right`/`cone` pick the hull as the surface pass does: the
//	spot's cone, or one sphere part for a face of a point light (cone PI/2).
//	Ldynamic_color.w carries the light's LOD fade, which the body reads as an early-out. Call after
//	the pass is bound, and last: it issues the draw.
static void r5_vol_lv_draw(const Fmatrix& light_vp, float atlas, const R5SmapRect& tile, u32 shape, const Fvector& pos,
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
	r5_accum_shadow_xform(light_vp, atlas, tile, m_shadow);
	RCache.set_c(N.m_shadow, m_shadow);

	Fvector dir = axis;
	dir.normalize_safe();
	RCache.set_c(N.Ldynamic_pos, pos.x, pos.y, pos.z, att_factor);
	RCache.set_c(N.Ldynamic_dir, dir.x, dir.y, dir.z, -_cos(cone * 0.5f));
	RCache.set_c(N.Ldynamic_color, L_clr.x, L_clr.y, L_clr.z, lod);

	//	The body's globals. A table built by direct reflection has no handler for names the
	//	standard mapping does not own, so each is uploaded by name; names the body does not
	//	declare are skipped.
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("eye_position", Device.vCameraPosition.x, Device.vCameraPosition.y,
	             Device.vCameraPosition.z, 1.f);
	r5_accum_set_corpus_constants();

	RCache.set_VS(g_vol_lv_vs);
	RCache.set_Geometry(g_lv_geom[shape]);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, g_lv_vcount[shape], 0, g_lv_fcount[shape]);
}

//	Exposure metering (CRenderTarget::luminance_init in r5_rendertarget.cpp) meters the IMAGE, as
//	R4 does: rt_bloom_src is R4's rt_Generic_1 (phase_composite writes it as MRT 1, phase_bloom
//	reads it as s_image), so every value the exposure weighs is a pixel that was displayed.
//	Rebuilding the frame from the G-buffer instead is wrong twice: the reconstruction is not the
//	image, so any composite change the meter does not reproduce is invisible to exposure; and
//	rt_Position's w is a bit-packed word (sky flag, hemi byte, material index) read with asuint,
//	so a tap that misses a texel centre (nearly all of them at 1/64 spacing) gets a bilinear BLEND
//	of two packed words, scrambled noise that swings exposure with view direction.
//	The three stages compile the MOUNTED r3\bloom_luminance_1/_2/_3.ps, each paired with the
//	mounted vertex shader R4's blender names for it (stub_notransform_build / _filter,
//	blender_luminance.cpp); the install's tap rings are the single source of truth.

//////////////////////////////////////////////////////////////////////////
//	Dynamic light accumulation - MOUNTED CORPUS. Point and spot surface lighting compiles the
//	DEPLOYED R4 closure off $game_shaders$ as R4 selects it: vertex r3\accum_volume.vs (all four
//	families); point r3\accum_omni_unshadowed_nomsaa.ps (SE_L_UNSHADOWED) and
//	r3\accum_omni_normal_nomsaa.ps (SE_L_NORMAL / SE_L_FULLSIZE); spot
//	r3\accum_spot_unshadowed_nomsaa.ps and r3\accum_spot_fullsize_nomsaa.ps (blender_light_point.cpp
//	and blender_light_spot.cpp hold the C.r_Pass calls). The *_nomsaa.ps files wrap
//	accum_omni_*/accum_spot_*.ps, which are USE_SHADOW/USE_LMAP permutations of accum_base.ps, so
//	every local-light formula comes from the install's accum_base.ps + lmodel.h + shadow.h, never
//	from a copy here.
//
//	WHY THE LIGHT VOLUME IS DRAWN, NOT A FULL-SCREEN TRIANGLE: accum_base.ps's entry takes
//	p_volume and starts with `I.tc.xy / I.tc.w`, a PROJECTIVE screen coordinate that
//	accum_volume.vs produces from m_texgen applied to the volume's own clip position. An
//	SV_VertexID triangle cannot supply that interpolant without moving the corpus' transform into
//	engine code. R5 therefore draws R4's du_sphere / du_cone / du_sphere_part hulls under the
//	light's xform_calc world matrix (r5_light_volume_geom_ensure). Three engine-owned inputs reach
//	the corpus, uploaded by reflected NAME since a reflected table has no R4 binder: m_WVP
//	(world*view*projection for this volume), m_texgen (u_compute_texgen_screen: the
//	0.5/-0.5/+0.5 texel-adjust matrix times m_WVP) and m_texgen_J (u_compute_texgen_jitter, read
//	only when USE_SJITTER compiles in).

//	VOLUMETRIC LIGHT CONE. The pass draws the corpus pair "accum_volumetric" (vertex and pixel),
//	resolved through the shader VFS. The renderer supplies only what it owes that pair (slice
//	geometry, per-light constants, resource aliases, sampler semantics, render state); no lighting,
//	shadow or attenuation formula is expressed here, and overrides that read a different set of
//	names are authoritative. Everything is bound by reflected NAME and skipped when absent.
//	Invariants:
//	 - The volume is positioned AT THE LIGHT: slice corners land inside the light's own
//	   camera-space bounds, so a distant light still has a cone (a camera-anchored substitute
//	   loses every light further than its radius).
//	 - The SUM is tonemapped, not each light: the pass writes raw additive HDR into the volumetric
//	   accumulator and the combine applies the curve once, since tonemap(a)+tonemap(b) !=
//	   tonemap(a+b).
//	 - Scene depth is attached and tested, never written, so a body that resolves occlusion by the
//	   depth test alone is still occluded by the world.
//	 - A light contributes exactly once per sample: a point light's sub-volumes are separated by
//	   their own light frusta, passed to the vertex body as clip planes.
//	 - The image bound under s_smap is the one the uploaded m_shadow transform was built from; a
//	   mismatch is a wrong shadow, not a missing one.

//	The slice volume the vertex body consumes: one quad per slice over the unit cube, corners
//	(0,0,t) (0,1,t) (1,0,t) (1,1,t) with t stepping 0..1 across the slice count, six indices per
//	quad in the order 0,1,2,2,1,3. Declared POSITION/FLOAT3 (the body's input); the unit cube is
//	the whole stream and the light's bounds arrive as a constant, so the buffer is built once.
//
//	t is a NORMALISED ordinate over R5_VOLUMETRIC_SLICES, the denominator the light's
//	authored-quality arm normalises intensity by; changing it alone changes slice spacing and the
//	weight every slice carries. Capacity is larger, since the distance-faded arm selects its count
//	against a higher budget: the buffer holds the largest count either arm can select, so the draw
//	uses the count and fraction exactly as chosen.

//	Built on first use: the shader compiler may not be up at device creation, and a failure must
//	degrade this pass alone, never the device.
static BOOL r5_vol_slice_geom_ensure()
{
	if (g_vol_slice_tried)
		return g_vol_slice_ready;
	g_vol_slice_tried = TRUE;

	static D3DVERTEXELEMENT9 layout[] = {
		{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
		D3DDECL_END(),
	};
	//	t spans 0..1 across R5_VOLUMETRIC_SLICES; slices beyond that continue the same spacing
	//	rather than rescaling it, so a draw with a larger budget gets a longer run of the same
	//	ordinate.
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
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK vol spot: volumetric slice buffer creation failed");
		return FALSE;
	}
	g_vol_slice_geom.create(layout, g_vol_slice_vb, g_vol_slice_ib);
	if (!g_vol_slice_geom)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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


//	R4's material response table: diffuse in R against dot(L,N), specular in G against dot(H,N),
//	one slice per material index. A pure function of the index, generated on the CPU under R4's
//	registry alias and extents.
//
//	It MUST be a volume: the corpus declares Texture3D s_material, and a flat view bound to that
//	slot is rejected and replaced by the transparent-black stand-in, zeroing the WHOLE table
//	(diffuse response included).
static ref_texture g_material_lut;

//	Idempotent. Callers invoke it only when their mounted table reflects s_material, so a closure
//	that never samples the table never allocates it.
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
				//	The saturated corner texel every slice carries (deliberate).
				if (y == h - 1 && x == w - 1)
				{
					_d = 255;
					_s = 255;
				}
				//	Slice-major; R is diffuse, G is specular, the order the corpus swizzle expects.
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
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK material: %ux%ux%u LUT creation failed, every lit pass that samples "
		    "s_material reads the black stand-in", w, h, d);
		return FALSE;
	}
	g_material_lut.create(r2_material);
	g_material_lut->surface_set((ID3DBaseTexture*)img);
	//	surface_set took its own reference; drop the creation one so teardown retires the image.
	TexturesVK.Release(img);
	return TRUE;
}

//	R4's smp_material state: linear min/mag, no mip filter, clamped U and V, WRAPPED W. W
//	addresses the material index and the flora index lies outside the four slices, so the wrap
//	lands it back on slice 0 (a clamped W would pin it to the metal slice).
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

//	The sun shadow pass's own jitter table, separate from the AO and screen-space families (same
//	generation shape, own registry name) so one pass regenerating its noise cannot disturb another's.
static ref_texture g_sun_jitter;

//	R4's whole noise table, not just the slot the stock body samples: R4 binds jitter0..jitter4
//	and jitterMipped into every element that asks for jitter, so all must be supplied or an
//	override reaching for another slot reads a stand-in. The bind step takes whatever the
//	reflection asks for. The last index is the HBAO direction/distance texture, with a different
//	format and fill from the first four.
static ref_texture g_ssao_jitter[TEX_jitter_count];
static ref_texture g_ssao_jitter_mipped;
BOOL r5_sun_jitter_ensure()
{
	if (g_sun_jitter)
		return TRUE;
	//	R4_rendertarget.cpp verbatim, including the color_rgba(sA.x, sA.y, sB.y, sB.x) byte
	//	order: shadow.h's J0.xy / J0.wz swizzle recovers the two 2D offset vectors only if the
	//	R8G8B8A8 view of this packing matches R4's bit-for-bit.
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
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK composite: sun jitter texture creation failed");
		return FALSE;
	}
	g_sun_jitter.create("$user$sun_jitter_0");
	g_sun_jitter->surface_set((ID3DBaseTexture*)img);
	TexturesVK.Release(img);
	return TRUE;
}

//	R4's moving cloud projection for the sun term, from the frame's wind direction and velocity.
//	R4 keeps one wind-drift accumulator per accumulation site (accum_direct /
//	accum_direct_cascade) and advances it by 0.005*w_speed*dt per call; the cascade site is called
//	once per cascade, so clouds drift at the full authored rate. This is R5's only such builder:
//	`advance=true` (once per cascade call) advances the accumulator and rebuilds the projection;
//	`advance=false` returns what the cascade loop built this frame, unadvanced, so the scene
//	combine samples the same clouds in the same frame.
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
	//	R4 builds this from the adapted sun direction, not the environment vector: the cloud
	//	shadow must travel along the sun the lighting and cascades use.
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

//	The min/max shadow reduction pass: its own pipeline, reflection, resource list and lifecycle.
static R_constant_table g_minmax_table;
static VkShaderModule g_minmax_ps = VK_NULL_HANDLE;
static vkState* g_minmax_state = nullptr;
static STextureList* g_minmax_tex = nullptr;
//	The same reduction's input list bound to the far cascade, for the volumetric sun when the
//	cascades are not ssfx_core-sized (see phase_volumetric_sun).
static STextureList* g_minmax_tex_far = nullptr;
//	The mounted two-coordinate vertex stub this element pairs with; it declares a real vertex
//	stream (36-byte stride), so the pass needs R4's quad geometry beside it.
static SVS* g_minmax_vs = nullptr;
static ref_geom g_minmax_geom;

//	Four fixed physical shadow-map sizes; a requested size rounds UP to a rung, which never
//	coarsens the requested density and lets a bucket switch be a pointer repoint instead of a
//	reallocation.
static const u32 s_smap_bucket_sizes[4] = {768, 1024, 1280, 1536};

static u32 r5_smap_bucket_index(u32 size)
{
	for (u32 i = 0; i < 3; ++i)
		if (size <= s_smap_bucket_sizes[i])
			return i;
	return 3;
}

//	SMAP_size for the compiles raised inside the scope, read by r5_build_shader_defines. 0 keeps
//	the configured o.smapsize.
extern u32 g_r5_smap_size_override;
struct R5SmapSizeScope
{
	u32 prev;
	explicit R5SmapSizeScope(u32 size) : prev(g_r5_smap_size_override) { g_r5_smap_size_override = size; }
	~R5SmapSizeScope() { g_r5_smap_size_override = prev; }
	R5SmapSizeScope(const R5SmapSizeScope&) = delete;
	R5SmapSizeScope& operator=(const R5SmapSizeScope&) = delete;
};

//	Whether the min/max reduction is used THIS frame: gated on the mode, on shafts being enabled
//	with a non-trivial intensity, and for the autodetect mode on screen area against a vendor threshold.
static bool r5_use_minmax_sm_this_frame(u32 mode)
{
	//	R4 drives both consumers (scene_shadow()'s near-cascade cheap_reject early-out and
	//	phase_volumetric_sun's g_vol_sun_minmax variant) off one per-frame
	//	use_minmax_sm_this_frame() decision, so this stays a single shared gate. `mode` resolves
	//	the same MMSM_ON/AUTO/AUTODETECT option R4's decision reads.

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
//	Pairs the mounted min/max reduction body with the mounted two-coordinate vertex stub and binds
//	the near cascade's raw depth as its only input, lazily on first use.
//
//	The body reduces that depth to one value per quarter-resolution texel: a fitted-plane depth
//	when every gathered quad agrees on one plane, else a negative sentinel the cheap-reject
//	consumer reads directly. It addresses the map through the shadow-map size define, so that
//	define must be emitted for this compile like any other.
BOOL CRenderTarget::minmax_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted stub, not a synthetic triangle: its passthrough and colour swizzle are the corpus's own.
	g_minmax_vs = r5_corpus_vs("stub_notransform_2uv", "r5_smap_minmax_vs", g_minmax_table,
	                           g_minmax_vs);
	if (!g_minmax_vs)
		return FALSE;
	g_minmax_ps = r5_pp_corpus_compile("create_minmax_sm", g_minmax_table, "r5_smap_minmax");
	if (VK_NULL_HANDLE == g_minmax_ps)
		return FALSE;

	//	Point sampling is required: the mounted body's gather arithmetic assumes raw, unfiltered depth.
	if (!r5_pp_fixed_function_state(g_minmax_table, "smp_nofilter", g_minmax_state))
		return FALSE;
	if (!g_minmax_state)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK minmax SM: pipeline state creation failed");
		return FALSE;
	}

	//	The stream the mounted stub's input declares, plus the shared quad index
	//	buffer its indexed draw walks.
	g_minmax_geom.create(FVF::F_TL2uv, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_minmax_geom)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK minmax SM: geometry creation failed");
		return FALSE;
	}

	R_constant* C = g_minmax_table.get("s_smap");
	if (!C)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK minmax SM: 's_smap' missing from reflection");
		return FALSE;
	}
	g_minmax_tex = xr_new<STextureList>();
	g_minmax_tex->push_back(std::make_pair(u32(C->samp.index), rt_smap[0]->pTexture));
	g_minmax_tex_far = xr_new<STextureList>();
	g_minmax_tex_far->push_back(std::make_pair(u32(C->samp.index), rt_smap[R5_SMAP_CASCADES - 1]->pTexture));

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK minmax SM: ready (%ux%u)",
	    SmapCascadeSize(0) / 4, SmapCascadeSize(0) / 4);
	return TRUE;
}

//	Reduces the shadow map bound in `src` into `minmax`. Opens its own RT scope and does not
//	restore the previous attachments; the caller's next pass sets its own.
static void r5_minmax_reduce(ref_rt& minmax, STextureList* src)
{
	//	R4's vertex fill for this pass: the first vertex's literal zero (the others carry the
	//	depth epsilon) and opaque white, which the body never reads but the stub swizzles.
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
	//	Geometry BEFORE the vertex shader: the mounted stub has a non-empty input signature that
	//	the pipeline pairs against the bound declaration.
	RCache.set_Geometry(g_minmax_geom);
	RCache.set_VS(g_minmax_vs);
	RCache.set_PS((ID3DPixelShader*)g_minmax_ps, "r5_smap_minmax");
	RCache.set_Constants(&g_minmax_table);
	RCache.set_Textures(src);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

//	Builds this frame's min/max reduction immediately before the pass that samples it: the near
//	cascade's depth must already be rendered, and the reduction must exist before the shadow
//	lookup reads it. Runs only when the reduction is enabled for this frame.
void CRenderTarget::phase_smap_minmax_build()
{
	m_smap_minmax_generated = FALSE;
	if (!rt_smap_minmax || !rt_smap[0])
		return;
	if (!r5_use_minmax_sm_this_frame(r5_minmax_sm_mode()))
		return;
	if (!r5_stage_ensure(m_minmax_ready, m_minmax_failed, [&] { return minmax_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK minmax SM: setup failed, near cascade stays on the fixed 4-tap path");
		}))
		return;

	r5_minmax_reduce(rt_smap_minmax, g_minmax_tex);
	m_smap_minmax_generated = TRUE;
}

//	One mounted accumulation ELEMENT: the shared light-volume vertex shader plus that element's own
//	mounted pixel body, reflected into the pass's SINGLE table. They must share it: the vertex
//	stage's transform block and the pixel stage's material read resolve the same names, and a
//	merged table lets one upload reach both stages.
//	smap_buckets: the point-face shadow-sampling form. SMAP_size is the texel grid the body samples
//	the map on, so each element is compiled once per bucket size and a draw takes the variant
//	matching the face map it binds (a 768 map read through a 2048 define is addressed on the wrong
//	grid). The spot elements compile once at the atlas edge (o.smapsize). The
//	variants reflect the same names into the one table; re-merging a present name is idempotent
//	(vkConstantTable.cpp), so the slots every variant shares hold.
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
//	The mask is blender_light_mask.cpp's SE_MASK_POINT / SE_MASK_SPOT: both compile the same pass
//	(accum_mask.vs over dumb.ps, every colour channel masked off), so ONE pass object serves point,
//	spot and every face of a decomposed point light. The two R4 slots differ only in the cull and
//	stencil program their draw site sets, which lives in r5_accum_mask_volume.
//
//	The marker reset is blender_light_occq.cpp's element 2, drawn by R4's reset_light_marker when a
//	frame runs out of marker values.
//
//	Neither is best effort: a missing mask makes every local light shade whatever its hull
//	rasterises, and a missing reset stops the marker sequence restarting inside a frame, both silent
//	wrong lighting. So failure fails accum_init and takes the local-light path down with a logged reason.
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
		//	Depth TESTED, never written: the mask decides containment from the depth the base
		//	pass left, LESSEQUAL as R4's r_Pass(..., ztest TRUE, zwrite FALSE) records. Colour
		//	off is R4's r_ColorWriteEnable(false x4): the pass writes stencil only. Func, ref,
		//	both masks and the ops are programmed per draw, since the two passes over one hull
		//	differ in exactly those fields.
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", g_accum_mask.dbg);
			return FALSE;
		}
	}
	//	dumb.ps samples nothing, but the bind wants a list of this pass's own: an empty one retires
	//	the previous pass's slots instead of leaving them live under this pipeline.
	xr_delete(g_accum_mask.tex[0]);
	g_accum_mask.tex[0] = xr_new<STextureList>();

	//	The reset draws R4's full-screen quad, so it needs the screen stream the other
	//	stub_notransform_t passes use.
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
		//	R4's element-2 state (CBlender_light_occq case 2): no depth test, no cull, no colour,
		//	stencil ALWAYS with ZERO on every outcome. R4 programs write mask 0x7E when
		//	o.dx10_msaa is set and 0xFE otherwise; R5 pins o.dx10_msaa FALSE
		//	(r5_setup_shader_options: no multisample attachment or per-sample pipeline variants),
		//	so 0xFE is reproduced: every bit but bit 0 goes to zero, geometry keeps its "this is a
		//	surface" bit, and every marker is retired. An MSAA implementation must follow R4 back
		//	to 0x7E, which also spares bit 7. Recorded in the state, as R4 records it in the blender.
		//	Deliberately NO D3DRS_STENCILREF: R4's blender emits none, and set_States overwrites
		//	the backend's reference only when the state records one, so omission reproduces R4's
		//	inherited reference. Recording 0x00 would force the backend to zero for every later pass
		//	whose blender records none. Nothing reads the reference here anyway: the compare is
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

	//	Zero colour attachments: the shadow elements write only depth, and unbound slots are a
	//	validation error unless every shader in the pipeline writes no colour. Four explicit nulls
	//	make the PSO key carry that count so the pipeline built here matches.
	r5_set_single_RT(nullptr, rt_smap[cascade]->pZRT);
	RenderScopeVK.ClearNextOpen("smap begin", 0.f);
	//	A depth-only pass: the shadow map IS the depth attachment, so it must start clear on every open.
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

//	Re-points rt_point_smap[face] at the cached physical bucket target for `size`: one independent
//	set of four buckets (768/1024/1280/1536, created on first use, never destroyed) PER FACE, since
//	up to six point-light faces of different sizes can each want a different bucket in one frame.
//	The size snaps UP to a rung, so a bucket switch is a pointer swap, never a reallocation. No
//	texture-table re-point is needed (see r5_rendertarget.h).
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
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK targets: point shadow map[%u] bucket %ux%u failed; retaining current %ux%u map",
				face, bsize, bsize, rt_point_smap[face]->dwWidth, rt_point_smap[face]->dwHeight);
			return;
		}
		++g_r5_smap_resizes;
	}
	if (rt_point_smap[face]._get() != cached._get())
		rt_point_smap[face] = cached;
}

//	Opens the depth-only scope on the whole spot atlas for one pack and clears it. The scope opens
//	here, not at the first caster draw: a pack whose lights all draw nothing must still consume the
//	clear, or a volumetric light with zero casters would march the previous pack's depth. Later
//	lights of the pack find the same attachment set open and never re-arm the clear.
void CRenderTarget::phase_spot_atlas_begin(u32 pack_ordinal)
{
	if (!rt_spot_smap)
		return;
	if (RenderDebug::Enabled())
		RenderScopeVK.SetPassName(VK_SpotSmapSlotName(pack_ordinal));
	r5_set_single_RT(nullptr, rt_spot_smap->pZRT);
	//	DEPTH clear only. This scope binds NO colour attachment, and an armed colour clear must
	//	never reach the next scope that has one: phase_accumulate reopens rt_Accumulator as soon as
	//	the pack's depth is rendered, and a clear there would wipe every light accumulated so far.
	//	VK_RenderScope::Set drops every armed latch at a non-null open, so the open below consumes
	//	only this depth clear.
	RenderScopeVK.ClearDepthNextOpen("spot atlas begin");
	RCache.set_Scissor(nullptr, "r5_light_scissor(smap pack)");
	RCache.set_RT_apply();
}

//	Point twin of phase_spot_atlas_begin: depth-only, clear on every call, for the same reason.
//	'face' is a face index 0..5 into rt_point_smap[]; this opens once per face per shadowing
//	point light this frame.
void CRenderTarget::phase_point_smap_begin(u32 face)
{
	if (face >= 6 || !rt_point_smap[face])
		return;
	r5_set_single_RT(nullptr, rt_point_smap[face]->pZRT);
	RenderScopeVK.ClearDepthNextOpen("point smap begin");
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
	r5_set_single_RT(rt_vol_spot->pRT, zb, zb != nullptr);
	RenderScopeVK.ClearNextOpen("vol spot", 0.f);
	RCache.set_RT_apply();
}

//	The shadow and lighting constants derived from the CAMERA and the SUN rather than the weather,
//	uploaded for whichever consumer declares them. Called from phase_composite, AFTER the caller's
//	own set_Constants: RCache.set_c(LPCSTR,...) resolves the name against the CURRENTLY BOUND table
//	(R_Backend.h) and silently writes nothing, or the wrong pass's block, when no table or the
//	previous pass's table is bound. `smap_size` (the near cascade's edge, which the single-texel
//	constants below describe) and the cascade targets are parameters because the call site is a
//	CRenderTarget member that already holds them.
void r5_set_scene_shadow_constants(u32 smap_size, ref_rt* smap, BOOL minmax_generated)
{
	//	Unconditional: fog rebuilds the view ray from this to get the radial distance.
	RCache.set_c("c_proj", 1.f / Device.mProject._11, 1.f / Device.mProject._22, 0.f, 0.f);
	//	Unconditional: the ambient rotates the G-buffer normal into world space to sample the sky cubes.
	Fmatrix inv_view;
	inv_view.invert(Device.mView);
	RCache.set_c("m_inv_view", inv_view);
	//	Always send a matrix for every cascade, even one that drew nothing: the shader walks all
	//	three unconditionally, and a skipped matrix leaves the previous frame's value live, which can
	//	land the pixel in [0,1] UV, select the cascade, and sample the cleared depth as fully-black
	//	shadow instead of falling through. An all-zero matrix gives sp.w == 0, failing the sp.w > 0
	//	gate. The mask still controls bias + s_smap.
	Fmatrix zero;
	ZeroMemory(&zero, sizeof(zero));
	const u32 smask = RImplementation.m_smap_active_mask;
	//	m_shadow/1/2 read m_sun_compare_xform, NOT m_sun_xform: the receiver-side depth remap and
	//	tsm-bias (build_sun_xform) live only on the compare copy, where R4 keeps them (accum_direct's
	//	m_shadow, never the raw combine render_scene_smap rasterizes rt_smap with).
	RCache.set_c("m_shadow",
	    (smap[0] && (smask & (1 << 0)))
	        ? RImplementation.m_sun_compare_xform[0] : zero);
	RCache.set_c("m_shadow1",
	    (smap[1] && (smask & (1 << 1)))
	        ? RImplementation.m_sun_compare_xform[1] : zero);
	RCache.set_c("m_shadow2",
	    (smap[2] && (smask & (1 << 2)))
	        ? RImplementation.m_sun_compare_xform[2] : zero);
	//	R4's far-cascade edge fade reads view_shadow_proj, built by transform_dir-ing the VIEW-space
	//	forward (0,0,1) through the same m_shadow the pixel shader samples with; R4's m_shadow has
	//	the UV bake (m_TexelAdjust's 0.5/-0.5 diagonal) folded in, so the stripped-translation
	//	transform still carries that scale. R5's m_shadow2 has no such bake (scene_shadow's
	//	suv = sc.xy * float2(0.5, -0.5) + 0.5 does it in the shader), so the 0.5/-0.5 is applied
	//	here on the WORLD-space forward (R5's wp is world-space and m_shadow2 maps world ->
	//	light-clip) to land in the linear space of scene_shadow's tc_f. m_sun_compare_xform is used
	//	for consistency with m_shadow2; its depth remap scales the Z column alone and cannot change
	//	the X/Y extracted.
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
	//	Set unconditionally, ahead of the smask early-return below: a skipped set_c leaves the
	//	PREVIOUS pass's value live in the ring, not a neutral 0 (see L_sun_color's disabled path in
	//	phase_composite). minmax_generated is FALSE when rt_smap_minmax does not exist or this
	//	frame's mode resolved off, so scene_shadow()'s cheap_reject gate reads 0.0 and takes the
	//	original 4-tap path.
	RCache.set_c("c_minmax", minmax_generated ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (!smask)
	{
		RCache.set_c("c_shadow", 0.f, 0.f, 0.f, 0.f);
		return;
	}
	//	.z is the sun shadow jitter radius: R4's `scale` from r3/shadow.h's sun shadow test,
	//	0.7/SMAP_size (not shadow_hw's unrelated 0.6 KERNEL). A constant because the embedded
	//	composite never sees the game's SMAP_size define.
	//	.w is shadow.h's SMAP_size/4.0 jitter-texture tiling factor, for the same reason.
	const float smap_texel = smap_size ? (0.7f / float(smap_size)) : 0.f;
	const float smap_jitter_tile = smap_size ? (float(smap_size) / 4.f) : 0.f;
	RCache.set_c("c_shadow", 1.f, 0.0015f, smap_texel, smap_jitter_tile);
	//	Per-cascade depth bias derived from R4's: cascade.bias = size * -2.5e-6 (R_sun.cpp
	//	init_cacades), size = ps_ssfx_shadow_cascades (20/40/160 by default), handed to
	//	accum_direct_cascade directly in the cascade's normalised ortho-depth units. `sf[c]`
	//	(m_smap_far) is R4's `dist + size`, dist being the light's fixed 500 m pull-back
	//	(GetSunPosition), so the `(500+size)/sf[c]` term cancels to ~1 and bias(c) converges on R4's
	//	`size * 2.5e-6` bit-for-bit. It stays an expression so that moving -ssfx_shadow_cascades or
	//	GetSunPosition's pull-back moves both renderers together. Too large a bias detaches contact
	//	shadows from their casters (peter-panning, worst in the near cascade).
	const float* sf = RImplementation.m_smap_far;
	const float* sr = RImplementation.m_smap_radius;
	auto bias = [&](u32 c) -> float
	{
		const float size = 2.f * sr[c];               // R4's `size`, R5 stores the radius
		return size * 2.5e-6f * (500.f + size) / _max(sf[c], 1.f);
	};
	//	.w is shadow.h's k = 0.5/SMAP_size half-texel offset the jitter taps add to the base coordinate.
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

	//	The mounted light-volume vertex shader draws real hulls, so these buffers are a hard
	//	requirement, not a degrade.
	if (!r5_light_volume_geom_ensure())
		return FALSE;

	//	The four elements R4 selects between (by light type and whether the light shadows this
	//	frame), and the mounted logical name each resolves to. The draw sites must reproduce that
	//	choice exactly: these are independent compiles that do not agree on a slot layout.
	//
	//	A shadowing spot takes R4's FULLSIZE element when its tile is the whole atlas, its NORMAL
	//	element otherwise (the sub-rect lightmap transform corrects the cookie for a tile), and the
	//	FULLSIZE body again for a translucent light: R4's SE_L_TRANSLUENT compiles the same pass.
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
	                           "r5_accum_spot_shadowed"))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_normal, "accum_spot_normal_nomsaa",
	                           "r5_accum_spot_normal"))
		return FALSE;

	//	Compile the mounted reflected element as an independent VS/PS reflection pair.
	if (!r5_accum_pass_compile(g_accum_reflected, "accum_indirect_nomsaa", "r5_accum_reflected"))
		return FALSE;

	//	R4's stencil volume mask and marker reset, which confine every local light below. Required:
	//	without them a light shades whatever its hull rasterises.
	if (!r5_accum_mask_init())
		return FALSE;

	//	One recipe, but a SEPARATE state object per pass: sampler slots come from each element's own
	//	reflection and elements do not agree on them.
	//
	//	Back-face culling is required: rasterising the BACK faces keeps the draw alive when the
	//	camera is inside the volume (front faces would be near-clipped), while culling nothing
	//	would shade every covered pixel twice.
	//
	//	Depth test off, depth never written, as R4's accumulation elements (blender_light_point /
	//	blender_light_spot record ztest FALSE, zwrite FALSE). The light is confined by the STENCIL
	//	marker r5_accum_mask_volume wrote over the receivers between the hull's two surfaces; the
	//	draw site programs the EQUAL test against it AFTER this state is bound, so the recorded
	//	state leaves the stencil test off (a draw that never gates falls back to hull coverage, not
	//	to an uninitialised stencil program).
	//
	//	Additive on RGB and alpha. The bodies return alpha 0, so summing adds zeros, but alpha is set
	//	explicitly because the API default is ONE/ZERO, which would make the accumulator's alpha mean
	//	"last light drawn". `dest` exists for the one element whose destination factor depends on
	//	the accumulator's format.
	//
	//	Each sampler is programmed only when THIS element's reflection carries it: a declaration no
	//	reachable path samples is dropped by the compiler (a comparison sampler is absent from an
	//	unshadowed element, a cookie sampler from a point one).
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
			//	R4's semantics for this name: point min/mag, NO mip filter, wrapped because the table
			//	tiles across the screen. The noise is a sample table; filtering would blend unrelated
			//	offset pairs into one tap.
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
		//	smp_material is not in the bank above: that loop programs all three address modes from
		//	one field, and this sampler's W must wrap while U and V clamp.
		r5_prog_smp_material(pass.table, code);
		//	shadow.h's SamplerComparisonState: the recipe composite_init programs for the sun cascades.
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", pass.dbg);
		return nullptr != pass.state;
	};

	//	The G-buffer pair every element samples through gbuffer_load_data, plus per-element optional
	//	slots. bind_req fails the init when a name the element provably samples is missing (the
	//	compiled body is not the one this code was written against); bind_opt records the slot only
	//	when present.
	auto bind_req = [](R5AccumPass& pass, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

	//	rt_ssfx_sss_tmp exists only when o.ssfx_sss; the placeholder's content is irrelevant
	//	(sss_id stays -1 for every light when the producer never ran), Vulkan only needs SOME valid
	//	binding for a statically-referenced slot.
	const ref_texture& sss_tex = rt_ssfx_sss_tmp ? rt_ssfx_sss_tmp->pTexture : rt_Position->pTexture;
	u32 sink = R5_ACCUM_NO_SLOT;
	//	The material LUT is a volume created on reflection demand: a closure whose lighting model does
	//	not sample it declares no slot and must not pay for it. Asked once, ahead of the per-element
	//	binds, so every element that declares it gets the same image. Not a gate: the helper logs its
	//	own failure and each bind is guarded on g_material_lut, so a failed LUT costs the material
	//	response (the slot falls to the black stand-in), never every local light. sun_accum_init
	//	makes the same decision for the same resource.
	if (g_accum_pt_unshadowed.table.get("s_material") ||
	    g_accum_pt_shadowed.table.get("s_material") ||
	    g_accum_pt_transluent.table.get("s_material") ||
	    g_accum_sp_unshadowed.table.get("s_material") ||
	    g_accum_sp_shadowed.table.get("s_material") ||
	    g_accum_sp_normal.table.get("s_material") ||
	    g_accum_reflected.table.get("s_material"))
		r5_material_lut_ensure();
	//	R4's noise table, which jitter(C) binds into every shadowed point and spot element. Built
	//	before the binds so a declared jitter slot has real content; a failure costs jitter quality,
	//	not the light, so it is not a gate.
	r5_ssao_jitter_ensure();
	for (R5AccumPass* p : {&g_accum_pt_unshadowed, &g_accum_pt_shadowed, &g_accum_pt_transluent,
	                       &g_accum_sp_unshadowed, &g_accum_sp_shadowed, &g_accum_sp_normal})
	{
		R5AccumPass& pass = *p;
		pass.tex[0] = xr_new<STextureList>();
		pass.tex[1] = xr_new<STextureList>();
		//	Safe to read rt_Color: phase_accumulate renders into rt_Accumulator, so the G-buffer is a
		//	plain shader resource for the whole pass.
		if (!bind_req(pass, "s_position", rt_Position) || !bind_req(pass, "s_diffuse", rt_Color))
			return FALSE;
		if (!build_state(pass))
			return FALSE;
		//	s_lmap: the projected spot cookie (USE_LMAP); a placeholder here, repointed per light by
		//	phase_accumulate. Absent from the point elements.
		bind_opt(pass, "s_lmap", rt_Position->pTexture, pass.slot_lmap);
		//	s_ssfx_sss: SSFX_SSS's per-light mask atlas, R4's r2_RT_ssfx_sss_tmp under the same name
		//	(blender_light_point.cpp / blender_light_spot.cpp).
		bind_opt(pass, "s_ssfx_sss", sss_tex, sink);
		//	s_material: R4 registers its LUT on every accumulation element; bound only when this
		//	element's closure reflects the name (the LUT was created on that demand above).
		if (g_material_lut)
			bind_opt(pass, "s_material", g_material_lut, sink);
		//	R4's jitter(C) list: the numbered table plus the mipped slot. Which a body samples
		//	depends on its include closure, so each is bound only when this element reflects it and
		//	the table exists (an empty reference would bind the black stand-in under a name the
		//	shader believes carries real offsets).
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

	//	s_smap: shadow.h's depth map. Spot reads the rt_spot_smap atlas; a point light's per-face draw
	//	reads its own rt_point_smap[face] target, so face 0 is the placeholder and
	//	phase_accumulate repoints it per face. Absent from the unshadowed elements, so only the
	//	shadowed pair is queried; a miss degrades that light type to unshadowed rather than failing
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: 's_smap' missing from the shadowed spot reflection, spot lights stay unshadowed");
	}
	else
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: 's_smap' missing from the shadowed point reflection, point lights stay unshadowed");
	}
	else
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK accum: point shadow target unavailable, point lights stay unshadowed");

	//	Bind every reflected R4 alias; placeholders keep unavailable aliases valid without selecting
	//	or emulating a shader body.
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
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK accum: ready, mounted point+spot over R4 light volumes%s%s",
	    m_spot_smap_ok ? ", spot shadows" : "", m_point_smap_ok ? ", point shadows" : "");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	MOUNTED DIRECT SUN ACCUMULATION.
//
//	R4's cascade sun as R4 runs it: one mounted vertex body over a per-cascade frustum hull, one
//	mounted pixel body per cascade class, and a stencil mask that admits the geometry pixels the sun
//	may light.
//
//	The cascade partition is STENCIL, not shader: the mask writes a marker on admitted pixels, each
//	cascade tests for it, and finer cascades retire it on pass, so no pixel is lit twice and each is
//	lit by the finest cascade covering it. Cascade order is therefore load bearing. The mounted
//	element has NO blend: the sun REPLACES the accumulator, so it must be the frame's first writer.
struct R5SunPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	//	One list per cascade this pass serves: a list is rebound only when its POINTER changes, so
	//	two cascades drawn back to back through one module need pointer-distinct lists or the
	//	second keeps the first cascade's shadow image.
	STextureList* tex[R5_SMAP_CASCADES] = {};
	LPCSTR dbg = nullptr;
};
//	Serves the two finest cascades (R4 shares one element between them).
static R5SunPass g_sun_near;
//	Finest cascade only, and optional: an install whose corpus has no min/max body takes the
//	plain one every frame (a coarser shadow test, not a missing one).
static R5SunPass g_sun_near_minmax;
//	The coarsest cascade: its own body, and the only one sampling its shadow map through a white
//	border so everything outside that map reads lit.
static R5SunPass g_sun_far;
//	The stencil mask: without it every cascade's test rejects every pixel and the sun adds nothing.
static R5SunPass g_sun_mask;

//	The cascade hull: POSITION-only float4, the mounted vertex entry's signature. Vertices are
//	per-cascade through the shared dynamic stream; the index content is invariant, so it lives in an
//	IMMUTABLE buffer (the dynamic index stream returns slice-relative offsets that cannot be
//	addressed from index zero).
static ref_geom g_sun_hull_geom;
static ID3DIndexBuffer* g_sun_hull_ib = nullptr;
//	The mask quad, over the shared dynamic stream and the shared quad indices.
static ref_geom g_sun_mask_geom;

//	R4's first light marker: the sun is the frame's first light, so this is the value the mask
//	writes and every cascade tests against.
enum { R5_SUN_MARKER = 5 };

//	R4's frustum-box corners and face table. The last four triangles are degenerate and rasterise
//	nothing; they are kept so the drawn primitive count matches.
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

//	R4's cascade extent, read live from the shared cvar so a retuned size reaches the bias next frame.
static float r5_sun_cascade_size(u32 cascade)
{
	return (0 == cascade) ? ps_ssfx_shadow_cascades.x
	     : (1 == cascade) ? ps_ssfx_shadow_cascades.y
	                      : ps_ssfx_shadow_cascades.z;
}

//	The matrix a mounted sun body samples its cascade with: view space, through world, into that
//	cascade's shadow UV and compare depth. The UV half-scale and half-offset belong to THIS matrix
//	because the mounted lookup divides by w and samples directly; the partial compare transform
//	the scene shadow term uses is not interchangeable (it would apply the depth scale and bias twice).
//
//	The coarsest cascade's receiver nudge is prepended, moving the compare point before the
//	projection rather than moving the projection.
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
	//	The xform the cascade's map was last drawn with, not this frame's fit: a cascade that
	//	skips its redraw is sampled with its saved matrix.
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

//	Stands up one mounted sun variant. `required` is FALSE for the min/max twin. `border_smap`
//	selects the coarsest cascade's lit-outside-the-map border rule; finer cascades clamp, since
//	their edge is covered by the next one out.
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

	//	Depth tested with no write, stencil driving the cascade partition, NO blending. Cull, depth
	//	function and every stencil field are overridden per draw, so only the enables and the blend
	//	decision are recorded.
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
	//	The depth comparison sampler is required: without it the body has nothing to test its map against.
	const R_constant* smp_smap = pass.table.get("smp_smap");
	if (!smp_smap)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

//	This pass's per-cascade resource lists. `first`/`count` name the cascades it serves; each gets
//	its own list so a rebind cannot be elided between two cascades drawn through one module.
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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
		//	Safe to read the G-buffer: this pass renders into the accumulator.
		if (!req(list, "s_position", position->pTexture) ||
		    !req(list, "s_diffuse", albedo->pTexture) ||
		    !req(list, "s_smap", smap[c] ? smap[c]->pTexture : ref_texture()))
			return FALSE;
		//	Declared by some closures and not others; the material table is created on demand only.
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
		//	The target this pass WRITES: a closure sampling it would read its own colour attachment,
		//	so the reflected slot gets a neutral stand-in and the frame keeps drawing.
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

	//	The mask element: its own mounted pair, no depth test, stencil write only.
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
		//	Stencil only: the mask decides which pixels the cascades may light and writes no colour.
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
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK sun accum: ready (minmax variant %s)",
	    (VK_NULL_HANDLE != g_sun_near_minmax.ps) ? "present" : "absent");
	return TRUE;
}

//	R4's stencil mask for the sun: marks the geometry pixels the mounted body does not clip, so each
//	cascade's test admits only marked pixels and the partition can retire them cascade by cascade.
//	Once per frame, before the finest cascade.
void CRenderTarget::sun_accum_mask(const Fvector& sun_dir_view, const Fvector& sun_color)
{
	const float w = float(Device.dwWidth), h = float(Device.dwHeight);
	const u32 C = color_rgba(255, 255, 255, 255);
	const float p0x = 0.5f / w, p0y = 0.5f / h;
	const float p1x = (w + 0.5f) / w, p1y = (h + 0.5f) / h;

	//	R4's quad in SCREEN PIXELS: the mounted stub maps them to clip space through screen_res.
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
	//	The mask's light term: the sun direction scaled by the negative root of its perceived
	//	intensity, so the body's own clip threshold rejects back-facing and unlit pixels together.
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

//	One cascade of the mounted sun. The hull is that cascade's own clip-space frustum box, except
//	on the coarsest cascade, which draws the PREVIOUS cascade's box and shades what lies beyond it:
//	that is how it reaches everything the finer ones do not cover.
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

	//	The hull in world space: the box of the cascade whose footprint bounds this draw, pulled back
	//	through that cascade's own transform. It uses this frame's fit (m_sun_xform) even for a cascade
	//	that keeps its map: the hull bounds what the sun lights, not what the map holds (R4's
	//	cascade.xform).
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

	//	The hull is already in world space, so the frame's own transform carries it to clip space, and
	//	the screen texgen must come off that same product or the body samples the G-buffer somewhere
	//	other than the pixel it is shading.
	RCache.set_c(m_const_names.m_WVP, Device.mFullTransform);
	Fmatrix texgen, texgen_j;
	r5_accum_texgen(Device.mFullTransform, texgen, texgen_j);
	RCache.set_c(m_const_names.m_texgen, texgen);
	RCache.set_c(m_const_names.m_texgen_J, texgen_j);

	//	The sun as a light: the VIEW-space direction the light TRAVELS (what the mounted light model
	//	takes), and the perceived intensity in alpha, from which the closure derives its roughness terms.
	RCache.set_c(m_const_names.Ldynamic_dir, sun_dir_view.x, sun_dir_view.y, sun_dir_view.z, 0.f);
	RCache.set_c(m_const_names.Ldynamic_color, sun_color.x, sun_color.y, sun_color.z,
	             u_diffuse2s(sun_color.x, sun_color.y, sun_color.z));
	Fmatrix m_shadow;
	r5_sun_shadow_xform(cascade, inv_view, sun_dir_view, m_shadow);
	RCache.set_c(m_const_names.m_shadow, m_shadow);
	RCache.set_c("m_sunmask", clouds_xform);
	//	Each cascade's own map edge when the cascades are sized individually, as R4 does; without
	//	ssfx_core every map has the base size the body's SMAP_size carries. R4's cascade index is
	//	1-based (sub_phase + 1), in R4's near/middle/far order.
	if (RImplementation.o.ssfx_core)
		RCache.set_c("m_SMAP_res", float(SmapCascadeSize(cascade)), 0.f, 0.f, 0.f);
	RCache.set_c("m_cascade_id", float(cascade + 1), 0.f, 0.f, 0.f);
	if (coarsest)
	{
		//	The in-map direction the coarsest cascade fades towards, so its edge fade only softens the
		//	boundary it owns.
		Fvector view_dir;
		view_dir.set(0.f, 0.f, 1.f);
		m_shadow.transform_dir(view_dir);
		Fvector4 proj;
		proj.set(view_dir.x, view_dir.y, 0.f, 0.f);
		proj.normalize();
		RCache.set_c("view_shadow_proj", proj);
	}

	//	The finer cascades depth-clip so their hull shades only what lies inside their slab; the
	//	coarsest is bounded by stencil alone unless depth culling is on, where it shades only what
	//	lies beyond the previous cascade's box.
	if (!coarsest)
		RCache.set_ZFunc(D3DCMP_GREATEREQUAL);
	else if (!ps_r2_ls_flags_ext.is(R2FLAGEXT_SUN_ZCULLING))
		RCache.set_ZFunc(D3DCMP_ALWAYS);
	else
		RCache.set_ZFunc(D3DCMP_LESS);

	//	A finer cascade retires the marker of every pixel it lights; the coarsest runs last and writes nothing.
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

//	The whole sun contribution, inside the accumulator scope its caller opened and cleared. Runs
//	before any local light: the mounted element has no blend and REPLACES what it finds.
void CRenderTarget::sun_accum()
{
	if (!RImplementation.m_bSUN || !rt_Accumulator || !rt_Depth)
		return;
	if (!r5_stage_ensure(m_sun_accum_ready, m_sun_accum_failed, [&] { return sun_accum_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK sun accum: setup failed, direct sun lighting disabled");
		}))
		return;
	//	The filtered arm has no target in this renderer: reported once so a frame never silently
	//	claims the unfiltered picture is that arm's.
	if (RImplementation.o.sunfilter)
	{
		static bool reported = false;
		if (!reported)
		{
			reported = true;
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK sun accum: filtered sun arm unavailable, running the unfiltered elements");
		}
	}
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return;

	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector sun_dir_view;
	//	The ADAPTED direction, the vector build_sun_xform produced this frame's cascades from: a
	//	static sun biases the environment direction toward straight down before the shadow maps are
	//	rendered, so the raw direction would test every receiver against a map built for a different sun.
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

//	Retires the four mounted sun elements plus the hull and mask geometry. Vertex handles belong to
//	the pool its own shutdown drains first, so only the dangling pointers are cleared here.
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





//	Reflected GI is generated lazily for admitted point and spot lights; each qualifying bounce
//	sample is rendered through the mounted reflected volume pass.
void CLight_R5::gi_generate(u32 slot) const
{
	VERIFY(slot < INDIRECT_SLOTS);
	xr_vector<Indirect>& out = m_indirect[slot];
	out.clear();
	//	ps_r2_ls_flags (R2FLAG_GI), ps_r2_GI_photons, ps_r2_GI_clip and ps_r2_GI_refl are the live r2_gi*
	//	console commands registered in xrRender_console.cpp, not new cvars.
	const int photons = ps_r2_ls_flags.test(R2FLAG_GI) ? ps_r2_GI_photons : 0;
	if (photons <= 0 || !g_pGameLevel)
		return;

	//	thread_local scratch query object, as r5_sectors.cpp's sector_detect_xrc.
	thread_local xrXRC gi_xrc;
	gi_xrc.ray_options(CDB::OPT_CULL | CDB::OPT_ONLYNEAREST);

	CRandom random;
	random.seed(0x12071980);

	CDB::MODEL* model = g_pGameLevel->ObjectSpace.GetStaticModel();
	CDB::TRI* tris = g_pGameLevel->ObjectSpace.GetStaticTris();
	Fvector* verts = g_pGameLevel->ObjectSpace.GetStaticVerts();

	//	R4's three arms, selected by which set this is. A face slot is R4's OMNIPART arm: that face's
	//	axis as the cone axis and the PI_DIV_2 an omnipart child carries. Its cone term is numerically
	//	inert (float PI_DIV_2 lands just above pi/2, so tanf is -2.29e7 and randF(tanf) swamps the unit
	//	axis, leaving a uniform full-sphere direction), so the six sets agree to ~0.02 deg. The arm is
	//	still reproduced exactly: it consumes a third randF per sample and negates the sample, which
	//	the POINT arm does not, so substituting POINT would yield a different photon set.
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
	//	A live r2_gi_photons edit invalidates every slot at once (R4 regenerates per light, not per set).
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

//	CRenderTarget::accum_reflected(light*) (r4_rendertarget_accum_reflected.cpp): the draw for ONE
//	already-generated sample. posWS/dirWS/color/range are LIGEN's fields at the point R4 calls
//	accum_reflected(&LIGEN); r5_render_indirect computes them the same way as R4's render_indirect.
//	r5_light_scissor is defined later in this file and forward-declared for this use.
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

	//	A full sphere is invariant under the basis rotation: no roll reference, so the fallback is taken on purpose.
	const Fvector axis = {0.f, 0.f, 1.f};
	const Fvector no_roll = {0.f, 0.f, 0.f};
	Fmatrix volume;
	r5_light_volume_xform(posWS, axis, no_roll, range, 0.f, R5_LV_SPHERE, volume);
	r5_accum_set_volume_xform(volume);
	RCache.set_CullMode(near_intersect ? CULL_CW : CULL_CCW);
	//	R4's gate for this pass, not the containment helper's: admit every pixel the base pass
	//	marked as a surface (bit 0 set, stencil >= 1) and reject sky (0). It must be LESSEQUAL
	//	against 0x01, not EQUAL against a marker: a receiver may already hold an earlier light's
	//	marker and still owes this indirect sample its term. Write mask 0x00: the pass reads the
	//	stencil and never writes it. Left programmed on exit, as R4 does; the next pass's
	//	set_States reseeds the whole stencil program from its own state block.
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	r5_accum_draw_volume(g_accum_reflected, R5_LV_SPHERE);
	++n_gi_reflected;
}

//	CRender::render_indirect(light*), the per-sample consumer. R4 calls it once per light it
//	ACCUMULATES, and a shadowed point light accumulates as six OMNIPART children, so it runs once
//	per admitted face with that face's own set (see the caller).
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

		//	R4's linear-falloff pseudo-range (lights_render.cpp: "approximate energy by linear
		//	falloff Emax/(1+x) = Emin"): x = (Emax-Emin)/Emin.
		const float Emax = LIE;
		const float Emin = 1.f / 255.f;
		const float x = (Emax - Emin) / Emin;
		if (x < 0.1f)
			continue;

		r5_accum_reflected(inv_view, width, height, LI.P, LI.D, T, x, n_gi_reflected);
	}
}

//	Tonemap-and-add: R4's phase_combine_volumetric, drawing the MOUNTED r3\combine_volumetric.ps,
//	the second half of the two-stage pipeline the volumetric cone pass documents above. It reads the
//	raw HDR sum every volumetric spot light wrote into rt_vol_spot this frame, applies
//	common_functions.h's tonemap ONCE against the sum (not per light), and the ONE/ONE blend
//	combine_volumetric.s asks for adds the result into rt_scene (R4's rt_Generic_0, SV_Target0/`low`)
//	and rt_bloom_src (rt_Generic_1, SV_Target1/`high`).
//	The mounted body is MRT-ONLY (its `_out` declares both targets, no define collapses it), so the
//	!m_bloom_ok arm binds one attachment and SV_Target1 lands nowhere, as D3D discards R4's second
//	output with fewer RTVs bound. That arm is reached only when the bloom target set failed to
//	allocate (Create's m_bloom_ok), a frame already degraded to the direct-swapchain composite.
//	Both halves are mounted: r3\combine_volumetric.s pairs combine_1.vs with combine_volumetric.ps and
//	this pass compiles that pair through r5_corpus_vs / r5_pp_corpus_compile into one table; no
//	engine-owned interpolant.
//	THE TONEMAP SCALE IS A VERTEX-STAGE TEXTURE READ, R4's own: combine_1.vs does
//	s_tonemap.Load(int3(0,0,0)).x and passes it as tc0.w to combine_volumetric.ps. s_tonemap binds at
//	its NATIVE reflected local t0 (no register pin), which is correct only because the per-stage
//	resource windows separate it from the pixel stage's own t0 (s_vollight): binding = base(class) +
//	128 * stage_ordinal + local, so this VS t0 is 640 and that PS t0 is 512. Without the windows
//	both would reflect to binding 0, the layout would dedupe them, and the two push-descriptor writes
//	would last-one-wins (GetLayoutEntry, vkPipeline.cpp): the cones would read the exposure texel as
//	their HDR sum or the exposure would read the HDR image. R4 has no metering-off fallback scale:
//	$user$tonemap IS rt_LUM_pool, and an unmetered frame reads the 127/255 value phase_frame_begin
//	primes it with.
static VkShaderModule g_vol_spot_combine_ps = VK_NULL_HANDLE;
//	The MOUNTED r3\combine_1.vs: one handle into the r5_corpus_vs/r5_adapter_vs pool, whose rule is
//	that the vertex reflection lands in THIS pass's table, so no module is shared with another pass.
static SVS* g_vol_spot_combine_vs = nullptr;
static vkState* g_vol_spot_combine_state = nullptr;
static R_constant_table g_vol_spot_combine_table;
//	Two lists, one per exposure-pool parity, as the composite uses: only s_tonemap differs, and here
//	it is a VERTEX-stage texture (its reflected index carries R5_RST_VERTEX, which set_Textures routes on).
static STextureList* g_vol_spot_combine_tex[2] = {nullptr, nullptr};
//	combine_volumetric.ps's own optional reads, s_position (sky-discard depth tap) and noise_tex
//	(dither), which the vertex/pixel pair does not declare as required. Bound if present, as
//	elsewhere in this file (g_final_noise_1's corpus_tex loop): an absent slot leaves the read on
//	R5's 1x1 transparent-black stand-in and costs only that term, never the pass.
static ref_texture g_vol_spot_combine_noise;

//	The tonemap-and-add pass over the volumetric accumulator owns its own readiness, not either
//	producer's: the accumulator is shared by the light cones and the sun march, and whichever is
//	available on an install must be composited. Tying it to one producer's latch would discard the
//	other's output.
static BOOL g_vol_combine_ready = FALSE;
static BOOL g_vol_combine_failed = FALSE;

//	Retires the cone accumulate pass AND the shared combine pass (modules, state, texture lists,
//	slice geometry) plus the combine's latches. Every device object here must go before the device.
void r5_vol_spot_shutdown()
{
	for (VkShaderModule& m : g_vol_spot_ps_bucket)
		r5_destroy_module(m);
	g_vol_spot_table.clear();
	xr_delete(g_vol_spot_tex[0]);
	xr_delete(g_vol_spot_tex[1]);
	r5_release_state(g_vol_spot_state);
	//	Handle into the shared vertex-module pool, which its own shutdown drains first; only the
	//	dangling pointer is cleared here.
	g_vol_spot_vs = nullptr;
	r5_vol_slice_geom_destroy();

	r5_destroy_module(g_vol_spot_combine_ps);
	g_vol_spot_combine_table.clear();
	for (STextureList*& list : g_vol_spot_combine_tex)
		xr_delete(list);
	g_vol_spot_combine_noise = 0;
	r5_release_state(g_vol_spot_combine_state);
	//	Handle into the pool r5_adapter_vs_shutdown drains; Destroy calls r5_composite_shutdown BEFORE
	//	this, so the SVS is gone and only the dangling pointer is cleared.
	g_vol_spot_combine_vs = nullptr;
	//	Latches, not resources: cleared so a device rebuild stands the combine back up instead of
	//	inheriting the old device's verdict.
	g_vol_combine_ready = FALSE;
	g_vol_combine_failed = FALSE;
	//	The texture lists that held it are gone above, so this drops the last ref.
	g_vol_spot_lmap.destroy();
}

//	Retires the accum_volumetric_lv pass: modules, state, lists, table. Also the failure path of
//	vol_lv_init, so a half-built pass never lingers.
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

//	`position` is passed in because this is a file-static helper, not a CRenderTarget member, so the
//	owning target arrives as an argument like `scene`/`vol`/`lum`.
static BOOL r5_vol_combine_init(ref_rt& scene, ref_rt& vol, ref_rt (&lum)[2], ref_rt& position)
{
	if (g_vol_combine_ready)
		return TRUE;
	//	A hard failure latches so the compile is not retried every frame; a merely absent target does
	//	not, because Create may yet supply it.
	if (g_vol_combine_failed)
		return FALSE;
	if (!scene || !vol)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	auto build = [&scene, &vol, &lum, &position]() -> BOOL
	{
		//	The MOUNTED pair combine_volumetric.s names, reflected into one table: the vertex stage's
		//	s_tonemap and the pixel stage's s_vollight must share it (parse_vk merges the two stages'
		//	views of a name). The previous handle is passed back so a re-init recycles the pool slot.
		g_vol_spot_combine_vs = r5_corpus_vs("combine_1", "r5_combine_vol_spot_vs",
		                                     g_vol_spot_combine_table, g_vol_spot_combine_vs);
		if (!g_vol_spot_combine_vs)
			return FALSE;
		g_vol_spot_combine_ps = r5_pp_corpus_compile("combine_volumetric", g_vol_spot_combine_table,
		                                             "r5_combine_vol_spot");
		if (VK_NULL_HANDLE == g_vol_spot_combine_ps)
			return FALSE;
		//	The shared screen-space quad, ensured here (as g_final_geom is) because it only matters
		//	once the mounted VS that consumes it compiled.
		if (!r5_screen_geom_ensure())
			return FALSE;
		SimulatorStates combine_code;
		combine_code.set_RS(D3DRS_ZENABLE, FALSE);
		combine_code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		combine_code.set_RS(D3DRS_STENCILENABLE, FALSE);
		combine_code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		combine_code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		//	combine_volumetric.s: `blend (true,blend.one,blend.one)`.
		combine_code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		combine_code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
		combine_code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO);
		combine_code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
		//	combine_volumetric.s's dx10sampler("smp_nofilter"), bind-if-present: the stock body reads
		//	s_vollight through .Load alone, so DXC reflects no sampler and r5_pp_prog_samplers' "no bank
		//	sampler is a hard error" rule does not apply. A body that does sample gets the CLAMP/POINT
		//	recipe common_samplers.h names for that slot.
		if (const R_constant* smp = g_vol_spot_combine_table.get("smp_nofilter"))
			r5_set_sampler(combine_code, u32(smp->samp.index), D3DTEXF_POINT);
		g_vol_spot_combine_state = vkState::Create(combine_code);
		if (!g_vol_spot_combine_state)
			return FALSE;
		//	Two lists, one per exposure-pool parity, as volumetric_sun_init does.
		for (u32 parity = 0; parity < 2; ++parity)
		{
			auto cbind = [&parity](LPCSTR name, ref_rt& rt) -> BOOL
			{
				R_constant* C = g_vol_spot_combine_table.get(name);
				if (!C)
				{
					RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK vol combine: '%s' missing from reflection", name);
					return FALSE;
				}
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
				return TRUE;
			};
			//	s_vollight is combine_volumetric.ps's name for $user$generic2, which IS the accumulator
			//	(r2_RT_generic2).
			if (!cbind("s_vollight", vol))
				return FALSE;
			//	VERTEX-stage bind at combine_1.vs's native local t0: the reflected index carries
			//	R5_RST_VERTEX, which routes it to textures_vs[] and keeps it clear of s_vollight's
			//	pixel-stage t0 under the per-stage binding windows. It is the one source of the tonemap
			//	scale, bind-if-present: a missing pool leaves the engine stand-in and costs the exposure,
			//	not the frame.
			if (lum[parity] && !cbind("s_tonemap", lum[parity]))
				return FALSE;
			//	s_position, bind-if-present: combine_volumetric.ps's optional sky-discard read
			//	`s_position.Sample(...).z`. Absent, the transparent-black stand-in reads z = 0, so
			//	`_depth < 0.001` is true for EVERY pixel and the discard multiplier is always 1.0: sky
			//	pixels never drop out of the volumetric-fog additive term (the SURFACE colour is unaffected).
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
			//	noise_tex: the same corpus asset the final combine loads as s_noise_1 (g_final_noise_1),
			//	dithering the tonemapped result. Loaded once, cached, bound only if the compiled body
			//	declares the name; the file check decides WHICH texture lands there, never WHETHER the slot
			//	is bound, so a reflected slot never reaches vkDraw.cpp's "declared by the shader but the
			//	blender bound no texture there" report. The asset
			//	(gamedata\textures\shaders\noise\noise_tex.dds) is absent from this install's merged VFS
			//	(not a late-load race). R4 has the same gap: r3\combine_volumetric.ps is shared, and DX11
			//	resolves a missing corpus texture to its null-SRV stand-in, so the explicit black stand-in
			//	below reproduces that content.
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
						RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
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
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol combine: ready");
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

	//	The mounted pair, reflected into one table: the vertex stage's volume bounds and clip planes
	//	and the pixel stage's light constants are addressed by the same names from one call site.
	//	The previous handle is passed back so a re-init recycles the pool slot.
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
	//	The spot atlas variant: SMAP_size stays the configured atlas edge.
	g_vol_spot_ps_bucket[R5_VOL_ATLAS_PS] =
	    r5_pp_corpus_compile("accum_volumetric", g_vol_spot_table, "r5_vol_spot");
	if (VK_NULL_HANDLE == g_vol_spot_ps_bucket[R5_VOL_ATLAS_PS])
		return FALSE;
	if (!r5_vol_slice_geom_ensure())
		return FALSE;

	//	Depth TESTED but not written, additive, unculled: the slices are camera-facing quads drawn in
	//	arbitrary order, and a body that resolves occlusion by depth test alone needs the test live.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, TRUE);
	code.set_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
	//	Colour only: the accumulator's alpha belongs to whoever else writes it.
	code.set_RS(D3DRS_COLORWRITEENABLE,
	            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	//	Bank samplers by name, each at its own reflected slot. Which a body declares is the body's
	//	business (an override may reach the position target through a point sampler, the cookie
	//	through a tiling one, or neither).
	if (!r5_pp_prog_samplers(g_vol_spot_table, code, nullptr))
		return FALSE;
	if (const R_constant* J = g_vol_spot_table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The shadow comparison sampler is required: a body with no depth compare has no shadow term,
	//	and this pass is reached only for lights that cast one.
	const R_constant* smp_smap = g_vol_spot_table.get("smp_smap");
	if (!smp_smap)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK vol spot: 'smp_smap' missing from reflection");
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
	//	Bound only when the resolved body declares the name: a body that resolves occlusion by depth
	//	test alone never samples the position target, and one without a cookie term never samples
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
	//	The pass's fixed cookie, resolved through the texture registry so an override is honoured.
	if (!g_vol_spot_lmap)
		g_vol_spot_lmap.create("lights\\lights_spot01");
	bind_opt("s_lmap", g_vol_spot_lmap);
	//	Required: the shadow image the per-draw m_shadow matrix is built against. Its slot is kept
	//	because the draw site repoints it (spot map, or the map of the sub-volume being drawn).
	{
		R_constant* C = g_vol_spot_table.get("s_smap");
		if (!C)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK vol spot: 's_smap' missing from reflection");
			return FALSE;
		}
		g_vol_spot_smap_slot = u32(C->samp.index);
		g_vol_spot_tex[0]->push_back(std::make_pair(g_vol_spot_smap_slot, rt_spot_smap->pTexture));
		g_vol_spot_tex[1]->push_back(std::make_pair(g_vol_spot_smap_slot, rt_spot_smap->pTexture));
	}

	//	The cone needs the combine too, so it is stood up in the same call.
	if (!r5_vol_combine_init(rt_scene, rt_vol_spot, rt_LUM_pool, rt_Position))
		return FALSE;

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol spot: ready");
	return TRUE;
}

//	Sets up the accum_volumetric_lv pass (see g_vol_lv_table). Called lazily from phase_accumulate
//	the first frame pfx_volumetric_mode is 1, after vol_spot_init (it accumulates into the same
//	target and is combined by the same phase_volumetric_spot), and latched on failure like every
//	best-effort pass here: FALSE leaves the slice pass in charge.
//
//	R4 binds only s_position, s_smap and three samplers for this element and renders with no depth
//	test, no stencil, additive ONE/ONE, CULL_CW (the hull's back faces, so the march ends at the far
//	side of the volume when the scene is deeper than it).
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
		g_vol_lv_ps_bucket[R5_VOL_ATLAS_PS] =
		    r5_pp_corpus_compile("pfx_volumetric_light", g_vol_lv_table, "r5_vol_lv");
		if (VK_NULL_HANDLE == g_vol_lv_ps_bucket[R5_VOL_ATLAS_PS])
			return FALSE;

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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol lv: ready");
	return TRUE;
}

//	Ambient-occlusion statics. ssao_init compiles the mounted bodies, builds the persistent
//	STextureList and the vkState; it is called lazily from phase_ssao on the first frame that asks
//	for it and is idempotent. The jitter noise is generated procedurally, as R4 builds its jitter
//	textures at device creation.

static R_constant_table g_ssao_table;
static VkShaderModule g_ssao_ps = VK_NULL_HANDLE;
static vkState* g_ssao_state = nullptr;
//	One list per exposure-pool parity: the mounted vertex stage reads s_tonemap itself, so the
//	resource set differs between the two pool entries, and set_Textures rebinds on list POINTER
//	identity (mutating one list in place would leave the second parity sampling the first's
//	exposure). The HDAO arm declares no s_tonemap and fills [0] only.
static STextureList* g_ssao_tex[2] = {nullptr, nullptr};
//	The mounted vertex shader, with its own pool slot: the vertex reflection MUST land in this
//	pass's table, so no module is shared with another pass even when both compile the same file.
static SVS* g_ssao_vs = nullptr;
static BOOL g_ssao_jitter_ready = FALSE;
//	HDAO-ultra's compute variant: a compute pipeline and compute-stage reflection cannot share a
//	module, table or resource list with the pixel statics above, so it owns its own.
static VkShaderModule g_ssao_cs = VK_NULL_HANDLE;
static STextureList* g_ssao_cs_tex = nullptr;
static R_constant_table g_ssao_cs_table;

//	R4's depth-downsample element: one mounted vertex body and one mounted pixel body reflected
//	into a single table, with its own state and pool slot. Nothing is shared with the AO statics
//	above: a different element has a different reflection, and a shared table would give one pass
//	the other's register assignment.
static R_constant_table g_halfdepth_table;
static VkShaderModule g_halfdepth_ps = VK_NULL_HANDLE;
static SVS* g_halfdepth_vs = nullptr;
static vkState* g_halfdepth_state = nullptr;
//	One list per exposure-pool parity, for the reason the AO pass keeps two (the mounted vertex
//	stage reads the exposure texture itself).
static STextureList* g_halfdepth_tex[2] = {nullptr, nullptr};



//	Builds R4's noise table under R4's registry aliases, so a mounted body asking for any jitter
//	slot gets R4's content rather than a stand-in.
//	 - jitter 0 .. TEX_jitter_count-2: TEX_jitter square, R8G8B8A8_SNORM. One rejection-sampled set
//	   per TEXEL supplies one channel-pair quad to EVERY one of these textures at that texel, which
//	   decorrelates the slots instead of making them shifted copies.
//	 - jitter TEX_jitter_count-1: TEX_jitter square, R32G32B32A32_SFLOAT, (cos a, sin a, dist, 0)
//	   with the angle quantised into the current quality's direction count (the HBAO ray jitter).
//	 - jitterMipped: mip 0 identical to jitter 0, every further mip a POINT decimation of it (the
//	   consumer wants raw sample pairs at a coarser stride; averaging would destroy the separation
//	   the rejection sampler paid for).
//	Idempotent; a failure leaves the set unusable rather than partially registered.
BOOL r5_ssao_jitter_ensure()
{
	if (g_ssao_jitter_ready)
		return TRUE;

	const u32 size = TEX_jitter;
	const u32 texels = size * size;
	const u32 packed_count = TEX_jitter_count - 1;

	//	Rejection-sampled pairs, mutually separated in L1. The set is per-call and small: one
	//	spanning the whole texture cannot satisfy the separation bound at this density, so its
	//	rejection loop would never terminate. The attempt cap keeps a pathological RNG from
	//	spinning; an unseparated sample costs noise quality, never the frame.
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
						RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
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
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

	//	Direction count per quality level, which quantises the angle; levels past the highest
	//	tabulated one keep its count.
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

//	Compiles one stage of the mounted ssao pass with the engine's option/quality define set.
//
//	One deliberate deviation: the stock corpus implements this pass's quality define only up to its
//	highest pixel-path level, while the console can select a level beyond that for the compute AO
//	family, and a body that does not implement the requested level fails to compile. So the
//	requested level is tried first (an override that implements it must win), and only a failure
//	retries at the highest level the caller names as implementable. Nothing else in the define set
//	is touched.
static BOOL r5_ssao_corpus_stage(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                                 R_constant_table& table, VkShaderModule& out_module,
                                 VK_StageReflection& out_stage, u32 quality_cap)
{
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	//	A failed r5_corpus_shader_load leaves out_module null (it destroys a module that reflected
	//	badly), so the retry needs no cleanup.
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

	RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
	    "VK AO: %s%s does not implement SSAO_QUALITY %u - retrying at %u",
	    name, ext, clampr(ps_r_ssao, 0u, 9u), quality_cap);
	return r5_corpus_shader_load(name, ext, target, stage, defines, out_module, table, out_stage) ? TRUE : FALSE;
}

BOOL CRenderTarget::ssao_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;


	VK_StageReflection ps_stage;
	//	Mode 2: HDAO. Ultra is the only HDAO pass this renderer runs, as the only one the corpus
	//	exposes as an entry point. Below it the AO term is computed inside the scene composite from
	//	the same define set, so there is nothing to build here.
	if (m_ssao_mode == 2)
	{
		if (!m_ssao_ultra)
		{
			RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK AO: hdao below ultra needs no pass - the composite owns the term");
			return TRUE;
		}

		//	The PLAIN define set, not the quality-capping helper: this kernel exists only at the
		//	above-3 level, and lowering the quality define would compile the write-1.0 arm instead.
		xr_vector<std::pair<shared_str, shared_str>> defines;
		string_path variant;
		r5_build_shader_defines(defines, variant);

		VK_StageReflection cs_stage;
		if (!r5_corpus_shader_load("ssao_hdao", ".cs", "cs_5_0", RC_dest_compute, defines,
		                           g_ssao_cs, g_ssao_cs_table, cs_stage))
		{
			//	There is no raster arm under this mode (the mode-1 vertex and pixel bodies are
			//	compiled by the block below, which mode 2 never reaches), so losing the kernel costs
			//	the whole AO pass; claiming otherwise would send phase_ssao into a draw with no vertex
			//	module.
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK AO: mounted hdao compute unavailable - no AO pass this session");
			return FALSE;
		}

		//	The sampled G-buffer and the storage output are named by reflection, never by a guessed
		//	register. The two indices differ because a resource index carries its class; the VERIFY
		//	keeps a regression there from degrading silently into one overwritten slot.
		R_constant* Cpos = g_ssao_cs_table.get("s_position");
		R_constant* Cout = g_ssao_cs_table.get("g_ResultTexture");
		if (!Cpos || !Cout)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

		//	A mounted kernel gathers through the corpus point sampler, so the dispatch needs a state
		//	carrying it.
		SimulatorStates code;
		if (!r5_pp_prog_samplers(g_ssao_cs_table, code, "smp_nofilter"))
		{
			xr_delete(g_ssao_cs_tex);
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK AO: hdao-ultra sampler not reflected - no AO pass this session");
			return FALSE;
		}
		g_ssao_state = vkState::Create(code);

		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK AO: hdao ready (quality ultra, mounted compute)");
		return TRUE;
	}

	//	Mode 1: R4's ssao-calc element, mounted. R4 pairs the ssao-calc pixel body with the combine
	//	vertex body and feeds it R4's quad stream, so both stages are compiled from the VFS. Both
	//	reflect into ONE table: the vertex stage samples the exposure texture itself, and a merged
	//	table lets a single texture list carry both stages' bindings.
	if (!r5_ssao_jitter_ensure())
		return FALSE;

	//	The previous handle is passed back so a re-init recycles this pass's pool slot.
	g_ssao_vs = r5_corpus_vs("combine_1", "r5_ssao_vs", g_ssao_table, g_ssao_vs);
	if (!g_ssao_vs)
		return FALSE;

	if (!r5_ssao_corpus_stage("ssao_calc_nomsaa", ".ps", "ps_5_0", RC_dest_pixel, g_ssao_table,
	                          g_ssao_ps, ps_stage, 3))
		return FALSE;

	//	The shared screen-space quad stream, ensured here because it names the dynamic vertex buffer,
	//	which may not be up when the render targets are created.
	if (!r5_screen_geom_ensure())
		return FALSE;

	//	R4's element state: depth test and write off, no blend, no culling. R4's element also carries
	//	a stencil test, but its ssao phase binds NO depth-stencil attachment, so it can never apply;
	//	this pass binds none either, so no stencil recipe is recorded.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	Every shared-bank sampler the compiled body reflected, each at the filter/address semantics
	//	its NAME carries in the corpus. Which a body samples depends on the include closure the VFS
	//	resolved, so none is required individually, but a body that reflected no sampler at all would
	//	draw through pipeline defaults, a hard failure. smp_jitter MUST wrap: its texture tiles across
	//	the screen.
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
		//	smp_material wraps W and has its own helper: this loop sets U and V only, so leaving the
		//	name in the bank would drop the wrap R4's recorder sets.
		r5_prog_smp_material(g_ssao_table, code);
		if (!programmed && r5_table_declares_sampler(g_ssao_table))
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK AO: mounted ssao body reflected no known sampler");
			return FALSE;
		}
	}
	g_ssao_state = vkState::Create(code);
	if (!g_ssao_state)
		return FALSE;

	//	R4's resource map for this element, bound at reflected indices for names the compiled body
	//	kept. Every slot other than the G-buffer is bind-if-present: which a body reads depends on the
	//	include closure the VFS resolved, and a name this renderer cannot satisfy must cost that slot,
	//	never the pass.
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
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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
	//	The downsampled depth the sibling pass in this slot fills, bound when the option that creates
	//	it is on. When off, a body that reads the name lands on the unbound-slot stand-in, as R4 does
	//	in that configuration; logged once so it does not look like a missing feature.
	if (rt_half_depth)
		bind_both("s_half_depth", rt_half_depth->pTexture);
	else if (g_ssao_table.get("s_half_depth"))
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK AO: mounted ssao body reads s_half_depth but the opt-data option is "
		    "off - reads the stand-in, R4's own behaviour in this configuration");
	//	Exposure: the only slot that differs between the two lists, and a vertex-stage read. Missing
	//	metering leaves the pool's primed value instead of failing the pass.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		const R_constant* C = g_ssao_table.get("s_tonemap");
		if (C && rt_LUM_pool[parity])
			g_ssao_tex[parity]->push_back(
			    std::make_pair(u32(C->samp.index), rt_LUM_pool[parity]->pTexture));
	}

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK AO: ssao ready (mounted, quality %u)", ps_r_ssao);
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4'S LOCAL-LIGHT VOLUME CONTAINMENT.
//
//	R4 does not let a light hull's rasterisation decide which receivers a local light may shade: it
//	MARKS the contained ones in the stencil first (r4_rendertarget_accum_point.cpp / _accum_spot.cpp,
//	"similar to Carmack's reverse, but assumes convex, non intersecting objects"), then admits the
//	accumulate draw only where the mark survived. Without it a receiver the hull merely covers on
//	screen (the wall behind the volume, the floor in front, the sky) takes accumulator writes R4 rejects.
//
//	One marker value per accumulated VOLUME (a spot's cone, an unshadowed point's sphere, or one
//	OMNIPART face of a shadowed point, R4's unit of accumulation); no stencil clear is needed between
//	them because the second mask pass puts every pixel it does not own back to 0x01. Markers are always
//	ODD: bit 0 is the G-buffer's "this pixel is a surface" bit and the first mask pass compares through
//	mask 0x01 alone, so sky, which never carries bit 0, can never be marked.
//
//	R4 seeds dwLightMarkerID at 5 (reset_light_marker, r4_rendertarget.cpp), steps it by 2 per
//	increment_light_marker and wraps to the seed past 255 (127 under dx10_msaa). The SUN spends two
//	steps (in CRender::Render between render_sun_cascades and accum_direct_blend, and at the tail of
//	accum_direct_blend), both gated by bSUN, so R4's first local marker is 9 on a sun frame and 5
//	otherwise. R5_LIGHT_MARKER_FIRST is 7 unconditionally, equal to neither, which is fine: what must
//	hold is the ordering. Every issued value sits above R5_SUN_MARKER, so no local volume matches the
//	sun's. Markers do NOT only increase within a frame: r5_accum_mask_volume wraps the sequence to
//	R5_LIGHT_MARKER_FIRST once the range is spent, and r5_accum_marker_clear retires every marker in
//	the buffer before each wrap so a restarted value cannot match a live one. One step is consumed per
//	volume (R4 increments in accum_point/accum_spot too). Nothing may key off an absolute marker value.
//	The sequence lives on the render target (CRenderTarget::m_light_marker), being per-frame mutable
//	state of one target; every helper below takes it by reference.
enum { R5_LIGHT_MARKER_STEP = 2, R5_LIGHT_MARKER_MAX = 255,
       R5_LIGHT_MARKER_FIRST = R5_SUN_MARKER + R5_LIGHT_MARKER_STEP };

//	R4's reset_light_marker(true) and its element: blender_light_occq's element 2 over a
//	full-screen quad, zeroing every stencil bit but bit 0. Reached only when one frame's lights
//	have consumed the whole marker range; it retires every marker so the sequence can restart without
//	a stale value matching a later light's gate.
//
//	`light_rect` is the caller's per-light scissor, or null when unscissored. It must come OFF for
//	this draw and back on after: the clear retires markers across the WHOLE target, and every marker
//	outside the current light's rect is exactly what a clipped clear would leave behind. R4's
//	per-light scissor path is dead code, so its own clear is always full-screen.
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

//	R4's two-pass stencil mask for ONE light volume, returning the marker value the caller must
//	gate its accumulate draw with.
//
//	Both passes draw the SAME hull with colour off and the depth test on:
//	  back faces  - the hull's FAR surface. Where it fails the depth test the receiver lies in
//	                front of it, so is not behind the volume: zfail REPLACE writes this light's
//	                marker, and compare mask 0x01 admits only surfaces.
//	  front faces - the hull's NEAR surface. Where it fails the depth test the receiver lies in
//	                front of the volume: zfail REPLACE puts 0x01 back.
//	What still holds the marker is exactly the receivers BETWEEN the two hull surfaces, the ones
//	inside the volume along the view ray.
//
//	One marker per accumulated volume, as R4: a shadowed point light is six OMNIPART children in
//	R4's light package (xrRender/lights_render.cpp), each accumulated by its own accum_spot call,
//	and every accum_point / accum_spot ends in increment_light_marker. `light_rect` is forwarded
//	only to the marker reset, whose draw must escape the caller's scissor.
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
	//	accum_mask.vs transforms the hull and reads nothing else. The upload must follow the bind
	//	above: set_c resolves the name against the currently bound table.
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
	//	Cull and the stencil program are left as the second pass set them; the accumulate draw's own
	//	set_States reseeds both from its state block before r5_accum_draw_volume programs the gate.
	return marker;
}

//////////////////////////////////////////////////////////////////////////
//	Projects a view-space sphere onto the framebuffer and returns its pixel rect. FALSE means the
//	sphere cannot be bounded (the eye is inside it, or it crosses the near plane, where one tangent
//	falls behind the eye and the perspective divide stops bounding) and the caller must draw the
//	light fullscreen.
//	This replaces R4's stencil light volumes (the Carmack's-reverse mask pair accum_point wraps
//	around a sphere mesh) for the scissor: the accumulation shader already rejects out-of-range
//	fragments per pixel, so the rect only stops rasterising fragments it would reject. It must never
//	be SMALLER than the lit region (too large costs time, too small clips light off the pool).
static BOOL r5_light_scissor(const Fvector& cVS, float radius, u32 W, u32 H, Irect& out)
{
	if (cVS.square_magnitude() <= radius * radius)
		return FALSE; // the eye is inside the sphere: every pixel is a candidate
	if (cVS.z - radius <= VIEWPORT_NEAR)
		return FALSE; // the silhouette crosses the near plane

	//	One axis at a time. The silhouette's extremes are where the two tangent lines from the eye
	//	touch the sphere: the eye->centre vector rotated by +-asin(r/d) and scaled to the tangent
	//	length t. Both tangent points lie ON the sphere, whose nearest z cleared the near plane above,
	//	so neither divisor can vanish. Returns FALSE when this axis has no finite bound.
	auto axis = [radius](float c, float z, float scale, float& lo, float& hi)
	{
		const float t = _sqrt(c * c + z * z - radius * radius);
		//	The divisors are the tangent lines' z components and either can be zero: although the nearest
		//	z clears the near plane, as the light moves to the side |c| grows against z and one divisor
		//	passes through zero and changes sign (that tangent is parallel to the view axis and its
		//	silhouette edge runs to infinity in projection). Past the flip the interval is wrong, not
		//	merely swapped, so it would clamp to an empty rect and the caller would drop the light
		//	ENTIRELY (a campfire that switches off when the player turns far enough that it sits near
		//	the edge of view).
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
	//	An unbounded axis means "no useful bound", NOT "no pixels": the light still lights whatever is
	//	on screen. Fall back to no scissor, the conservative answer of the two early-outs above.
	if (!axis(cVS.x, cVS.z, Device.mProject._11, x0, x1))
		return FALSE;
	if (!axis(cVS.y, cVS.z, Device.mProject._22, y0, y1))
		return FALSE;

	//	NDC to framebuffer pixels. The scissor rect is framebuffer space with y down from the top edge
	//	(the negative-height viewport flips the rasteriser, not this), so the rect's TOP comes from the
	//	LARGER ndc y. Outward rounding keeps the bound conservative.
	const int px0 = iFloor((x0 * 0.5f + 0.5f) * float(W));
	const int px1 = iCeil((x1 * 0.5f + 0.5f) * float(W));
	const int py0 = iFloor((0.5f - y1 * 0.5f) * float(H));
	const int py1 = iCeil((0.5f - y0 * 0.5f) * float(H));

	//	Every side gets BOTH bounds, not one per side: a tangent's pixel coordinate can run off the
	//	screen on EITHER side. Near the sign flip in dena/denb (see axis()) the tangent is numerically
	//	unstable and a/b can spike to an arbitrary magnitude before the EPS_S guard trips. An unclamped
	//	x1 (or y1) would reach RCache.set_Scissor still spiked, survive the device-pixel rescale in
	//	vkDraw.cpp, and land at vkCmdSetScissor as an offset thousands of pixels outside the target
	//	(negative when the rescale overflows s32), a VUID-vkCmdSetScissor-x-00595 violation. Clamping
	//	every side to [0,W]/[0,H] is the same conservative answer as the early-outs above: a rect that
	//	saturates to the whole target is never smaller than the lit region.
	out.x1 = _max(_min(px0, int(W)), 0);
	out.x2 = _max(_min(px1, int(W)), 0);
	out.y1 = _max(_min(py0, int(H)), 0);
	out.y2 = _max(_min(py1, int(H)), 0);
	return TRUE;
}

//	R4's light::vis_prepare() occlusion test, ported to async Vulkan occlusion queries. Modes 1 and 2
//	issue queries and keep state identically; the mode-1 GATE lives in phase_accumulate /
//	smap_static_prefetch (CRender::light_occq_visible), which read this function's verdicts. This
//	function never consults the gate: a face the gate skips is still queried every frame (a hidden
//	face re-arms to frame + 1), the only way it can become visible again.
//
//	WHERE: CRender::render_gbuffer_geometry calls it after render_scene_particles_gbuffer() (the last
//	opaque scene draw) and before gbuffer_prehud_snapshot() and the HUD, so the hulls test against the whole world
//	and the weapon never occludes a light. It lives here because g_accum_mask, g_lv_geom,
//	r5_light_volume_xform and r5_accum_set_volume_xform are file-statics.
//
//	WHAT: for every face phase_accumulate would render a SHADOWED map for, draw the face's bounding
//	hull with the accum_mask.vs + dumb.ps pass (colour write 0, Z test on, Z write off, LESSEQUAL;
//	its own state block) between a Begin/End occlusion query. Results are harvested two frames later
//	by CRender::occq_apply_harvest.
//
//	ELIGIBILITY mirrors phase_accumulate, so a face that would not be rendered is never queried (a
//	would-hide count then means 'would hide AFTER the other culls'), with the same rejects in the
//	same order: active; POINT or SPOT; shadowed as the point/spot branches decide it (m_*_smap_ok &&
//	is_shadowing(), which already contains the LOD admission gate); light_visible_from_sectors; fog
//	distance from the registration sphere (fail closed without an environment); behind-camera z; the
//	off-screen scissor rect; and for point faces point_face_camera_culled under the same
//	non-volumetric / non-HUD conditions.
//	Exempt (always visible, never queried): HUD-mode lights (their position is in HUD space until the
//	accumulate bracket's hud_to_world_apply, so they are skipped before ANY position-dependent test),
//	lights whose owner cleared get_occq_mode() (R4's flags.bOccq), the player torch, and volumetric
//	lights (their cone pass samples the face maps, so a gate must never hide them). set_volumetric
//	forces EVERY light volumetric when ps_ssfx_volumetric.x > 0 (r5.h), leaving nothing eligible.
//
//	SCHEDULE and STATE are R4's, per face: a face tests when Device.dwFrame >= frame2test. The
//	camera-inside rule is light::vis_prepare's (distance to the registration sphere <= R*1.01 +
//	safe_area + R*0.1, safe_area as computed in that function): such a face is visible, not queried,
//	re-checked in 1..3 frames. The sphere is the face sphere for point faces and the cone's enclosing
//	sphere for spots (r5_light_spatial_sphere). Spot + shadow + volumetric would draw stencil-off in
//	R4; volumetric is exempt here so that case never reaches a draw. Stencil is otherwise R4's
//	LESSEQUAL 0x01 0xff 0x00, cull CCW (camera outside the volume by construction). A face is re-armed
//	at issue time so the 2-frame latency does not re-query it: visible faces wait 3 frames (the
//	harvest overwrites it with R4's 10..20), a face with a hidden streak is re-tested every frame.
//
//	STALENESS: a not-visible face with no result for more than R5_OCCQ_STALE_FRAMES frames is reset
//	to visible and may test at once: its hull was off-screen or culled and never re-queried, so the
//	old verdict is untrustworthy. Done for every shadowed active face before any cull can skip it.
//
//	FAIL OPEN: no pool / no frame / slot full (R5_OCCQ_NONE) = no query. A hull draw PrepareDrawVK
//	refused (DrawStatsVK.draws did not move) reads 0 samples for a draw that never happened, so its
//	query is cancelled (HWVK.OccqCancel) and harvests as Invalid, leaving the face's state untouched.
//
//	BINDING: the four G-buffer colour targets plus rt_Depth are re-applied before the first hull draw
//	(VK_RenderScope::Set early-outs on an identical set, so it is free while the scope is open;
//	vk_submit_dispatch from the fluid sim can have closed it and invalidated RCache's RT cache, which
//	this reopens with LOAD). Bound lazily: frames with nothing to query touch no render state.
void CRenderTarget::phase_occq()
{
	//	SVP/scope frames never issue or flip state (the caller already skips them; restated so the
	//	function is safe on its own). m_accum_ready: accum_init, which builds g_accum_mask and the hull
	//	buffers, runs lazily inside phase_accumulate AFTER this, so until it has run every light stays visible.
	if (!RImplementation.o.light_occq || !Valid() || !m_accum_ready || RImplementation.m_svp_frame)
		return;
	R5VolumeXformScope restore_world;
	if (!HWVK.OccqAvailable() || !FrameLoopVK.m_frame_valid)
		return;
	const VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd || !rt_Depth || !rt_Position || !rt_Color || !rt_Heat || !rt_MotionVectors)
		return;

	const u32 frame = Device.dwFrame;
	//	One overflow line per call: every remaining face of a full slot would repeat it.
	bool warned_overflow = false;
	const CEnvDescriptorMixer* fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;

	//	light::vis_prepare's safe_area.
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
	//	Diagnostics (-dxdebug only, CRender::occq_log_harvest): the first hull's draw state. Pure
	//	reads of CPU state; nothing below changes a draw or a decision.
	const bool occq_dbg = RenderDebug::Enabled();

	for (CLight_R5* L : RImplementation.v_all_lights)
	{
		if (!L->get_active())
			continue;
		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;
		//	HUD lights: position still in HUD space here. R4 also keeps them visible unconditionally.
		//	No counter: nothing of theirs is tested.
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
			//	light::vis_prepare's camera-inside rule.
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
				//	The scope normally still holds the G-buffer set and this is a no-op re-bind. If a
				//	dispatch closed it, RCache's RT cache was invalidated; the explicit invalidate here
				//	makes the reopen unconditional even if that stops being true.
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
					//	First-hull draw state: is the depth the hulls test the scene's own, when was it
					//	last cleared, and what viewport/scissor the hull draws see.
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
			{
				//	Slot full (frame validity and the pool were checked at entry): no information, fail open.
				if (occq_debug && !warned_overflow && 0 == frame % 40)
				{
					warned_overflow = true;
					Msg(" RENDER [Warning]: Too many occlusion queries were issued(>%u)!!!", R5_OCCQ_PER_SLOT);
				}
				continue;
			}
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
			HWVK.OccqEnd(cmd, idx);
			if (DrawStatsVK.draws == draws0)
				HWVK.OccqCancel(idx); // PrepareDrawVK refused the draw: 0 samples would be a lie
			RImplementation.occq_record(idx, L, f);
			//	Re-arm now so the harvest latency does not re-query this face meanwhile.
			st.frame2test = (st.visible && 0 == st.inv_streak) ? frame + 3 : frame + 1;
		}
	}
}

//	One row per spot light rendered this frame, up to R5_SPOT_SMAP_CENSUS_ROWS: the per-light
//	CPU/ring/caster breakdown. It bounds this diagnostic table, NOT rendering: a 9th and later shadowing
//	spot in one frame still renders and accumulates fully, just without a CPU/ring breakdown row.
//	Row index is the 0-based render-order ordinal (census_slot = n_smap_rendered before its increment).
//	The GPU row is per pack: VK_SpotSmapSlotName keys it by the pack ordinal, and its table cap is 8 too.
static constexpr u32 R5_SPOT_SMAP_CENSUS_ROWS = 8;
struct R5_SpotSmapSlotCensus
{
	u64 cpu_ticks = 0;
	u64 ring_bytes = 0;
	u32 pack = 0, tile_x = 0, tile_y = 0, tile_size = 0;
	u32 static_considered = 0, static_draws = 0, static_ssa_rejected = 0;
	u32 dynamic_considered = 0, dynamic_draws = 0;
	BOOL detail_ran = FALSE;
};

//	phase_accumulate's per-frame state: the counters, census tallies and cached
//	values the per-light routines below share. Filled by r5_accum_frame_begin and
//	read back by the stats feed and the periodic census log at the end of the phase.
struct R5AccumFrame
{
	Fmatrix inv_view;
	//	n_behind is the coarse z-reject that predates the scissor bound; n_offscreen is the bound's
	//	own empty-rect skip. They are reported separately so a missing-light report is
	//	attributable to one mechanism. R4's per-light occlusion-query visibility test
	//	(light::vis_prepare()/vis_update(), xrRender/light_vis.cpp) is not a reject counted here:
	//	its port is phase_occq plus the occlusion-query gate in the light loop
	//	(CRender::light_occq_visible), with its own census (g_occq_*). Where R4 runs it, it is
	//	redundant with the per-pixel att<=0 reject the point/spot accumulation shaders carry (see
	//	CLight_R5::m_hom, r5.h, for the chain, and why the bleed-through-walls fix is R4's
	//	sector-limited shadow-map content gather, light::export_ in lights_render.cpp).
	u32 n_point = 0, n_spot = 0, n_shadowing = 0, n_behind = 0, n_bounded = 0, n_offscreen = 0;
	CFrustum point_cull_cam;
	//	Debug tracking inside the light loop.
	float dbg_widest_range = 0.f, dbg_widest_cone = 0.f;
	float dbg_nearest_dist = 1e9f, dbg_nearest_range = 0.f, dbg_nearest_cone = 0.f;
	BOOL dbg_widest_spot = FALSE, dbg_nearest_spot = FALSE;
	//	Per-light spot shadow census: how many shadowing spots got a fresh depth pass this frame.
	//	Every spot that survives the n_behind/n_offscreen culls renders, so n_smap_rendered is the
	//	spot-only share of n_shadowing; the only way a shadowing spot skips a render is
	//	!m_spot_smap_ok, a whole-subsystem init failure reported at startup.
	u32 n_smap_rendered = 0, n_smap_considered = 0, n_smap_draws = 0;
	//	Spot atlas packing: shadowing spots that took a tile, the packs they needed, and the summed
	//	tile area (fill = tile texels / (packs * atlas^2)).
	u32 n_spot_atlas_lights = 0, n_spot_packs = 0;
	u64 n_spot_tile_texels = 0;
	//	Admission: shadow-requesting lights (spot lights whole, point lights per face) dropped
	//	outright on a confirmed zero-caster capture (see render_spot_smap/render_point_smap's
	//	admission comment for the R4 derivation). There is no "degraded to unshadowed"
	//	counterpart: a required local map's production never self-truncates, and an allocation
	//	failure during one is a Debug.do_exit.
	u32 n_dropped_zero_caster = 0;
	//	Split of the above: n_dropped_zero_caster counts point lights per face (a point light with
	//	a dark face is still accumulated and counted in n_point), so it cannot reconcile n_shadowing
	//	against n_point + n_spot. These count whole lights.
	u32 n_spot_dropped_no_casters = 0, n_spot_dropped_occluded = 0;
	//	Point shadow census for the plots: lights with a captured face, and captured faces.
	u32 n_point_smap_lights = 0, n_point_smap_faces = 0;
	//	Lights the full admission drop below (r__dsgraph_render.cpp's gate, ported) removed from
	//	the frame entirely: a different count from n_shadowing.
	u32 n_lod_dropped = 0;
	//	Per-light census, -dxdebug only, one burst per 5 s: names WHICH lights rendered this frame
	//	(the aggregate cannot single out the torch from a wall lamp). The pointer is the identity
	//	key; position tells a stationary lamp from the moving headlamp across bursts.
	bool rank_census = false;
	R5_SpotSmapSlotCensus spot_smap_census[R5_SPOT_SMAP_CENSUS_ROWS] = {};
	//	Spot lights that drew a volumetric cone this frame (needs 'shadowed', the prerequisite of
	//	the shadow census above, and CLight_R5::get_volumetric).
	u32 n_vol_spot = 0;
	//	Subset of n_vol_spot incremented only inside the shadowed-cone draw branch (is_spot &&
	//	shadowed), never in the gate-passed fallthrough n_vol_spot also counts, so it can be
	//	subtracted from n_vol_spot for a degraded count.
	u32 n_vol_spot_shadowed_draws = 0;
	//	Breakdown of the volumetric-cone gate (L->is_shadowing() && m_vol_spot_ready &&
	//	L->get_volumetric() && ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS)): n_vol_spot alone
	//	says how many cones drew, not which term dropped the rest.
	u32 n_vol_considered = 0, n_vol_shadowed = 0, n_vol_capable = 0;
	//	Point-volumetric shadow parity, shaped like the spot counters but without a pre-draw
	//	'shadowed' gate term (neither light type's cone draw gate reads 'shadowed') and with a
	//	post-draw sample term: n_vol_point_shadowed counts cones whose per-face point shadow maps
	//	(rt_point_smap[6]) drove the march's spot_shadow() term, not the unshadowed fallback.
	u32 n_vol_point = 0, n_vol_point_considered = 0, n_vol_point_capable = 0, n_vol_point_shadowed = 0;
	//	Colour-clear consumptions so far this frame. The accumulator and volumetric clears are
	//	already consumed; the light loop must add ZERO. Any additional clear means a clear armed
	//	elsewhere was consumed by a scope reopened inside the loop, discarding every light
	//	accumulated so far, which the light counters (draws issued, not retained) cannot show.
	u32 clears_before_loop = 0;
	//	Light draws that landed somewhere other than rt_Accumulator (checked at the surface
	//	Render() call).
	u32 n_wrong_rt = 0;
	//	Reflected/GI samples drawn this frame: R4's census has no direct counterpart, so a
	//	separate counter with its own line.
	u32 n_gi_reflected = 0;
	//	R4's fog-distance reject (Light_DB.cpp add_light): a light beyond the environment's fog
	//	distance never reaches export_() on R4 and never accumulates. Not folded into
	//	n_lod_dropped: a different gate and reason.
	u32 n_fog_rejected = 0;
	//	Null env alone, separate from n_fog_rejected: exposes the null-env path for a future
	//	fail-open/fail-closed decision without changing the current fail-closed policy (every light
	//	is rejected in r5_accum_admit_light when fog_env is null).
	u32 n_fog_env_null = 0;
	//	Squared, in the units of the compare in r5_accum_admit_light; -1 when the gate saw no
	//	candidate, so the census prints n/a instead of a false 0 m.
	float f_fog_farthest_sq = -1.f;
	//	Lights that REACHED the fog compare, so a zero drop is read against a real denominator.
	u32 n_fog_candidates = 0;
	//	R4 reads CurrentEnv unguarded in that gate and would crash without one; R5 fails CLOSED
	//	(as UpdateStaticLightFeed's identical guard does): no environment means this gate rejects
	//	every light this frame, never admits every distance.
	const CEnvDescriptorMixer* fog_env = nullptr;
	//	R4's other admission-line term (the sector-visibility half beside the get_LOD() gate in
	//	r5_accum_admit_light), counted apart from n_lod_dropped and n_fog_rejected: a different
	//	R4 rejection reason.
	u32 n_sector_rejected = 0;
	//	Population that reached and PASSED the sector gate, so a zero rejection count is read
	//	against a real denominator (as n_fog_candidates).
	u32 n_sector_admitted = 0;
};

//	One local light's state across the per-light routines of phase_accumulate:
//	the view-space placement and screen bound from accum_light_bounds, the
//	shadow outcome the spot/point routines hand to the GI and volumetric steps.
struct R5AccumLight
{
	Fvector posVS;
	float invRangeSq;
	Irect rect{};
	BOOL have_rect = FALSE;
	BOOL is_spot = FALSE;
	//	Hoisted out of the is_spot block so they outlive it: the volumetric draw after the common
	//	Render() call at the bottom of the loop needs shadowed/light_vp/cos_half/cone_inv for
	//	exactly the light the surface pass just used, not re-derived.
	BOOL shadowed = FALSE;
	//	Which of the sites that write `shadowed` produced this frame's value, for the flip record.
	//	A string literal set where the decision is made, never re-derived at the record: when every
	//	gate input is identical across a flip, the site is all that can explain it. Ungated (one
	//	pointer store per light); gating on RenderDebug::Enabled() would make the first record after
	//	a console toggle report a stale site.
	LPCSTR shadowed_site = "gate_not_entered";
	//	R4 bForward_Shadows for this spot (render_spot_smap's out_transluent, r5.h): selects
	//	SE_L_TRANSLUENT at the accumulate pass pick.
	BOOL spot_transluent = FALSE;
	//	Spot atlas plan: a shadowing spot that passed the occlusion gate takes a tile (size from
	//	r5_compute_smap_size, position from the packer) in pack `pack`. smap_any_casters is the
	//	admission signal render_spot_smap reports.
	BOOL atlas_candidate = FALSE;
	BOOL smap_any_casters = FALSE;
	R5SmapRect tile;
	u32 pack = ~0u;
	//	Identity, not uninitialized: the unshadowed-no-cookie path never overwrites this but still
	//	uploads it, and the shader gates every read on its own shadow/cookie enables, so the value
	//	is never consumed there. Uploading uninitialized stack bytes would be UB and put garbage
	//	floats in the constant ring.
	Fmatrix light_vp = Fidentity;
	//	The point branch issues its OWN per-face draw for every rendered face, with its own
	//	per-draw rt_Accumulator landing check. This flag tells the shared check after the if/else to
	//	skip itself when that loop already ran one per face.
	BOOL point_faces_checked = FALSE;
	//	Point-volumetric-shadow parity: hoisted out of the point branch like shadowed/light_vp
	//	above, since the shared volumetric draw after the branch needs this SAME light's per-face
	//	point shadow state (which faces rendered this frame, and their build_point_xform matrices)
	//	to shadow its cone, not a zeroed default.
	BOOL point_shadow_active = FALSE;
	Fmatrix face_xform[6];
	BOOL face_rendered[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
	//	Admission: the per-face analogue of the spot admission. R4 admits each OMNIPART sub-light
	//	independently (see render_point_smap). face_admitted FALSE drops this face's draw entirely
	//	(confirmed zero caster, non-volumetric: its wedge goes dark this frame, as R4). There is no
	//	degraded/truncated counterpart: a face's map never self-truncates, and an allocation
	//	failure during its production is a Debug.do_exit (render_point_smap), not a state this
	//	loop observes.
	BOOL face_admitted[6] = {TRUE, TRUE, TRUE, TRUE, TRUE, TRUE};
	//	R4 bForward_Shadows for this face (render_point_smap's out_transluent, r5.h): selects
	//	SE_L_TRANSLUENT at the per-face accumulate draw instead of SE_L_NORMAL/FULLSIZE.
	BOOL face_transluent[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
	//	Set for each face that actually ISSUED its wedge draw. R4 fires render_indirect once per
	//	child it accumulates and never for a dropped child, so this (not face_rendered, which only
	//	says the capture ran) is the per-face GI draw list.
	BOOL face_accumulated[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
	bool point_any_face = false;
	//	Faces the camera cull skipped (never submitted to render_point_smap, so face_rendered stays
	//	FALSE) and the whole-light verdict. Kept apart from failed faces (render_point_smap returned
	//	rendered == FALSE) because the two mean opposite things for the degrade guard.
	BOOL face_cam_culled[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
	BOOL point_light_all_culled = FALSE;
};

//	Per-frame setup of phase_accumulate's light loop: the camera-derived values the per-light
//	routines read, and the frame-scoped counters other translation units own.
static void r5_accum_frame_begin(R5AccumFrame& af)
{
	//	Device.mView/mProject read here are the bytes R4 reads at its accum entry (accum_spot /
	//	accum_point / accum_reflected, `RCache.set_xform_view(Device.mView)`): both renderers read them
	//	after CCameraManager::ApplyDevice and device.cpp's once-per-frame Matrices block, and nothing
	//	writes Device.mView again during the frame's render phases. There is no camera-frame split between
	//	scene and lights. Per-light view-space transforms (posVS/dirVS) use Device.mView directly; the
	//	spot/point cookie and shadow projection (build_spot_xform) comes from the LIGHT's live
	//	position/direction, never Device.mView, as R4's always-current unshadowed arm does.
	//	c_proj/m_inv_view are TABLE-RELATIVE constants: RCache.set_c(LPCSTR,...) resolves the name
	//	against whichever ctable is CURRENTLY BOUND and otherwise no-ops or writes a foreign table.
	//	No accumulation table is bound yet here, so an upload would stage into whatever table the
	//	previous frame's last r5_set_pass left bound. r5_set_accum_recon_constants uploads both from
	//	the local computed below, after each of the loop's own r5_set_pass calls (as R4:
	//	RCache.set_Element binds the table first, per-light constants follow). Device.mView does not
	//	change across the loop, so one inverse is correct for every light.
	af.inv_view.invert(Device.mView);
	//	Camera frustum the six-face loop tests each point-light face's wedge box against
	//	(CRender::point_face_camera_culled). Built from the current frame's Device.mFullTransform (the
	//	matrix r5_accum_set_volume_xform projects every wedge hull with), not the once-per-frame
	//	ViewBase, with LRTB + far and NO near plane so a light straddling or behind the camera never pops.
	af.point_cull_cam.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);
	//	There is no ranking or single-owner pre-pass for the shadow maps: every shadowing spot and
	//	point light gets its own fresh render this frame (spots into tiles of the rt_spot_smap atlas,
	//	points into rt_point_smap[6] reused serially per light), so there is nothing to rank, grant or
	//	evict. The collect pass's n_behind/n_offscreen culls gate every light before it reaches the
	//	shadow render.
	static u32 rank_census_logged = 0;
	af.rank_census = RenderDebug::Enabled() && RenderDebug::Throttled(rank_census_logged, 5000);
	af.clears_before_loop = RenderScopeVK.ColorClearOpens();
	af.fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;
	//	The five-branch census (r5_sectors.cpp) is frame-scoped like the counters above but lives in
	//	another translation unit, so it is reset here explicitly.
	g_sector_admission_trivial = 0;
	g_sector_admission_seed_unresolved = 0;
	g_sector_admission_walk_empty = 0;
	g_sector_admission_visible = 0;
	g_sector_admission_not_visible = 0;
}

//	The light-admission gates ahead of any per-light work: R4's progressive-LOD drop, its
//	sector-visibility term and its fog-distance reject. false drops the light.
static bool r5_accum_admit_light(R5AccumFrame& af, CLight_R5* L)
{
	//	R4's admission gate (r__dsgraph_render.cpp, `L->get_LOD() > ps_r2_shadow_lod_min &&
	//	L->has_light_visible_from_sectors(*this)`) drops a rejected light from RImplementation.Lights
	//	ENTIRELY, before it is classified shadowed/unshadowed: it casts no shadow AND adds no
	//	unshadowed light (see is_shadowing() in r5.h). This block is the get_LOD() half; the
	//	sector half is CRender::light_visible_from_sectors below, counted separately.
	//	get_LOD() returns 1.f for a non-shadow-casting light (r5.h, as R4's light::get_LOD) and
	//	ps_r2_shadow_lod_min is in [0,1] (default 0.02), so this test can only reject a light with its
	//	own shadow flag set, as R4. It reads get_shadow(), not is_shadowing(): is_shadowing() also
	//	folds g_r5_noshadows, but R4's -noshadows/-r4_dev suppression clears flags.bShadow at LOAD
	//	time, making get_LOD() return 1 for every light, so this gate is a no-op under -noshadows
	//	too. Folding g_r5_noshadows into the term keeps that no-op instead of dropping lights R4 would not.
	if (L->get_shadow() && !g_r5_noshadows && L->get_LOD() <= ps_r2_shadow_lod_min)
	{
		++af.n_lod_dropped;
		return false;
	}

	//	R4's has_light_visible_from_sectors half of the same admission line, ported as
	//	CRender::light_visible_from_sectors (r5_sectors.cpp; see its fail-open rules).
	if (!RImplementation.light_visible_from_sectors(L))
	{
		++af.n_sector_rejected;
		return false;
	}
	++af.n_sector_admitted;

	//	R4's fog-distance reject (Light_DB.cpp add_light), metered from this light's registration-
	//	sphere centre as that gate is: a cone's enclosing sphere can sit a whole radius down the beam
	//	from the light, so metering from the raw position rejects a spot dozens of metres too early
	//	or too late.
	if (!af.fog_env)
	{
		++af.n_fog_rejected;
		++af.n_fog_env_null;
		return false;
	}
	{
		Fvector fog_sphere_P;
		float fog_sphere_R;
		L->registration_sphere(fog_sphere_P, fog_sphere_R);
		const float fog_dist_sq = Device.vCameraPosition.distance_to_sqr(fog_sphere_P);
		++af.n_fog_candidates;
		//	Farthest candidate the gate SAW, admitted or not, so a zero rejection count can be told
		//	apart from a gate that never fires (a farthest light well inside fog_distance proves
		//	nothing about the comparison).
		if (fog_dist_sq > af.f_fog_farthest_sq)
			af.f_fog_farthest_sq = fog_dist_sq;
		if (fog_dist_sq > _sqr(af.fog_env->fog_distance))
		{
			++af.n_fog_rejected;
			return false;
		}
	}
	return true;
}

//	View-space placement of one light and its screen bound: the coarse behind-camera
//	reject and the scissor rect. false drops the light (counted in af).
bool CRenderTarget::accum_light_bounds(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	//	Transform position and direction into view space, exactly
	//	as R4 does in accum_point (r4_rendertarget_accum_point.cpp)
	//	and accum_spot. The shader works in view-space coordinates.
	Device.mView.transform_tiny(al.posVS, L->get_position());
	const float effectiveRange = L->get_range() * 0.95f;
	al.invRangeSq = 1.f / (effectiveRange * effectiveRange);

	//	Widest and nearest light of the frame, for the census. A light that floods the screen has an
	//	enormous range (att = saturate(1 - distSq*invRangeSq) never falls off) or, for a spot, a cone
	//	wide enough that cone_falloff saturates; the counters only say a light was DRAWN. Tracked here
	//	because both values are in hand before any reject runs.
	if (effectiveRange > af.dbg_widest_range)
	{
		af.dbg_widest_range = effectiveRange;
		af.dbg_widest_spot = (al.is_spot);
		af.dbg_widest_cone = L->get_cone();
	}
	//	The torch rides the camera, so 'nearest' finds it without identifying it.
	const float dbg_d = al.posVS.magnitude();
	if (dbg_d < af.dbg_nearest_dist)
	{
		af.dbg_nearest_dist = dbg_d;
		af.dbg_nearest_range = effectiveRange;
		af.dbg_nearest_spot = (al.is_spot);
		af.dbg_nearest_cone = L->get_cone();
	}

	//	Is the light sphere visible at all? If its centre is behind the camera and farther than its
	//	radius, no pixel is lit. A coarse reject (the shader still range-checks every fragment) that
	//	catches most offscreen lights cheaply; R5 has no equivalent of R4's dsgraph Bounds check (r4.h).
	if (al.posVS.z + effectiveRange < 0.f)
	{
		++af.n_behind;
		return false;
	}

	//	Bound the draw to the light's screen rect. R4 gets this from a stencil volume; here one
	//	dynamic-state call gives the same saving (the scissor is dynamic on every pipeline). An empty
	//	rect means the sphere projected to nothing on screen: the fine half of the coarse z-reject.
	//	`rect` is zero-initialised and `have_rect` records whether r5_light_scissor populated it: it
	//	leaves `rect` unwritten on its early returns (eye inside the sphere, silhouette crossing the
	//	near plane, an unbounded axis). Downstream reads (the smap-walk and vol-spot RT restores)
	//	must test have_rect, not the rect's fields, which on an unwritten rect hold stale stack
	//	memory that decodes as plausible small floats; whether it happened to pass would decide if
	//	the next draw got vkCmdSetScissor'd with float bits reinterpreted as a device-pixel rect.
	//	The headlamp (get_is_playerlight()) is usually closest to the eye and so the likeliest to
	//	take the eye-inside-sphere early-out, making the symptom state-dependent.
	al.have_rect = r5_light_scissor(al.posVS, effectiveRange, m_width, m_height, al.rect);
	if (al.have_rect)
	{
		if (al.rect.x2 <= al.rect.x1 || al.rect.y2 <= al.rect.y1)
		{
			++af.n_offscreen;
			return false;
		}
		RCache.set_Scissor(&al.rect, "r5_light_scissor");
		++af.n_bounded;
	}
	else
		RCache.set_Scissor(nullptr, "r5_light_scissor(none)");
	return true;
}

//	Collect-pass half of a spot light's shadow: whether it takes an atlas tile, the occlusion gate
//	and the tile size. false drops the light for this frame. Runs exactly once per light per
//	frame, because r5_compute_smap_size carries R4's size hysteresis on the light.
bool CRenderTarget::accum_spot_plan(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	//	Every shadowing spot renders (no slot-ranking gate), so the torch, the only light with
	//	get_volumetric(), can never lose its slot and have its volumetric beam appear and vanish
	//	with what else is in view.
	if (L->is_shadowing() && !rt_spot_smap)
		Debug.do_exit("VK: required spot shadow map is unavailable.");
	al.atlas_candidate = (m_spot_smap_ok && L->is_shadowing()) ? TRUE : FALSE;
	if (!al.atlas_candidate)
		return true;
	//	Occlusion gate: a shadowed spot whose stored occlusion verdict is not visible renders neither
	//	its shadow map nor its accumulation, the same drop as the zero-caster admission below, one
	//	step earlier so no caster walk is spent. Reached only for non-volumetric lights
	//	(light_occq_visible exempts volumetric, HUD and torch lights), so the volumetric cone that
	//	follows can never be skipped by it. phase_occq still queries this spot next frame, which is
	//	how it un-hides.
	if (!RImplementation.light_occq_visible(L, 0))
	{
		++af.n_spot_dropped_occluded;
		return false;
	}
	//	R4's optimize_smap_size reads the light's spatial sphere, which for a spot is the cone's
	//	minimal enclosing sphere (spatial_move's SPOT arm), not its position/range.
	Fvector reg_P;
	float reg_R;
	L->registration_sphere(reg_P, reg_R);
	al.tile.size = r5_compute_smap_size(L, reg_P, reg_R, L->get_direction(), L->get_cone(), 0);
	return true;
}

//	Depth pass of one planned spot light into its atlas tile. Runs between phase_spot_atlas_begin
//	and the pack's accumulator restore; it sets al.shadowed, light_vp, spot_transluent and the
//	caster-admission signal the accumulate step reads.
void CRenderTarget::accum_spot_shadow_render(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	u32 c = 0, d = 0;
	BOOL any_casters = FALSE, transluent = FALSE;
	//	This light's render-order ordinal, 0-based, captured BEFORE n_smap_rendered's increment:
	//	the key of every per-light number here. All -vkdebug-gated, so a release frame pays none of
	//	it (not even the QPC/ring reads).
	const u32 census_slot = af.n_smap_rendered;
	u64 census_t0 = 0, census_ring0 = 0;
	if (RenderDebug::Enabled())
	{
		census_t0 = CPU::QPC();
		census_ring0 = u64(ConstantRingVK.cursor);
	}
	RImplementation.render_spot_smap(L, al.tile, al.light_vp, c, d, any_casters, transluent);
	al.spot_transluent = transluent;
	al.smap_any_casters = any_casters;
	af.n_smap_considered += c;
	af.n_smap_draws += d;
	al.shadowed = TRUE;
	al.shadowed_site = "smap_rendered";
	++af.n_smap_rendered;
	if (af.rank_census)
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK spot rank: L=%p pos=(%.1f,%.1f,%.1f) vol=%d RENDERED (uncapped)",
		    L, VPUSH(L->get_position()), L->get_volumetric() ? 1 : 0);

	//	This slot's row. The static/dynamic/detail figures come from the g_spot_smap_* externs, which
	//	render_spot_smap resets and refills every call, so they are THIS light's breakdown, not a
	//	running total.
	if (RenderDebug::Enabled() && census_slot < R5_SPOT_SMAP_CENSUS_ROWS)
	{
		R5_SpotSmapSlotCensus& census = af.spot_smap_census[census_slot];
		census.cpu_ticks = CPU::QPC() - census_t0;
		census.ring_bytes = u64(ConstantRingVK.cursor) - census_ring0;
		census.pack = al.pack;
		census.tile_x = al.tile.x;
		census.tile_y = al.tile.y;
		census.tile_size = al.tile.size;
		census.static_considered = g_spot_smap_static_considered;
		census.static_draws = g_spot_smap_static_draws;
		census.static_ssa_rejected = g_spot_smap_static_ssa_rejected;
		census.dynamic_considered = g_spot_smap_dynamic_considered;
		census.dynamic_draws = g_spot_smap_dynamic_draws;
		census.detail_ran = g_spot_smap_detail_ran ? TRUE : FALSE;
	}
}

//	Admission, as R4 (xrRender/lights_render.cpp; see render_spot_smap): a shadowed light
//	whose capture (static OR dynamic, grass/detail excluded, since R4 decides admission
//	BEFORE its grass draw) came back genuinely empty is never pushed into L_spot_s, never
//	reaches accum_spot() that frame, and is dropped rather than accumulated unshadowed. The
//	volumetric exception is R4's else-if: a volumetric light still joins L_spot_s (and
//	marches its cone) with zero casters, so it falls through to the normal shadowed path
//	with its empty (cleared-to-far) tile. render_spot_smap's map never self-truncates, so
//	`shadowed` already reflects a complete capture when this gate runs. false drops the light.
static bool r5_spot_shadow_admit(R5AccumFrame& af, const R5AccumLight& al, CLight_R5* L)
{
	if (!al.smap_any_casters && !L->get_volumetric())
	{
		++af.n_dropped_zero_caster;
		++af.n_spot_dropped_no_casters;
		return false;
	}
	return true;
}

//	Per-light cookie episode record, keyed on the light and emitted only when THAT light's episode
//	tuple changes, so a steady beam costs one line per transition and no light is shadowed out by a
//	neighbour's record.
//
//	bound: which surface reached s_lmap on this draw: 'surface' for lmap_source, 'white_standin' for
//	  r5_white_texture(). cookie names the asset lmap_source resolved to, which is the DEFAULT cookie
//	  whenever this light's own is not resident, so cookie and requested=custom can disagree.
//	surface_source: the PROVENANCE of those bytes as recorded by the loader itself (vkSH_Texture.cpp
//	  stores it on the created image through VK_TextureRegistry::SetSourceProvenance), never
//	  re-derived here: the renderer's white-stand-in decision is a different claim from the loader's
//	  file substitution. 'requested_asset': the bytes came from the cookie name this light asked for.
//	  'loader_standin': the loader read a file of its own choosing (the editor's red-text
//	  not-existing texture, or a neutral dummy bump). 'unknown': nothing to ask; on a white_standin
//	  frame that is structural (no surface bound, so no provenance record), and it also covers a bound
//	  surface no file resolution produced.
//	first_standin_bind / first_requested_asset_bind: Device.dwFrame of this light's FIRST observation
//	  of each bind kind, 'n/a' until it happens. Frame stamps that date a transition, not counters.
//	pass: the element selected for this light, which decides whether s_lmap is sampled with a shadow
//	  term at all.
void CRenderTarget::accum_spot_cookie_census(CLight_R5* L, const ref_texture& lmap_source, bool lmap_bound,
                                             bool has_custom_texture, const R5AccumPass& pass,
                                             BOOL shadowed, LPCSTR shadowed_site)
{
	struct R5CookieEpisode
	{
		u32 last_seen = 0;
		u32 first_standin = 0;
		u32 first_asset = 0;
		LPCSTR pass = nullptr;      // nullptr == nothing recorded yet
		LPCSTR requested = nullptr; // shared_str body of the requested cookie name
		bool standin = false;
		//	Last observed value of the accumulate site's `shadowed`, of every input it derives from,
		//	and of the site that produced it: the PREVIOUS half of the flip record's
		//	previous->current pairs. Lifetime is the R5_COOKIE_EPISODE_STALE sweep below, which erases
		//	a dead light's row with the rest of its episode. shadowed_valid false == nothing observed
		//	yet (a first sighting is not a flip).
		bool shadowed = false;
		bool shadowed_valid = false;
		LPCSTR shadowed_site = nullptr; // nullptr == nothing recorded yet
		bool gate_shadow = false;
		bool gate_noshadows = false;
		bool gate_smap_ok = false;
		float gate_lod = 0.f;
		float gate_lod_min = 0.f;
	};
	//	Render-thread only, like every census in this file. Entries are dropped once a light has been
	//	absent for R5_COOKIE_EPISODE_STALE frames, so a level change cannot leave one row per light of
	//	every level ever loaded; the sweep runs only when a new light is inserted.
	static const u32 R5_COOKIE_EPISODE_STALE = 600;
	static xr_map<const CLight_R5*, R5CookieEpisode> s_cookie_episodes;
	const bool standin = !lmap_bound;
	//	shared_str dedups by content, so this pointer identifies WHICH asset the light asked for: a
	//	light swapped from one custom cookie to another is a transition, and comparing a
	//	custom/default flag would miss it.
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
		//	Resolved only on an emitted line, off the surface lmap_bound already proved, so a steady
		//	beam pays nothing. The registry answers Unknown for a handle it holds no live record for,
		//	so a lookup miss cannot read as a positive provenance claim.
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
		RendererLog(ELogCategory::Resource,
		    standin ? ELogSeverity::Warning : ELogSeverity::Info,
		    ERendererLogVisibility::DedicatedOnly,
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
	//	A cookie stand-in frame and a change of accumulate element are independent causes of a
	//	one-frame artefact, and the record above reports only the first. This line names the CHANGED
	//	input, not just the flipped outcome: every term `shadowed` derives from is printed as
	//	previous->current. CLight_R5::is_shadowing() (r5.h) is m_shadow && !g_r5_noshadows &&
	//	get_LOD() > ps_r2_shadow_lod_min; this site ANDs it with m_spot_smap_ok and drops the light on
	//	a genuinely empty non-volumetric capture, so `shadowed` here is the FINAL value this draw used.
	//	site is the load-bearing field when the inputs do not move: several are configuration-time
	//	constants, so a flip with an unchanged input set is a change of CODE PATH, and only the site
	//	names it. pos identifies WHICH lamp (one value: get_position() returns stored_position
	//	itself, so a previous/current pair would print it twice). On change only, and only for a
	//	light that reached this site: one the caster-admission gate dropped is absent from the log that
	//	frame, not reported as flipped.
	const bool spot_shadowed = !!shadowed;
	const bool gate_shadow = !!L->get_shadow();
	const bool gate_noshadows = !!g_r5_noshadows;
	const bool gate_smap_ok = !!m_spot_smap_ok;
	const float gate_lod = L->get_LOD();
	if (ep.shadowed_valid && ep.shadowed != spot_shadowed)
		RendererLog(ELogCategory::Stats, ELogSeverity::Info,
		    ERendererLogVisibility::DedicatedOnly,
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

//	One spot light's accumulation: the zero-caster admission, the cookie and element pick, and
//	the cone-bounded accumulate draw. The light's tile was rendered by its pack beforehand.
//	false drops the light for this frame.
bool CRenderTarget::accum_spot_light(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	Fvector dirVS;
	float cos_half = 1.f, cone_inv = 0.f;
	Device.mView.transform_dir(dirVS, L->get_direction());
	dirVS.normalize_safe();
	const float half_cone = L->get_cone() * 0.5f;
	cos_half = cosf(half_cone);
	//	Fixed smoothstep band outside the cone; approximates R4's spot texture.
	const float cos_falloff = cosf(half_cone * 1.05f);
	cone_inv = 1.f / (cos_half - cos_falloff + 1e-6f);
	if (al.atlas_candidate && !r5_spot_shadow_admit(af, al, L))
		return false;

	//	Pick and mutate this light's texture-list slot BEFORE binding it. r5_set_pass ->
	//	RCache.set_Textures pointer-compares against the LAST bound list (R_Backend_Runtime.cpp) and
	//	skips the rebind when it is the same pointer; mutating a shared list's s_lmap entry AFTER that
	//	call would leave consecutive textured spots all showing the FIRST one's texture. Two lists,
	//	alternated per light, keep consecutive pairs pointer-distinct (see R5AccumPass::tex).
	//	R4's default cookie: a spot with no CUSTOM texture draws through s_accum_spot (light::
	//	set_texture("") destroys L->s_spot back to nullptr, so accum_spot falls to
	//	s_accum_spot/s_accum_point), which r4_rendertarget.cpp creates WITH a texture parameter
	//	(`s_accum_spot.create(b_accum_spot, "r2\\accum_spot_s", "lights\\lights_spot01")`). So R4 samples a
	//	projected cookie for EVERY spot, custom-textured or not; only a genuine resource failure
	//	lacks one. A file-scope ref is created on first use (released with the other textures):
	//	every spot shares the ONE default, unlike the per-light m_texture CLight_R5 owns.
	if (g_default_spot_cookie_dirty)
	{
		g_default_spot_cookie.create("lights\\lights_spot01");
		g_default_spot_cookie_dirty = false;
	}
	//	Cookie source: this light's own cookie when it has one, else the default above. R4's bind
	//	path waits for the load (SH_Texture.h wait_for_loading), which is unacceptable mid-accumulate
	//	here, and R4 never substitutes one light's cookie for another's, so a custom cookie not yet
	//	resident falls to white, the multiplicative identity for the mounted USE_LMAP fetch, leaving
	//	the beam shaped by the du_cone volume alone. Eager creation in CLight_R5::set_texture keeps
	//	that frame from arising; this is the floor. Binding the unresident ref itself must never
	//	happen: it reaches the 1x1 transparent-black fallback SRV (vkDraw.cpp descriptor path), which
	//	multiplies the whole [0,1] cookie window to zero, a straight-edged dark quad no shadow bias
	//	can lift, sitting inside the omni-lit pool.
	const bool has_custom_texture = L->get_texture();
	const ref_texture& lmap_source = has_custom_texture ? L->get_texture() : g_default_spot_cookie;
	const bool lmap_bound = lmap_source && lmap_source->surface_get_for_bind();
	//	R4 samples the projected cookie for EVERY textured spot, shadowed AND unshadowed: the deployed
	//	accum_spot_unshadowed.ps is '#define USE_LMAP' + accum_base.ps (no USE_SHADOW), and R4's CPU
	//	side aliases m_Shadow=m_Lmap for its unshadowed arm (r4_rendertarget_accum_spot.cpp), which
	//	rebuilds both matrices from the light's live transform every draw, so 'm_shadow' always carries
	//	a valid, CURRENT lightmap projection. has_custom_texture/lmap_source do not require 'shadowed',
	//	so a light that reaches here with shadowed FALSE (not shadowing this frame, or dropped by the
	//	caster-admission gate) has no valid light_vp from render_spot_smap's out-param: build one from
	//	the light's CURRENT transform so the cookie UV is never garbage. Gated on lmap_bound so an
	//	untextured-and-defaultless or unresident-texture spot never pays for an unused transform.
	if (lmap_bound && !al.shadowed)
	{
		CFrustum unused_frustum;
		RImplementation.build_spot_xform(L, al.light_vp, unused_frustum);
	}
	//	The mounted element R4 would select: SE_L_TRANSLUENT first (spot's R4 shader is identical to
	//	SE_L_FULLSIZE's, see g_accum_sp_shadowed), then FULLSIZE for a tile that is the whole atlas
	//	(`L->X.S.size == o.smapsize`) and NORMAL for any smaller tile. A translucent light therefore
	//	reads its cookie through the tile-relative m_shadow, exactly as R4 does.
	const bool spot_fullsize = al.tile.size == RImplementation.o.smapsize;
	R5AccumPass& pass = !al.shadowed                          ? g_accum_sp_unshadowed
	                    : (al.spot_transluent || spot_fullsize) ? g_accum_sp_shadowed
	                                                        : g_accum_sp_normal;
	STextureList* sp_tex = pass.tex[pass.cur];
	pass.cur ^= 1;
	//	s_lmap: the projected cookie, read unconditionally by both mounted spot elements (USE_LMAP).
	//	An unresident cookie lands on white, not on the rt_Position placeholder accum_init binds (see
	//	r5_white_texture).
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
	if (RenderDebug::Enabled())
		accum_spot_cookie_census(L, lmap_source, lmap_bound, has_custom_texture, pass, al.shadowed, al.shadowed_site);
	//	No per-light s_smap rebind: rt_spot_smap is the one atlas, bound once at accum_init.
	//	R4's world/view/project triple for this light's cone, then draw_volume's SPOT arm. The light's
	//	roll goes in so the hull and the shadow projection share one basis (a cone lit through a
	//	rolled cookie must be rolled the same way). Built ahead of the element bind so R4's stencil
	//	volume mask can draw this same cone first through its own pass and table; the accumulate draw
	//	below is admitted only where that mask left this light's marker.
	Fmatrix volume;
	r5_light_volume_xform(L->get_position(), L->get_direction(), L->get_right(),
	                      L->get_range(), L->get_cone(), R5_LV_CONE, volume);
	const u32 marker = r5_accum_mask_volume(m_light_marker,
	                                        al.have_rect ? &al.rect : nullptr,
	                                        volume, R5_LV_CONE);
	r5_set_pass(pass.state, pass.ps, pass.dbg, &pass.table, sp_tex);
	r5_set_accum_recon_constants(af.inv_view);
	r5_accum_set_corpus_constants();
	RCache.set_c(m_const_names.Ldynamic_pos, al.posVS.x, al.posVS.y, al.posVS.z, al.invRangeSq);
	const Fcolor& clr = L->get_color();
	//	R4's distance-fade colour multiply (r4_rendertarget_accum_spot.cpp: `L_clr.mul(L->get_LOD())`),
	//	applied before the specular drive is derived, as R4 computes L_spec from the ALREADY-faded
	//	L_clr.
	const float lod = L->get_LOD();
	const float fr = clr.r * lod, fg = clr.g * lod, fb = clr.b * lod;
	//	R4's Ldynamic_color.w, u_diffuse2s of this light's colour, still load-bearing in the mounted
	//	closure: every calc_rough variant builds its exponent as
	//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w).
	RCache.set_c(m_const_names.Ldynamic_color, fr, fg, fb, u_diffuse2s(fr, fg, fb));
	//	Ldynamic_dir/Ldynamic_cone are not uploaded: accum_base.ps has no cone term. A spot's cone is
	//	the du_cone volume the rasterizer bounds this draw to, times the projected cookie, as in R4.
	//	Local-light SSFX SSS consumer, R4's light::sss_id (blender_light_spot.cpp binds the atlas this
	//	slot selects into); -1 when the producer assigned this light none.
	RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
	//	m_shadow (this tile's inset compare) and m_lmap (R4's configured atlas size, full range, no
	//	inset) are separate reflected entries; a mounted body under USE_LMAPXFORM reads both.
	//	Unshadowed element: R4 aliases m_Shadow=m_Lmap because that light's atlas slot was never
	//	populated for a real compare, so the full-range cookie matrix stands in for both names. The
	//	shadowed element keeps the real inset compare.
	{
		const float spot_atlas = float(RImplementation.o.smapsize);
		Fmatrix basis;
		basis.mul(al.light_vp, af.inv_view);
		Fmatrix m_shadow;
		r5_accum_shadow_xform(basis, spot_atlas, al.tile, m_shadow);
		Fmatrix m_lmap;
		r5_accum_lmap_xform(basis, float(RImplementation.o.smapsize), m_lmap);
		RCache.set_c(m_const_names.m_shadow, al.shadowed ? m_shadow : m_lmap);
		RCache.set_ca(m_const_names.m_lmap, 0, m_lmap._11, m_lmap._21, m_lmap._31, m_lmap._41);
		RCache.set_ca(m_const_names.m_lmap, 1, m_lmap._12, m_lmap._22, m_lmap._32, m_lmap._42);
	}
	r5_accum_set_volume_xform(volume);
	r5_accum_draw_volume(pass, R5_LV_CONE, marker);
	++af.n_spot;
	return true;
}

//	Shadow-map half of a point light's accumulation: the six-face caster walk, with the
//	camera and occlusion culls, and the per-face admission. Records its outcome in al.
void CRenderTarget::accum_point_shadow_walk(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	u32 point_faces_considered = 0, point_faces_drawn = 0, point_faces_culled = 0;
	//	Static-only subtotals: not the same numbers as point_faces_considered/_drawn, which fold the
	//	dynamic walk's delta in too (see the extern globals above).
	u32 point_faces_static_considered = 0, point_faces_static_draws = 0;
	//	Per-face SSA-discard reject subtotal, summed the same way.
	u32 point_faces_static_ssa_rejected = 0;
	//	Census: how many of this light's six faces landed in each of the four fixed bucket sizes
	//	(s_smap_bucket_sizes/r5_smap_bucket_index), read from the ACTUAL bound target's dwWidth right
	//	after each face's ensure_point_smap_size call, so a hysteresis-held size reads as its real
	//	physical bucket.
	u32 point_bucket_hist[4] = {0, 0, 0, 0};
	//	Faces that issued a grass/detail draw for this light, summed from g_point_smap_detail_ran in
	//	the per-face loop.
	u32 point_faces_detail_drawn = 0;
	R5_PHASE(R5P_smap_point);
	//	No scissor during the shadow walk, as for spot: it is a light-space depth pass over the whole
	//	target.
	RCache.set_Scissor(nullptr, "r5_light_scissor(point smap walk)");
	//	Volumetric and HUD lights are never camera-culled (their cone/slice pass samples the face
	//	maps, and the HUD light's position is only valid inside its bracket); the rest are eligible.
	const bool cull_eligible = !L->get_volumetric() && !L->get_hud_mode();
	u32 point_faces_cam_culled = 0, point_faces_failed = 0;
	//	Faces the occlusion gate skipped, kept apart from point_faces_cam_culled so the camera-cull
	//	census keeps its meaning; the all-skipped verdict sums both.
	u32 point_faces_gated = 0;
	for (u32 f = 0; f < 6; ++f)
	{
		u32 c = 0, d = 0;
		BOOL any_casters = FALSE, transluent = FALSE;
		if (cull_eligible)
		{
			if (RImplementation.point_face_camera_culled(L, f, af.point_cull_cam))
			{
				//	Not submitted at all: no target bound, no scope opened, no caster walk.
				//	face_rendered[f] stays FALSE, so the accumulate and volumetric loops skip this face as
				//	any unrendered one, and the per-light census counts it in point_faces_culled.
				al.face_cam_culled[f] = TRUE;
				++point_faces_cam_culled;
				++point_faces_culled;
				continue;
			}
		}
		//	Occlusion gate: a face whose stored occlusion verdict is not visible is treated EXACTLY like
		//	the camera-culled face above (same flags and counters), so the accumulate loop, the GI
		//	per-face list, the volumetric loop and the all-skipped verdict see an unrendered, unfailed
		//	face (never `failed`, which would route an all-hidden light to the unshadowed degrade
		//	draw). Checked AFTER the camera cull so a camera-culled face is not also counted as gated.
		//	Volumetric and HUD lights never reach here hidden (light_occq_visible exempts them, as
		//	cull_eligible does). phase_occq keeps querying this face, which is how it un-hides.
		if (!RImplementation.light_occq_visible(L, f))
		{
			al.face_cam_culled[f] = TRUE;
			++point_faces_gated;
			++point_faces_culled;
			continue;
		}
		RImplementation.render_point_smap(L, f, al.face_xform[f], c, d, al.face_rendered[f], any_casters,
		                                   transluent);
		al.face_transluent[f] = transluent;
		//	face_rendered is the Tier-1-cull signal alone, NOT considered/draws: a camera-visible face
		//	with zero casters must still accumulate (its depth cleared to far-plane IS "nothing
		//	occludes"), so the accumulate loop keys off face_rendered and only the census/log uses
		//	considered==0 as "culled".
		if (!al.face_rendered[f])
		{
			++point_faces_culled;
			++point_faces_failed;
		}
		point_faces_considered += c;
		point_faces_drawn += d;
		point_faces_static_considered += g_point_smap_static_considered;
		point_faces_static_draws += g_point_smap_static_draws;
		point_faces_static_ssa_rejected += g_point_smap_static_ssa_rejected;
		//	Bucket histogram, only when this face's render_point_smap call actually ran
		//	(face_rendered[f]), as the static/dynamic subtotals above implicitly rely on: an early-out
		//	call leaves ensure_point_smap_size uncalled, so rt_point_smap[f]->dwWidth would read last
		//	frame's bucket.
		if (al.face_rendered[f] && rt_point_smap[f])
			++point_bucket_hist[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)];
		//	This face's detail-draw signal, captured right after render_point_smap before the next
		//	face's call overwrites the global.
		if (g_point_smap_detail_ran)
			++point_faces_detail_drawn;

		//	Admission: see face_admitted's declaration. A face's map never self-truncates.
		if (!any_casters && !L->get_volumetric())
		{
			al.face_admitted[f] = FALSE;
			++af.n_dropped_zero_caster;
		}
	}

	//	render_point_smap's scope(s) replaced this one: reopened ONCE for all six faces, not per face,
	//	since nothing draws into rt_Accumulator between faces. The same load-not-clear / VS-restore /
	//	scissor-restore trio as the spot pack's reopen (see phase_accumulate), the scene depth-stencil
	//	included: every face's mask pass tests that depth and writes its marker into that stencil.
	r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT, true);
	RCache.set_RT_apply();
	if (al.have_rect)
		RCache.set_Scissor(&al.rect, "r5_light_scissor(point smap restore)");

	//	Every one of the six faces was camera-culled and none failed, so nothing is left to
	//	accumulate. This is NOT the degrade case below (zero rendered faces from a budget drop or
	//	missing target, where the on-screen light owes an unshadowed draw): the whole sphere is out of
	//	view and owes nothing. With each face culled, rendered or failed, "none rendered, none failed"
	//	can only mean all six culled, so the cam_culled == 6 test is a consistency check on that
	//	arithmetic, not a second condition. Faces the occlusion gate skipped count as culled.
	if (point_faces_cam_culled + point_faces_gated == 6 && point_faces_failed == 0)
		al.point_light_all_culled = TRUE;

	if (RenderDebug::Enabled())
	{
		static u32 last_face_probe = 0;
		if (RenderDebug::Throttled(last_face_probe, 1000))
			//	Static/dynamic split mirrors the per-slot spot census line's "static %u/%u | dynamic %u/%u"
			//	format (VK smap slot); dynamic here is the delta left after the static subtotal, as
			//	g_spot_smap_dynamic_considered derives it. "ssa-rej" (g_point_smap_static_ssa_rejected) and
			//	"buckets" (how many of this light's six faces landed in each of the four physical sizes,
			//	s_smap_bucket_sizes) show which term moved, without guessing from smapP alone.
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK point smap: %u/6 faces camera-culled | static %u/%u (ssa-rej %u) | dynamic %u/%u | "
			    "total %u/%u | detail %u/6 | buckets 768:%u 1024:%u 1280:%u 1536:%u",
			    point_faces_culled, point_faces_static_considered, point_faces_static_draws,
			    point_faces_static_ssa_rejected, point_faces_considered - point_faces_static_considered,
			    point_faces_drawn - point_faces_static_draws, point_faces_considered,
			    point_faces_drawn, point_faces_detail_drawn, point_bucket_hist[0], point_bucket_hist[1],
			    point_bucket_hist[2], point_bucket_hist[3]);
	}
}

//	The six per-face wedge draws of a shadowed point light (R4's OMNIPART children), each
//	sampling its own face map.
void CRenderTarget::accum_point_faces(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L,
                                      const Fcolor& clr, const Fvector& posWS)
{
	//	R4 does not shade a shadowed point light as one sphere with a per-pixel face select:
	//	lights_render.cpp splits it into six OMNIPART sub-lights (its vis-update loop walks
	//	L->m_parent->omnipart[0..5], pushing each into LP.v_shadowed), and accum_spot draws each as
	//	du_sphere_part (r4_rendertarget_draw_volume.cpp's OMNIPART arm) with s_accum_point selected.
	//	So the wedge partition is GEOMETRY: the rasteriser never hands a pixel to a face whose hull
	//	does not cover it. No per-face mask or shadow constant is uploaded because the mounted body
	//	reads a SINGLE shadow transform and samples a SINGLE shadow map per draw, as the spot arm does.
	//	Six draws sum to one sphere's worth of light because the six hulls are disjoint; a
	//	blend-order hazard would need two DIFFERENT lights under a non-commutative op.
	for (u32 f = 0; f < 6; ++f)
	{
		//	rt_point_smap[f] is non-null whenever face_rendered[f] is set (render_point_smap sets it
		//	after its own ensure_point_smap_size), but this loop dereferences the target and reads its
		//	bound size, so the guard is stated, as in the bucket histogram above.
		if (!al.face_rendered[f] || !al.face_admitted[f] || !rt_point_smap[f])
			continue;
		//	Every admitted face is a complete capture (render_point_smap's map never self-truncates),
		//	so there is no degraded case to route through an unshadowed element.
		//	R4 SE_L_TRANSLUENT (blender_light_point.cpp) is a real, distinct mounted PS for point (see
		//	face_transluent). NORMAL/FULLSIZE stay folded into g_accum_pt_shadowed: R4 compiles the
		//	identical "accum_omni_normal_nomsaa" pass for both, so there is no slot to pick between.
		R5AccumPass& pass = al.face_transluent[f] ? g_accum_pt_transluent : g_accum_pt_shadowed;
		//	The same pointer-equality rebind trap as spot's cookie (CBackend::set_Textures early-outs
		//	on T == _T): alternate lists so each consecutive draw rebinds s_smap to ITS OWN face
		//	instead of reusing face 0's texture.
		STextureList* pt_tex = pass.tex[pass.cur];
		pass.cur ^= 1;
		//	NO_SLOT on the unshadowed element: accum_omni_unshadowed_nomsaa never samples s_smap, so
		//	there is nothing to repoint.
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
		//	This face's light volume: light::xform_calc's OMNIPART arm, oriented on the face axis R4's
		//	omnipart[f]->set_rotation feeds it. PI_DIV_2 is that line's set_cone: unread for a
		//	sphere-part hull, passed to state R4's value. The parent's roll is deliberately NOT passed:
		//	this hull is a sphere wedge about a FIXED face axis, and rolling it would twist the face
		//	away from the shadow map built for that axis. Built ahead of the element bind so R4's
		//	stencil volume mask draws this same wedge first through its own pass and table. One marker
		//	per FACE, as R4: a shadowed point light is six OMNIPART children, each accumulated by its
		//	own accum_spot call, each ending in increment_light_marker.
		Fmatrix volume;
		{
			const Fvector no_roll = {0.f, 0.f, 0.f};
			r5_light_volume_xform(posWS, r5_lv_face_axis[f], no_roll,
			                      L->get_range(), PI_DIV_2, R5_LV_SPHERE_PART, volume);
		}
		const u32 marker = r5_accum_mask_volume(m_light_marker,
		                                        al.have_rect ? &al.rect : nullptr,
		                                        volume, R5_LV_SPHERE_PART);
		r5_set_pass(pass.state, pass.ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
		            pass.dbg, &pass.table, pt_tex);
		r5_set_accum_recon_constants(af.inv_view);
		r5_accum_set_corpus_constants();
		RCache.set_c(m_const_names.Ldynamic_pos, al.posVS.x, al.posVS.y, al.posVS.z, al.invRangeSq);
		//	This face's own distance fade. R4 evaluates get_LOD on the OMNIPART CHILD that draws this
		//	wedge, whose registration sphere is face_sphere (radius range*M_SQRT1_2, centred that far
		//	along the face axis), not the parent's position/range sphere. A child always carries
		//	set_shadow(true), so get_LOD's !bShadow short-circuit never applies to a face.
		Fvector face_sphere_P;
		float face_sphere_R;
		r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f],
		                        L->get_range(), PI_DIV_2, face_sphere_P, face_sphere_R);
		const float face_lod = CLight_R5::lod_from_sphere(face_sphere_P, face_sphere_R);
		const float ffr = clr.r * face_lod, ffg = clr.g * face_lod,
		            ffb = clr.b * face_lod;
		//	R4's Ldynamic_color.w, u_diffuse2s of the ALREADY-faded colour (R4 derives L_spec from the
		//	faded L_clr the same way): the roughpow drive every calc_rough variant reads, not an alpha
		//	specular output.
		RCache.set_c(m_const_names.Ldynamic_color, ffr, ffg, ffb, u_diffuse2s(ffr, ffg, ffb));
		//	Local-light SSFX SSS consumer (see the spot arm). Reuploaded per face like
		//	Ldynamic_pos/_color: the slot does not change, but this keeps the upload shape uniform.
		RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
		//	shadow.h's m_shadow for THIS face: the view -> world -> light-view -> light-projection ->
		//	texel-adjust chain of the spot arm, over this face's build_point_xform product. R4 bakes
		//	fRange/fBias into that matrix for OMNIPARTs through the same accum_spot() path, so depth
		//	bias and scale live inside r5_accum_shadow_xform. Uploaded unconditionally: set_c by name
		//	is a no-op against the unshadowed element's table, which does not carry it.
		{
			Fmatrix basis;
			basis.mul(al.face_xform[f], af.inv_view);
			Fmatrix m_shadow;
			r5_accum_shadow_xform(basis, float(rt_point_smap[f]->dwWidth),
			                      r5_whole_map_tile(rt_point_smap[f]->dwWidth), m_shadow);
			RCache.set_c(m_const_names.m_shadow, m_shadow);
		}
		r5_accum_set_volume_xform(volume);
		r5_accum_draw_volume(pass, R5_LV_SPHERE_PART, marker);
		al.face_accumulated[f] = TRUE;
		if (RenderDebug::Enabled() && rt_Accumulator && RenderScopeVK.ColorView(0) != rt_Accumulator->pRT)
			++af.n_wrong_rt;
	}
}

//	The single unshadowed sphere draw of a point light (R4's accum_point).
void CRenderTarget::accum_point_unshadowed(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L,
                                           const Fvector& posWS, float fr, float fg, float fb)
{
	//	R4's accum_point (r4_rendertarget_accum_point.cpp): ONE du_sphere draw through
	//	SE_L_UNSHADOWED. Reached when the light never shadows (the common case), there is no
	//	point-shadow target, or every face was culled or dropped this frame (the degrade guard).
	R5AccumPass& pass = g_accum_pt_unshadowed;
	//	One list, not the alternating pair of the other arms: nothing mutates this element's bindings
	//	per light (no cookie or shadow map, only the fixed G-buffer pair and the SSS atlas), so two
	//	consecutive unshadowed point lights want the same descriptor set. The mask pass drawn between
	//	two lights binds its own list, so set_Textures' pointer early-out does not fire and this
	//	costs one rebind per light; still correct, and never the trap it is for spot's cookie and
	//	point's per-face map.
	//	R4's world/view/project triple for this light's sphere (light::xform_calc's POINT arm, the
	//	plain range scale), then draw_volume's POINT arm. Axis and roll are immaterial for a full
	//	sphere (r5_light_volume_xform only ROTATES the hull); both are passed explicitly rather than
	//	leaning on its degenerate-input fallbacks. Built ahead of the element bind because R4's
	//	stencil volume mask draws this same hull FIRST through its own pass and constant table; the
	//	accumulate draw is then admitted only where that mask left this light's marker.
	Fmatrix volume;
	{
		const Fvector axis = {0.f, 0.f, 1.f};
		const Fvector no_roll = {0.f, 0.f, 0.f};
		r5_light_volume_xform(posWS, axis, no_roll, L->get_range(), 0.f,
		                      R5_LV_SPHERE, volume);
	}
	const u32 marker = r5_accum_mask_volume(m_light_marker,
	                                        al.have_rect ? &al.rect : nullptr,
	                                        volume, R5_LV_SPHERE);
	r5_set_pass(pass.state, pass.ps, pass.dbg, &pass.table, pass.tex[0]);
	r5_set_accum_recon_constants(af.inv_view);
	r5_accum_set_corpus_constants();
	RCache.set_c(m_const_names.Ldynamic_pos, al.posVS.x, al.posVS.y, al.posVS.z, al.invRangeSq);
	//	R4's Ldynamic_color.w, u_diffuse2s of this light's colour: not an alpha specular output,
	//	but load-bearing, as every calc_rough variant in the corpus builds its exponent as
	//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w).
	RCache.set_c(m_const_names.Ldynamic_color, fr, fg, fb, u_diffuse2s(fr, fg, fb));
	//	Local-light SSFX SSS consumer (see the spot arm).
	RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
	r5_accum_set_volume_xform(volume);
	r5_accum_draw_volume(pass, R5_LV_SPHERE, marker);
}

//	One point light's accumulation: the shadow walk, then the six-face draws, nothing at
//	all for a light whose faces were all culled, or the single unshadowed draw.
void CRenderTarget::accum_point_light(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	//	Every shadowing POINT light gets its own caster walk (no single-owner pick), depth pass FIRST
	//	for the reason given at the spot branch: render_point_smap draws through a different pipeline
	//	and RT scope, so anything set before it would be overwritten before this light's own
	//	RCache.Render(). point_shadow_active mirrors the condition the walk runs under and later picks
	//	six per-face accumulate draws instead of one.
	if (L->is_shadowing() && !rt_point_smap[0])
		Debug.do_exit("VK: required point shadow map is unavailable.");
	al.point_shadow_active = (m_point_smap_ok && L->is_shadowing());
	if (al.point_shadow_active)
		accum_point_shadow_walk(af, al, L);

	const Fcolor& clr = L->get_color();
	const Fvector& posWS = L->get_position();
	//	R4's distance-fade colour multiply for the SINGLE-draw arm only (accum_point never calls
	//	get_LOD, and light::get_LOD returns 1 for a !bShadow light, so it is an exact no-op for an
	//	unshadowed point light and a whole-light fade for the degrade path, which R4 has no analogue
	//	for). The six-face arm derives its own per-face value: R4 fades each OMNIPART child by ITS
	//	OWN sphere.
	const float lod = L->get_LOD();
	const float fr = clr.r * lod, fg = clr.g * lod, fb = clr.b * lod;
	//	Degrade-to-unshadowed guard (also covers the six-face path): if the light is nominally
	//	shadowed but ZERO faces rendered this frame (budget drop, missing target), fall through to the
	//	single unshadowed draw instead of contributing nothing. R4's fail-open occlusion machinery
	//	never drops a visible light's whole contribution; neither may R5.
	al.point_any_face = false;
	u32 point_faces_rendered = 0;
	for (u32 f = 0; f < 6; ++f)
	{
		al.point_any_face |= !!al.face_rendered[f];
		point_faces_rendered += al.face_rendered[f] ? 1u : 0u;
	}
	af.n_point_smap_faces += point_faces_rendered;
	af.n_point_smap_lights += al.point_any_face ? 1u : 0u;
	if (al.point_shadow_active && al.point_any_face)
	{
		accum_point_faces(af, al, L, clr, posWS);
		al.point_faces_checked = TRUE;
	}
	else if (al.point_light_all_culled)
	{
		//	Nothing to draw (see the verdict above). Specifically NOT the unshadowed single-sphere draw
		//	below, which would light through walls the skipped shadow maps exist to block. No draw was
		//	issued, so the landing check after this branch has nothing to verify.
		al.point_faces_checked = TRUE;
	}
	else
	{
		accum_point_unshadowed(af, al, L, posWS, fr, fg, fb);
	}
	++af.n_point;
}

//	R4's render_indirect(L) call for this light - once per accumulated or camera-culled
//	face of a point light, once for any other light.
void CRenderTarget::accum_light_indirect(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	//	R4's render_indirect(L) call, fired right after the accumulate draw for every light it
	//	accumulates (lights_render.cpp's shadowed-spot, unshadowed-point and unshadowed-spot arms).
	//	Its shadowed queue holds the six OMNIPART children of a shadowed point light, not the parent,
	//	so such a light gets one call per ADMITTED child, each reading that child's own photon set;
	//	every other light gets one call with its own set. Called after the whole branch, not
	//	interleaved into the face loop: the reflected draw sets its own scissor rect per sample, which
	//	would clobber this light's rect for faces still to draw. The draws are additive into
	//	rt_Accumulator and nothing reads it here, so their order is immaterial. Gated inside
	//	r5_render_indirect on R2FLAG_GI, so it costs nothing when GI is off (the default).
	//	A camera-culled face keeps its indirect call: GI photons are looked up per face slot and need
	//	no shadow map, and the face would have been accumulated (and so called) before the cull existed.
	bool point_gi_per_face = false;
	for (u32 f = 0; f < 6; ++f)
		point_gi_per_face |= (!!al.face_accumulated[f] || !!al.face_cam_culled[f]);
	if (point_gi_per_face)
	{
		for (u32 f = 0; f < 6; ++f)
			if (al.face_accumulated[f] || al.face_cam_culled[f])
				r5_render_indirect(L, f, af.inv_view, m_width, m_height, af.n_gi_reflected);
	}
	else
		r5_render_indirect(L, CLight_R5::INDIRECT_WHOLE, af.inv_view, m_width, m_height,
		                   af.n_gi_reflected);
}

//	pfx_volumetric_mode 1: R4's accum_volumetric_lv in place of the slice stack, for a
//	spot with its shadow map or the faces of a point light that rendered one.
void CRenderTarget::accum_volumetric_lv(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L, float intensity)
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
	if (al.is_spot)
	{
		STextureList* lv_tex = g_vol_lv_tex[g_vol_lv_tex_cur];
		g_vol_lv_tex_cur ^= 1;
		r5_set_pass(g_vol_lv_state, g_vol_lv_ps_bucket[R5_VOL_ATLAS_PS],
		            "r5_vol_lv", &g_vol_lv_table, lv_tex);
		const float lv_lod = L->get_LOD();
		Fvector lv_clr = lv_base;
		lv_clr.mul(lv_lod);
		r5_vol_lv_draw(al.light_vp, float(rt_spot_smap->dwWidth), al.tile, R5_LV_CONE, lv_pos,
		               L->get_direction(), L->get_right(), lv_range, L->get_cone(),
		               lv_att, lv_clr, lv_lod);
		++lv_draws;
	}
	else
	{
		const Fvector lv_no_roll = {0.f, 0.f, 0.f};
		for (u32 f = 0; f < 6; ++f)
		{
			if (!al.face_rendered[f] || !rt_point_smap[f])
				continue;
			//	Each face samples its OWN depth image, so each draw takes a pointer-distinct list (see
			//	g_vol_spot_tex).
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
			r5_vol_lv_draw(al.face_xform[f], float(rt_point_smap[f]->dwWidth),
			               r5_whole_map_tile(rt_point_smap[f]->dwWidth), R5_LV_SPHERE_PART,
			               lv_pos, r5_lv_face_axis[f], lv_no_roll, lv_range, PI_DIV_2,
			               lv_att, lv_clr, lv_lod);
			++lv_draws;
		}
		//	Both lists go back to the spot map: the next light through this pass alternates onto one of
		//	them and must not inherit a face's image.
		for (u32 list_i = 0; list_i < 2; ++list_i)
			for (auto& kv : *g_vol_lv_tex[list_i])
				if (kv.first == g_vol_lv_smap_slot)
				{
					kv.second = rt_spot_smap->pTexture;
					break;
				}
	}
	//	The same restore and counting the slice path ends with: the accumulator and depth come back
	//	for the next light, the light's scissor is re-applied, and the SSFX combine's "a local cone
	//	drew this frame" latch reads these counters.
	r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT, true);
	RCache.set_RT_apply();
	if (al.have_rect)
		RCache.set_Scissor(&al.rect, "r5_light_scissor(vol restore)");
	if (lv_draws > 0)
	{
		if (al.is_spot)
		{
			++af.n_vol_spot;
			++af.n_vol_spot_shadowed_draws;
		}
		else
		{
			++af.n_vol_point;
			++af.n_vol_point_shadowed;
		}
	}
}

//	One light's volumetric cone: the census tallies, the opt-in gate, then either the lv
//	pass or the slice march, ending with the light accumulator and scissor restored.
void CRenderTarget::accum_light_volumetric(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	//	Volumetric cone, for both light types. The light's own opt-in is the only per-light gate: a
	//	shadow map is NOT a prerequisite for either type, since the shadow term is a multiplier
	//	inside the pass, not a condition on whether the volume draws.
	//
	//	The draw MUST happen here, not in the combine phase: rt_spot_smap still holds THIS light's
	//	tile at this point in the loop, and the next pack's atlas clear overwrites it.
	if (al.is_spot)
	{
		++af.n_vol_considered;
		if (al.shadowed)
			++af.n_vol_shadowed;
		if (L->get_volumetric())
			++af.n_vol_capable;
	}
	else
	{
		++af.n_vol_point_considered;
		if (L->get_volumetric())
			++af.n_vol_point_capable;
	}
	//	Admission, as R4: R4 reaches its volumetric cone from exactly one place, the shadowed-spot
	//	block, so a light it never flagged shadowing gets no cone however its volumetric flag is set.
	//	is_shadowing() is that term: a stable per-light configuration flag, NOT this frame's shadow
	//	outcome. Gating on the frame's outcome would couple the cone to whether the light won a
	//	shadow map, so a light that loses one mid-frame loses its entire shaft and regains it when
	//	the camera turns away (a hard on/off with view angle that reads as a cull). A light
	//	configured shadowing that captured nothing this frame must still draw its cone, unshadowed:
	//	the shadow term inside the pass returns fully lit when no map was bound, as R4 does for its
	//	own zero-caster volumetric exception.
	if (!(L->is_shadowing() && m_vol_spot_ready && L->get_volumetric() &&
	      ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS)))
		return;
	R5_PHASE(R5P_vol_spot); // doubles as the point-cone timer - see r5.h's R5P_vol_spot comment
	//	R4's legacy distance fade (accum_spot, both SSFX arms), live whenever ps_ssfx_volumetric.x is
	//	positive. R4's input is L->vis.distance, which light::vis_update sets to the camera's distance
	//	to the light's REGISTRATION-SPHERE CENTRE, not its position: for a cone that centre sits up to
	//	a whole enclosing-sphere radius down the beam, so metering from the position fades a spot by
	//	tens of metres of the wrong distance. These lights carry no spatial node;
	//	CLight_R5::registration_sphere (r5.h) rebuilds the sphere light::spatial_move would have
	//	registered. The falloff has no is_spot term; it serves both types.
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
	if (!volumetric)
		return;
	//	The volumetric accumulator, with the scene depth attached so a body that relies on the depth
	//	test is occluded.
	ensure_vol_spot_ready_for_write(rt_Depth->pZRT);
	r5_set_single_RT(rt_vol_spot->pRT, rt_Depth->pZRT, true);
	RCache.set_RT_apply();

	//	pfx_volumetric_mode 1: R4's accum_volumetric_lv in place of the slice stack, for exactly the
	//	lights the slice pass would have drawn a shadowed volume for (a spot with its map, or the point
	//	faces that rendered one). The colour composes as R4's lv body does (colour * intensity *
	//	distance * LOD * 0.33, the 0.33 being its comparability scale against the SSFX volumetric, with
	//	no slice-quality or dim term), and the LOD fade rides in Ldynamic_color.w, where the body reads
	//	it. A face's LOD is its own sphere's, as in the slice pass.
	if (1 == ps_pfx_volumetric_mode && m_vol_lv_ready &&
	    ((al.is_spot && al.shadowed) || (!al.is_spot && al.point_shadow_active && al.point_any_face)))
	{
		accum_volumetric_lv(af, al, L, intensity);
		return;
	}

	//	Colour, quality and slice count, composed in the order the light's own volumetric settings
	//	apply. Two arms (the distance-faded one and the light's authored quality), each with its own
	//	slice budget and normalising denominator, so slice count trades resolution for cost without
	//	changing how bright the volume reads.
	const Fcolor& vclr = L->get_color();
	const float vol_distance = L->get_volumetric_distance();
	//	The light's distance fade for the SINGLE-volume arms below (shadowed spot, and the point
	//	fallback that draws one whole volume). A shadowed point light's sub-volumes do NOT use it: R4
	//	runs accum_volumetric once per OMNIPART child, so each wedge fades by its own face sphere (see
	//	the per-face loop).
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
		//	The dim applies to a light whose volume is tiled by sub-volumes and to the player's lamp,
		//	which is modelled far brighter than its in-cone contribution should read at eye distance.
		const float dim = (!al.is_spot || L->get_is_playerlight()) ? 0.2f : 1.f;
		quality = ps_ssfx_volumetric.z;
		slices = int(24.f * quality);
		L_clr.mul(intensity * dim);
		L_clr.mul(1.f / quality);
		quality = float(slices) / float(R5_VOLUMETRIC_SLICE_BUDGET);
	}
	//	Composed WITHOUT the fade so the per-face loop can apply its own; the single-volume arms take
	//	the whole-light value immediately below.
	const Fvector L_clr_base = L_clr;
	L_clr.mul(vol_lod);
	const float L_spec = u_diffuse2s(L_clr);
	//	Buffer bound only: the slice geometry is sized to the largest count either arm can select, so
	//	this never fires for an in-range setting; it stops an out-of-range console value indexing past
	//	the buffer. The count and the fraction the colour was normalised by stay as selected.
	slices = _min(slices, int(R5_VOLUMETRIC_SLICE_CAPACITY));
	if (slices <= 0)
	{
		//	The volumetric accumulator and its depth attachment were bound above; the rest of the
		//	light loop expects the light accumulator, as the tail of this block restores it.
		r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT, true);
		RCache.set_RT_apply();
		if (al.have_rect)
			RCache.set_Scissor(&al.rect, "r5_light_scissor(vol restore)");
		return;
	}

	//	Attenuation reach: the light's own range, shortened by its volumetric distance and by the same
	//	margin the surface pass applies.
	const float att_R = vol_distance * L->get_range() * .95f;
	const float att_factor = (att_R > EPS_S) ? 1.f / (att_R * att_R) : 0.f;
	const Fvector& posWS = L->get_position();

	//	n_vol_point/n_vol_point_shadowed count only a light that issued at least one real
	//	r5_vol_draw_slices call this iteration: point_shadow_active/point_any_face say a face's capture
	//	ran, not that its sub-volume draw fired.
	u32 point_face_draws = 0;
	//	Likewise n_vol_spot counts only a cone that ACTUALLY drew: the is_spot branch can be entered
	//	with shadowed==FALSE (never shadow-configured, or dropped on a genuinely empty capture) and
	//	drop through to the common tail with no draw at all.
	bool spot_face_drawn = false;
	if (!al.is_spot && al.point_shadow_active && al.point_any_face)
	{
		for (u32 f = 0; f < 6; ++f)
		{
			if (!al.face_rendered[f] || !rt_point_smap[f])
				continue;
			//	Each sub-volume samples its OWN depth image, so each draw needs a pointer-distinct list.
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
			//	This sub-volume's own fade: R4 evaluates get_LOD on the OMNIPART child that draws this
			//	wedge, whose registration sphere is the face sphere derived just above for the slice march,
			//	so one sphere drives both. Ldynamic_color.w stays u_diffuse2s of the ALREADY-faded colour,
			//	the roughpow drive the mounted closure reads (see the surface arm).
			const float face_vol_lod =
			    CLight_R5::lod_from_sphere(sphere_P, sphere_R);
			Fvector face_L_clr = L_clr_base;
			face_L_clr.mul(face_vol_lod);
			const float face_L_spec = u_diffuse2s(face_L_clr);
			//	This wedge's OWN axis in the view space posVS is in, matching the face_xform[f] handed in
			//	beside it, not the parent light's aim, which would fall the whole decomposition off
			//	against one face's direction.
			Fvector face_dir_vs;
			Device.mView.transform_dir(face_dir_vs, r5_lv_face_axis[f]);
			face_dir_vs.normalize_safe();
			r5_vol_draw_slices(al.face_xform[f], af.inv_view,
			                   float(rt_point_smap[f]->dwWidth),
			                   r5_whole_map_tile(rt_point_smap[f]->dwWidth), posWS, sphere_P,
			                   sphere_R, vol_distance, quality, slices, al.posVS,
			                   face_dir_vs, att_factor, face_L_clr, face_L_spec);
			++point_face_draws;
		}
		//	Both lists go back to the spot map immediately: the next light through this pass alternates
		//	onto one of them and must not inherit a sub-volume's image.
		for (u32 list_i = 0; list_i < 2; ++list_i)
			for (auto& kv : *g_vol_spot_tex[list_i])
				if (kv.first == g_vol_spot_smap_slot)
				{
					kv.second = rt_spot_smap->pTexture;
					break;
				}
		if (point_face_draws > 0)
			++af.n_vol_point_shadowed;
	}
	else if (al.is_spot && al.shadowed)
	{
		STextureList* vol_sp_tex = g_vol_spot_tex[g_vol_spot_tex_cur];
		g_vol_spot_tex_cur ^= 1;
		r5_set_pass(g_vol_spot_state, g_vol_spot_ps_bucket[R5_VOL_ATLAS_PS],
		            "r5_vol_spot", &g_vol_spot_table, vol_sp_tex);
		Fvector sphere_P;
		float sphere_R;
		r5_light_spatial_sphere(R5_LV_CONE, posWS, L->get_direction(),
		                        L->get_range(), L->get_cone(), sphere_P, sphere_R);
		//	The spot's own aim in view space, the space posVS is in.
		Fvector spot_dir_vs;
		Device.mView.transform_dir(spot_dir_vs, L->get_direction());
		spot_dir_vs.normalize_safe();
		r5_vol_draw_slices(al.light_vp, af.inv_view,
		                   float(rt_spot_smap->dwWidth), al.tile,
		                   posWS, sphere_P, sphere_R, vol_distance, quality, slices,
		                   al.posVS, spot_dir_vs, att_factor, L_clr, L_spec);
		++af.n_vol_spot_shadowed_draws;
		spot_face_drawn = true;
	}


	//	Back to the accumulator for the rest of the light loop, loading rather than clearing (as the
	//	pack restore after the shadow pass) so earlier lights' contributions survive. The scene
	//	depth-stencil comes back with it, unconditionally: the mask passes that confine the next light
	//	test depth and write the stencil marker, and a colour-only rebind silently disables both.
	r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT, true);
	RCache.set_RT_apply();
	if (al.have_rect)
		RCache.set_Scissor(&al.rect, "r5_light_scissor(vol restore)");
	if (al.is_spot && spot_face_drawn)
		++af.n_vol_spot;
	else if (!al.is_spot && point_face_draws > 0)
		++af.n_vol_point;
}

//	The periodic -vkdebug census of the light loop: admission counts, shadow-map rows, the
//	clear/landing checks and the volumetric breakdown, throttled to once a second.
void CRenderTarget::accum_log_census(const R5AccumFrame& af)
{
	//	Wall-clock throttled to at most once per second so it reflects in-game values, not the menu.
	//	Format mirrors R4's line (r4_R_render.cpp) for A/B diffs.
	static u32 accum_logged = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(accum_logged, 1000))
	{
		//	The two lights that can flood the screen, with the values that decide whether they do: a
		//	light lights everything when its range is large enough that saturate(1 - distSq*invRangeSq)
		//	never falls off or, for a spot, its cone is wide enough that cone_falloff saturates (a point
		//	light has no cone test, so range is the whole story). The counters say a light was drawn,
		//	not how far it reached.
		//	Then what the renderer was HANDED versus what it kept: the counters below only see lights
		//	that cleared the get_active() and POINT/SPOT filters, so a short list and an over-eager
		//	filter look the same from them. This line decides which: either lights never reach R5, or R5
		//	discards them.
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
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light list: %u held | %u inactive | %u neither point nor spot | %u reached the loop",
			    held, inactive, othertype, held - inactive - othertype);
		}

		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light extents: widest %s range %.1fm cone %.0fdeg | nearest %s dist %.2fm range %.1fm cone %.0fdeg",
		    af.dbg_widest_spot ? "spot" : "point", af.dbg_widest_range,
		    rad2deg(af.dbg_widest_cone),
		    af.dbg_nearest_spot ? "spot" : "point", af.dbg_nearest_dist,
		    af.dbg_nearest_range, rad2deg(af.dbg_nearest_cone));

		//	"total" mirrors the field in R4's census so the two lines close the same accounting and
		//	abdiff.py can pair them. "casters" is the static+dynamic sum (render_spot_smap folds the
		//	dynamic caster walk into these same n_smap_considered/n_smap_draws totals, so a
		//	"statics" label would mislead), matching casters_considered/casters_drawn elsewhere in this
		//	file. The static/dynamic SPLIT is reported PER SLOT on the line below via the
		//	g_spot_smap_* externs, so no counter pair is threaded through render_spot_smap's signature
		//	(r5.h) to reach frame-wide totals.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK lights: %u point, %u spot | %u shadowing | %u behind | %u offscreen | %u bounded | %u total | accum %s | smap %u shadowed (uncapped), %u casters, %u draws | vol %u spot + %u point",
		    af.n_point, af.n_spot, af.n_shadowing, af.n_behind, af.n_offscreen, af.n_bounded,
		    af.n_point + af.n_spot + af.n_behind + af.n_offscreen,
		    (!(m_accum_ready && g_accum_pt_unshadowed.ps != VK_NULL_HANDLE))
		        ? "OFF" : "scissored",
		    af.n_smap_rendered, af.n_smap_considered, af.n_smap_draws,
		    af.n_vol_spot, af.n_vol_point);

		//	Admission: dropped-zero-caster counts whole spot lights AND individual point-light faces
		//	whose capture confirmed no static/dynamic caster and that were not volumetric, excluded from
		//	accumulation this frame as in R4's lights_render.cpp. There is no degraded-truncated
		//	counterpart: a required local map never self-truncates on its own ring budget.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light admission: %u dropped-zero-caster",
		    af.n_dropped_zero_caster);

		//	Lights the admission drop in r5_accum_admit_light removed before any shadow/unshadowed
		//	classification: a different count from n_shadowing (which tallies only lights that survived
		//	to accumulate).
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light LOD admission: %u dropped (get_LOD() <= r2_shadow_lod_min)",
		    af.n_lod_dropped);

		//	The fog-distance gate's rejection count (see n_fog_rejected), a separate R4 reason from the
		//	LOD drop above. The cutoff and the farthest candidate the gate SAW are printed beside it
		//	because the count alone cannot tell a working gate with nothing to reject from a gate that
		//	never compares: only a farthest candidate BEYOND the cutoff makes a zero meaningful. Both
		//	read n/a when no environment or candidate existed, never a false 0 m.
		string32 fog_far_txt, fog_cut_txt;
		if (af.f_fog_farthest_sq < 0.f)
			xr_strcpy(fog_far_txt, "n/a");
		else
			xr_sprintf(fog_far_txt, sizeof(fog_far_txt), "%.1fm", _sqrt(af.f_fog_farthest_sq));
		if (af.fog_env)
			xr_sprintf(fog_cut_txt, sizeof(fog_cut_txt), "%.1fm", af.fog_env->fog_distance);
		else
			xr_strcpy(fog_cut_txt, "n/a (no env)");
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light fog admission: %u dropped of %u candidates (%u null-env) | fog_distance %s | farthest candidate %s",
		    af.n_fog_rejected, af.n_fog_candidates, af.n_fog_env_null, fog_cut_txt, fog_far_txt);

		//	The sector-visibility gate's count (see n_sector_rejected): R4's OTHER AND term on the LOD
		//	gate's admission line, not the fog gate above. admitted+rejected should sum to the
		//	population that reached this point (the LOD gate's denominator minus n_lod_dropped), the
		//	same cross-check as n_fog_candidates for the fog line.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light sector admission: %u admitted, %u rejected (owner sector unreached this frame)",
		    af.n_sector_admitted, af.n_sector_rejected);

		//	The five-branch census (see r5_sectors.cpp's declaration). The sum must equal every call
		//	the gate received this frame (n_sector_admitted+n_sector_rejected, the population the line
		//	above counts), so a zero in any one branch is decidable; "recon" prints OK only when the two
		//	sides agree.
		const u32 sector_branch_sum = g_sector_admission_trivial + g_sector_admission_seed_unresolved +
		    g_sector_admission_walk_empty + g_sector_admission_visible + g_sector_admission_not_visible;
		const u32 sector_calls_total = af.n_sector_admitted + af.n_sector_rejected;
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK light sector census: %u trivial, %u seed-unresolved, %u walk-empty, %u visible, %u not-visible | recon %s (%u vs %u)",
		    g_sector_admission_trivial, g_sector_admission_seed_unresolved, g_sector_admission_walk_empty,
		    g_sector_admission_visible, g_sector_admission_not_visible,
		    (sector_branch_sum == sector_calls_total) ? "OK" : "MISMATCH", sector_branch_sum, sector_calls_total);

		//	Reflected/GI bounce-light draws this frame. Zero whenever r2_gi is off (the default), which is
		//	correct, not a missing feature; the suffix says which.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK GI: %u reflected lights accumulated%s", af.n_gi_reflected,
		    ps_r2_ls_flags.test(R2FLAG_GI) ? "" : " (r2_gi off)");

		//	One row per spot light rendered this frame, up to R5_SPOT_SMAP_CENSUS_ROWS, the per-light
		//	CPU/ring/caster breakdown. This loop is the periodic RenderDebug::Enabled() heartbeat; every
		//	row IS a light that rendered.
		for (u32 i = 0; i < af.n_smap_rendered && i < R5_SPOT_SMAP_CENSUS_ROWS; ++i)
		{
			const R5_SpotSmapSlotCensus& e = af.spot_smap_census[i];
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK smap slot %u: rendered | pack %u tile %u,%u %ux%u | cpu %.3fms | ring %u B | static %u/%u (ssa-rej %u) | dynamic %u/%u | "
			    "detail %s",
			    i, e.pack, e.tile_x, e.tile_y, e.tile_size, e.tile_size,
			    double(e.cpu_ticks) * 1000.0 / double(CPU::qpc_freq), (u32)e.ring_bytes,
			    e.static_considered, e.static_draws, e.static_ssa_rejected, e.dynamic_considered, e.dynamic_draws,
			    e.detail_ran ? "yes" : "no");
		}

		//	The spot atlas plan: how many shadowing spots shared how many clears of the atlas, and how
		//	full the packs were.
		if (af.n_spot_packs)
		{
			const double atlas = double(RImplementation.o.smapsize);
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK spot atlas: %u lights in %u packs | edge %u | fill %.0f%% | pack=%s",
			    af.n_spot_atlas_lights, af.n_spot_packs, RImplementation.o.smapsize,
			    100.0 * double(af.n_spot_tile_texels) / (double(af.n_spot_packs) * atlas * atlas),
			    r__vk_spot_atlas_pack ? "on" : "off");
		}

		//	See clears_before_loop. Zero is correct; a non-zero value is a wipe inside the loop, and
		//	"last=accum" names rt_Accumulator as the target that received it. The first volumetric cone
		//	opens rt_vol_spot with its lazy clear inside this loop; that is not a wipe.
		const u32 lazy_vol_spot_clear = (m_vol_spot_written_this_frame && 11 != r__vkdebug_gbuffer) ? 1u : 0u;
		const u32 clears_total = RenderScopeVK.ColorClearOpens() - af.clears_before_loop;
		const u32 clears_in_loop = clears_total >= lazy_vol_spot_clear ? clears_total - lazy_vol_spot_clear : 0u;
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK accum clears: %u in loop (0 expected) | last=%s | %u draws off-target",
		    clears_in_loop,
		    (rt_Accumulator && RenderScopeVK.LastColorClearView() == rt_Accumulator->pRT)
		        ? "accum" : "other",
		    af.n_wrong_rt);

		//	Per-term breakdown of the volumetric-cone gate (L->is_shadowing() && m_vol_spot_ready &&
		//	L->get_volumetric() && ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS); see accum_light_volumetric):
		//	"VK lights:" gives n_vol_spot (cones drawn) but not which other term dropped the rest.
		//	n_vol_shadowed is a different count from the gate's is_shadowing() term: how many considered
		//	lights had this FRAME's 'shadowed' true, a strict subset of is_shadowing()==true.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol: %u spot | %u shadowed | %u get_volumetric | ready=%s | R2FLAG_VOLUMETRIC_LIGHTS=%s | %u cones drawn",
		    af.n_vol_considered, af.n_vol_shadowed, af.n_vol_capable,
		    m_vol_spot_ready ? "yes" : "no",
		    ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS) ? "set" : "CLEAR",
		    af.n_vol_spot);
		//	POINT's own breakdown, shaped like the spot line but without the 'shadowed' GATE term (not
		//	part of either type's draw gate) and with a shadowed SAMPLE term split out post-draw:
		//	n_vol_point_shadowed counts cones that issued their per-face point-shadow draws
		//	(point_shadow_active && at least one face rendered). There is no degraded-skipped count: a
		//	face's map never self-truncates.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol point: %u considered | %u get_volumetric | %u cones drawn (%u shadowed)",
		    af.n_vol_point_considered, af.n_vol_point_capable, af.n_vol_point, af.n_vol_point_shadowed);

		//	Paired local point/spot volumetric evidence lane (R4 logs the matching record in
		//	xrRenderPC_R4/r4_rendertarget_accum_spot.cpp's accum_volumetric/accum_volumetric_lv). Field
		//	order: spot then point, each considered/admitted/drawn/shadowed/degraded. considered =
		//	reached the volumetric gate; admitted = get_volumetric() TRUE (the light's own opt-in);
		//	drawn = shadowed: the only two r5_vol_draw_slices call sites (point's per-face loop, spot's
		//	branch) both live inside their type's `shadowed`-gated branch and there is no unshadowed
		//	fallback draw, so n_vol_spot/n_vol_point (which also count a gate-passed-but-neither-branch
		//	no-op) are not reused here. Both degraded fields stay n/a: neither type has an unshadowed
		//	fallback draw to count (R4's accum_volumetric_lv comment carries the matching n/a), and a
		//	point face's map never self-truncates.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol local: spot considered=%u admitted=%u drawn=%u shadowed=%u degraded=n/a | "
		    "point considered=%u admitted=%u drawn=%u shadowed=%u degraded=n/a",
		    af.n_vol_considered, af.n_vol_capable, af.n_vol_spot_shadowed_draws, af.n_vol_spot_shadowed_draws,
		    af.n_vol_point_considered, af.n_vol_point_capable, af.n_vol_point_shadowed, af.n_vol_point_shadowed);
	}
}

//	Opens the accumulate scope (cleared, depth attached) and builds the accumulation and
//	volumetric elements on first use. false when accumulation is unavailable.
bool CRenderTarget::accum_begin()
{
	//	Bind the accumulator as the sole colour target WITH the scene depth-stencil (rt_Depth). Not
	//	every draw in this phase is stencil-gated: the sun cascades, the local-light containment mask
	//	and the reflected/GI draw call set_Stencil, while the local volumetric cones draw with
	//	STENCILENABLE FALSE (vol_spot_init's state) and rely on the depth TEST alone. A scope is its
	//	attachment set, so rt_Depth must be attached at every draw in it or one group loses its gate
	//	and the other its occlusion. Every site in the phase that redirects colour elsewhere (the spot
	//	and point shadow walks, the volumetric cones) re-binds rt_Accumulator WITH rt_Depth
	//	afterwards; a colour-only restore silently turns off every stencil and depth test for the rest
	//	of the phase. The accumulate bodies never SAMPLE depth; they unpack view position from
	//	rt_Position via s_position.
	//
	//	Done ahead of the readiness gate below, and the scope opened immediately rather than left for
	//	the first light draw. The clear is a load op that happens only when the scope opens, which
	//	would otherwise need a light to survive the culls: a frame with no dynamic lights, or one returning
	//	early because accumulation is disabled, would keep the PREVIOUS frame's lighting in
	//	rt_Accumulator, and scene_lit in phase_composite samples s_accumulator unconditionally
	//	(composite_init binds it whenever rt_Accumulator exists), painting stale light onto unlit
	//	surfaces. R4's CRenderTarget::phase_accumulator clears rt_Accumulator once per frame under its
	//	dwAccumulatorClearMark gate from a call site that runs regardless of light count
	//	(r4_R_render.cpp, DEFER_SELF_ILLUM); this is that contract: whenever the composite samples the
	//	accumulator, its content starts at zero.
	//	The scene depth-stencil is attached for the whole phase: the sun's cascade partition is a
	//	stencil test against the markers the G-buffer pass and sun mask wrote, its finer cascades
	//	depth-clip against scene depth, and the local lights' containment mask tests this depth and
	//	writes its marker into this stencil; a depth-less scope silently forces all of it off. Only
	//	the colour clear is armed, so depth and stencil LOAD (the markers the base pass and sun left
	//	are exactly what the mask compares against).
	//	Unlike rt_Accumulator, rt_vol_spot is NOT cleared here: its writers clear it on first use
	//	(ensure_vol_spot_ready_for_write) and phase_volumetric_spot skips the combine on a frame none
	//	ran. Its other readers are gated on a writer having run this frame too (the SSFX volumetric
	//	blur on m_ssfxvol_active_frame, set only by the cone writer). The buffer visualiser's raw view
	//	(mode 11) is the one ungated reader, and the generic2 alias is overwritten by the 3DSS reticle
	//	later in a frame, so that mode keeps the clear-every-frame contract. It is opened ahead of the
	//	accumulate scope so the phase does not open rt_Accumulator, bounce to this target and reopen
	//	rt_Accumulator with the depth set.
	if (rt_vol_spot && 11 == r__vkdebug_gbuffer)
		ensure_vol_spot_ready_for_write(nullptr);

	r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT, true);
	RenderScopeVK.ClearNextOpen("accumulate", 0.f);
	RCache.set_RT_apply();
	m_accum_cleared_frame = TRUE; // R4's dwAccumulatorClearMark: this frame's clear is armed
	//	As R4's phase_accumulator: the stencil was cleared with the depth buffer at frame start, so
	//	the per-light marker sequence restarts from its first value here.
	r5_accum_marker_reset(m_light_marker);

	//	Latched like SSAO and metering: a failed init must not retry (each retry recreated both
	//	accumulation shaders, once per frame). The scope above is already open and cleared by the
	//	time either return happens, which is why it is done first.
	if (!r5_stage_ensure(m_accum_ready, m_accum_failed, [&] { return accum_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK accum: setup failed, dynamic lights disabled");
		}))
		return false;

	//	Volumetric cones are best-effort: unlike m_accum_failed above, a setup failure here does not
	//	return; surface lighting keeps working and only the cones are missing (see vol_spot_init).
	r5_stage_ensure(m_vol_spot_ready, m_vol_spot_failed, [&] { return vol_spot_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK vol spot: setup failed, volumetric cones disabled");
		});
	//	pfx_volumetric_mode can change live, so it is asked for every frame and built the first time
	//	it is 1. Best-effort like the cones: the mode is a cvar the .peak volumetrics mod sets and its
	//	pixel pair ships with that mod, so a missing pair is a reported fallback to the slice pass.
	if (1 == ps_pfx_volumetric_mode && m_vol_spot_ready)
	{
		r5_stage_ensure(m_vol_lv_ready, m_vol_lv_failed, [&] { return vol_lv_init(); },
			[&]
			{
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				    "pfx_volumetric_mode 1 requested - r3\\pfx_volumetric_light is unavailable or failed to "
				    "build (the .peak volumetrics mod provides it), lights keep accumulating through the "
				    "standard volumetric path");
			});
	}
	return true;
}

//	The tail every accumulated light shares: the render-target landing check, the GI call and the
//	volumetric cone.
void CRenderTarget::accum_light_finish(R5AccumFrame& af, R5AccumLight& al, CLight_R5* L)
{
	//	Every arm draws its OWN light volume (spot's du_cone, point's du_sphere, or one
	//	du_sphere_part per admitted face), so no shared fullscreen draw follows the arm.
	//
	//	Its landing check stays: the counters say a draw was ISSUED, not where it went. If the
	//	scope opened on another target (anything a shadow sub-pass left staged), the light is fully
	//	accounted for in the census and contributes nothing to the image, a state no other counter
	//	can distinguish. The six-face loop runs its own copy per draw, hence the flag.
	if (!al.point_faces_checked && RenderDebug::Enabled() && rt_Accumulator &&
	    RenderScopeVK.ColorView(0) != rt_Accumulator->pRT)
		++af.n_wrong_rt;

	accum_light_indirect(af, al, L);

	accum_light_volumetric(af, al, L);
}

//	One local light of phase_accumulate's collect pass: the admitted light with its screen bound
//	(and, for a shadowing spot, its atlas size), kept until the execute pass reaches it.
struct R5AccumEntry
{
	CLight_R5* L = nullptr;
	R5AccumLight al;
};

//	Retained scratch of one phase_accumulate call, render thread only (like every file-static
//	here): the collected lights in registration order, the shadowing spots' entry indices in
//	pack-then-placement order, and each pack's span of that order.
struct R5SpotPack
{
	u32 first, count;
};
static xr_vector<R5AccumEntry> s_accum_entries;
static xr_vector<u32> s_spot_order;
static xr_vector<R5SpotPack> s_spot_packs;

//	R4's atlas packing for the shadowing spots (lights_render.cpp, "PHASE_CALC_POOLS"): sort by
//	size descending, then per pack a fresh SMAP_Allocator first-fit pass over what is left, until
//	every tile is placed. A pack's lights render into one clear of the atlas. r__vk_spot_atlas_pack
//	0 puts one light in each pack (the same tiles and shaders, without the batching).
//	Fills each candidate's tile position and pack and the plan s_spot_order/s_spot_packs.
static void r5_spot_atlas_pack(R5AccumFrame& af)
{
	s_spot_order.clear();
	s_spot_packs.clear();
	static xr_vector<u32> pending, rest;
	pending.clear();
	for (u32 i = 0; i < s_accum_entries.size(); ++i)
		if (s_accum_entries[i].al.atlas_candidate)
			pending.push_back(i);
	if (pending.empty())
		return;
	//	Stable only so the plan is deterministic across frames; R4's std::sort leaves ties unspecified.
	std::stable_sort(pending.begin(), pending.end(), [](u32 a, u32 b)
	{
		return s_accum_entries[a].al.tile.size > s_accum_entries[b].al.tile.size;
	});
	const u32 atlas = RImplementation.o.smapsize;
	const u32 cap = r__vk_spot_atlas_pack ? ~0u : 1u;
	SMAP_Allocator pool;
	for (u32 pack = 0; !pending.empty(); ++pack)
	{
		pool.initialize(atlas);
		R5SpotPack span = {u32(s_spot_order.size()), 0};
		rest.clear();
		for (u32 i : pending)
		{
			R5AccumLight& al = s_accum_entries[i].al;
			SMAP_Rect R;
			//	R4's first push of a pool is unconditional, so every pack places at least one tile and
			//	the loop terminates.
			if (span.count < cap && pool.push(R, al.tile.size))
			{
				al.tile.x = u32(R.min.x);
				al.tile.y = u32(R.min.y);
				al.pack = pack;
				s_spot_order.push_back(i);
				++span.count;
				af.n_spot_tile_texels += u64(al.tile.size) * al.tile.size;
			}
			else
				rest.push_back(i);
		}
		s_spot_packs.push_back(span);
		pending.swap(rest);
	}
	af.n_spot_atlas_lights = u32(s_spot_order.size());
	af.n_spot_packs = u32(s_spot_packs.size());
	if (RenderDebug::Enabled())
	{
		//	Every tile inside the atlas and no two tiles of a pack overlapping.
		for (const R5SpotPack& sp : s_spot_packs)
			for (u32 a = sp.first; a < sp.first + sp.count; ++a)
			{
				const R5SmapRect& ta = s_accum_entries[s_spot_order[a]].al.tile;
				bool ok = ta.x + ta.size <= atlas && ta.y + ta.size <= atlas;
				for (u32 b = sp.first; ok && b < a; ++b)
				{
					const R5SmapRect& tb = s_accum_entries[s_spot_order[b]].al.tile;
					ok = ta.x + ta.size <= tb.x || tb.x + tb.size <= ta.x ||
					     ta.y + ta.size <= tb.y || tb.y + tb.size <= ta.y;
				}
				if (!ok)
				{
					RendererLog(ELogCategory::Gap, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
					    "VK spot atlas: tile %u,%u %ux%u overlaps or leaves the %u atlas",
					    ta.x, ta.y, ta.size, ta.size, atlas);
					VERIFY(ok);
				}
			}
	}
}

//	Re-applies a collected light's screen rect, which accum_light_bounds left in RCache while the
//	collect pass walked on to other lights.
static void r5_accum_apply_light_scissor(R5AccumLight& al)
{
	if (al.have_rect)
		RCache.set_Scissor(&al.rect, "r5_light_scissor");
	else
		RCache.set_Scissor(nullptr, "r5_light_scissor(none)");
}

void CRenderTarget::phase_accumulate()
{
	m_vol_spot_written_this_frame = FALSE;
	if (!Valid() || !rt_Accumulator)
		return;
	R5VolumeXformScope restore_world;

	if (!accum_begin())
		return;

	//	FIRST writer into the freshly cleared accumulator: the mounted sun element has no blend and
	//	replaces what it finds, so every local light below must come after it.
	sun_accum();

	R5AccumFrame af;
	r5_accum_frame_begin(af);

	//	Collect pass: admission, screen bound and, for a shadowing spot, occlusion gate and tile size,
	//	for every light, before any depth is rendered. The shared atlas needs every tile of a pack
	//	known before its first caster draw.
	s_accum_entries.clear();
	for (CLight_R5* L : RImplementation.v_all_lights)
	{
		if (!L->get_active())
			continue;

		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;

		if (!r5_accum_admit_light(af, L))
			continue;

		s_accum_entries.emplace_back();
		R5AccumEntry& entry = s_accum_entries.back();
		entry.L = L;
		R5AccumLight& al = entry.al;
		al.is_spot = (type == IRender_Light::SPOT);
		if (!accum_light_bounds(af, al, L))
		{
			s_accum_entries.pop_back();
			continue;
		}

		//	Shadowing lights still accumulate (unshadowed on the degrade path); the log reports the gap.
		if (L->is_shadowing())
			++af.n_shadowing;

		if (al.is_spot && !accum_spot_plan(af, al, L))
			s_accum_entries.pop_back();
	}

	r5_spot_atlas_pack(af);

	//	Execute pass, shadowed spots first as R4 orders them: per pack, one clear of the atlas, every
	//	member's depth into its tile, then the members' accumulation, GI and volumetric cone. The atlas
	//	stays untouched until the next pack's clear, which is after the last cone that samples it.
	for (u32 pack = 0; pack < s_spot_packs.size(); ++pack)
	{
		//	Members read one by one into size_t, not the 8-byte struct copied whole: MSVC 14.52 /O2 kept
		//	such a copy in one 64-bit register and indexed the second loop below with all of it, `count`
		//	in the upper half (an access violation on the first shadowed spot pack).
		const size_t first = s_spot_packs[pack].first;
		const size_t end = first + s_spot_packs[pack].count;
		{
			R5_PHASE(R5P_smap_spot);
			phase_spot_atlas_begin(pack);
			for (size_t k = first; k < end; ++k)
			{
				R5AccumEntry& entry = s_accum_entries[s_spot_order[k]];
				accum_spot_shadow_render(af, entry.al, entry.L);
			}
			//	render_spot_smap's scope replaced the accumulator's: reopen it, LOADING rather than
			//	clearing (every later switch inside a phase loads), so every light accumulated earlier
			//	survives. The scene depth-stencil comes back with it: the mask passes that confine each
			//	light read that depth and write their marker into that stencil.
			r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT, true);
			RCache.set_RT_apply();
		}
		for (size_t k = first; k < end; ++k)
		{
			R5AccumEntry& entry = s_accum_entries[s_spot_order[k]];
			r5_accum_apply_light_scissor(entry.al);
			if (!accum_spot_light(af, entry.al, entry.L))
				continue;
			accum_light_finish(af, entry.al, entry.L);
		}
	}

	//	Everything without a tile: points, unshadowed spots and spots whose shadow map is unavailable.
	for (R5AccumEntry& entry : s_accum_entries)
	{
		if (entry.al.pack != ~0u)
			continue;
		R5AccumLight& al = entry.al;
		r5_accum_apply_light_scissor(al);
		if (al.is_spot)
		{
			if (!accum_spot_light(af, al, entry.L))
				continue;
		}
		else
			accum_point_light(af, al, entry.L);
		accum_light_finish(af, al, entry.L);
	}

	//	Leave scissoring off: the emissive pass re-attaches depth and draws into this same scope and
	//	the UI path sets its own rect, so a stale light rect would clip whichever ran next.
	RCache.set_Scissor(nullptr, "r5_light_scissor(loop end)");
	//	R4's SSFX combine runs only when at least one local volumetric light produced a cone this
	//	frame; sun-only frames skip it.
	m_ssfxvol_active_frame = (af.n_vol_spot || af.n_vol_point) ? Device.dwFrame : u32(-1);

	//	Feed CRender::Statistics (rs_stats) unconditionally so the overlay works without -vkdebug.
	RImplementation.frame_stats.l_point = af.n_point;
	RImplementation.frame_stats.l_spot = af.n_spot;
	RImplementation.frame_stats.l_shadowing = af.n_shadowing;
	RImplementation.frame_stats.l_behind = af.n_behind;
	RImplementation.frame_stats.l_offscreen = af.n_offscreen;
	RImplementation.frame_stats.l_smap_rendered = af.n_smap_rendered;
	RImplementation.frame_stats.l_point_smap_lights = af.n_point_smap_lights;
	RImplementation.frame_stats.l_point_smap_faces = af.n_point_smap_faces;
	RImplementation.frame_stats.l_spot_dropped_no_casters = af.n_spot_dropped_no_casters;
	RImplementation.frame_stats.l_spot_dropped_occluded = af.n_spot_dropped_occluded;
	RImplementation.frame_stats.l_smap_casters = af.n_smap_considered;
	RImplementation.frame_stats.l_smap_draws = af.n_smap_draws;
	RImplementation.frame_stats.l_vol_spot = af.n_vol_spot;
	RImplementation.frame_stats.l_vol_point = af.n_vol_point;

	accum_log_census(af);
}
//////////////////////////////////////////////////////////////////////////
//	R4's depth-downsample element, mounted whole: its own vertex body and pixel body, both
//	reflected into one table. The vertex stage is compiled FIRST because the state block and texture
//	lists below are built from that same table, and a table missing the vertex stage's names would
//	program the wrong slots.
BOOL CRenderTarget::halfdepth_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!r5_screen_geom_ensure())
		return FALSE;

	g_halfdepth_vs = r5_corpus_vs("combine_1", "r5_half_depth_vs", g_halfdepth_table, g_halfdepth_vs);
	if (!g_halfdepth_vs)
		return FALSE;
	//	The plain corpus compile, not the AO helper, whose quality-define retry is for the AO body;
	//	this one reads no quality define.
	g_halfdepth_ps = r5_pp_corpus_compile("depth_downs", g_halfdepth_table, "r5_half_depth");
	if (VK_NULL_HANDLE == g_halfdepth_ps)
		return FALSE;

	//	R4's element state: no depth test, depth write, stencil, blend or culling. It binds no
	//	depth-stencil attachment either, so the stencil recipe is stated off rather than defaulted.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	The two sampler names R4 registers on THIS element, no more: a wider bank would program
	//	slots the body never reflected. No jitter sampler: this element requests none.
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
		//	smp_material wraps W and has its own helper; it is not in the bank above because that
		//	loop sets U and V only.
		r5_prog_smp_material(g_halfdepth_table, code);
		if (!programmed && r5_table_declares_sampler(g_halfdepth_table))
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK half-depth: mounted depth_downs body reflected no known sampler");
			return FALSE;
		}
	}
	g_halfdepth_state = vkState::Create(code);
	if (!g_halfdepth_state)
		return FALSE;

	//	Two lists, one per exposure parity. This pass PRODUCES the downsampled depth, so it binds no
	//	such name itself (nor does R4's element).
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
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK half-depth: 's_position' missing from the mounted depth_downs reflection");
		return FALSE;
	}
	//	Exposure, the one slot that differs between the two lists, and a vertex-stage read. Absent
	//	metering leaves the pool's primed value rather than failing the pass.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		const R_constant* C = g_halfdepth_table.get("s_tonemap");
		if (!C || !rt_LUM_pool[parity])
			continue;
		g_halfdepth_tex[parity]->push_back(
		    std::make_pair(u32(C->samp.index), rt_LUM_pool[parity]->pTexture));
	}

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK half-depth: ready (%ux%u)", rt_half_depth->dwWidth, rt_half_depth->dwHeight);
	return TRUE;
}

//	Fills the downsampled depth from the G-buffer. Runs at the head of the AO slot so both readers
//	(the AO body in this slot and the scene combine later in the frame) see this frame's values. The
//	target's own extent is the raster extent in this backend, so there is no viewport call: R4
//	shrinks its viewport to match a target it created at full size, while this renderer creates the
//	target at the size it means to write.
void CRenderTarget::phase_downsamp()
{
	if (!Valid() || !rt_half_depth)
		return;
	if (!r5_stage_ensure(m_halfdepth_ready, m_halfdepth_failed, [&] { return halfdepth_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK half-depth: setup failed, s_half_depth stays on the stand-in");
		}))
		return;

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

	//	A table built by direct reflection carries no binders, so this pass uploads every global the
	//	mounted closure reads. screen_res stays FULL screen even when the target is half of it: the
	//	body's tap offsets are G-buffer texel steps, not steps in this target.
	RCache.set_c("m_v2w", Device.mInvView);
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("screen_res", sw, sh, 1.f / sw, 1.f / sh);
	//	R4's binder_pos_decompress_params formula, NOT 1.f/mProject._22 (an exact sign negation; see
	//	r5_accum_set_corpus_constants).
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
	             (2.f * horz_tan) / sw, (2.f * vert_tan) / sh);
	//	"ssfx_jitter" needs no manual upload: r5_attach_standard_binders wires the standard binder onto
	//	this table and set_Constants already dispatched it (see r5_accum_set_corpus_constants).

	//	R4's quad for this element: position xy is ALREADY clip space and zw carries the G-buffer
	//	coordinate the mounted vertex body forwards; the coordinate pair carries the noise tile, scaled
	//	by THIS target's extent over the noise texture's size. Corner order is the one the shared quad
	//	index buffer assumes. Colour is declared and unread.
	const float scale_X = hd_w / float(TEX_jitter);
	const float scale_Y = hd_h / float(TEX_jitter);
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, r5_shared_screen_geom().stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, scale_Y); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0u, scale_X, scale_Y); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0u, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, r5_shared_screen_geom().stride());

	//	Geometry before the draw: the mounted vertex body has a real input signature and the pipeline
	//	is built against the bound declaration.
	RCache.set_Geometry(r5_shared_screen_geom());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}



//	rt_ssao's identity: fully unoccluded. The composite samples this target as s_occ for the whole
//	session once it exists, and an existing-but-unwritten target is undefined image memory that the
//	composite's unbound-slot guard cannot answer for, so a frame that will not draw AO still owes the
//	target its 1.0. Forced open with no draw, because a clear armed and never consumed leaks into
//	whichever scope opens next.
static void r5_ssao_clear_identity(ref_rt& rt_ssao)
{
	if (!rt_ssao)
		return;
	r5_set_single_RT(rt_ssao->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssao identity", 1.0f);
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	Ambient occlusion into rt_ssao. Runs after the base pass (which completes the G-buffer) and
//	before the composite, which consumes the result; the exposure meter reads the composed image and
//	needs no ordering against this.
//
//	Layout is the scope machinery's job: opening this scope moves the G-buffer out to shader-read and
//	rt_ssao to colour attachment, and the next scope change moves rt_ssao back. The compute family
//	bypasses that and writes rt_ssao as a storage image.
//
//	Cleared to 1.0 (no occlusion), so a frame in which this does not draw still reads identity, and
//	the composite's own guard turns an unbound slot into 1.0 as well. Losing AO must cost AO, never
//	the frame.
void CRenderTarget::phase_ssao()
{
	//	The console can express an AO configuration this device cannot adopt until it restarts, and
	//	silently dropping that request is worse than refusing it loudly. The console flags are read
	//	live, not the cached shader options (frozen at engine start, so they can never disagree with
	//	themselves), and ahead of the rt_ssao early-out below, so an off-to-on request, where no
	//	target exists at all, is still caught.
	{
		const BOOL live_on = (ps_r_ssao != 0);
		const BOOL live_hdao = live_on && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HDAO);
		const BOOL live_hbao = live_on && !live_hdao && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO);
		//	R4's derivation of the two gates that decide whether the classic pass runs at all, read
		//	LIVE so a console change to either is reported rather than silently deferred.
		const BOOL live_blur = live_on && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR);
		const BOOL live_opt = live_on && !live_hdao &&
		                      ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA);
		const u32 live_mode = !live_on ? 0
		                    : live_hdao ? 2
		                    : (live_hbao || live_opt || !live_blur) ? 0 : 1;
		const BOOL live_ultra = (live_mode == 2) && (ps_r_ssao > 3);
		if ((live_mode != m_ssao_mode || live_ultra != m_ssao_ultra) &&
		    r5_report_once("VK AO: console setting differs from the active target", 5))
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK AO: console AO setting no longer matches the active target - "
			    "off/on and quality/ultra apply at the next display restart; "
			    "switching between the SSAO and HDAO families needs a full engine "
			    "restart");
	}

	if (!Valid() || !rt_ssao)
		return;

	//	Latched both ways: a persistent failure must not recompile and reprint every frame, and a
	//	target rebuild must retry cleanly. Either way the target still owes the composite its
	//	identity (the clear below the drawing path is not reached from here).
	if (!r5_stage_ensure(m_ssao_ready, m_ssao_failed, [&] { return ssao_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK AO: setup failed, ambient occlusion disabled");
		}))
	{
		r5_ssao_clear_identity(rt_ssao);
		return;
	}

	if (m_ssao_ultra)
	{
		//	Storage-image write, not a colour attachment, so none of the attachment/clear machinery
		//	below applies. The dispatch call closes whatever rendering scope was open and owns the
		//	layout transitions; no scope or barrier code belongs here.
		RCache.set_CS((ID3D11ComputeShader*)g_ssao_cs, "r5_hdao_ultra");
		RCache.set_States(g_ssao_state);
		RCache.set_Constants(&g_ssao_cs_table);
		RCache.set_Textures(g_ssao_cs_tex);
		RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
		             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));
		//	One group per output tile, ceil-divided so edge tiles are covered; the kernel bounds-checks
		//	its own writes.
		const u32 gx = (Device.dwWidth + 31) / 32;
		const u32 gy = (Device.dwHeight + 31) / 32;
		RCache.Compute(gx, gy, 1);
		return;
	}

	r5_set_single_RT(rt_ssao->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssao begin", 1.0f);

	//	The raster extent is the bound target's, not always the screen: the mounted ssao family
	//	rasterises at half the screen on each axis. The G-buffer constants below stay full-screen,
	//	the space the G-buffer is in.
	const float ao_w = float(rt_ssao->dwWidth);
	const float ao_h = float(rt_ssao->dwHeight);
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);

	RCache.set_States(g_ssao_state);

	//	Mounted family: R4's own vertex body over R4's own quad stream.
	RCache.set_VS(g_ssao_vs);
	RCache.set_PS((ID3DPixelShader*)g_ssao_ps, "r5_ssao");
	RCache.set_Constants(&g_ssao_table);
	//	The finished exposure entry, not the one this frame's meter is still writing: the vertex
	//	stage samples it.
	RCache.set_Textures(g_ssao_tex[m_lum_cur ^ 1]);

	//	R4's field-of-view compensation on both kernel scalars: the tangent ratio against a fixed
	//	reference angle keeps the sampling radius the same angular size at any zoom.
	const float ref_tan = tan(deg2rad(67.5f));
	const float fov_tan = tan(deg2rad(Device.fFOV));
	RCache.set_c("ssao_noise_tile_factor", 2.0f * ref_tan / fov_tan);
	RCache.set_c("ssao_kernel_size", 150.0f * ref_tan / fov_tan);
	//	Uploaded because R4 uploads them from its AO phase. The stock body declares neither, but a
	//	body reached through the VFS may, and an upload by name is free when the name is absent.
	RCache.set_c("m_v2w", Device.mInvView);
	RCache.set_c("resolution", ao_w, ao_h, 1.f / ao_w, 1.f / ao_h);
	//	The engine-bound globals any mounted G-buffer consumer needs. R4 supplies them through its
	//	blender's standard binders; a table built by direct reflection has none, so this pass uploads
	//	them. All three describe the SCREEN, not this pass's smaller raster extent: the mounted body
	//	scales its own screen-space position into G-buffer space and needs the G-buffer's units.
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("screen_res", sw, sh, 1.f / sw, 1.f / sh);
	//	R4's binder_pos_decompress_params formula (cl_pos_decompress_params), NOT 1.f/mProject._22: the
	//	two are exact negations of each other (build_projection_HAT, _matrix.h, sets _22 = +cot(fovY/2)),
	//	so the reciprocal would mirror gbd.P.xy for every AO-reconstructed pixel this pass feeds into
	//	s_occ, which combine_1.ps samples for its ambient occlusion term.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
	             (2.f * horz_tan) / sw, (2.f * vert_tan) / sh);
	//	"ssfx_jitter" needs no manual upload: r5_attach_standard_binders wires the standard binder onto
	//	this table and set_Constants already dispatched it (see r5_accum_set_corpus_constants).

	//	R4's quad: clip-space corners in .xy, the G-buffer texcoord in .zw, and the jitter texcoord
	//	tiled by the raster extent over the noise texture's size. Corner order is LB, LT, RB, RT, the
	//	winding the shared quad index buffer assumes. The mounted vertex body passes .xy straight to
	//	clip space apart from flipping y, so these are normalised device coordinates, not pixels.
	const float scale_X = ao_w / float(TEX_jitter);
	const float scale_Y = ao_h / float(TEX_jitter);
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, r5_shared_screen_geom().stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0, 0.f, scale_Y); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0, scale_X, scale_Y); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, r5_shared_screen_geom().stride());

	//	Geometry before the draw: the mounted vertex body has a real input signature and the pipeline
	//	is built against the bound declaration.
	RCache.set_Geometry(r5_shared_screen_geom());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

//	Sun shafts: R4's screen-space chain (rendertarget_phase_sunshafts.cpp plus
//	ogse_sunshafts_{mask,blur,final}.ps). Five fullscreen passes: a sky mask, three radial blurs that
//	ping-pong the pair, and one blend into the LDR scene. The mask and the blurs take their formula
//	from the MOUNTED corpus (r3\ogse_sunshafts_mask.ps, r3\ogse_sunshafts_blur.ps), compiled through
//	the shared pp_stage_init/r5_pp_corpus_compile route every post-process stage in this file uses.
//	Both are fullscreen by construction: their PS entry takes v2p_ssss, R5's fullscreen VSOut with
//	the members in the other order (the layout identity pp_stage_init relies on for p_screen).
//	Neither reads a G-buffer channel whose R5 packing differs from R4's (the mask reads rt_Position.z
//	only, and sky there keeps its cleared z = 0, the input is_not_sky's `step(SKY_EPS, depth)`
//	expects), and neither samples the target it writes. Consequences: the blur's iteration count
//	rides the SUN_SHAFTS_QUALITY compile define (25/35/45/55) rather than an R5 constant, so
//	retuning r2_sun_shafts re-keys the shader cache (as every corpus quality option does); and
//	SS_LENGTH, FARPLANE, SKY_EPS and the is_not_sky/normalize_depth helpers come from whichever
//	anomaly_shaders.h / common_defines.h / common_functions.h the mod stack resolves.
//	The final blend takes its formula from the mounted corpus too, on the same route. That body
//	SAMPLES the LDR while producing the composed result, so the draw cannot target the LDR. R4 has
//	the identical problem and solves it by TOPOLOGY: it renders the element into a scratch target
//	and copies that back over the LDR. R5 reproduces that shape, borrowing rt_ssfx_generic_temp as
//	the scratch (the full-res A8R8G8B8 pairing R4 has between its own two generics) and the shared
//	copy stage as the copy, the substitution the fog-scattering and motion-blur passes make for
//	R4's own scratch borrows. Nothing reads that scratch between the SSR pass and fog scattering,
//	the window this pass occupies. An ONE/INVSRCCOLOR blend can reproduce the same arithmetic, but
//	the mounted body owns the formula, and a renderer-side blend that agrees today silently diverges
//	when an override changes it.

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

//	The copy half of R4's scratch-then-copy topology. It has its own source lists rather than the
//	shared copy stage's: CBackend::set_Textures early-outs on list POINTER equality, so a list shared
//	with another pass whose source differs would leave one of the two draws sampling the other's texture.
static STextureList* g_ss_copy_from_scratch = nullptr;

BOOL CRenderTarget::sunshafts_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Corpus formulas off $game_shaders$: pp_stage_init pairs each pixel body with R4's vertex body
	//	for this family and carries the standard R5 define set (SUN_SHAFTS_QUALITY included) into both
	//	the compile and the cache key. No embedded fallback: a corpus file this install lacks fails the
	//	pass, as for every stage on this route.
	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_mask", "r5_sunshafts_mask", g_ss_mask_table, g_ss_mask_ps, g_ss_mask_vs))
		return FALSE;
	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_blur", "r5_sunshafts_blur", g_ss_blur_table, g_ss_blur_ps, g_ss_blur_vs))
		return FALSE;

	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_final", "r5_sunshafts_final", g_ss_final_table, g_ss_final_ps, g_ss_final_vs))
		return FALSE;
	//	The mounted body samples only through smp_rtlinear, and R4's element 4 carries no blend: an
	//	opaque draw into the scratch.
	if (!r5_pp_fixed_function_state(g_ss_final_table, "smp_rtlinear", g_ss_final_state))
		return FALSE;

	//	The copy-back draw fallback needs the shared copy stage, which is lazy and owned by the SSFX
	//	section, so it is stood up here rather than assuming an SSFX pass ran first (sun shafts do not
	//	depend on any SSFX option). The direct image copy is the normal path and needs no shader, so a
	//	failed stage init only removes the fallback.
	r5_stage_ensure(m_ssfx_copy_ready, m_ssfx_copy_failed, [&] { return ssfx_copy_init(); });
	if (!rt_ssfx_generic_temp)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK sunshafts: scratch unavailable, final blend cannot land");
		return FALSE;
	}

	auto make_state = [](R_constant_table& table, LPCSTR sampler, u32 filter) -> vkState*
	{
		const R_constant* smp = table.get(sampler);
		if (!smp)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK sunshafts: '%s' missing from reflection", sampler);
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
		//	All three address modes, always: a defaulted ADDRESSW is a known trap.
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK sunshafts: '%s' missing from reflection", name);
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
	//	R4's element 4 binds s_sun_shafts to the shaft buffer and s_image to the LDR. The corpus body
	//	reads both; the position target and jitter R4 also binds are dead in it and never reach reflection.
	if (!bind_rt(g_ss_final_table, g_ss_final_tex, "s_sun_shafts", rt_sunshafts_1) ||
	    !bind_rt(g_ss_final_table, g_ss_final_tex, "s_image", rt_scene))
		return FALSE;

	xr_delete(g_ss_copy_from_scratch);
	if (m_ssfx_copy_ready)
	{
		g_ss_copy_from_scratch = r5_ssfx_copy_list(rt_ssfx_generic_temp->pTexture);
		if (!g_ss_copy_from_scratch)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK sunshafts: copy-back source lists unavailable");
			return FALSE;
		}
	}

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK sunshafts: screen-space chain ready");
	return TRUE;
}

void CRenderTarget::phase_sunshafts()
{
	if (!Valid() || !m_sunshafts_ok || r__vkdebug_gbuffer)
		return;
	//	R4 gates on both the mode and the weather (its combine calls the phase only for
	//	SCREEN_SPACE/COMBINE, and the phase early-outs on intensity). Dropping either turns five
	//	fullscreen passes into an invisible no-op, so both are kept.
	CEnvDescriptor& env = *g_pGamePersistent->Environment().CurrentEnv;
	//	Gate report, wall-clock throttled and printed BEFORE the gates so a null result is
	//	self-diagnosing: "no shafts" beside "intensity 0.0000" is the weather; beside a live intensity
	//	and a ready chain it is a real defect.
	static u32 ss_logged = 0;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(ss_logged, 1000))
	{
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK sunshafts: mode %u (needs 2 or 3), intensity %.4f (needs > 0.001), chain %s",
		    ps_sunshafts_mode, env.m_fSunShaftsIntensity,
		    m_sunshafts_ready ? "ready" : (m_sunshafts_failed ? "FAILED" : "not compiled yet"));
	}

	//	ps_sunshafts_mode is u32 and the R2SS_ enumerators are int: cast to avoid signed/unsigned.
	if (u32(R2SS_SCREEN_SPACE) != ps_sunshafts_mode && u32(R2SS_COMBINE_SUNSHAFTS) != ps_sunshafts_mode)
		return;
	if (env.m_fSunShaftsIntensity <= 0.001f)
		return;

	if (!r5_stage_ensure(m_sunshafts_ready, m_sunshafts_failed, [&] { return sunshafts_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK sunshafts: setup failed, sun shafts disabled");
		}))
		return;

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	//	R4's params: x exposure, y length, z the per-pass blur weight, w radius.
	Fvector4 params;
	params.set(env.m_fSunShaftsIntensity < 1.f ? env.m_fSunShaftsIntensity * 2.f : 1.f,
	           ps_r2_ss_sunshafts_length, 0.f, ps_r2_ss_sunshafts_radius);
	//	Quality rides on the SUN_SHAFTS_QUALITY compile define for all three stages, as every corpus
	//	quality option does: retuning the console token re-keys the shader cache.

	auto set_common = [&](BOOL with_eye_dir)
	{
		RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
		//	The RAW travel direction, as R4's binder_sun0_dir_w hands the shipped shader: the shafts'
		//	arithmetic depends on its sign.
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
	//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and no vertex colour (the
	//	mounted body applies the position offset itself).
	r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
	                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));

	//	2-4: three radial blurs ping-ponging the pair, R4's weights in order.
	//	2-4: three radial blurs ping-ponging the pair, R4's weights in order. Pass 0 reads _0 writes
	//	_1, pass 1 reads _1 writes _0, pass 2 reads _0 writes _1, so the final pass reads _1.
	static const float weights[3] = {1.0f, 0.7f, 0.3f};
	for (u32 pass = 0; pass < 3; ++pass)
	{
		begin_pass((pass & 1) ? rt_sunshafts_0 : rt_sunshafts_1, g_ss_blur_vs);
		r5_set_pass(g_ss_blur_state, g_ss_blur_ps, "r5_sunshafts_blur",
		            &g_ss_blur_table, g_ss_blur_tex[pass & 1]);
		params.z = weights[pass];
		RCache.set_c("c_sunshafts", params);
		set_common(TRUE);
		//	The same quad as pass 1.
		r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
		                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));
	}

	//	5: R4's element 4, an OPAQUE draw into the scratch: the corpus body samples s_image, so the
	//	LDR is an input here and cannot be the target.
	r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
	RCache.set_VS(g_ss_final_vs);
	r5_set_pass(g_ss_final_state, g_ss_final_ps, "r5_sunshafts_final",
	            &g_ss_final_table, g_ss_final_tex);
	params.z = 0.f;
	RCache.set_c("c_sunshafts", params);
	set_common(FALSE);
	//	Raw env sun colour, no lumscale: the engine applies the lumscale chain on R1 only and hands
	//	every later renderer the descriptor's sun colour as authored.
	RCache.set_c("L_sun_color", env.sun_color.x, env.sun_color.y, env.sun_color.z, 0.f);
	RCache.set_c("sun_shafts_intensity", env.m_fSunShaftsIntensity, env.m_fSunShaftsIntensity,
	             env.m_fSunShaftsIntensity, 0.f);
	//	The same quad as pass 1.
	r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
	                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));

	//	6: R4's copy back into the LDR.
	if (!r5_ssfx_copy_direct(rt_ssfx_generic_temp, rt_scene))
	{
		if (!g_ss_copy_from_scratch)
		{
			static u32 s_ss_copyfail_last = 0;
			if (RenderDebug::Throttled(s_ss_copyfail_last, 5000))
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK sunshafts: copy-back unavailable, this frame's shafts never reached rt_scene");
			return;
		}
		r5_set_single_RT(rt_scene->pRT, nullptr);
		r5_open_overwrite(rt_scene, "sunshafts copy back");
		r5_ssfx_copy_blit(g_ss_copy_from_scratch);
	}
}

//	VOLUMETRIC SUN SHAFTS. The pass draws the corpus pass pair R4 selects for volumetric sun shafts
//	(the mounted sun vertex body with the volumetric-sun pixel body or its min/max twin), resolved
//	through the shader VFS. The renderer supplies the screen quad, constants, resource aliases,
//	sampler semantics and state; the resolved bodies own every formula (ray count, jitter, saturation
//	remap, fog fade), none reproduced here.
//	Invariants:
//	 - The quad reaches the rasteriser as CLIP-SPACE geometry: corners at +-1, z a clip-space depth,
//	   so the transform the vertex body applies must be identity. The same body derives the pass's
//	   screen texgen from that product, so the identity must be uploaded to both.
//	 - The march samples the COARSEST sun cascade: the ray runs the full view distance, and a near
//	   cascade would leave most of it off the map.
//	 - The shadow transform maps VIEW space, the space the corpus hands its body after
//	   reconstructing position from the G-buffer.
//	 - Output is raw additive radiance into the volumetric accumulator, not a tonemapped colour: the
//	   volumetric combine applies the curve once over the sum of every volumetric producer, so this
//	   pass MUST run before that combine.
//	 - Variant selection is per frame, never per install: the min/max body is used exactly on frames
//	   that reduction was built, the plain body otherwise; an install where the min/max body does not
//	   resolve keeps the plain one every frame.

//	One variant. Vertex and pixel stages share a table because they share names; each variant
//	compiles its own vertex module so its vertex reflection lands in its own table.
struct R5VolSunPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	STextureList* tex = nullptr;
};
static R5VolSunPass g_vol_sun;
//	Optional. When it fails to compile the pass runs the plain variant every frame (a coarser shadow
//	test, never a missing one).
static R5VolSunPass g_vol_sun_minmax;
//	The screen quad, over the shared dynamic vertex stream and quad index buffer. Declared POSITION
//	rather than a transformed-position usage: that is the input the corpus vertex body takes, and the
//	layout builder matches declarations to shader inputs by semantic name.
static ref_geom g_vol_sun_geom;
//	The mounted ssfx_volumetric_combine stage. Owned by the SSFX volumetric blur section below
//	(ssfxvolcombine_init / r5_ssfxvolblur_shutdown); declared here because phase_volumetric_spot,
//	earlier in this file, consumes it.
VkShaderModule g_ssfxvolcombine_ps = VK_NULL_HANDLE;
SVS* g_ssfxvolcombine_vs = nullptr;
vkState* g_ssfxvolcombine_state = nullptr;
static R_constant_table g_ssfxvolcombine_table;
STextureList* g_ssfxvolcombine_tex = nullptr;

//	Every device object this pass owns must go before the device does. The vertex handles are pool
//	entries the pool's own shutdown drains, so only the dangling pointers are cleared here. The
//	geometry wraps the shared dynamic stream and index buffer, which device teardown frees, so the
//	reference must not outlive it either.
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


//	Mandatory: without it three VkShaderModules leak per vid_restart, and because the texture lists
//	survive while m_sunshafts_ready resets with the new CRenderTarget, sunshafts_init's bind_rt
//	APPENDS to them, leaving one stale duplicate descriptor pair per restart, each naming a destroyed
//	target that resolves to the stand-in.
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

//	Stands up one variant. `required` is FALSE for the min/max twin: an install whose corpus has no
//	such body is not broken, it just always takes the plain path.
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

	//	No depth attachment and no depth test: the march resolves its own occlusion from the position
	//	target. Additive, as one contributor to a sum. Back-face culled, as R4 asks for this draw.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_CCW);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
	//	Bank samplers at their own reflected slots; which the resolved body declares is its business.
	if (!r5_pp_prog_samplers(pass.table, code, nullptr))
		return !required;
	if (const R_constant* J = pass.table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The shadow comparison sampler, programmed when the body kept it. A body that resolves its own
	//	depth compare (the mounted atmospherics march Gathers s_smap through smp_nofilter and reaches
	//	SampleCmp only in an edge-tap branch its defines compile out) never reflects smp_smap, and DXC
	//	drops the name: absent is a legitimate body, not a broken install. The s_smap check below is
	//	the real gate on a depth source.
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
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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

	//	The quad this pass draws. Position is four floats because the corpus vertex entry takes a
	//	float4; the two texture coordinate sets and the colour are declared because the shared vertex
	//	struct carries them, and a body that ignores one never reflects it.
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
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK volumetric shafts: quad geometry creation failed");
			return FALSE;
		}
	}

	r5_sun_jitter_ensure();
	if (!r5_vol_sun_variant(g_vol_sun, "accum_volumetric_sun_nomsaa", "r5_volumetric_sun",
	                        rt_smap[2], rt_smap_minmax, rt_Position, g_sun_jitter, TRUE))
		return FALSE;
	//	Best effort, silent when absent, and never attempted when the mode resolves OFF for this
	//	session: rt_smap_minmax is never created then (its own Create()-time gate), so a compiled but
	//	unusable minmax body would be dead weight. MMSM_OFF is a session-level verdict, the one
	//	rt_smap_minmax's Create() gate reads, NOT the per-frame r5_use_minmax_sm_this_frame() decision,
	//	which still runs every frame.
	if (CRender::MMSM_OFF != r5_minmax_sm_mode())
		r5_vol_sun_variant(g_vol_sun_minmax, "accum_volumetric_sun_nomsaa_minmax",
		                   "r5_volumetric_sun_minmax", rt_smap[2], rt_smap_minmax, rt_Position,
		                   g_sun_jitter, FALSE);

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK volumetric shafts: ready (minmax variant %s)",
	    (VK_NULL_HANDLE != g_vol_sun_minmax.ps) ? "present" : "absent");
	return TRUE;
}

//	R4's own gate: the mode must be one of the two that select a marched shaft, the quality knob
//	non-zero, the far cascade present and the sun enabled. Zero intensity integrates to black over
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

	if (!r5_stage_ensure(m_volsun_ready, m_volsun_failed, [&] { return volumetric_sun_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK volumetric shafts: setup failed, volumetric mode disabled");
		}))
		return;

	//	Without ssfx_core R4 draws every cascade into one shared map and reduces it after each, so
	//	the far cascade's shafts (accum_direct_volumetric runs right after the far cascade) read a
	//	reduction of the FAR map. This renderer keeps three maps and reduced the near one, so the
	//	reduction the body samples would not describe the map it is paired with: redo it from the far
	//	map (every other reader of the reduction has already run). With ssfx_core R4's reduction comes
	//	from cascade 0 and is paired with the far map, as here, so nothing changes. All maps share one
	//	size without ssfx_core, so the reduction target fits.
	if (!RImplementation.o.ssfx_core && m_smap_minmax_generated && VK_NULL_HANDLE != g_vol_sun_minmax.ps &&
	    g_minmax_tex_far)
		r5_minmax_reduce(rt_smap_minmax, g_minmax_tex_far);

	//	Variant selection: the min/max body has something to read only on a frame whose reduction
	//	was built.
	R5VolSunPass& pass = (m_smap_minmax_generated && VK_NULL_HANDLE != g_vol_sun_minmax.ps)
	                         ? g_vol_sun_minmax
	                         : g_vol_sun;
	const bool mounted_combine =
	    m_ssfxvolcombine_ready && m_ssfxvol_active_frame == Device.dwFrame;
	//	One selection, used by both the bind here and the evidence lane's target_rt field below, so
	//	the log cannot name a target this frame never bound. The mounted combine arm produces the sun
	//	term into the dedicated scratch (opened here with the zero clear the additive march needs,
	//	since the scratch is shared with SSFX TAA) and leaves the loaded accumulator for its own later
	//	sum; sun-only and body-absent frames march into that accumulator directly.
	ref_rt& sun_target = mounted_combine ? rt_ssfx_accum : rt_vol_spot;
	if (!mounted_combine)
		ensure_vol_spot_ready_for_write(nullptr);
	r5_set_single_RT(sun_target->pRT, nullptr);
	if (mounted_combine)
	{
		RenderScopeVK.ClearNextOpen("volumetric sun", 0.f);
		m_vol_sun_written_this_frame = TRUE;
	}
	RCache.set_RT_apply();

	//	The quad, in clip space. The jitter tiling factor rides the second texture coordinate set,
	//	where the shared vertex struct puts it and a body that tiles noise across the screen looks.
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

	//	Identity transform and the screen texgen derived from it: the quad is already in clip space,
	//	so anything else would rasterise it as a patch of world geometry, and the texgen must come
	//	off the same product or the body samples the G-buffer somewhere other than the pixel it shades.
	RCache.set_c("m_WVP", Fidentity);
	const Fmatrix texgen = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.5f, 0.5f, 0.0f, 1.0f
	};
	RCache.set_c("m_texgen", texgen);

	//	VIEW space to the FAR CASCADE's shadow UV + compare depth: the SAME matrix the far hull samples
	//	rt_smap[2] with. R4 passes accum_direct's mShadow straight into accum_direct_volumetric
	//	(r4_rendertarget_accum_direct.cpp), one matrix for both consumers of one map. The PARTIAL
	//	compare transform (m_sun_compare_xform[2] * inv_view) that r5_sun_shadow_xform says is not
	//	interchangeable lacks the clip->UV half-scale/half-offset, so using it would sample the cascade
	//	at 2x stretched, vertically mirrored UVs (the 0.5 offset and the v column at 2x with its sign
	//	flipped): occluders would land on the wrong view-ray depths and the shafts would detach from
	//	the sun.
	Fmatrix inv_view, m_shadow;
	inv_view.invert(Device.mView);
	Fvector sun_dir_view_for_xform;
	Device.mView.transform_dir(sun_dir_view_for_xform, RImplementation.GetSunDirection());
	sun_dir_view_for_xform.normalize_safe();
	r5_sun_shadow_xform(R5_SMAP_CASCADES - 1, inv_view, sun_dir_view_for_xform, m_shadow);
	RCache.set_c("m_shadow", m_shadow);

	//	The sun as a light: view-space travel direction, and the adapted colour the rest of the
	//	frame's sun terms use.
	Fvector sun_v;
	Device.mView.transform_dir(sun_v, RImplementation.GetSunDirection());
	sun_v.normalize_safe();
	RCache.set_c("Ldynamic_dir", sun_v.x, sun_v.y, sun_v.z, 0.f);
	//	Held in a local because the paired R4 log line reports the value that is UPLOADED. R4 prints
	//	Lights.sun_adapted's colour, which already has this lumscale chain applied (Light_DB.cpp);
	//	printing the raw descriptor colour would make a correct upload read 2.2x dark against R4.
	const Fvector sun_c_adapted = {
	    env.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	    env.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	    env.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z};
	RCache.set_c("Ldynamic_color", sun_c_adapted.x, sun_c_adapted.y, sun_c_adapted.z, 0.f);
	RCache.set_c("sun_shafts_intensity", env.m_fSunShaftsIntensity, env.m_fSunShaftsIntensity,
	             env.m_fSunShaftsIntensity, 0.f);

	//	The span the marched cascade covers, from the eye to the sun's far limit. Declared by some
	//	bodies and read by others.
	{
		extern float OLES_SUN_LIMIT_27_01_07;
		RCache.set_c("volume_range", 0.f, OLES_SUN_LIMIT_27_01_07, 0.f, 0.f);
	}

	//	Distance fog in the packing the shared binder uses, so the body's own fade reaches the same
	//	answer as the rest of the frame.
	{
		const float n = env.fog_near, f = env.fog_far;
		const float r = (f > n) ? 1.f / (f - n) : 0.f;
		RCache.set_c("fog_params", -n * r, n, f, r);
	}

	//	Screen size, position decompression and the jitter offset the G-buffer reconstruction needs.
	r5_accum_set_corpus_constants();

	//	Paired volumetric-sun evidence lane (R4 logs the matching record in
	//	xrRenderPC_R4/r4_rendertarget_accum_direct.cpp's accum_direct_volumetric). Shared prefix/field
	//	order: fog + SSFX scattering gate, then sun active/variant/slices/target/src/intensity/dir/
	//	color. slices=n/a on BOTH sides: this is a full-screen raymarched quad (2 tris), not R4's
	//	sliced-geometry local-light path (VOLUMETRIC_SLICES in r4_rendertarget_accum_spot_geom.cpp), so
	//	neither renderer has a slice count for the sun arm. The r5_only tail is deliberately unpaired:
	//	R4's sun target is invariant (its phase binds rt_Generic_2 in both branches) while R5
	//	alternates between two full-resolution targets with identical dims, so the name is the only
	//	field that tells them apart. It sits after every shared field, keeping the paired prefix
	//	diffable line-for-line.
	if (RenderDebug::Enabled())
	{
		static u32 s_volsun_last = 0;
		if (RenderDebug::Throttled(s_volsun_last, 1000))
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol sun: fog_near=%.1f fog_far=%.1f fog_density=%.3f ssfx_fog=%s ssfx_fog_height=%.1f "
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


//	Tonemaps the completed volumetric sum once and adds it to the scene. The mounted SSFX path first
//	sums the sun scratch and blurred local term into rt_vol_spot; the legacy path has both producers
//	write that target directly. The curve is not linear, so the SUM must be tonemapped, not each
//	producer's share.
void CRenderTarget::phase_volumetric_spot()
{
	if (!Valid() || r__vkdebug_gbuffer)
		return;

	//	The fluid raycast draw call site, the one place this file issues it. Unconditional ahead of
	//	the accumulator gate below, which names a DIFFERENT feature: gating fluid on it would silence
	//	every fog volume wherever volumetric lighting happens to be unavailable. r5_fluid_draw() carries
	//	its own o.volumetricfog / volume-count / sim-ready gates and checks rt_scene itself.
	r5_fluid_draw();
	const bool mounted_combine =
	    m_ssfxvolcombine_ready && m_ssfxvol_active_frame == Device.dwFrame;
	if (mounted_combine)
	{
		//	The combine reads the sun scratch, so it must hold this frame's term or zeros: a frame
		//	whose sun march did not run would otherwise hand it whatever SSFX TAA left there. Consumed
		//	here so a stale TRUE cannot survive into a later frame that skips the blur's reset.
		if (!m_vol_sun_written_this_frame)
		{
			r5_set_single_RT(rt_ssfx_accum->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("ssfx_volblur sun zero", 0.f);
			RCache.set_RT_apply();
		}
		m_vol_sun_written_this_frame = FALSE;
		//	The sum rewrites every pixel of rt_vol_spot, so the unblurred cones it held are dead.
		r5_set_single_RT(rt_vol_spot->pRT, nullptr);
		r5_open_overwrite(rt_vol_spot, "ssfx_volumetric_combine");
		RCache.set_VS(g_ssfxvolcombine_vs);
		r5_set_pass(g_ssfxvolcombine_state, g_ssfxvolcombine_ps,
		            "r5_ssfx_volumetric_combine", &g_ssfxvolcombine_table,
		            g_ssfxvolcombine_tex);
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
		                    color_rgba(0, 0, 0, 255));
	}

	//	Nothing wrote the accumulator this frame, so there is nothing to add, and it holds a previous
	//	frame's contents, not zeros. A mounted combine frame always has a writer: m_ssfxvol_active_frame
	//	is set only by the cone writer, which cleared rt_vol_spot first.
	if (!m_vol_spot_written_this_frame)
		return;
	if (!r5_vol_combine_init(rt_scene, rt_vol_spot, rt_LUM_pool, rt_Position))
		return;

	if (VK_NULL_HANDLE == g_vol_spot_combine_ps || !g_vol_spot_combine_vs ||
	    !r5_shared_screen_geom())
		return;

	//	MRT low+high, R4's unconditional pairing. The mounted body always writes both, so the
	//	!m_bloom_ok arm loses `high` to a missing attachment rather than a second compiled shape.
	if (m_bloom_ok)
		r5_set_dual_RT(rt_scene->pRT, rt_bloom_src->pRT, nullptr);
	else
		r5_set_single_RT(rt_scene->pRT, nullptr);
	//	The MOUNTED r3\combine_1.vs, not g_comp_vs: it consumes a real POSITIONT/TEXCOORD0 vertex
	//	stream and reads s_tonemap itself.
	RCache.set_VS(g_vol_spot_combine_vs);
	RCache.set_States(g_vol_spot_combine_state);
	RCache.set_PS((ID3DPixelShader*)g_vol_spot_combine_ps, "r5_combine_vol_spot");
	RCache.set_Constants(&g_vol_spot_combine_table);
	//	[m_lum_cur ^ 1], the SAME entry phase_composite reads. The flip happens in phase_luminance,
	//	nested inside phase_bloom, which runs AFTER this pass, so here m_lum_cur still names the entry
	//	phase_luminance overwrites later this frame: a scale two frames old, racing its own write. The
	//	shaft would be exposed with a different scale than the frame it is added to and, since only the
	//	shaft takes this second lookup, would flicker while the scene stayed steady.
	//	The list carries BOTH stages' textures: s_vollight (pixel t0) and s_tonemap (vertex t0).
	RCache.set_Textures(g_vol_spot_combine_tex[m_lum_cur ^ 1]);
	//	The mounted PIXEL body's only constant: it Loads s_vollight at int3(tc0.xy * screen_res.xy, 0),
	//	in the (w, h, 1/w, 1/h) convention every pass here uploads; rt_vol_spot is created at exactly
	//	m_width/m_height == Device's. combine_1.vs reads no constant (its transform is pure P).
	RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
	             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));

	//	R4's four vertices (r4_rendertarget_phase_combine.cpp): FVF::TL::set(x, y, z, w, color, u, v),
	//	so P.xy is ALREADY clip space (combine_1.vs only flips y) and P.zw carries tc0, which is why
	//	the numbers repeat in the uv slot: combine_1.vs writes tc0 = P.zw and tcJ = uv, and this
	//	pass's PS declares only tc0. Colour is 0 and read by nothing (combine_volumetric.ps's `_input`
	//	declares no COLOR) but stays in the declaration as on R4.
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, r5_shared_screen_geom().stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, 1.f); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0u, 1.f, 1.f); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0u, 1.f, 0.f); pv++;
	RCache.Vertex.Unlock(4, r5_shared_screen_geom().stride());

	//	R4 wraps this draw in set_ColorWriteEnable(RED|GREEN|BLUE) so the destination alpha survives a
	//	body that writes alpha 0 to both targets. The state this pass creates expresses it in the
	//	blend instead (SRCBLENDALPHA ZERO / DESTBLENDALPHA ONE, i.e. dest*1 + src*0), so no mask is set.
	RCache.set_Geometry(r5_shared_screen_geom());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	//	combine_ran answers what the target's image cannot: whether the mounted SSFX combine draw
	//	issued, or the frame simply had nothing to combine. Both halves of the ratio are counted HERE,
	//	at the report, so numerator and denominator cover the same population (frames that got past
	//	the accumulator-empty and combine-state early returns above), and the window resets on emit,
	//	so the pair is per-window, not whole-run.
	static u32 s_volspot_mrt_last = 0;
	static u32 s_combine_frames = 0;
	static u32 s_combine_ran = 0;
	if (RenderDebug::Enabled())
	{
		++s_combine_frames;
		if (mounted_combine)
			++s_combine_ran;
		if (RenderDebug::Throttled(s_volspot_mrt_last, 5000))
		{
			RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK vol-spot combine: MRT high %s (m_bloom_ok %s) | combine_ran %u/%u frames reaching this census",
			    m_bloom_ok ? "active -> rt_bloom_src" : "SKIPPED",
			    m_bloom_ok ? "yes" : "no", s_combine_ran, s_combine_frames);
			s_combine_frames = 0;
			s_combine_ran = 0;
		}
	}
}

//////////////////////////////////////////////////////////////////////////
//	The DEFER_RAIN set: compile the three passes, program their states, and resolve the
//	flowing-water map. Fails as a unit; failure costs wetness alone (the latch pattern every other
//	pass uses).

//	Rain pass state: one mounted pixel module, one mounted vertex module, one reflection, one state
//	and one resource list per element. Separate tables are required (see rain_init: one shared
//	vertex handle would starve two of the three).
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
//	R4's quad stream for this family, shared by the three elements.
static ref_geom g_rain_geom;
//	Registry assets under their own logical names, created once and never repointed; their
//	presence steers nothing.
static ref_texture g_waterfall;
static ref_texture g_watervol;
//	The 2D stand-in for s_water on packs whose rain patch declares it Texture2D without the ripple target.
static ref_texture g_waterbump2d;


BOOL CRenderTarget::rain_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	//	The noise table the mounted bodies may sample, built before the binds so an element declaring
	//	a jitter slot has real content.
	if (!r5_ssao_jitter_ensure())
		return FALSE;

	//	The sunmask provider is created HERE, not relied on from another pass's init, so a first rainy
	//	frame arriving before that pass ran does not latch rain off for the session.
	if (!g_sunmask)
		g_sunmask.create(r2_sunmask);

	//	One mounted vertex module PER element though all three compile the same stub: the compile
	//	merges that stub's vertex constants into the consumer's own table, so one shared handle would
	//	leave two of the three tables without them. An override that adds a vertex constant must reach
	//	its own element.
	g_rain_patch_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_patch_vs",
	                               g_rain_patch_table, g_rain_patch_vs);
	g_rain_applyn_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_apply_n_vs",
	                                g_rain_applyn_table, g_rain_applyn_vs);
	g_rain_applyg_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_apply_g_vs",
	                                g_rain_applyg_table, g_rain_applyg_vs);
	if (!g_rain_patch_vs || !g_rain_applyn_vs || !g_rain_applyg_vs)
		return FALSE;
	//	SMAP_size is the rain shelter map's own grid (s_smap). With no shelter map (m_rain_smap_size
	//	0) the scope is a no-op and the configured size stands, which nothing samples.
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

	//	The material LUT, created only if one of the three elements reflects it, so it is demanded
	//	after the compiles above whose reflection answers the question. A closure that never samples
	//	the table costs nothing.
	if (g_rain_patch_table.get("s_material") || g_rain_applyn_table.get("s_material") ||
	    g_rain_applyg_table.get("s_material"))
	{
		if (!r5_material_lut_ensure())
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK rain: material LUT unavailable");
			return FALSE;
		}
	}

	//	R4's stream for this family, shared by all three elements (identical declaration and stride).
	g_rain_geom.create(FVF::F_TL2uv, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_rain_geom)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK rain: quad geometry creation failed");
		return FALSE;
	}

	//	Registry assets under their own logical names, resolved by the VFS like any asset. Created
	//	unconditionally and never inspected: whether a body samples either is the body's business, and
	//	their presence must not steer any renderer decision.
	if (!g_waterfall)
		g_waterfall.create("water\\water_flowing_nmap");
	if (!g_watervol)
		g_watervol.create("water\\water_SBumpVolume");
	if (!g_waterbump2d)
		g_waterbump2d.create("fx\\water_sbumpvolume");

	//	Depth, stencil and cull are identical for all three elements: depth TESTED with an inverted
	//	compare and NOT written, stencil comparing bit 0 against 1 and writing nothing, no culling.
	//	That state selects live G-buffer pixels, so no body needs a coverage test of its own.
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
	//	Every reflected standard sampler, each at its own reflected slot; which an element declares is
	//	its business. The shadow comparison sampler additionally needs its compare mode, which the
	//	generic bank cannot express.
	auto prog_samplers = [](R_constant_table& table, SimulatorStates& code) -> BOOL
	{
		if (!r5_pp_prog_samplers(table, code, nullptr))
			return FALSE;
		//	The generic bank has no material recipe, and this sampler's W must wrap where its U and V
		//	clamp, so the shared helper programs it.
		r5_prog_smp_material(table, code);
		//	The generic recipe supplies this sampler's filtering and U/V wrap. The third coordinate
		//	addresses animated volume time, so it must wrap rather than clamp or the animation freezes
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
	//	The normal element writes RED and GREEN only (the two channels the position target carries a
	//	normal in) and does not blend.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN);
		if (!prog_samplers(g_rain_applyn_table, code))
			return FALSE;
		g_rain_applyn_state = vkState::Create(code);
	}
	//	The gloss element multiplies the destination by its own output on RGB and leaves alpha summed,
	//	writing every channel. The factors are the contract; no renderer-side clamp or formula belongs
	//	here.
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
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK rain: pipeline state creation failed");
		return FALSE;
	}

	//	Resource aliases, bound BY REFLECTION: an element gets a binding for a name only if it
	//	declares one, so an arbitrary override can read a different subset without renderer knowledge
	//	of which body resolved. A name absent from a table is skipped, never defaulted.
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
	//	s_water is a different resource per shader family, told apart by the dimension the body
	//	declared (R4, dx10RainBlender.cpp, binds $user$ssfx_rain_ripples for it on SSS24): a 2D slot
	//	takes the ripple target when the water-data module owns it, else the 2D bump map; any other
	//	dimension takes the bump volume.
	auto water_for = [](const R_constant& C) -> CTexture*
	{
		if (C.vk_dim != R_constant::VK_DIM_2D)
			return g_watervol._get();
		if (CTexture* ripples = r5_ssfx_rain_ripples_texture())
			return ripples;
		return g_waterbump2d._get();
	};
	//	`skip_alias` names one alias this element must NOT receive though it declares it. Exactly one
	//	element needs it: apply-normal WRITES rt_Position while its closure declares s_position against
	//	the same image. R4 is in that state too (dx10RainBlender's case 2 declares s_position and
	//	draw_rain binds rt_Position as the render target) and D3D unbinds the view, so R4's
	//	apply-normal body reads zero. Leaving the slot unbound lands the same zero through the
	//	descriptor fallback and avoids sampling an image that is also a colour attachment (undefined
	//	without an explicit feedback-loop layout). The other two elements read a real position:
	//	patch-normal writes rt_rain_patch and apply-gloss writes rt_Color.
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
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK rain: '%s' is declared but its source is unavailable", a.name);
				return FALSE;
			}
			list->push_back(std::make_pair(u32(C->samp.index), ref_texture(tex)));
		}
		//	The numbered noise slots, by the same rule: only what is declared.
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

	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK rain: mounted wet-surface set ready");
	return TRUE;
}


//	R4's deferred wet-surface block, gated the same way and run at the same point in the frame:
//	after the scene phase's last G-buffer writer and before sky, distort and accumulate, so occlusion
//	and lighting consume the wet normals and gloss.
//
//	Three mounted elements in a fixed order (patch into the scratch, apply the normal, apply the
//	gloss), each an indexed quad with scene depth attached. Coverage is the depth and stencil state,
//	not a shader test: an inverted depth compare plus stencil bit 0 selects exactly the G-buffer
//	pixels R4 selects.
//	pixels R4 selects.
void CRenderTarget::phase_rain()
{
	if (!Valid() || !rt_rain_patch || !rt_Depth)
		return;
	if (!ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
		return;
	//	R4's selector: rain density when the gloss method is the base one, otherwise the accumulated
	//	wetness. Drives the gate only; the bodies read the environment's rain density either way
	//	(draw_rain).
	const float density = (ps_ssfx_gloss_method == 0)
	                           ? g_pGamePersistent->Environment().CurrentEnv->rain_density
	                           : g_pGamePersistent->Environment().wetness_factor;
	if (density < EPS_L)
		return;
	const float env_rain_density = g_pGamePersistent->Environment().CurrentEnv->rain_density;
	if (!r5_stage_ensure(m_rain_ready, m_rain_failed, [&] { return rain_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK rain: setup failed, wet surfaces disabled");
		}))
		return;

	//	R4's per-frame constants for this family. The light direction and the two world axes arrive in
	//	VIEW space; the shadow transform is texture-space and applied to a view-space position, so the
	//	inverse view is folded into it here rather than in a body.
	//	The rain direction MUST be the axis the rain depth target was rendered along, or the shadow
	//	transform below and the direction the body shades with describe different lights. That target
	//	is a straight-down ortho over the wet range, so the direction is straight down; there is no
	//	separate authored rain vector.
	Fvector L_dir, W_dirX, W_dirZ;
	Device.mView.transform_dir(L_dir, Fvector().set(0.f, -1.f, 0.f));
	L_dir.normalize_safe();
	Device.mView.transform_dir(W_dirX, Fvector().set(1.f, 0.f, 0.f));
	W_dirX.normalize_safe();
	Device.mView.transform_dir(W_dirZ, Fvector().set(0.f, 0.f, 1.f));
	W_dirZ.normalize_safe();

	const float smapsize = float(m_rain_smap_size ? m_rain_smap_size : 1);
	const float texel_offset = .5f / smapsize;
	//	R4's receiver bias is -0.0001 of clip depth over a 3000 m ortho depth span (three times
	//	r4_R_rain.cpp's 1000 m offset), 0.3 m in the world. The rain map here spans far less, so the
	//	same world bias is a larger clip fraction: the span comes from the rain transform itself (the
	//	rain axis is straight down), not from the constant that built it.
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
	//	R4 order: (adjust*rain)*InvView, not InvView*(adjust*rain): mulB_44 post-multiplies the CURRENT
	//	m_shadow (adjust*rain) by InvView, where mulA_44 would pre-multiply it.
	m_shadow.mulB_44(Device.mInvView);

	//	R4's quad: clip-space corners, the depth of a point the rain range out along the view axis (so
	//	the inverted depth compare keeps the near field), and the noise tiling factor on the second
	//	coordinate set.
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

	//	Uploaded per element: each owns its own table and an upload reaches only the currently bound
	//	one. A name a body does not declare is a no-op, which is the point of binding by name: an
	//	override decides what it reads.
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

	//	Geometry before the vertex shader: a mounted stub has a real input signature and the pipeline
	//	is built against the bound declaration.
	auto draw_element = [&](ref_rt& target, vkState* state, SVS* vs, VkShaderModule ps,
	                        LPCSTR dbg, R_constant_table& table, STextureList* tex)
	{
		r5_set_single_RT(target->pRT, rt_Depth->pZRT, true);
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

//	LEVEL-LOAD PIPELINE PREWARM for the lighting, volumetric and rain passes. Each is conditional
//	on gameplay (a shadowed campfire, a volumetric spot, rain), so without this each would compile
//	its pipelines on the frame the player first meets it. The collector runs the same lazy init
//	phase_accumulate / phase_rain run, under the same latches and gates, then offers every pipeline
//	those draw sites can bind.
//
//	A pipeline key is (vs, ps, declaration, blend signature, fill mode, topology class, attachment
//	formats). Cull, depth, stencil and scissor are dynamic state and not part of it, so the per-draw
//	stencil programs of the mask and accumulate draws need no variants. None of these draws raise a
//	set_ColorWriteEnable override (only the sun cascades do), so every descriptor leaves cw_override
//	false and the state's own write mask (already in the blend signature) applies.
namespace
{
struct R5AccumWarmScope
{
	u32 count = 0;
	VkFormat color[4] = {VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED,
	                     VK_FORMAT_UNDEFINED};
	VkFormat depth = VK_FORMAT_UNDEFINED;
};

VkFormat r5_warm_color_format(ref_rt& rt)
{
	return (rt && rt->pRT) ? RenderTargetsVK.FormatOf((VkImageView)rt->pRT) : VK_FORMAT_UNDEFINED;
}

//	r5_set_single_RT(color, rt_Depth): one colour target, the scene depth. An empty scope (count 0)
//	means a target is missing and nothing is emitted.
R5AccumWarmScope r5_warm_scope_single(ref_rt& color, ref_rt& depth)
{
	R5AccumWarmScope s;
	const VkFormat c = r5_warm_color_format(color);
	const VkFormat d = (depth && depth->pZRT) ? RenderTargetsVK.FormatOf((VkImageView)depth->pZRT)
	                                          : VK_FORMAT_UNDEFINED;
	if (VK_FORMAT_UNDEFINED == c || VK_FORMAT_UNDEFINED == d)
		return s;
	s.count = 1;
	s.color[0] = c;
	s.depth = d;
	return s;
}

struct R5AccumWarmEmitter
{
	R5PrewarmEmitFn emit;
	void* ctx;

	void one(SVS* vs, VkShaderModule ps, const vkState* state, const R_constant_table* table,
	         LPCSTR name, const SDeclaration* decl, const R5AccumWarmScope& sc) const
	{
		if (!sc.count || !vs || VK_NULL_HANDLE == ps || !state || !decl)
			return;
		R5PrewarmPassDesc d;
		d.vs = vs;
		d.ps = ps;
		d.state = state;
		d.decl = decl;
		d.ctable = table;
		d.ps_name = name;
		d.color_count = sc.count;
		for (u32 i = 0; i < 4; ++i)
			d.color[i] = sc.color[i];
		d.depth = sc.depth;
		emit(d, ctx);
	}

	//	The same pass over each light-volume hull in `shapes` (bit per R5_LV_*). The three hulls
	//	share one POSITION declaration, so the key is identical and is emitted once.
	void hulls(const R5AccumPass& p, VkShaderModule ps, u32 shapes, const R5AccumWarmScope& sc) const
	{
		const SDeclaration* seen[R5_LV_COUNT] = {};
		u32 n_seen = 0;
		for (u32 k = 0; k < R5_LV_COUNT; ++k)
		{
			if (!(shapes & (1u << k)) || !g_lv_geom[k] || !g_lv_geom[k]->dcl)
				continue;
			const SDeclaration* decl = g_lv_geom[k]->dcl._get();
			bool dup = false;
			for (u32 i = 0; i < n_seen; ++i)
				dup = dup || seen[i] == decl;
			if (dup)
				continue;
			seen[n_seen++] = decl;
			one(p.vs, ps, p.state, &p.table, p.dbg, decl, sc);
		}
	}

	//	Point shadow-sampling elements: one body per shadow-map size rung, and a draw takes the rung of
	//	whatever face map its light renders, so every rung is live.
	void buckets(const R5AccumPass& p, u32 shapes, const R5AccumWarmScope& sc) const
	{
		for (VkShaderModule ps : p.ps_bucket)
			hulls(p, ps, shapes, sc);
	}
};

enum
{
	R5_WARM_ALL_HULLS = (1u << R5_LV_SPHERE) | (1u << R5_LV_CONE) | (1u << R5_LV_SPHERE_PART)
};
} // namespace

void r5_accum_collect_prewarm(CRenderTarget& rt, R5PrewarmEmitFn emit, void* ctx)
{
	//	phase_accumulate's own entry condition.
	if (!emit || !rt.Valid() || !rt.rt_Accumulator)
		return;
	const R5AccumWarmEmitter out{emit, ctx};

	//	Local lights. Same latch as phase_accumulate: a failed init is never retried and reports the
	//	same line.
	r5_stage_ensure(rt.m_accum_ready, rt.m_accum_failed, [&] { return rt.accum_init(); },
		[&]
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK accum: setup failed, dynamic lights disabled");
		});

	if (rt.m_accum_ready)
	{
		//	phase_accumulate draws every pass below with the accumulator as the sole colour target and
		//	the scene depth attached.
		const R5AccumWarmScope acc = r5_warm_scope_single(rt.rt_Accumulator, rt.rt_Depth);

		//	Stencil mask: colour-less, drawn over the spot cone, the point sphere and each point
		//	face's sphere part.
		out.hulls(g_accum_mask, g_accum_mask.ps, R5_WARM_ALL_HULLS, acc);
		//	phase_occq issues the same mask draw inside the G-buffer scope (four colour targets) over a
		//	spot cone or a point face's sphere part.
		if (RImplementation.o.light_occq && rt.rt_Position && rt.rt_Color && rt.rt_Heat && rt.rt_MotionVectors &&
		    rt.rt_Depth && rt.rt_Depth->pZRT)
		{
			R5AccumWarmScope gb;
			gb.count = 4;
			gb.color[0] = r5_warm_color_format(rt.rt_Position);
			gb.color[1] = r5_warm_color_format(rt.rt_Color);
			gb.color[2] = r5_warm_color_format(rt.rt_Heat);
			gb.color[3] = r5_warm_color_format(rt.rt_MotionVectors);
			gb.depth = RenderTargetsVK.FormatOf((VkImageView)rt.rt_Depth->pZRT);
			bool formats_ok = VK_FORMAT_UNDEFINED != gb.depth;
			for (VkFormat f : gb.color)
				formats_ok = formats_ok && VK_FORMAT_UNDEFINED != f;
			if (!formats_ok)
				gb.count = 0;
			out.hulls(g_accum_mask, g_accum_mask.ps, (1u << R5_LV_CONE) | (1u << R5_LV_SPHERE_PART),
			          gb);
		}

		//	Marker reset: full-screen quad over the shared screen stream.
		if (g_accum_marker_clear.vs && r5_shared_screen_geom() && r5_shared_screen_geom()->dcl)
			out.one(g_accum_marker_clear.vs, g_accum_marker_clear.ps, g_accum_marker_clear.state,
			        &g_accum_marker_clear.table, g_accum_marker_clear.dbg,
			        r5_shared_screen_geom()->dcl._get(), acc);

		//	Point: the single sphere for an unshadowed light; a shadowed one draws one sphere part per
		//	face (translucent faces use their own body).
		out.hulls(g_accum_pt_unshadowed, g_accum_pt_unshadowed.ps, 1u << R5_LV_SPHERE, acc);
		if (rt.m_point_smap_ok)
		{
			out.buckets(g_accum_pt_shadowed, 1u << R5_LV_SPHERE_PART, acc);
			out.buckets(g_accum_pt_transluent, 1u << R5_LV_SPHERE_PART, acc);
		}
		//	Spot: always the cone.
		out.hulls(g_accum_sp_unshadowed, g_accum_sp_unshadowed.ps, 1u << R5_LV_CONE, acc);
		if (rt.m_spot_smap_ok)
		{
			out.hulls(g_accum_sp_shadowed, g_accum_sp_shadowed.ps, 1u << R5_LV_CONE, acc);
			out.hulls(g_accum_sp_normal, g_accum_sp_normal.ps, 1u << R5_LV_CONE, acc);
		}
		//	GI reflected sample: only drawn while r2_gi is on.
		if (ps_r2_ls_flags.test(R2FLAG_GI))
			out.hulls(g_accum_reflected, g_accum_reflected.ps, 1u << R5_LV_SPHERE, acc);

		//	Volumetric cones. Init is phase_accumulate's, unconditional and best effort; only the
		//	emission follows the live draw gates.
		r5_stage_ensure(rt.m_vol_spot_ready, rt.m_vol_spot_failed, [&] { return rt.vol_spot_init(); },
			[&]
			{
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Error,
				    ERendererLogVisibility::MainAndDedicated,
				    "VK vol spot: setup failed, volumetric cones disabled");
			});
		//	r3\pfx_volumetric_light ships with the .peak volumetrics mod, so it is built only when
		//	pfx_volumetric_mode already asks for it, as phase_accumulate does.
		if (1 == ps_pfx_volumetric_mode && rt.m_vol_spot_ready)
		{
			r5_stage_ensure(rt.m_vol_lv_ready, rt.m_vol_lv_failed, [&] { return rt.vol_lv_init(); },
				[&]
				{
					RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning,
					    ERendererLogVisibility::MainAndDedicated,
					    "pfx_volumetric_mode 1 requested - r3\\pfx_volumetric_light is unavailable or failed "
					    "to build (the .peak volumetrics mod provides it), lights keep accumulating through "
					    "the standard volumetric path");
				});
		}
		if (rt.m_vol_spot_ready && ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS))
		{
			//	Cones draw into rt_vol_spot with the scene depth attached.
			const R5AccumWarmScope vol = r5_warm_scope_single(rt.rt_vol_spot, rt.rt_Depth);
			if (g_vol_slice_geom && g_vol_slice_geom->dcl)
			{
				const SDeclaration* decl = g_vol_slice_geom->dcl._get();
				for (VkShaderModule ps : g_vol_spot_ps_bucket)
					out.one(g_vol_spot_vs, ps, g_vol_spot_state, &g_vol_spot_table, "r5_vol_spot",
					        decl, vol);
			}
			//	pfx_volumetric_mode 1 draws the light's own hull instead: the spot cone or one sphere part
			//	per point face.
			if (rt.m_vol_lv_ready)
			{
				const SDeclaration* seen[R5_LV_COUNT] = {};
				u32 n_seen = 0;
				for (u32 k : {u32(R5_LV_CONE), u32(R5_LV_SPHERE_PART)})
				{
					if (!g_lv_geom[k] || !g_lv_geom[k]->dcl)
						continue;
					const SDeclaration* decl = g_lv_geom[k]->dcl._get();
					bool dup = false;
					for (u32 i = 0; i < n_seen; ++i)
						dup = dup || seen[i] == decl;
					if (dup)
						continue;
					seen[n_seen++] = decl;
					for (VkShaderModule ps : g_vol_lv_ps_bucket)
						out.one(g_vol_lv_vs, ps, g_vol_lv_state, &g_vol_lv_table, "r5_vol_lv", decl,
						        vol);
				}
			}
			//	phase_volumetric_spot's tonemap-and-add: MRT rt_scene + rt_bloom_src (or rt_scene alone
			//	without the bloom set), no depth, over the shared screen stream. Built by vol_spot_init.
			if (g_vol_combine_ready && rt.rt_scene && r5_shared_screen_geom() &&
			    r5_shared_screen_geom()->dcl)
			{
				R5AccumWarmScope comb;
				comb.color[0] = r5_warm_color_format(rt.rt_scene);
				comb.count = 1;
				if (rt.m_bloom_ok)
				{
					comb.color[1] = r5_warm_color_format(rt.rt_bloom_src);
					comb.count = 2;
				}
				bool formats_ok = true;
				for (u32 i = 0; i < comb.count; ++i)
					formats_ok = formats_ok && VK_FORMAT_UNDEFINED != comb.color[i];
				if (!formats_ok)
					comb.count = 0;
				out.one(g_vol_spot_combine_vs, g_vol_spot_combine_ps, g_vol_spot_combine_state,
				        &g_vol_spot_combine_table, "r5_combine_vol_spot",
				        r5_shared_screen_geom()->dcl._get(), comb);
			}
		}
	}

	//	Wet surfaces: phase_rain's own entry gates. Rain density is a runtime value, so the flag and
	//	the target are all that can be asked at load.
	if (rt.rt_rain_patch && rt.rt_Depth && ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
	{
		r5_stage_ensure(rt.m_rain_ready, rt.m_rain_failed, [&] { return rt.rain_init(); },
			[&]
			{
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Error,
				    ERendererLogVisibility::MainAndDedicated,
				    "VK rain: setup failed, wet surfaces disabled");
			});
		if (rt.m_rain_ready && g_rain_geom && g_rain_geom->dcl)
		{
			const SDeclaration* decl = g_rain_geom->dcl._get();
			//	draw_element's targets, in its order: scratch, position, albedo.
			out.one(g_rain_patch_vs, g_rain_patch_ps, g_rain_patch_state, &g_rain_patch_table,
			        "r5_rain_patch", decl, r5_warm_scope_single(rt.rt_rain_patch, rt.rt_Depth));
			out.one(g_rain_applyn_vs, g_rain_applyn_ps, g_rain_applyn_state, &g_rain_applyn_table,
			        "r5_rain_apply_n", decl, r5_warm_scope_single(rt.rt_Position, rt.rt_Depth));
			out.one(g_rain_applyg_vs, g_rain_applyg_ps, g_rain_applyg_state, &g_rain_applyg_table,
			        "r5_rain_apply_g", decl, r5_warm_scope_single(rt.rt_Color, rt.rt_Depth));
		}
	}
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
	//	The mounted accumulation elements, the stencil volume mask that confines them, and the
	//	light-volume hulls they all draw.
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

	//	The depth-downsample element retires with the AO family it serves. Its vertex handle points
	//	into the pool already drained above, so only the dangling pointer is cleared; a surviving
	//	pixel module would be a validation error at device teardown.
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
