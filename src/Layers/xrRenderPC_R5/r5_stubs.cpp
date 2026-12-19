// r5_stubs.cpp - what the engine calls that is neither CRender nor the device
// render: the render console init, the video-mode token list, the render-layer
// globals and CBackend debug-draw stubs shared xrRender would otherwise define,
// CImGuiRenderR5, and the dxRenderFactory table. Declarations in r5_stubs.h;
// the renderer is r5.cpp/r5_scene.cpp/r5_smap.cpp. The rest of this file family:
//   r5_device_render.cpp   CRenderDeviceRenderR5 (create/reset, Begin/End)
//   r5_shader_options.cpp  r5_setup_shader_options, r5_build_shader_defines
//   r5_screenshot.cpp      screenshot mirror, readback and writers
//   r5_corpus_shader.cpp   standard binders and the direct corpus shader load

#include "stdafx.h"
#include "r5_stubs.h"
#include "r5_stubs_internal.h"

#include "../../Include/xrRender/UISequenceVideoItem.h"
#include "../../Include/xrRender/UIShader.h"
#include "../../Include/xrRender/StatGraphRender.h"
#include "../../Include/xrRender/ConsoleRender.h"
#include "../../Include/xrRender/RenderDeviceRender.h"
#include "../../Include/xrRender/ApplicationRender.h"
#include "../../Include/xrRender/WallMarkArray.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../../Include/xrRender/StatsRender.h"
#include "../../Include/xrRender/LensFlareRender.h"
#include "../../Include/xrRender/ThunderboltRender.h"
#include "../../Include/xrRender/ThunderboltDescRender.h"
#include "../../Include/xrRender/RainRender.h"
#include "../../Include/xrRender/ImGuiRender.h"
#include "../../Include/xrRender/EnvironmentRender.h"
#include "../../Include/xrRender/FontRender.h"
#include "../../Include/xrRender/particles_systems_library_interface.hpp"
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

// The real UI-family implementations, shared with R4. Everything they touch -
// dynamic streams, shader creation, textures, RCache draws - is live on R5, so
// the factory hands these out instead of stubs.
#include "../xrRender/dxUIRender.h"
#include "../xrRender/dxUIShader.h"
#include "../xrRender/dxFontRender.h"
#include "../xrRender/dxConsoleRender.h"
#include "../xrRender/dxStatsRender.h"
#include "../xrRender/dxStatGraphRender.h"
#include "../xrRender/dxApplicationRender.h"
#include "../xrRender/dxUISequenceVideoItem.h"
#include "../xrRender/dxEnvironmentRender.h"
#include "../xrRender/dxLensFlareRender.h"
#include "../xrRender/dxThunderboltRender.h"
#include "../xrRender/dxThunderboltDescRender.h"
#include "../xrRender/dxRainRender.h"
#include "../xrRender/xrRender_console.h"
//	CDetailManager is a complete type here because the frame heartbeat reports
//	its live batch size and visible slot count.
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"
#include "imgui.h"
#include "../xrRender/ResourceManager.h"

bool r5_throttled(u32& next, u32 period_ms)
{
	if (Device.dwTimeGlobal < next)
		return false;
	next = Device.dwTimeGlobal + period_ms;
	return true;
}

//////////////////////////////////////////////////////////////////////////
// render-layer globals referenced by xrEngine/xrGame, normally defined in
// shared xrRender (xrRender_console.cpp, WallmarksEngine.cpp, ...). Defaults
// mirror the originals. Replaced when shared xrRender compiles under USE_VK.

// Permanent parity shim, not a placeholder: the shared console layer externs
// this symbol to register "r2_sun_far", so R5 must define it even though R5
// builds its own sun transform and never reads the value. Nothing reads it on
// any renderer generation - its only consumer derives zMin/zMax and feeds them
// to `u_DBT_enable`, which is commented out tree-wide. R5's console command
// still accepts writes so saved configs and replays round-trip identically to
// R4; it logs once instead of pretending to have an effect no renderer path
// has.
float OLES_SUN_LIMIT_27_01_07 = 100.f;

