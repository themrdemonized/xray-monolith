// SSS24 water data targets on R5. Contract in r5_ssfx_water_data.h.
//
// Mirrors CRenderTarget::phase_ssfx_rain_ripples (r4_rendertarget_phase_ssfx.cpp) and
// phase_ssfx_water_waves (rendertarget_phase_blur.cpp) in R4 over the blender route proven
// in r5_bus_passes.cpp: an IBlender compiled with ref_shader::create, one F_TL screen quad per
// pass, RCache.set_Element / set_Geometry / Render. The constants the shaders read (timers,
// rain_params, ssfx_timedelta) come from the standard binders of the shader's own constant
// table (R_constant_setup, applied by the backend at draw time), exactly as on R4; only
// wind_setup is set by hand, as R4 does. Every render target is set through RCache.set_RT,
// which opens R5's rendering scope on the draw; mip generation is a transfer and closes the
// scope first (r5_rt_ops.h).

#include "stdafx.h"
#include "r5_ssfx_water_data.h"
#include "r5_rt_ops.h"
#include "r5.h"
#include "r5_rendertarget.h" // R5PrewarmPassDesc
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FVF.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_Recorder.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"      // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkLog.h"

namespace
{
constexpr u32 k_ripples_size = 512;
constexpr u32 k_waves_size = 256;

// R4's CBlender_ssfx_rain elements 2..4 (blender_blur.cpp). Element 2 steps the simulation from
// ripples_prev into ripples, 3 steps it back from ripples into ripples_prev (two steps a frame),
// 4 turns ripples_prev into the normals written to ripples.
class CBlender_r5_ssfx_rain : public IBlender
{
public:
	CBlender_r5_ssfx_rain() { description.CLS = 0; }

	virtual LPCSTR getComment() { return "INTERNAL: SSFX rain ripples"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		switch (C.iElement)
		{
		case 2:
			C.r_Pass("stub_screen_space", "ssfx_rain_ripples", FALSE, FALSE, FALSE);
			C.r_dx10Texture("ripples_prev", r2_RT_ssfx_rain_ripples_prev);
			C.r_dx10Sampler("smp_linear");
			C.r_dx10Sampler("smp_nofilter");
			C.r_End();
			break;
		case 3:
			C.r_Pass("stub_screen_space", "ssfx_rain_ripples", FALSE, FALSE, FALSE);
			C.r_dx10Texture("ripples_prev", r2_RT_ssfx_rain_ripples);
			C.r_dx10Sampler("smp_linear");
			C.r_dx10Sampler("smp_nofilter");
			C.r_End();
			break;
		case 4:
			C.r_Pass("stub_screen_space", "ssfx_rain_ripples_build", FALSE, FALSE, FALSE);
			C.r_dx10Texture("ripples", r2_RT_ssfx_rain_ripples_prev);
			C.r_dx10Sampler("smp_linear");
			C.r_dx10Sampler("smp_nofilter");
			C.r_End();
			break;
		}
	}
};

// R4's CBlender_ssfx_water_blur elements 4 and 5 (blender_blur.cpp). Element 5 draws the
// procedural heights into the tmp target, element 4 turns them into the normals of the waves.
// The bindings a shader body does not declare are skipped by r_dx10Texture (the SSS24
// ssfx_water_waves.ps reads no texture at all).
class CBlender_r5_ssfx_waves : public IBlender
{
public:
	CBlender_r5_ssfx_waves() { description.CLS = 0; }

