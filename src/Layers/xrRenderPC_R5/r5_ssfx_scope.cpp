// SSS24 / 3DSS scope inputs on R5. Contract in r5_ssfx_scope.h.
//
// The 3DSS reticle shaders (models_scope_reticle*.s, SSS24) sample three targets R4 produces:
//  - `$user$scene_final`  (s_prev_frame): the scene as it was before the lens is drawn;
//  - `$user$upscaled_pos` (s_position):   the position buffer (thermal contours, depth);
//  - `$user$upscaled_heat` (s_heat):      the heat mask (thermal image).
// Without them the shader would sample a 2D stand-in and the lens would be black. Here each is a
// plain copy of the scene (post_scene()) / rt_Position / rt_Heat taken while a reticle is queued.
// They are copies, never aliases: the reticle draw attaches the scene and rt_Position as colour
// targets, and sampling an attached image is a feedback loop.
//
// All five targets are output-sized, as in R4: they are read by passes that run after the resolve.
// With an upscaler rt_Position and rt_Heat are render-sized, so their copies scale.
//
// When the install ships both ssfx_upscale_pos and ssfx_upscale_pos_pack, R4's temporal pass
// (CBlender_ssfx_dlss elements 3 and 4) replaces the pos/heat copies: position and heat are blended
// with last frame's (`$user$upscaled_pos_pv`, `$user$upscaled_data_pv`, reprojected by the motion
// vectors), which keeps thermal contours stable under TAA jitter. It runs every non-SVP frame in
// R4's slot (r5_ssfx_upscale_frame), because night vision, heat vision and fake scope sample the
// result whether or not a reticle is queued; an SVP frame takes the plain copies, so those stages
// see the scope camera's own position. After a gap in main frames (cold start) the copies seed the
// history, so the first blended frame equals the current one instead of smearing stale positions.
// Without the shader pair only the reticle phase refreshes the targets, from copies.
//
// Rules this module keeps:
//  - Nothing is recorded in create()/destroy(): they run at device/target create, outside
//    BeginFrame, where a transfer has no command buffer. The one-time clear is prime(), called
//    from CRenderTarget::phase_frame_begin(), so no target is ever sampled in UNDEFINED layout.
//  - Every function is a no-op when this install neither has the 3DSS scope shaders that read the
//    targets (SSS23 installs share o.ssfx_core) nor the upscale shader pair, so stock installs
//    create nothing.
//  - Transfers need no open rendering scope: r5_rt_close_scope() first, and the caller re-stages
//    its render targets afterwards (it invalidates the staged binding).

#include "stdafx.h"
#include "r5_ssfx_scope.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FVF.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_Recorder.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"      // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkLog.h"

#include "../xrRenderVK/vkGpuProfiler.h" // R5_GPU_SUBZONE

