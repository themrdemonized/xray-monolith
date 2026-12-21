// HDR10 half-resolution bloom and lens flare on R5. Contract in r5_hdr10.h.
//
// R4's two phases draw through blenders over the mounted r3\hdr10_*.ps bodies. The same blender
// route is proven on R5 by r5_bus_passes.cpp: CBlender_Compile compiles the stock
// stub_screen_space vertex shader with the pixel body, binds the `Texture2D` reads by registry
// name and the sampler from the shared bank, and the draw is one F_TL quad through
// set_Element / set_Geometry / Render. So the sequence below is R4's, draw for draw; what changes
// is the plumbing around it:
//  - the screen image lives in rt_pp (see r5_hdr10.h), copied into the module's own scratch with
//    VK_RenderTargets::CopyColor, which needs the rendering scope closed;
//  - there is no D3D viewport call: a target's scope extent is the viewport, so binding the
//    half-res target is what R4's set_viewport_size(bloom_w, bloom_h) does. The quad is authored
//    in screen pixels and the stub maps it to clip space through screen_res, as in
//    r5_bus_passes.cpp.
//  - R5StagedTargets puts back what the surrounding phases staged (rt_pp, scissor, viewport
//    override).
//
// Nothing here records outside a frame: create/destroy only make and release resources.

#include "stdafx.h"
#include "r5_hdr10.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FVF.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_Recorder.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"      // RenderTargetsVK, FrameLoopVK, HWVK
#include "../xrRenderVK/vkLog.h"

namespace
{
// The scratch rt_pp is copied into. Own registry name: the shaders bind it as `s_hdr10_game`
// where R4's blenders bind r2_RT_generic0 (which on R5 is rt_scene, see r5_hdr10.h).
constexpr LPCSTR k_scene_name = "$user$hdr10_scene";

enum hdr10_family : u32
{
	H10_BLOOM = 0,
	H10_FLARE,
	H10_FAMILIES
};

enum pass_id : u32
{
	P_BLOOM_DOWN = 0,
	P_BLOOM_BLUR,
	P_BLOOM_UP,
	P_FLARE_DOWN,
	P_FLARE_FGEN,
	P_FLARE_BLUR,
	P_FLARE_UP,
	P_COUNT
};

// One shader: its pixel body, how many elements R4's blender gives it (the element picks which
// half-res target `s_hdr10_halfres` reads) and which of the two reads it declares.
struct pass_def
{
	LPCSTR ps;
	u32 elements;
	bool game;    // s_hdr10_game: the scratch copy of the screen image
	bool halfres; // s_hdr10_halfres: r4_RT_HDR10_halfres0 for element 0, ..1 for element 1
};

// The elements are R4's: blender_hdr10_bloom.cpp case 0/1 and blender_hdr10_lens_flare.cpp.
const pass_def g_defs[P_COUNT] = {
	{"hdr10_bloom_downsample", 1, true, false},
	{"hdr10_bloom_blur", 2, false, true},
	{"hdr10_bloom_upsample", 2, true, true},
	{"hdr10_lens_flare_downsample", 1, true, false},
	{"hdr10_lens_flare_fgen", 2, false, true},
	{"hdr10_lens_flare_blur", 2, false, true},
	{"hdr10_lens_flare_upsample", 2, true, true},
};

const u32 g_family_first[H10_FAMILIES] = {P_BLOOM_DOWN, P_FLARE_DOWN};
const u32 g_family_end[H10_FAMILIES] = {P_BLOOM_UP + 1, P_FLARE_UP + 1};

// One compile-time instance per pass_def; a stack object is enough, the shader keeps no pointer
// to its blender once create() returns (r5_bus_passes.cpp).
class CBlender_hdr10_pass : public IBlender
{
public:
	const pass_def* def = nullptr;

