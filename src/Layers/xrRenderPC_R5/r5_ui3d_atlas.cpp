// UI3D icon atlas on R5. Contract in r5_ui3d_atlas.h.

#include "stdafx.h"
#include "r5_ui3d_atlas.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FVF.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"      // FrameLoopVK, RenderScopeVK
#include "../xrRenderVK/vkLog.h"

namespace
{
ref_rt g_icons;       // the atlas the UI samples (postprocess output)
ref_rt g_raw;         // the icons as drawn
ref_rt g_depth;       // depth/stencil for the icon draw
ref_shader g_pp;      // "ui_icons_pp": raw -> icons
ref_geom g_geom;      // the postprocess quad
bool g_pp_tried = false;
bool g_pp_ready = false;
bool g_active = false; // begin() answered true, finish() not yet run
bool g_bound = false;  // bind() opened the private pass, finish() owes the restore

// What bind() changed, handed back by finish().
CRenderTarget::Ui3dBindings g_prev_bindings = {};
Fmatrix g_saved_project;
Fmatrix g_saved_full;
CBackend::ViewportOverride g_saved_vp_override;
bool g_saved_scissor_on = false;
Irect g_saved_scissor = {};

bool targets_ready()
{
	return g_icons && g_icons->pRT && g_raw && g_raw->pRT && g_depth && g_depth->pZRT;
}

bool pp_element_ready()
{
	if (!g_pp._get() || !g_geom)
		return false;
	ShaderElement* el = g_pp->E[0]._get();
	return el && !el->passes.empty() && el->passes[0]._get() && el->passes[0]->ps &&
	    !el->passes[0]->ps->vk_compile_failed;
}

// Resolved once, on the first begin(). Both files must be present and the script must have
// loaded: CResourceManager::Create substitutes stub_default for a shader name the library does
// not carry, which would sharpen nothing and hand the UI an unfiltered or empty atlas.
bool pp_resolve()
{
	if (g_pp_tried)
		return g_pp_ready;
	g_pp_tried = true;

	string_path fn;
	if (!FS.exist(fn, "$game_shaders$", "r3\\ui_icons_pp", ".s") ||
	    !FS.exist(fn, "$game_shaders$", "r3\\ui_icons_pp", ".ps"))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK ui3d atlas: r3\\ui_icons_pp.s/.ps not in this install, 3D icons take the direct path");
		return false;
	}
	if (!DEV->_lua_HasShader("ui_icons_pp"))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK ui3d atlas: 'ui_icons_pp' is not in the shader script library (script failed to load), "
		    "3D icons take the direct path");
		return false;
	}

	g_pp.create("ui_icons_pp");
	g_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (g_geom && g_geom->vb_stride != sizeof(FVF::TL))
		g_geom.destroy();
	g_pp_ready = pp_element_ready();
	if (!g_pp_ready)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK ui3d atlas: 'ui_icons_pp' resolved no usable element or its quad failed, 3D icons take the "
		    "direct path");
		g_pp.destroy();
		g_geom.destroy();
		return false;
	}
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK ui3d atlas: ui_icons_pp ready");
	return true;
}

// One colour target (slots 1..3 explicitly null, the attachment count is part of the PSO key).
void stage_target(ID3DRenderTargetView* color, ID3DDepthStencilView* depth)
{
	RCache.set_RT(color, 0);
	RCache.set_RT(nullptr, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(depth);
}

bool nothing_bound(const CRenderTarget::Ui3dBindings& bound)
{
	for (ID3DRenderTargetView* rt : bound.rt)
		if (rt)
			return false;
	return !bound.zb;
}

// raw -> icons, one full-atlas quad. The quad is authored in device pixels like every
// stub_screen_space pass (screen_res is the device size), the atlas-sized viewport maps it onto
// the whole target.
void draw_postprocess()
{
	stage_target(g_icons->pRT, nullptr);
	// the quad covers the target, but the clear keeps a refused draw defined (transparent)
	RenderScopeVK.ClearNextOpen("ui3d atlas pp", 0.f, 0.f, 0.f, 0.f);
	// opens the scope now: this is what moves `raw` to shader-read before it is sampled
	RCache.set_RT_apply();

	RCache.set_Element(g_pp->E[0]);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	const u32 color = color_rgba(255, 255, 255, 255);
	u32 offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_geom->vb_stride, offset);
	pv->set(0.f, h, EPS_S, 1.f, color, 0.f, 1.f); ++pv;
	pv->set(0.f, 0.f, EPS_S, 1.f, color, 0.f, 0.f); ++pv;
	pv->set(w, h, EPS_S, 1.f, color, 1.f, 1.f); ++pv;
	pv->set(w, 0.f, EPS_S, 1.f, color, 1.f, 0.f);
	RCache.Vertex.Unlock(4, g_geom->vb_stride);
	RCache.set_Geometry(g_geom);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}
} // namespace