namespace
{
enum scope_target_id : u32
{
	TGT_SCENE_FINAL = 0,
	TGT_POS,
	TGT_HEAT,
	TGT_POS_PV,  // temporal history, only with the upscale shaders
	TGT_DATA_PV, // temporal history
	TGT_COUNT,
};

ref_rt g_rt[TGT_COUNT];
// the view each target was last zero-filled as, so a recreated image (new view) is primed again
VkImageView g_primed[TGT_COUNT] = {};
// copy refusals already logged, a bit per source target
u32 g_copy_warned = 0;
bool g_logged_first_prepare = false;

LPCSTR const g_names[TGT_COUNT] = {r2_RT_sceneFinal, r2_RT_upscaled_pos, r2_RT_upscaled_heat,
                                   r2_RT_upscaled_pos_pv, r2_RT_upscaled_data_pv};

// Temporal pass: element 0 is R4's element 3 (blend into upscaled_pos/heat), element 1 its element 4 (pack
// them into the history). Only these two are compiled, the other elements stay empty.
ref_shader g_upscale;
ref_geom g_geom;
bool g_upscale_ok = false;
// Main-frame sequence: one step per rendered frame that is not a second-viewport (SVP) frame.
// Device.dwFrame cannot serve, it also counts SVP frames (every frameDelay-th frame), which
// would make every consecutive main frame look like a gap. Stepped in prime(), which
// phase_frame_begin runs once per rendered frame.
u32 g_main_seq = 0;
// g_main_seq of the last refresh that ran the temporal passes, -1 for none since create
u32 g_last_run_seq = u32(-1);
// The temporal pass is the per-frame producer of upscaled_pos/upscaled_heat: set at create when
// o.ssfx_core and the upscale shaders both came up. Only then may the night vision, heat vision
// and fake scope stages bind those targets instead of rt_Position/rt_Heat.
bool g_per_frame = false;

class CBlender_ssfx_scope_upscale : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: SSS24 scope upscaled position/heat"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		switch (C.iElement)
		{
		case 0:
			C.r_Pass("stub_screen_space", "ssfx_upscale_pos", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_pos", r2_RT_P);
			C.r_dx10Texture("s_pos_prev", r2_RT_upscaled_pos_pv);
			C.r_dx10Texture("s_heat", r2_RT_heat);
			C.r_dx10Texture("s_data_prev", r2_RT_upscaled_data_pv);
			C.r_dx10Texture("s_mv", r2_RT_ssfx_motion_vectors);
			// s_fullres_hud: the HUD redrawn without jitter into rt_ssfx_taa
			// (CRenderTarget::phase_ssfx_hudfull), any texel with z > 0.05 replaces the position
			// with the HUD's own. Only valid after that pass wrote this frame: refresh_pos_heat
			// never runs this element otherwise.
			C.r_dx10Texture("s_fullres_hud", r2_RT_ssfx_taa_data);
			C.r_dx10Sampler("smp_base");
			C.r_dx10Sampler("smp_nofilter");
			C.r_dx10Sampler("smp_rtlinear");
			C.r_dx10Sampler("smp_point");
			C.r_End();
			break;
		case 1:
			C.r_Pass("stub_screen_space", "ssfx_upscale_pos_pack", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_pos", r2_RT_upscaled_pos);
			C.r_dx10Texture("s_data", r2_RT_upscaled_heat);
			C.r_dx10Sampler("smp_nofilter");
			C.r_End();
			break;
		}
	}
};

bool upscale_shaders_installed()
{
	string_path fn;
	return FS.exist(fn, "$game_shaders$", "r3\\ssfx_upscale_pos", ".ps") &&
	       FS.exist(fn, "$game_shaders$", "r3\\ssfx_upscale_pos_pack", ".ps");
}

bool upscale_elements_ready()
{
	if (!g_upscale)
		return false;
	for (u32 e = 0; e < 2; ++e)
	{
		ShaderElement* el = g_upscale->E[e]._get();
		if (!el || el->passes.empty() || !el->passes[0]->ps || el->passes[0]->ps->vk_compile_failed)
			return false;
	}
	return true;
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

// One fullscreen draw of upscale element `e` into two colour targets (the other slots null).
void draw_upscale(u32 e, scope_target_id a, scope_target_id b)
{
	RCache.set_RT(g_rt[a]->pRT, 0);
	RCache.set_RT(g_rt[b]->pRT, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(nullptr);
	// both elements write every pixel of both targets (opaque, no discard) and sample neither
	r5_open_overwrite_mrt(g_rt[a], g_rt[b], (0 == e) ? "ssfx scope upscale" : "ssfx scope pack");
	RCache.set_Element(g_upscale->E[e]);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();

	// pixel coordinates of the device size, the viewport scales them to the target
	u32 offset = 0;
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_geom->vb_stride, offset);
	pv->set(0, sh, EPS_S, 1.0f, 0, 0.0f, 1.0f); pv++;
	pv->set(0, 0, EPS_S, 1.0f, 0, 0.0f, 0.0f); pv++;
	pv->set(sw, sh, EPS_S, 1.0f, 0, 1.0f, 1.0f); pv++;
	pv->set(sw, 0, EPS_S, 1.0f, 0, 1.0f, 0.0f); pv++;
	RCache.Vertex.Unlock(4, g_geom->vb_stride);
	RCache.set_Geometry(g_geom);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}

// R4's order: blend this frame's position/heat with the history into upscaled_pos/heat, then
// pack those as the history of the next frame. On a cold start upscaled_pos/heat already hold
// the unblended frame (the caller copied them) and the history is stale, so only the pack runs:
// blending first would reproject the frame by its own motion vectors against a seed of itself.
void run_upscale(bool cold)
{
	const bool saved_scissor_on = RCache.m_scissor_enabled;
	Irect saved_scissor = RCache.m_scissor;
	if (saved_scissor_on)
		RCache.set_Scissor(nullptr, "ssfx scope upscale");
	const CBackend::ViewportOverride saved_vp_override = RCache.get_ViewportOverride();
	RCache.reset_ViewportSizeOverride();

	//	Each draw's zone starts at its own scope open, so the previous scope's close and the barrier into
	//	the MRT pair are in it, as R4's two draws pay their own target switch.
	if (!cold)
	{
		R5_GPU_SUBZONE("3dss/upscale_pos draw");
		draw_upscale(0, TGT_POS, TGT_HEAT);
	}
	{
		R5_GPU_SUBZONE("3dss/upscale_pos pack");
		draw_upscale(1, TGT_POS_PV, TGT_DATA_PV);
	}

	// closes the scope the draws opened and invalidates the staged targets, the caller sets its own
	r5_rt_close_scope();
	if (saved_vp_override.active())
		RCache.set_ViewportOverride(saved_vp_override);
	if (saved_scissor_on)
		RCache.set_Scissor(&saved_scissor, "ssfx scope upscale restore");
}

// True when the shader source of this install mentions the needle. A missing file is false.
bool shader_mentions(LPCSTR name, LPCSTR ext, LPCSTR needle)
{
	string_path fn;
	if (!FS.exist(fn, "$game_shaders$", name, ext))
		return false;
	IReader* file = FS.r_open(fn);
	if (!file)
		return false;
	const char* text = (const char*)file->pointer();
	const char* end = text + file->length();
	const size_t n = xr_strlen(needle);
	const bool hit = std::search(text, end, needle, needle + n) != end;
	FS.r_close(file);
	return hit;
}

// The SSS24 scope shaders bind `$user$scene_final`; SSS23 and older installs share o.ssfx_core
// but bind `$user$generic_temp`, so the file content (not only its presence) is the probe.
// Probed once per create and cached: the reticle phase asks every frame a reticle is queued.
int g_scene_final_probe = -1;

bool scope_shaders_installed()
{
	if (g_scene_final_probe < 0)
	{
		g_scene_final_probe = RImplementation.o.ssfx_core &&
		    (shader_mentions("r3\\models_scope_reticle", ".s", r2_RT_sceneFinal) ||
		     shader_mentions("r3\\models_scope_reticle_precise", ".s", r2_RT_sceneFinal));
	}
	return g_scene_final_probe != 0;
}

// CopyColor where the extents match, the scaling blit where they do not. `filter` only applies to the
// blit: rt_Position packs material and hemi data that must not be interpolated, colour can be.
BOOL copy_color(VkCommandBuffer cmd, const CRT& src, const CRT& dst, VkFilter filter)
{
	if (src.dwWidth == dst.dwWidth && src.dwHeight == dst.dwHeight)
		return RenderTargetsVK.CopyColor(cmd, (VkImageView)src.pRT, (VkImageView)dst.pRT);
	return r5_rt_copy_scaled(src, dst, filter);
}

void copy_target(VkCommandBuffer cmd, scope_target_id id, const ref_rt& src, VkFilter filter)
{
	CRT* const dst = g_rt[id]._get();
	if (src && src->pRT && dst && dst->pRT && copy_color(cmd, *src, *dst, filter))
		return;
	// the target keeps its previous contents (zero before the first copy), a defined image
	if (g_copy_warned & (1u << id))
		return;
	g_copy_warned |= 1u << id;
	RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
	    "VK ssfx scope: copy into '%s' declined (src fmt %d, dst fmt %d, undefined source or mismatch), "
	    "the lens keeps stale contents; logged once",
	    g_names[id], src ? int(src->fmt) : -1, dst ? int(dst->fmt) : -1);
}

// Brings upscaled_pos/upscaled_heat up to date for this frame, after the caller closed the open
// scope: the temporal pass when it can run, else plain copies of rt_Position/rt_Heat. The
// temporal pass blends the MAIN camera's frames: never on an SVP frame (scope camera, the copies
// serve it), and once per main frame (a second caller in the same frame keeps the first one's
// result instead of blending the same frame twice). It also needs this frame's HUD pass
// (hudfull_valid): without it s_fullres_hud holds TAA data, whose z passes the HUD test almost
// everywhere. Invalidates the staged render targets.
void refresh_pos_heat(CRenderTarget* T, VkCommandBuffer cmd, bool hudfull_valid)
{
	if (g_upscale_ok && !geom_ensure())
	{
		g_upscale_ok = false;
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx scope: quad geometry unavailable, temporal upscaled_pos pass off, per-frame copies stay in use");
	}

	const bool svp = Device.m_SecondViewport.IsSVPFrame();
	const bool blended_already = g_upscale_ok && !svp && g_last_run_seq == g_main_seq;
	const bool run = g_upscale_ok && hudfull_valid && !svp && !blended_already;
	// Cold start: the passes did not run on the previous main frame (first frame, or scoped in
	// again after an idle gap), so the history is stale or empty. The copies seed it.
	const bool cold = run && (g_last_run_seq == u32(-1) || g_main_seq - g_last_run_seq > 1);

	// the copies are the producer without the temporal pass, and its seed on a cold start
	if (!blended_already && (!run || cold))
	{
		// VK-only: R4 has no copy fallback.
		R5_GPU_SUBZONE("3dss/upscale_pos copy");
		copy_target(cmd, TGT_POS, T->rt_Position, VK_FILTER_NEAREST);
		copy_target(cmd, TGT_HEAT, T->rt_Heat, VK_FILTER_LINEAR);
	}
	RCache.invalidate_RT();

	if (run)
	{
		g_last_run_seq = g_main_seq;
		run_upscale(cold);
	}
}
} // namespace