	virtual LPCSTR getComment() { return "INTERNAL: SSFX water waves"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		switch (C.iElement)
		{
		case 4:
			C.r_Pass("stub_screen_space", "ssfx_water_waves_build", FALSE, FALSE, FALSE);
			C.r_dx10Texture("water_waves", r2_RT_ssfx_water_waves_tmp);
			C.r_dx10Texture("water_n0", "fx\\water_normal");
			C.r_dx10Texture("water_n1", "water\\water_normal");
			C.r_dx10Sampler("smp_linear");
			C.r_End();
			break;
		case 5:
			C.r_Pass("stub_screen_space", "ssfx_water_waves", FALSE, FALSE, FALSE);
			C.r_dx10Texture("water_waves", "fx\\water_height");
			C.r_dx10Texture("water_n0", "fx\\water_normal");
			C.r_dx10Sampler("smp_linear");
			C.r_End();
			break;
		}
	}
};

ref_shader s_rain;
ref_shader s_waves;
ref_rt rt_ripples;
ref_rt rt_ripples_prev;
ref_rt rt_waves_tmp;
ref_rt rt_waves;
ref_geom g_geom;

bool g_ripples_on = false;
bool g_waves_on = false;
bool g_primed = false;
bool g_ripples_logged = false;

bool shader_exists(LPCSTR name)
{
	string_path fn;
	return FS.exist(fn, "$game_shaders$", name, ".ps") ? true : false;
}

// The element compiled and its pixel shader is usable (same test as the shader bus).
bool element_ok(const ref_shader& s, u32 el)
{
	ShaderElement* e = s ? s->E[el]._get() : nullptr;
	return e && e->passes.size() && e->passes[0]->ps && !e->passes[0]->ps->vk_compile_failed;
}

bool geom_ensure()
{
	if (g_geom)
		return true;
	g_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_geom || g_geom->vb_stride != sizeof(FVF::TL))
	{
		g_geom.destroy();
		return false;
	}
	return true;
}

bool target_ok(const ref_rt& rt, u32 size)
{
	return rt && rt->pRT && rt->dwWidth == size && rt->dwHeight == size;
}

// What the passes of a call take over and give back: the staged targets, the viewport override
// and the scissor. Targets are bound again so the caller's next draw reopens its own scope.
struct pass_scope
{
	ID3DRenderTargetView* rt[4];
	ID3DDepthStencilView* zb;
	CBackend::ViewportOverride vp_override;
	bool scissor_on;
	Irect scissor;

	pass_scope()
	{
		for (u32 i = 0; i < 4; ++i)
			rt[i] = RCache.get_RT(i);
		zb = RCache.get_ZB();
		vp_override = RCache.get_ViewportOverride();
		RCache.reset_ViewportSizeOverride();
		scissor_on = RCache.m_scissor_enabled;
		scissor = RCache.m_scissor;
		if (scissor_on)
			RCache.set_Scissor(nullptr, "ssfx water data");
	}

	~pass_scope()
	{
		for (u32 i = 0; i < 4; ++i)
			RCache.set_RT(rt[i], i);
		RCache.set_ZB(zb);
		RCache.invalidate_RT();
		if (vp_override.active())
			RCache.set_ViewportOverride(vp_override);
		if (scissor_on)
			RCache.set_Scissor(&scissor, "ssfx water data restore");
	}
};

// One full-target quad of element `el` of `s` into `dst`. The viewport follows the target; the
// quad covers the screen in device pixels like R4's, which the screen-space vertex shader maps
// to the whole target. All four colour slots are bound explicitly (the pipeline key carries
// the attachment count).
void draw_quad(const ref_rt& dst, const ref_shader& s, u32 el, bool wind)
{
	RCache.set_RT(dst->pRT, 0);
	for (u32 i = 1; i < 4; ++i)
		RCache.set_RT(nullptr, i);
	RCache.set_ZB(nullptr);

	u32 offset = 0;
	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_geom->vb_stride, offset);
	pv->set(0, h, EPS_S, 1.0f, 0, 0.0f, 1.0f); pv++;
	pv->set(0, 0, EPS_S, 1.0f, 0, 0.0f, 0.0f); pv++;
	pv->set(w, h, EPS_S, 1.0f, 0, 1.0f, 1.0f); pv++;
	pv->set(w, 0, EPS_S, 1.0f, 0, 1.0f, 0.0f); pv++;
	RCache.Vertex.Unlock(4, g_geom->vb_stride);

	RCache.set_Element(s->E[el]);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();
	if (wind)
		RCache.set_c("wind_setup", g_pGamePersistent->Environment().wind_anim.w,
		             g_pGamePersistent->Environment().CurrentEnv->wind_velocity, 0.f, 0.f);
	RCache.set_Geometry(g_geom);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}

// Fills one target, every level, with `rgba`; ok drops to FALSE when it could not.
void clear_target(const ref_rt& rt, const float rgba[4], BOOL& ok)
{
	if (!rt || !rt->pRT)
		return;
	ok = RenderTargetsVK.ClearColor(FrameLoopVK.current().cmd, (VkImageView)rt->pRT, rgba) && ok;
}