//////////////////////////////////////////////////////////////////////////
// CBackend debug-draw geometry: the shared implementation's D3D11 arm reaches
// for HW.pBaseRT and RImplementation, neither of which exists for R5. Empty
// bodies are the contract here - debug draw simply does not exist on this
// renderer, exactly as it does not on D3D9.

void CBackend::InitDebugDraw()
{
}

void CBackend::DestroyDebugDraw()
{
}

//////////////////////////////////////////////////////////////////////////
// The full render console, shared with R4 through xrRender_console.cpp. It
// must register the one pointer the engine dereferences at startup:
// CGamePersistent reads GetFVectorPtr("r2_dof").

void r5_initconsole()
{
	xrRender_initconsole();
}

//////////////////////////////////////////////////////////////////////////
// video mode token (normally filled by the DX HW layer)

void r5_fill_vid_mode_list()
{
	if (vid_mode_token)
		return;

	xr_vector<std::pair<u32, u32>> modes;
	DEVMODEA dm;
	ZeroMemory(&dm, sizeof(dm));
	dm.dmSize = sizeof(dm);
	for (int i = 0; EnumDisplaySettingsA(nullptr, i, &dm); ++i)
	{
		if (dm.dmPelsWidth < 800)
			continue;
		std::pair<u32, u32> m(dm.dmPelsWidth, dm.dmPelsHeight);
		if (std::find(modes.begin(), modes.end(), m) == modes.end())
			modes.push_back(m);
	}
	std::sort(modes.begin(), modes.end());
	if (modes.empty())
		modes.push_back(std::make_pair(1920u, 1080u));

	vid_mode_token = xr_alloc<xr_token>(u32(modes.size()) + 1);
	for (u32 i = 0; i < modes.size(); ++i)
	{
		string64 buf;
		xr_sprintf(buf, sizeof(buf), "%dx%d", modes[i].first, modes[i].second);
		vid_mode_token[i].id = int(i);
		vid_mode_token[i].name = xr_strdup(buf);
	}
	vid_mode_token[modes.size()].id = -1;
	vid_mode_token[modes.size()].name = nullptr;
}

void r5_free_vid_mode_list()
{
	if (!vid_mode_token)
		return;
	for (int i = 0; vid_mode_token[i].name; ++i)
		xr_free(vid_mode_token[i].name);
	xr_free(vid_mode_token);
	vid_mode_token = nullptr;
}


//////////////////////////////////////////////////////////////////////////
// Factory products R5 implements itself. Every other row of the table below
// hands out the shared dx* implementation unchanged.

// No R5 application/stats render: dxRenderFactory::CreateApplicationRender /
// CreateStatsRender (dxRenderFactory.cpp, shared) always build
// dxApplicationRender / dxStatsRender, and both compile and work under USE_VK
// (dxApplicationRender.cpp's load_draw_internal has a USE_VK arm for the
// RT/clear it need not do itself; dxStatsRender.cpp's OutData1..4 are
// USE_VK-clean apart from one #if-guarded portal-debug block).

// CImGuiRenderR5: no official imgui_impl_vulkan exists in this tree (backends/
// only has dx9/dx10/dx11 - see the R4 counterpart, dxImGuiRender.cpp, which
// rides imgui_impl_dx11 directly). R4's mechanism doesn't port, so this reuses
// the mechanism dxUIRender.cpp already proves out on R5 instead: RCache's
// dynamic streams (xrRenderVK/vkDStreams.cpp) for geometry, a "hud\\default"-shaped
// ref_shader for the textured-quad pass, and RCache.set_Scissor for clipping -
// the same three calls dxUIRender::FlushPrimitive/SetScissor make for every
// other piece of 2D UI already on screen.
class CImGuiRenderR5 : public IImGuiRender
{
	// $user$-prefixed name: CTexture::Load skips the disk-load path for it,
	// which is what makes a CPU-built runtime texture legal here. ref_shader
	// keeps a second CTexture reference through the same registry entry once
	// hud\default resolves it by name, so surface_set here is what both see.
	ref_texture m_font_tex;
	ref_shader m_shader;
	ref_geom m_geom;