bool r5_ssfx_scope_has_scene_final()
{
	return scope_shaders_installed();
}

bool r5_ssfx_scope_create(u32 w, u32 h, D3DFORMAT scene_fmt)
{
	r5_ssfx_scope_destroy();
	g_scene_final_probe = -1;

	// scene_final only exists for the SSS24 reticle shaders; the position/heat pair also serves
	// night vision, heat vision and fake scope, so the upscale shader pair alone brings it up.
	const bool scope = scope_shaders_installed();
	const bool upscale = RImplementation.o.ssfx_core && upscale_shaders_installed();
	if (!scope && !upscale)
		return false;

	if (scope)
		g_rt[TGT_SCENE_FINAL].create(r2_RT_sceneFinal, w, h, scene_fmt);
	g_rt[TGT_POS].create(r2_RT_upscaled_pos, w, h, D3DFMT_A16B16G16R16F);
	g_rt[TGT_HEAT].create(r2_RT_upscaled_heat, w, h, D3DFMT_A8R8G8B8);

	for (u32 i = 0; i < TGT_POS_PV; ++i)
	{
		if (i == TGT_SCENE_FINAL && !scope)
			continue;
		if (!g_rt[i] || !g_rt[i]->pRT)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK ssfx scope: target '%s' %ux%u could not be created, the module stays off", g_names[i], w, h);
			r5_ssfx_scope_destroy();
			return false;
		}
	}

	// The temporal pass needs both shaders of this install. Without them, or when anything below
	// fails, the per-frame copies stay the producer.
	if (upscale)
	{
		g_rt[TGT_POS_PV].create(r2_RT_upscaled_pos_pv, w, h, D3DFMT_A16B16G16R16F);
		g_rt[TGT_DATA_PV].create(r2_RT_upscaled_data_pv, w, h, D3DFMT_A8R8G8B8);
		CBlender_ssfx_scope_upscale blender;
		g_upscale.create(&blender, "ssfx_upscale_pos");
		g_upscale_ok = g_rt[TGT_POS_PV] && g_rt[TGT_POS_PV]->pRT && g_rt[TGT_DATA_PV] && g_rt[TGT_DATA_PV]->pRT &&
		    upscale_elements_ready();
		if (!g_upscale_ok)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK ssfx scope: temporal upscaled_pos pass unavailable (history target or shader failed), "
			    "per-frame copies stay in use");
			g_upscale.destroy();
			g_rt[TGT_POS_PV].destroy();
			g_rt[TGT_DATA_PV].destroy();
		}
	}

	g_per_frame = g_upscale_ok;

	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK ssfx scope: inputs created %ux%u (%s, upscaled_pos, upscaled_heat%s)", w, h,
	    scope ? "scene_final" : "no 3DSS scope shaders", g_upscale_ok ? ", temporal upscaled_pos_pv/upscaled_data_pv" : "");
	return true;
}