void destroy_ripples()
{
	g_ripples_on = false;
	s_rain.destroy();
	rt_ripples_prev.destroy();
	rt_ripples.destroy();
}

void destroy_waves()
{
	g_waves_on = false;
	s_waves.destroy();
	rt_waves.destroy();
	rt_waves_tmp.destroy();
}

void create_ripples()
{
	if (!RImplementation.o.ssfx_water || !shader_exists("r3\\ssfx_rain_ripples") ||
	    !shader_exists("r3\\ssfx_rain_ripples_build"))
		return;

	CBlender_r5_ssfx_rain blender;
	s_rain.create(&blender, "r5_ssfx_rain");
	if (!element_ok(s_rain, 2) || !element_ok(s_rain, 3) || !element_ok(s_rain, 4))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: rain ripple shaders could not be created, ripples stay off");
		s_rain.destroy();
		return;
	}

	rt_ripples_prev.create(r2_RT_ssfx_rain_ripples_prev, k_ripples_size, k_ripples_size, D3DFMT_G16R16F, 1, false, false);
	rt_ripples.create(r2_RT_ssfx_rain_ripples, k_ripples_size, k_ripples_size, D3DFMT_G16R16F, 1, false, true); // chain
	if (!target_ok(rt_ripples, k_ripples_size) || !target_ok(rt_ripples_prev, k_ripples_size))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: rain ripple targets could not be created, ripples stay off");
		destroy_ripples();
		return;
	}
	if (RenderTargetsVK.MipsOf((VkImageView)rt_ripples->pRT) <= 1)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: '%s' has no mip chain, s_rainsplash samples level 0 only", r2_RT_ssfx_rain_ripples);
	g_ripples_on = true;
}

void create_waves()
{
	// Without the build shader (SSS23) the single-pass path of CRenderTarget stays in charge.
	if (!RImplementation.o.ssfx_water || !shader_exists("r3\\ssfx_water_waves") ||
	    !shader_exists("r3\\ssfx_water_waves_build"))
		return;

	CBlender_r5_ssfx_waves blender;
	s_waves.create(&blender, "r5_ssfx_waves");
	if (!element_ok(s_waves, 4) || !element_ok(s_waves, 5))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: water wave shaders could not be created, the single-pass waves stay in charge");
		s_waves.destroy();
		return;
	}

	rt_waves_tmp.create(r2_RT_ssfx_water_waves_tmp, k_waves_size, k_waves_size, D3DFMT_A8R8G8B8, 1, false, false);
	rt_waves.create(r2_RT_ssfx_water_waves, k_waves_size, k_waves_size, D3DFMT_A8R8G8B8, 1, false, true); // chain
	// The resource manager hands back the first CRT registered under a name, whatever its size:
	// a target another owner created first (the single-pass 512x512 one) is not ours to draw.
	if (!target_ok(rt_waves_tmp, k_waves_size) || !target_ok(rt_waves, k_waves_size))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: water wave targets are not %ux%u (taken by another owner or not created), "
		    "the single-pass waves stay in charge",
		    k_waves_size, k_waves_size);
		destroy_waves();
		return;
	}
	if (RenderTargetsVK.MipsOf((VkImageView)rt_waves->pRT) <= 1)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: '%s' has no mip chain, the water normals sample level 0 only",
		    r2_RT_ssfx_water_waves);
	g_waves_on = true;
}
} // namespace

bool r5_ssfx_water_data_create(u32, u32)
{
	r5_ssfx_water_data_destroy();

	create_ripples();
	create_waves();
	g_primed = false;

	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK ssfx water data: ripples %s, waves %s", g_ripples_on ? "on" : "off",
	    g_waves_on ? "two-pass (owned)" : "left to the single-pass path");
	return g_ripples_on || g_waves_on;
}

void r5_ssfx_water_data_destroy()
{
	// shaders first: they hold the textures of the targets
	destroy_waves();
	destroy_ripples();
	g_geom.destroy();
	g_primed = false;
	g_ripples_logged = false;
}