	// Atlas-generation stamp for EnsureFontResources() below. AddFont()/
	// ClearFonts() flip ImFontAtlas::TexReady false and, on the next
	// GetTexDataAsRGBA32(), reallocate TexPixelsRGBA32 at the new extent - the
	// pixel pointer plus width/height is therefore the atlas' own generation
	// counter, no separate one needed. TexID is compared too so a caller that
	// clears it (SetTexID(0), the convention
	// ImGui_ImplDX11_DestroyFontsTexture uses) also forces a rebuild here
	// instead of silently keeping the old atlas.
	int m_atlas_w = 0;
	int m_atlas_h = 0;
	const void* m_atlas_pixels = nullptr;

	// Caller textures for ImGui::Image(). The contract is set at EnsureFontResources() below -
	// io.Fonts->SetTexID((ImTextureID)(intptr_t)&*m_font_tex) - so every ImTextureID in this backend, including the font atlas'
	// own, is a CTexture* cast through intptr_t. A caller building an ImTextureID must hand ImGui::Image() the address of an
	// already-loaded CTexture (a ref_texture's operator&, e.g. `(ImTextureID)(intptr_t)&*some_ref_texture`) - the same registry
	// every other 2D UI texture resolves through, reached as m_shader below reaches the font atlas: by name, via
	// ref_shader::create. Resolving by name rather than wrapping the VkImage directly keeps this on the path every other shader
	// element in this file uses, and lets the resource manager's refcount keep the texture alive for as long as this cache
	// remembers it.
	// Keyed by texture NAME, not CTexture* identity: a raw-pointer key would return a stale shader if an unrelated CTexture were
	// later allocated at a freed texture's address, and would pin every entry forever. The name is the resource manager's stable
	// identity; ref_shader's refcount keeps the resolved texture alive while cached.
	xr_unordered_map<shared_str, ref_shader> m_image_shaders;

	// Resolves an ImDrawCmd::TextureId to the ref_shader that binds it,
	// creating and caching one on first use. `tex` is trusted the same way
	// the font atlas' own CTexture* is - ImTextureID is a raw pointer
	// contract, not a validated handle, matching every stock imgui_impl_*
	// backend's TextureId dispatch.
	ref_shader& ResolveImageShader(CTexture* tex)
	{
		auto it = m_image_shaders.find(tex->cName);
		if (it != m_image_shaders.end())
			return it->second;
		ref_shader s;
		s.create("hud\\default", tex->cName.c_str());
		return m_image_shaders.emplace(tex->cName, s).first->second;
	}