	virtual LPCSTR getComment() { return "INTERNAL: HDR10 bloom/flare pass"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		if (C.iElement >= def->elements)
			return;
		C.r_Pass("stub_screen_space", def->ps, FALSE, FALSE, FALSE);
		if (def->game)
			C.r_dx10Texture("s_hdr10_game", k_scene_name);
		if (def->halfres)
			C.r_dx10Texture("s_hdr10_halfres", C.iElement ? r4_RT_HDR10_halfres1 : r4_RT_HDR10_halfres0);
		C.r_dx10Sampler("smp_rtlinear");
		C.r_End();
	}
};

struct hdr10_state
{
	ref_rt half[2];
	ref_rt scene;
	ref_shader shader[P_COUNT];
	ref_geom geom;
	bool shaders_tried[H10_FAMILIES] = {};
	bool shaders_ready[H10_FAMILIES] = {};
	bool warned_not_in_pp[H10_FAMILIES] = {};
	bool warned_copy = false;
};

hdr10_state g_hdr10;

bool targets_ok(CRenderTarget& t)
{
	return g_hdr10.half[0]._get() && g_hdr10.half[0]->pRT && g_hdr10.half[1]._get() && g_hdr10.half[1]->pRT && g_hdr10.scene._get() &&
	    g_hdr10.scene->pRT && t.rt_pp._get() && t.rt_pp->pRT;
}

bool geom_ensure()
{
	if (g_hdr10.geom)
		return true;
	g_hdr10.geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_hdr10.geom || g_hdr10.geom->vb_stride != sizeof(FVF::TL))
	{
		g_hdr10.geom.destroy();
		return false;
	}
	return true;
}

// Every element the pass declares must have compiled a pixel body: a failed compile is visible
// on the pass's SPS.
bool shader_usable(u32 pass)
{
	const ref_shader& sh = g_hdr10.shader[pass];
	if (!sh._get())
		return false;
	for (u32 e = 0; e < g_defs[pass].elements; ++e)
	{
		ShaderElement* el = sh->E[e]._get();
		if (!el || el->passes.empty() || !el->passes[0]._get() || !el->passes[0]->ps ||
		    el->passes[0]->ps->vk_compile_failed)
			return false;
	}
	return true;
}

void shaders_release(hdr10_family f)
{
	for (u32 p = g_family_first[f]; p < g_family_end[f]; ++p)
		g_hdr10.shader[p].destroy();
	g_hdr10.shaders_ready[f] = false;
}

// Compiles one family on first use; a failure is final for the session, so the frame keeps the
// unbloomed image instead of retrying a compile every frame.
bool shaders_ensure(hdr10_family f)
{
	if (g_hdr10.shaders_ready[f])
		return true;
	if (g_hdr10.shaders_tried[f])
		return false;
	g_hdr10.shaders_tried[f] = true;

	bool ok = geom_ensure();
	for (u32 p = g_family_first[f]; ok && p < g_family_end[f]; ++p)
	{
		CBlender_hdr10_pass blender;
		blender.def = &g_defs[p];
		g_hdr10.shader[p].create(&blender, g_defs[p].ps);
		ok = shader_usable(p);
		if (!ok)
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK hdr10 %s: r3\\%s.ps resolved no usable element", f == H10_BLOOM ? "bloom" : "lens flare",
			    g_defs[p].ps);
	}
	if (!ok)
	{
		shaders_release(f);
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK hdr10 %s: setup failed, the effect is off for this session", f == H10_BLOOM ? "bloom" : "lens flare");
		return false;
	}
	g_hdr10.shaders_ready[f] = true;
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK hdr10 %s: ready",
	    f == H10_BLOOM ? "bloom" : "lens flare");
	return true;
}

// The pass's quad: the one locked in the phase, authored in screen pixels.
struct hdr10_quad
{
	u32 offset;
	float w, h;
};