void r5_ssfx_water_data_prime()
{
	if (g_primed || (!g_ripples_on && !g_waves_on))
		return;
	if (!r5_rt_close_scope())
		return;

	// Zero is what D3D gives a new target (R4 parity); every level is cleared, so a chain needs
	// no generation before the first write.
	const float zero[4] = {0.f, 0.f, 0.f, 0.f};
	BOOL ok = TRUE;
	clear_target(rt_ripples, zero, ok);
	clear_target(rt_ripples_prev, zero, ok);
	clear_target(rt_waves_tmp, zero, ok);
	clear_target(rt_waves, zero, ok);
	RCache.invalidate_RT();
	if (!ok)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: a target could not be cleared, it holds undefined contents until its first write");
	g_primed = true;
}

void r5_ssfx_rain_ripples()
{
	if (!g_ripples_on || !FrameLoopVK.m_frame_valid)
		return;
	if (g_pGamePersistent->Environment().CurrentEnv->rain_density < EPS_L)
		return;
	if (!geom_ensure())
		return;
	// the first call of a frame sequence may land before the frame-start prime did
	r5_ssfx_water_data_prime();
	if (!g_primed)
		return;

	{
		pass_scope scope;
		// two simulation steps a frame (R4: "I can't cheat more in the shader"), then the normals
		draw_quad(rt_ripples, s_rain, 2, false);
		draw_quad(rt_ripples_prev, s_rain, 3, false);
		draw_quad(rt_ripples, s_rain, 4, false);
		r5_rt_mips(rt_ripples._get());
	}

	if (!g_ripples_logged)
	{
		g_ripples_logged = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx water data: first rain ripple pass (rain_density %.3f)",
		    g_pGamePersistent->Environment().CurrentEnv->rain_density);
	}
}

void r5_ssfx_water_waves()
{
	if (!g_waves_on || !FrameLoopVK.m_frame_valid)
		return;
	if (!geom_ensure())
		return;
	r5_ssfx_water_data_prime();
	if (!g_primed)
		return;

	pass_scope scope;
	draw_quad(rt_waves_tmp, s_waves, 5, true); // heights
	draw_quad(rt_waves, s_waves, 4, true);     // normals
	r5_rt_mips(rt_waves._get());
}

bool r5_ssfx_water_waves_owned()
{
	return g_waves_on;
}

CTexture* r5_ssfx_rain_ripples_texture()
{
	return g_ripples_on && rt_ripples ? rt_ripples->pTexture._get() : nullptr;
}

namespace
{
// Every pass of element `el` of `s`, drawn the way draw_quad draws it: one colour target in slot 0
// (the others unbound), no depth, a plain triangle list over the F_TL quad.
void emit_element(R5PrewarmEmitFn emit, void* ctx, const ref_shader& s, u32 el, const ref_rt& dst)
{
	ShaderElement* e = s ? s->E[el]._get() : nullptr;
	if (!e || !dst || !dst->pRT)
		return;
	const VkFormat fmt = RenderTargetsVK.FormatOf((VkImageView)dst->pRT);
	if (VK_FORMAT_UNDEFINED == fmt)
		return;
	for (u32 i = 0; i < e->passes.size(); ++i)
	{
		SPass* P = e->passes[i]._get();
		if (!P || !P->vs || !P->ps || P->ps->vk_compile_failed || !P->state)
			continue;
		R5PrewarmPassDesc d;
		d.vs = P->vs._get();
		d.ps = (VkShaderModule)P->ps->ps;
		d.state = (const vkState*)P->state->state;
		d.decl = g_geom->dcl._get();
		d.ctable = P->constants._get();
		d.ps_name = P->ps->cName.c_str();
		d.color_count = 1;
		d.color[0] = fmt;
		d.depth = VK_FORMAT_UNDEFINED;
		d.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		d.cw_override = false;
		emit(d, ctx);
	}
}
} // namespace

void r5_ssfx_water_data_collect_prewarm(R5PrewarmEmitFn emit, void* ctx)
{
	if (!emit || (!g_ripples_on && !g_waves_on))
		return;
	if (!geom_ensure() || !g_geom || !g_geom->dcl)
		return;

	if (g_ripples_on && s_rain)
	{
		emit_element(emit, ctx, s_rain, 2, rt_ripples);
		emit_element(emit, ctx, s_rain, 3, rt_ripples_prev);
		emit_element(emit, ctx, s_rain, 4, rt_ripples);
	}
	if (g_waves_on && s_waves)
	{
		emit_element(emit, ctx, s_waves, 5, rt_waves_tmp);
		emit_element(emit, ctx, s_waves, 4, rt_waves);
	}
}