	void EnsureFontResources()
	{
		ImGuiIO& io = ImGui::GetIO();
		unsigned char* pixels = nullptr;
		int w = 0, h = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

		// Cheap in the common case: once TexReady is true,
		// GetTexDataAsRGBA32() above just returns the same cached
		// TexPixelsRGBA32 pointer every time (imgui_draw.cpp), so this whole
		// function costs one pointer/int/ID compare per frame until the
		// atlas actually changes - m_font_tex/m_atlas_* stay put and control
		// falls straight through to Render()'s caller.
		if (m_shader && m_font_tex && pixels == m_atlas_pixels && w == m_atlas_w && h == m_atlas_h &&
		    io.Fonts->TexID == (ImTextureID)(intptr_t)&*m_font_tex)
			return;

		const void* mips[1] = { pixels };
		VkImage img = TexturesVK.Create2D("$user$imgui_font", u32(w), u32(h), VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
		if (VK_NULL_HANDLE == img)
		{
			static u32 s_next_report = 0;
			if (RenderDebug::Enabled() && r5_throttled(s_next_report, 1000))
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK ImGui: font atlas texture creation failed, ImGui will not draw");
			return;
		}

		const bool first_build = !m_font_tex;
		if (first_build)
			m_font_tex.create("$user$imgui_font");

		// Create2D() above hands back img holding its own creation ref (refs=1, vkTexture.h's Record default) - the same convention
		// every other Create2D call site follows (r5_fluid.cpp's fluid_ensure_jitter, r5_rendertarget.cpp's material-atlas/jitter
		// rebuilds). surface_set() (vkSH_Texture.cpp) AddRefs img to 2 for the CTexture that is about to own it, then Releases the
		// previous pSurface (the atlas' outgoing VkImage, or VK_NULL_HANDLE on first_build, which Release() no-ops on) down by one. The
		// explicit Release(img) right after this drops img back to the single ref its new CTexture owner holds, which lets the outgoing
		// image's own matching Release actually reach 0 instead of leaking upward every rebuild.
		//
		// A reference reaching 0 is what VK_TextureRegistry::Release() moves to the retire list against the current submission timeline
		// instead of freeing immediately; CollectGarbage() - called once per frame from the device render's Begin(), right after
		// vk_frame_begin - only frees it once that timeline value has completed. That is this codebase's deferred-destroy idiom: a
		// frame still in flight against the previous atlas keeps sampling a live image. Same create-new/release-old shape as
		// ImGui_ImplDX11_CreateFontsTexture/DestroyFontsTexture, minus DX11's need for the app to call
		// Invalidate/CreateDeviceObjects itself - the pixel/extent/TexID check above notices the rebuild instead.
		m_font_tex->surface_set((ID3DBaseTexture*)img);
		TexturesVK.Release(img);
		io.Fonts->SetTexID((ImTextureID)(intptr_t)&*m_font_tex);
		m_atlas_pixels = pixels;
		m_atlas_w = w;
		m_atlas_h = h;

		// hud\default: the same textured-quad-plus-vertex-color shader every
		// other 2D UI element binds by name (HitMarker.cpp, UIDosimeter.cpp,
		// ...); already compiled and blended for alpha UI on R5, so nothing
		// ImGui-specific needs adding to gamedata/shaders. Only needed once:
		// ref_shader::create() resolves "$user$imgui_font" BY NAME through
		// the same resource-manager entry surface_set() above just updated
		// in place (see the class comment on m_image_shaders), so the
		// existing shader/geom pair sees the new VkImage on every later
		// rebuild with no further action here.
		if (first_build)
		{
			m_shader.create("hud\\default", "$user$imgui_font");
			m_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.Index.Buffer());
		}

		static u32 s_next_census = 0;
		if (RenderDebug::Enabled() && r5_throttled(s_next_census, 1000))
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK ImGui: font atlas %s (%dx%d)", first_build ? "created" : "rebuilt", w, h);
	}

public:
	virtual void Copy(IImGuiRender&) {}

	// Runs before ImGui::NewFrame()/widget code this frame (imgui_base.cpp's
	// ide::OnFrame calls m_render->Frame() first), so a mid-session AddFont*
	// call rebuilds the atlas' CPU pixels here in time for this frame's
	// widgets to see correct glyph metrics. This only forces the CPU-side
	// rebuild (GetTexDataAsRGBA32 -> ImFontAtlas::Build() when !TexReady,
	// imgui_draw.cpp); EnsureFontResources() below - called every frame from
	// Render(), after ImGui::Render() has produced draw data - is what
	// notices the resulting pixel/extent/TexID change and does the actual
	// GPU texture recreate + rebind.
	virtual void Frame()
	{
		ImGuiIO& io = ImGui::GetIO();
		if (!io.Fonts->IsBuilt())
		{
			unsigned char* pixels = nullptr;
			int w = 0, h = 0;
			io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
		}
	}