// One draw of R4's sequence: bind `dst` alone, the element, the per-draw parameters, the quad.
// `cname` is the pass family's `*_sparams` uniform, null where the pass has none (the upsamples).
// Every pass writes opaque alpha 1 for every pixel: blend and depth off, no discard in the pixel
// bodies, and the quad spans the whole clip space of `dst` (screen_res maps it, the scope extent
// is the viewport, R5StagedTargets took the scissor and the viewport override off). No pass
// reads `dst`, and nothing reads its previous contents afterwards, so the scope opens without
// loading them.
void draw_pass(const hdr10_quad& q, u32 pass, u32 element, const ref_rt& dst, LPCSTR cname, float x, float y, float z)
{
	RCache.set_RT(dst->pRT, 0);
	RCache.set_RT(nullptr, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(nullptr);
	r5_open_overwrite(dst, g_defs[pass].ps);
	RCache.set_Element(g_hdr10.shader[pass]->E[element]);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_c("screen_res", q.w, q.h, 1.f / q.w, 1.f / q.h);
	if (cname)
		RCache.set_c(cname, x, y, z, 0.f);
	RCache.set_Geometry(g_hdr10.geom);
	RCache.Render(D3DPT_TRIANGLELIST, q.offset, 0, 4, 0, 2);
}

void run_phase(CRenderTarget& t, hdr10_family f)
{
	const bool bloom = f == H10_BLOOM;
	if (!HWVK.hdr10_active() || !(bloom ? ps_r4_hdr10_bloom_on : ps_r4_hdr10_flare_on))
		return;
	if (!FrameLoopVK.m_frame_valid || !targets_ok(t))
		return;
	// The image has to be in rt_pp: on an unclaimed frame combine_2 drew the swapchain and rt_pp
	// holds whatever an earlier frame left.
	if (!t.PostImageInPP())
	{
		if (!g_hdr10.warned_not_in_pp[f])
		{
			g_hdr10.warned_not_in_pp[f] = true;
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK hdr10 %s: requested but the frame image is not in rt_pp (pp_begin did not claim it), skipped",
			    bloom ? "bloom" : "lens flare");
		}
		return;
	}
	if (!shaders_ensure(f))
		return;

	// Everything below closes or replaces the staged scope, so the destructor must restore it
	// whatever path leaves this function.
	R5StagedTargets staged(bloom ? "hdr10 bloom" : "hdr10 lens flare",
	    bloom ? "hdr10 bloom restore" : "hdr10 lens flare restore");
	staged.mark_touched();
	if (!r5_rt_close_scope() ||
	    !RenderTargetsVK.CopyColor(FrameLoopVK.current().cmd, (VkImageView)t.rt_pp->pRT, (VkImageView)g_hdr10.scene->pRT))
	{
		if (!g_hdr10.warned_copy)
		{
			g_hdr10.warned_copy = true;
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK hdr10: copy of rt_pp into the scratch was declined (format or extent differ), effects skipped");
		}
		return;
	}

	hdr10_quad q;
	q.w = float(Device.dwWidth);
	q.h = float(Device.dwHeight);
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_hdr10.geom->vb_stride, q.offset);
	const u32 C = color_rgba(0, 0, 0, 255);
	pv->set(0.f, q.h, EPS_S, 1.f, C, 0.f, 1.f); pv++;
	pv->set(0.f, 0.f, EPS_S, 1.f, C, 0.f, 0.f); pv++;
	pv->set(q.w, q.h, EPS_S, 1.f, C, 1.f, 1.f); pv++;
	pv->set(q.w, 0.f, EPS_S, 1.f, C, 1.f, 0.f);
	RCache.Vertex.Unlock(4, g_hdr10.geom->vb_stride);

	// The texel steps are the sampled textures' own: the scratch for the first reads, the
	// half-res pair for the blurs.
	const float src_dx = 1.f / float(g_hdr10.scene->dwWidth);
	const float src_dy = 1.f / float(g_hdr10.scene->dwHeight);
	const float half_w = float(g_hdr10.half[0]->dwWidth);
	const float half_h = float(g_hdr10.half[0]->dwHeight);

	const u32 p_down = bloom ? P_BLOOM_DOWN : P_FLARE_DOWN;
	const u32 p_blur = bloom ? P_BLOOM_BLUR : P_FLARE_BLUR;
	const u32 p_up = bloom ? P_BLOOM_UP : P_FLARE_UP;
	const LPCSTR sparams = bloom ? "hdr10_bloom_sparams" : "hdr10_flare_sparams";
	const int blur_passes = bloom ? ps_r4_hdr10_bloom_blur_passes : ps_r4_hdr10_flare_blur_passes;
	const float blur_scale = bloom ? ps_r4_hdr10_bloom_blur_scale : ps_r4_hdr10_flare_blur_scale;

	u32 src = 0;
	u32 dst = 1;

	// downsample: the screen image into half-res
	draw_pass(q, p_down, 0, g_hdr10.half[dst], sparams, src_dx, src_dy, 0.f);

	// feature generation (flare only), reading what the downsample wrote
	if (!bloom)
	{
		std::swap(src, dst);
		draw_pass(q, P_FLARE_FGEN, src, g_hdr10.half[dst], sparams, src_dx, src_dy, 0.f);
	}

	// blur: ping-pong between the pair, horizontal then vertical per pass at a growing step
	// (Kawase), the element naming the target read
	for (int pass = 0; pass < blur_passes; ++pass)
		for (int dir = 0; dir < 2; ++dir)
		{
			std::swap(src, dst);
			const float k = blur_scale * float(pass + 1);
			draw_pass(q, p_blur, src, g_hdr10.half[dst], sparams, k / half_w, k / half_h, float(dir % 2));
		}

	// upsample: blend with the screen copy and write the result back into rt_pp
	draw_pass(q, p_up, dst, t.rt_pp, nullptr, 0.f, 0.f, 0.f);
}
} // namespace