bool r5_ui3d_atlas_create()
{
	r5_ui3d_atlas_destroy();
	if (!ps_r4_atlas)
		return false;

	const u32 w = u32(ps_r4_atlas_width);
	const u32 h = u32(ps_r4_atlas_height);
	g_icons.create(r2_RT_ui_3d_icons, w, h, D3DFMT_A8R8G8B8);
	g_raw.create(r2_RT_ui_3d_icons_raw, w, h, D3DFMT_A8R8G8B8);
	g_depth.create(r2_RT_ui_3d_icons_depth, w, h, D3DFMT_D24S8);
	if (!targets_ready())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK ui3d atlas: targets %ux%u could not be created, 3D icons take the direct path", w, h);
		r5_ui3d_atlas_destroy();
		return false;
	}
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK ui3d atlas: created %ux%u (1x, icon scale %.2f)", w, h, ps_r4_atlas_resolution);
	return true;
}

void r5_ui3d_atlas_destroy()
{
	// the postprocess shader binds `raw`, so it goes before the targets
	g_pp.destroy();
	g_geom.destroy();
	g_pp_tried = false;
	g_pp_ready = false;
	g_icons.destroy();
	g_raw.destroy();
	g_depth.destroy();
	g_active = false;
	g_bound = false;
}

bool r5_ui3d_atlas_info(u32& width, u32& height, float& resolution)
{
	// a failed resolve is final for this target set: do not make the widgets pack for nothing
	if (!ps_r4_atlas || !targets_ready() || (g_pp_tried && !g_pp_ready))
		return false;
	width = g_icons->dwWidth;
	height = g_icons->dwHeight;
	resolution = clampr(ps_r4_atlas_resolution, 0.1f, 1.f);
	return true;
}

bool r5_ui3d_atlas_active()
{
	return g_active;
}

bool r5_ui3d_atlas_begin(CRenderTarget& target)
{
	if (g_active || !ps_r4_atlas || !targets_ready() || !target.Valid() || !FrameLoopVK.m_frame_valid)
		return false;
	// the icons draw with the same per-skinning "ui_icons" materials as the direct path
	if (!target.ui_icons_shader(-1) || !pp_resolve())
		return false;
	g_active = true;
	return true;
}

bool r5_ui3d_atlas_bind()
{
	if (!g_active || g_bound || !FrameLoopVK.m_frame_valid)
		return false;

	for (u32 slot = 0; slot < 4; ++slot)
		g_prev_bindings.rt[slot] = RCache.get_RT(slot);
	g_prev_bindings.zb = RCache.get_ZB();

	// A frame nothing has drawn into yet still owes its deferred clear. Taking it here (as
	// ui3d_begin does) keeps the restore below from opening the frame target on a LOAD of an
	// undefined image, or the clear from wiping what the UI drew afterwards.
	if (!g_prev_bindings.rt[0])
		FrameLoopVK.OpenPendingFrameScope();
	if (!r5_rt_close_scope())
		return false;

	g_saved_project = Device.mProject3DIcons;
	g_saved_full = Device.mFullTransform3DIcons;
	g_saved_vp_override = RCache.get_ViewportOverride();
	g_saved_scissor_on = RCache.m_scissor_enabled;
	g_saved_scissor = RCache.m_scissor;
	if (g_saved_scissor_on)
		RCache.set_Scissor(nullptr, "ui3d atlas");

	const u32 w = g_raw->dwWidth;
	const u32 h = g_raw->dwHeight;
	// CUI3dStatic maps cells to model space with the atlas aspect (QueueVisuals), so the icon
	// projection must carry the same one to keep model proportions.
	Device.mProject3DIcons.build_projection_ortho(UI_3D_ICON_ORTHO_HEIGHT * float(w) / float(h),
	    UI_3D_ICON_ORTHO_HEIGHT, UI_3D_ICON_NEAR_PLANE, UI_3D_ICON_FAR_PLANE);
	Device.mFullTransform3DIcons.mul(Device.mProject3DIcons, Device.mView);
	// size-only: a tile origin or clip left armed by the caller would offset the atlas draws
	RCache.reset_ViewportRectOverride();
	RCache.set_ViewportSizeOverride(float(w), float(h));

	stage_target(g_raw->pRT, g_depth->pZRT);
	// Colour and depth are both load-op clears of this open, and the open must not depend on a
	// draw following: an empty queue still has to leave `raw` defined for the postprocess.
	RenderScopeVK.ClearNextOpen("ui3d atlas", 0.f, 0.f, 0.f, 0.f);
	RenderScopeVK.ClearDepthNextOpen("ui3d atlas");
	RCache.set_RT_apply();
	g_bound = true;
	return true;
}

void r5_ui3d_atlas_finish()
{
	if (g_bound)
	{
		draw_postprocess();

		Device.mProject3DIcons = g_saved_project;
		Device.mFullTransform3DIcons = g_saved_full;
		// the atlas armed its own size-only override, so a saved inactive value must clear it
		RCache.set_ViewportOverride(g_saved_vp_override);
		if (g_saved_scissor_on)
			RCache.set_Scissor(&g_saved_scissor, "ui3d atlas restore");

		// Back to what the UI was drawing into. Applied now so the atlas leaves its attachment
		// layout before anything samples it.
		if (nothing_bound(g_prev_bindings))
			RCache.set_RT_present();
		else
		{
			for (u32 slot = 0; slot < 4; ++slot)
				RCache.set_RT(g_prev_bindings.rt[slot], slot);
			RCache.set_ZB(g_prev_bindings.zb);
			RCache.set_RT_apply();
		}
		g_bound = false;
	}
	g_active = false;
}