void r5_ssfx_scope_destroy()
{
	// the shader holds the history textures, so it goes before the targets
	g_upscale.destroy();
	g_geom.destroy();
	g_upscale_ok = false;
	g_per_frame = false;
	g_last_run_seq = u32(-1);
	for (u32 i = 0; i < TGT_COUNT; ++i)
	{
		g_rt[i].destroy();
		g_primed[i] = VK_NULL_HANDLE;
	}
	g_copy_warned = 0;
	g_logged_first_prepare = false;
}

void r5_ssfx_scope_prime()
{
	if (!g_rt[TGT_POS])
		return;
	// the SVP frame renders the scope camera: it is not a step of the main camera's history
	if (!Device.m_SecondViewport.IsSVPFrame())
		++g_main_seq;
	if (!FrameLoopVK.m_frame_valid)
		return;

	bool need = false;
	for (u32 i = 0; i < TGT_COUNT; ++i)
		need = need || (g_rt[i] && g_rt[i]->pRT && g_primed[i] != (VkImageView)g_rt[i]->pRT);
	if (!need || !r5_rt_close_scope())
		return;

	const float zero[4] = {0.f, 0.f, 0.f, 0.f};
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	for (u32 i = 0; i < TGT_COUNT; ++i)
	{
		const VkImageView view = g_rt[i] ? (VkImageView)g_rt[i]->pRT : VK_NULL_HANDLE;
		if (!view || g_primed[i] == view)
			continue;
		if (RenderTargetsVK.ClearColor(cmd, view, zero))
			g_primed[i] = view;
		else
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK ssfx scope: '%s' could not be cleared, it holds undefined contents until its first copy",
			    g_names[i]);
	}
	RCache.invalidate_RT();
}