	// Every stock ImGui widget - including filled rects, which sample the
	// atlas' baked-in white texel - draws through the font atlas.
	// ImGui::Image() with a caller-supplied texture switches shaders for
	// just that ImDrawCmd via ResolveImageShader() above, then Render()
	// switches back for the next command whose TextureId reverts to the
	// font atlas - see ResolveImageShader's own comment for the
	// ImTextureID == CTexture* contract this depends on.
	virtual void Render(ImDrawData* data)
	{
		if (!data || !data->Valid || 0 == data->CmdListsCount)
			return;

		EnsureFontResources();
		if (!m_shader || !m_geom)
			return;

		RCache.set_Shader(m_shader);
		const ImTextureID font_id = (ImTextureID)(intptr_t)&*m_font_tex;
		ImTextureID bound_id = font_id;

		const ImVec2 clip_off = data->DisplayPos;

		for (int n = 0; n < data->CmdListsCount; ++n)
		{
			const ImDrawList* cmd_list = data->CmdLists[n];
			const u32 vtx_count = u32(cmd_list->VtxBuffer.Size);
			const u32 idx_count = u32(cmd_list->IdxBuffer.Size);
			if (0 == vtx_count || 0 == idx_count)
				continue;

			u32 vOffset = 0;
			FVF::TL* verts = (FVF::TL*)RCache.Vertex.Lock(vtx_count, m_geom.stride(), vOffset);
			const ImDrawVert* src = cmd_list->VtxBuffer.Data;
			for (u32 i = 0; i < vtx_count; ++i)
			{
				// ImGui packs col R,G,B,A byte order (an ABGR u32 on a
				// little-endian host); FVF::TL::color is D3DCOLOR (ARGB) -
				// swap R/B, same conversion every stock imgui_impl_dx9/dx11
				// backend applies (imgui_impl_dx9.cpp: IMGUI_COL_TO_DX9_ARGB).
				const u32 c = src[i].col;
				const u32 argb = (c & 0xFF00FF00) | ((c & 0xFF0000) >> 16) | ((c & 0xFF) << 16);
				verts[i].set(src[i].pos.x, src[i].pos.y, argb, src[i].uv.x, src[i].uv.y);
			}
			RCache.Vertex.Unlock(vtx_count, m_geom.stride());

			u32 iOffset = 0;
			u16* idx = RCache.Index.Lock(idx_count, iOffset);
			CopyMemory(idx, cmd_list->IdxBuffer.Data, idx_count * sizeof(ImDrawIdx));
			RCache.Index.Unlock(idx_count);

			RCache.set_Geometry(m_geom);

			for (int c = 0; c < cmd_list->CmdBuffer.Size; ++c)
			{
				const ImDrawCmd& cmd = cmd_list->CmdBuffer[c];
				if (cmd.UserCallback)
				{
					if (cmd.UserCallback == ImDrawCallback_ResetRenderState)
					{
						RCache.set_Shader(m_shader);
						bound_id = font_id;
					}
					else
						cmd.UserCallback(cmd_list, &cmd);
					continue;
				}
				// Bind the caller's texture for this one command if it differs
				// from whatever is currently bound, then fall through to the
				// same scissor/draw path every command uses - the font atlas is
				// just the common case where TextureId never changes across a
				// whole cmd_list.
				if (cmd.TextureId && cmd.TextureId != bound_id)
				{
					RCache.set_Shader(ResolveImageShader((CTexture*)(intptr_t)cmd.TextureId));
					bound_id = cmd.TextureId;
				}
				// ClipRect arrives in the same DisplayPos-relative pixel
				// space set_Scissor's device-pixel contract expects (see
				// vkDraw.cpp's scissor comment) once DisplayPos is
				// subtracted - single-viewport ImGui here always has
				// DisplayPos == (0,0), but the subtraction is free and keeps
				// this correct if that ever changes.
				//
				// Clamp to the display BEFORE floor/ceil, same as every stock
				// imgui_impl_* backend's clip_min/clip_max clamp: a window
				// dragged partially off the top/left edge, or a tooltip
				// opened near a screen corner, hands back a ClipRect with a
				// negative min. R5's other two scissor producers both clamp
				// before reaching set_Scissor (ui_core::PushScissor's
				// intersection against the UI_BASE rect; r5_light_scissor's
				// explicit [0,W]/[0,H] clamp), so this call needs its own.
				const float clip_x1 = _max(cmd.ClipRect.x - clip_off.x, 0.0f);
				const float clip_y1 = _max(cmd.ClipRect.y - clip_off.y, 0.0f);
				const float clip_x2 = _min(cmd.ClipRect.z - clip_off.x, data->DisplaySize.x);
				const float clip_y2 = _min(cmd.ClipRect.w - clip_off.y, data->DisplaySize.y);
				if (clip_x2 <= clip_x1 || clip_y2 <= clip_y1)
					continue;
				Irect scissor;
				scissor.set(iFloor(clip_x1), iFloor(clip_y1), iCeil(clip_x2), iCeil(clip_y2));
				if (scissor.x2 <= scissor.x1 || scissor.y2 <= scissor.y1)
					continue;

				RCache.set_Scissor(&scissor, "imgui");
				RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, vtx_count, iOffset + cmd.IdxOffset,
				              cmd.ElemCount / 3);
			}
		}