void r5_hdr10_create_targets(CRenderTarget& t)
{
	r5_hdr10_destroy_targets(t);

	// The pair works on rt_pp, which the final combine fills at the output size.
	const u32 w = t.OutWidth();
	const u32 h = t.OutHeight();
	// R4: rt_HDR10_HalfRes[i].create(r4_RT_HDR10_halfresN, w / 2, h / 2, D3DFMT_A16B16G16R16F)
	g_hdr10.half[0].create(r4_RT_HDR10_halfres0, w / 2, h / 2, D3DFMT_A16B16G16R16F);
	g_hdr10.half[1].create(r4_RT_HDR10_halfres1, w / 2, h / 2, D3DFMT_A16B16G16R16F);
	// The scratch has to match rt_pp exactly (CopyColor refuses a format or extent mismatch).
	// rt_pp is A16B16G16R16F under HDR10; follow whatever it actually is.
	if (t.rt_pp._get() && t.rt_pp->pRT)
		g_hdr10.scene.create(k_scene_name, t.rt_pp->dwWidth, t.rt_pp->dwHeight, t.rt_pp->fmt);
	if (!targets_ok(t))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK hdr10: bloom/flare targets unavailable (%ux%u half-res, rt_pp %s), HDR10 bloom and lens flare are off", w / 2,
		    h / 2, (t.rt_pp._get() && t.rt_pp->pRT) ? "present" : "missing");
		r5_hdr10_destroy_targets(t);
		return;
	}
	if (D3DFMT_A16B16G16R16F != t.rt_pp->fmt)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK hdr10: rt_pp is not A16B16G16R16F, bloom and lens flare work on a clamped image");
}

void r5_hdr10_destroy_targets(CRenderTarget&)
{
	// the shaders hold the targets' textures by name, so they go first
	for (u32 f = 0; f < H10_FAMILIES; ++f)
	{
		shaders_release(hdr10_family(f));
		g_hdr10.shaders_tried[f] = false;
		g_hdr10.warned_not_in_pp[f] = false;
	}
	g_hdr10.warned_copy = false;
	g_hdr10.geom.destroy();
	g_hdr10.scene.destroy();
	g_hdr10.half[1].destroy();
	g_hdr10.half[0].destroy();
}

void r5_hdr10_phase_bloom(CRenderTarget& t)
{
	run_phase(t, H10_BLOOM);
}

void r5_hdr10_phase_lens_flare(CRenderTarget& t)
{
	run_phase(t, H10_FLARE);
}