void r5_ssfx_scope_prepare(bool hudfull_valid)
{
	if (!g_rt[TGT_SCENE_FINAL] || !FrameLoopVK.m_frame_valid)
		return;
	CRenderTarget* const T = RImplementation.Target;
	if (!T || !T->Valid() || !T->post_scene() || !T->rt_Position || !T->rt_Heat || !r5_rt_close_scope())
		return;

	if (!g_logged_first_prepare)
	{
		g_logged_first_prepare = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx scope: first reticle frame, scene_final is a per-frame copy, upscaled_pos/upscaled_heat %s",
		    g_upscale_ok ? "come from the temporal pass" : "are per-frame copies");
	}

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	copy_target(cmd, TGT_SCENE_FINAL, T->post_scene(), VK_FILTER_LINEAR);
	refresh_pos_heat(T, cmd, hudfull_valid);
}

void r5_ssfx_upscale_frame(bool hudfull_valid)
{
	if (!g_per_frame || !FrameLoopVK.m_frame_valid)
		return;
	//	Opened before r5_rt_close_scope: that call ends the hudfull scope, which is R4's SSFX_FULLRES_STENCIL
	//	tail and lands in this zone, outside the draw and pack children.
	R5_GPU_SUBZONE("3dss/upscale_pos");
	CRenderTarget* const T = RImplementation.Target;
	if (!T || !T->Valid() || !T->rt_Position || !T->rt_Heat || !r5_rt_close_scope())
		return;
	refresh_pos_heat(T, FrameLoopVK.current().cmd, hudfull_valid);
}

CRT* r5_ssfx_upscaled_pos()
{
	return g_per_frame ? g_rt[TGT_POS]._get() : nullptr;
}

CRT* r5_ssfx_upscaled_heat()
{
	return g_per_frame ? g_rt[TGT_HEAT]._get() : nullptr;
}