		RCache.set_Scissor(nullptr, "imgui(end)");
	}

	virtual void OnDeviceCreate(ImGuiContext* context) { ImGui::SetCurrentContext(context); }
	// m_font_tex/m_shader/m_geom teardown rides their ref_* destructors
	// (CImGuiRenderR5 dtor via R5_FACTORY_IMPL's xr_delete): CTexture::Unload
	// releases the VkImage through the texture registry regardless of which
	// owner triggers it.
	virtual void OnDeviceDestroy() {}

	// No-ops verified, not assumed: R5's Reset(HWND, ...) (this file, the CRenderDeviceRender::Reset override above) recreates the
	// swapchain and every screen-sized render target (RecreateSwapchain, g_ResourcesR5->reset_begin/reset_end) but never touches
	// TexturesVK, PipelineManagerVK or HWVK.device itself - those are torn down only by DestroyHW(), the full-shutdown path, which
	// runs through OnDeviceDestroy() above first. So the font atlas' VkImage, its "hud\default" shader/pipeline and m_geom survive
	// a device reset unchanged; the per-frame check in EnsureFontResources() that handles a live AddFont()/ClearFonts() rebuild
	// would also catch a reset-triggered one if a future change made one necessary. Contrast dxImGuiRender.cpp's DX11 backend,
	// which calls InvalidateDeviceObjects()/CreateDeviceObjects() here because DX11's swapchain resize is where that backend's
	// device objects can go away; R5/Vulkan's doesn't.
	virtual void OnDeviceResetBegin() {}
	virtual void OnDeviceResetEnd() {}
};

//////////////////////////////////////////////////////////////////////////
// dxRenderFactory: R5's definitions of the concrete factory the engine calls

dxRenderFactory RenderFactoryImpl;

R5_FACTORY_IMPL(UISequenceVideoItem, dxUISequenceVideoItem)
R5_FACTORY_IMPL(UIShader, dxUIShader)
R5_FACTORY_IMPL(StatGraphRender, dxStatGraphRender)
R5_FACTORY_IMPL(ConsoleRender, dxConsoleRender)
R5_FACTORY_IMPL(ApplicationRender, dxApplicationRender)
R5_FACTORY_IMPL(WallMarkArray, dxWallMarkArray)
R5_FACTORY_IMPL(StatsRender, dxStatsRender)
R5_FACTORY_IMPL(FlareRender, dxFlareRender)
R5_FACTORY_IMPL(ThunderboltRender, dxThunderboltRender)
R5_FACTORY_IMPL(ThunderboltDescRender, dxThunderboltDescRender)
R5_FACTORY_IMPL(RainRender, dxRainRender)
R5_FACTORY_IMPL(LensFlareRender, dxLensFlareRender)
R5_FACTORY_IMPL(ImGuiRender, CImGuiRenderR5)
R5_FACTORY_IMPL(EnvironmentRender, dxEnvironmentRender)
R5_FACTORY_IMPL(EnvDescriptorMixerRender, dxEnvDescriptorMixerRender)
R5_FACTORY_IMPL(EnvDescriptorRender, dxEnvDescriptorRender)
R5_FACTORY_IMPL(FontRender, dxFontRender)

//////////////////////////////////////////////////////////////////////////
// globals wired by DllMainXrRenderR5

IRender_interface& RImplementationR5 = RImplementation;
// the shared implementation's own global (dxUIRender.cpp)
IUIRender& UIRenderImplR5 = UIRenderImpl;
IDebugRender& DebugRenderImplR5 = g_r5DebugRender;
CDUInterface& DUImplR5 = g_r5DUInterface;
