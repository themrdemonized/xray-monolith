// SSFX terrain height map on R5. Contract in r5_ssfx_terrain.h.
//
// Port of R4's CBlender_ssfx_terrain element 0 and CRenderTarget::phase_ssfx_build_terrain:
// one fullscreen draw of `ssfx_terrain_build` into `$user$ssfx_terrain_h` (2048x2048 A8R8G8B8,
// full mip chain) over the four terrain detail textures and their `_height` companions, then
// GenerateMips. The pass runs on the blender route proven in r5_bus_passes.cpp: an IBlender
// compiled with ref_shader::create, drawn as one F_TL quad through RCache.
//
// What differs from R4 is texture residency. R5 loads textures on worker threads, so the build
// is deferred until every input that has a file is resident, and repeated when an input later gets
// a new surface (a higher mip streamed in). Inputs are exactly the textures the compiled shader
// binds (so TERRAIN_GTR_COMPATIBILITY, which makes the pixel shader read `s_dt_*` instead of
// `s_height*`, is respected by shader reflection). Names with no .dds are ignored: such a texture
// never loads and would hold the build back forever.

#include "stdafx.h"
#include "r5.h"
#include "r5_rt_ops.h"
#include "r5_ssfx_terrain.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FVF.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_Recorder.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"     // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkSH_Texture.h"       // MarkUsedThisFrame, r5_texture_task_pending, r5_texture_admit_reload_if_due
#include "../xrRenderVK/vkLog.h"

namespace
{
constexpr u32 kMapSize = 2048;
// Frames spent waiting for inputs to become resident before the map is built with what is there.
constexpr u32 kRetryCap = 400;
// Builds per level (the first plus input-change rebuilds); past it the inputs are no longer watched.
constexpr u32 kMaxBuilds = 16;

// CBlender_ssfx_terrain element 0.
class CBlender_ssfx_terrain_r5 : public IBlender
{
public:
	const xr_string* names = nullptr; // [4]

	virtual LPCSTR getComment() { return "INTERNAL: ssfx terrain height build"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		if (C.iElement > 0)
			return;

		C.r_Pass("stub_screen_space", "ssfx_terrain_build", FALSE, FALSE, FALSE);

		static LPCSTR height_slots[4] = {"s_height1", "s_height2", "s_height3", "s_height4"};
		static LPCSTR detail_slots[4] = {"s_dt_r", "s_dt_g", "s_dt_b", "s_dt_a"};
		for (u32 i = 0; i < 4; ++i)
		{
			const xr_string height = names[i] + "_height";
			C.r_dx10Texture(height_slots[i], height.c_str());
		}
		for (u32 i = 0; i < 4; ++i)
			C.r_dx10Texture(detail_slots[i], names[i].c_str());

		C.r_dx10Sampler("smp_linear");
		C.r_End();
	}
};

// One texture the compiled build shader binds.
struct terrain_input
{
	ref_texture tex;
	bool exists = false;                 // a .dds is on disk; false inputs never gate or trigger a build
	ID3DBaseTexture* built = nullptr;    // surface the last build sampled
	u32 built_token = 0;                 // vk_view_token() beside it: a recycled handle moves the token, not the pointer
};

ref_rt g_rt;
ref_shader g_shader;
ref_geom g_geom;
xr_string g_names[4];
xr_vector<terrain_input> g_inputs;

bool g_primed = false;
bool g_dirty = false;  // a (re)build is owed
bool g_watch = false;  // a built map is being watched for input surface changes
bool g_failed = false; // the build pass cannot run this level (shader or geometry), logged once
u32 g_wait = 0;        // update calls since the build became owed
u32 g_builds = 0;      // builds since the level's names were taken

LPCSTR log_name(const terrain_input& in)
{
	return in.tex._get() ? in.tex->cName.c_str() : "?";
}

bool terrain_gate()
{
	if (!RImplementation.o.ssfx_terrain)
		return false;
	string_path fn;
	return FS.exist(fn, "$game_shaders$", "r3\\ssfx_terrain_build", ".ps") != nullptr;
}

bool names_known()
{
	for (const xr_string& n : g_names)
		if (n.empty())
			return false;
	return true;
}

void release_level_shader()
{
	g_shader.destroy();
	g_inputs.clear();
	g_dirty = false;
	g_watch = false;
	g_failed = false;
	g_wait = 0;
	g_builds = 0;
}

// Compiles the build shader over the level's names and takes its bound textures as the inputs.
void ensure_shader()
{
	release_level_shader();
	if (!g_rt || !names_known())
		return;

	CBlender_ssfx_terrain_r5 blender;
	blender.names = g_names;
	g_shader.create(&blender, "ssfx_terrain_build");

	ShaderElement* e = g_shader ? g_shader->E[0]._get() : nullptr;
	if (!e || 0 == e->passes.size() || !e->passes[0]->ps || e->passes[0]->ps->vk_compile_failed)
	{
		g_shader.destroy();
		g_failed = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: ssfx_terrain_build could not be created, terrain heights stay flat");
		return;
	}

	u32 with_file = 0;
	STextureList* list = e->passes[0]->T._get();
	if (list)
		for (const auto& slot : *list)
		{
			terrain_input in;
			in.tex = slot.second;
			CTexture* t = in.tex._get();
			if (!t || t->flags.bUser || !t->cName.size() || '$' == t->cName.c_str()[0])
				continue;
			string_path fn;
			in.exists = FS.exist(fn, "$game_textures$", t->cName.c_str(), ".dds") != nullptr;
			if (in.exists)
				++with_file;
			else
				RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				    "VK ssfx terrain: input '%s' has no .dds, ignored", t->cName.c_str());
			g_inputs.push_back(in);
		}

	g_dirty = true;
	g_wait = 0;
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK ssfx terrain: %u inputs, %u with files, build pending", u32(g_inputs.size()), with_file);
}

// True when every input that has a file is resident. Admits the loads of those that are not and
// keeps them off the stalled-texture sweep meanwhile.
bool inputs_resident()
{
	bool ready = true;
	for (terrain_input& in : g_inputs)
	{
		CTexture* t = in.tex._get();
		if (!in.exists || !t)
			continue;
		MarkUsedThisFrame(t);
		const bool pending = r5_texture_task_pending(t);
		if (!t->flags.bLoaded)
		{
			if (!t->flags.bLoading && !pending)
				r5_texture_admit_reload_if_due(t);
			ready = false;
		}
		else if (pending)
			ready = false;
		else if (!t->surface_get_for_bind())
		{
			// RAM-first loads leave a loaded texture with no surface until its first bind, and a
			// height map is only ever sampled by the build, so nothing else would ever materialize
			// it. The bind accessor does that (and re-queues the load of a payload the RAM cap
			// evicted); null means in flight, so this input still gates the build.
			ready = false;
		}
	}
	return ready;
}

// True when an input has a NEW surface, non-null and not the one the last build sampled. A null
// surface (evicted) is not a change: the built map is still valid, and rebuilding for it would
// only re-admit the load against the eviction and burn the build budget on an identical map.
// An input that returns with the same surface as built does not count either.
bool inputs_changed()
{
	for (const terrain_input& in : g_inputs)
	{
		const CTexture* t = in.tex._get();
		if (!in.exists || !t)
			continue;
		ID3DBaseTexture* const surf = t->surface_get_raw();
		if (surf && (surf != in.built || t->vk_view_token() != in.built_token))
			return true;
	}
	return false;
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

// The fullscreen draw into mip 0 and the mip chain. FALSE with nothing recorded when it cannot run.
bool build_map()
{
	if (!g_rt || !g_rt->pRT || !g_shader || !geom_ensure())
		return false;

	// what the phases around this one staged, put back at the end
	ID3DRenderTargetView* saved_rt[4];
	for (u32 i = 0; i < 4; ++i)
		saved_rt[i] = RCache.get_RT(i);
	ID3DDepthStencilView* saved_zb = RCache.get_ZB();
	const bool saved_scissor_on = RCache.m_scissor_enabled;
	Irect saved_scissor = RCache.m_scissor;
	const CBackend::ViewportOverride saved_vp_override = RCache.get_ViewportOverride();

	if (saved_scissor_on)
		RCache.set_Scissor(nullptr, "ssfx terrain");
	RCache.reset_ViewportSizeOverride();

	// the quad is in device pixels; the viewport (the target's own size, from set_RT) scales it
	u32 offset = 0;
	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	const u32 C = color_rgba(255, 255, 255, 255);
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_geom->vb_stride, offset);
	pv->set(0, h, EPS_S, 1.0f, C, 0.0f, 1.0f); pv++;
	pv->set(0, 0, EPS_S, 1.0f, C, 0.0f, 0.0f); pv++;
	pv->set(w, h, EPS_S, 1.0f, C, 1.0f, 1.0f); pv++;
	pv->set(w, 0, EPS_S, 1.0f, C, 1.0f, 0.0f); pv++;
	RCache.Vertex.Unlock(4, g_geom->vb_stride);

	RCache.set_RT(g_rt->pRT, 0);
	for (u32 i = 1; i < 4; ++i)
		RCache.set_RT(nullptr, i);
	RCache.set_ZB(nullptr);
	RCache.set_Element(g_shader->E[0]);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();
	RCache.set_Geometry(g_geom);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);

	// close the scope that holds the target before the transfers, and again leave nothing staged
	r5_rt_close_scope();
	r5_rt_mips(&*g_rt);
	RCache.invalidate_RT();

	for (u32 i = 0; i < 4; ++i)
		RCache.set_RT(saved_rt[i], i);
	RCache.set_ZB(saved_zb);
	if (saved_vp_override.active())
		RCache.set_ViewportOverride(saved_vp_override);
	if (saved_scissor_on)
		RCache.set_Scissor(&saved_scissor, "ssfx terrain restore");
	return true;
}
} // namespace

bool r5_ssfx_terrain_create()
{
	if (g_rt)
		return true;
	if (!terrain_gate())
		return false;

	g_rt.create(r2_RT_ssfx_terrain_h, kMapSize, kMapSize, D3DFMT_A8R8G8B8, 1, false, true);
	if (!g_rt || !g_rt->pRT)
	{
		g_rt.destroy();
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: %s could not be created, terrain heights stay flat", r2_RT_ssfx_terrain_h);
		return false;
	}
	if (RenderTargetsVK.MipsOf((VkImageView)g_rt->pRT) <= 1)
	{
		// the format cannot carry or blit a chain: sample mip 0 only
		g_rt.destroy();
		g_rt.create(r2_RT_ssfx_terrain_h, kMapSize, kMapSize, D3DFMT_A8R8G8B8, 1, false, false);
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: no mip chain for %s, SampleGrad reads mip 0 only", r2_RT_ssfx_terrain_h);
		if (!g_rt || !g_rt->pRT)
		{
			g_rt.destroy();
			return false;
		}
	}

	g_primed = false;
	// a reset or device recreate comes back here with the level's names still held
	ensure_shader();
	return true;
}

void r5_ssfx_terrain_destroy()
{
	release_level_shader();
	g_geom.destroy();
	g_rt.destroy();
	g_primed = false;
}

void r5_ssfx_terrain_prime()
{
	if (!g_rt || g_primed || !FrameLoopVK.m_frame_valid || !g_rt->pRT)
		return;
	if (!r5_rt_close_scope())
		return;
	const float rgba[4] = {0.f, 0.f, 0.f, 0.f};
	const BOOL ok = RenderTargetsVK.ClearColor(FrameLoopVK.current().cmd, (VkImageView)g_rt->pRT, rgba);
	RCache.invalidate_RT();
	if (!ok)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: %s could not be cleared, it holds undefined contents until the first build",
		    r2_RT_ssfx_terrain_h);
	g_primed = true;
}

void r5_ssfx_terrain_level_loaded()
{
	if (!g_rt)
		return;
	for (u32 i = 0; i < 4; ++i)
		g_names[i] = RImplementation.MapTextures[i] ? RImplementation.MapTextures[i] : "";
	if (!names_known())
	{
		release_level_shader();
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: no terrain blender compiled for this level, nothing to build");
		return;
	}
	ensure_shader();
}

void r5_ssfx_terrain_level_unloaded()
{
	// the pointers alias a terrain blender's buffers, which go with the level
	for (LPCSTR& t : RImplementation.MapTextures)
		t = nullptr;
	for (xr_string& n : g_names)
		n.clear();
	release_level_shader();
}

void r5_ssfx_terrain_update()
{
	if (!g_rt || !g_shader || g_failed || !FrameLoopVK.m_frame_valid)
		return;
	if (!g_primed)
	{
		r5_ssfx_terrain_prime();
		if (!g_primed)
			return;
	}

	if (!g_dirty)
	{
		if (!g_watch || !inputs_changed())
			return;
		if (g_builds >= kMaxBuilds)
		{
			g_watch = false;
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK ssfx terrain: %u builds this level, no longer rebuilding when inputs change", g_builds);
			return;
		}
		g_dirty = true;
		g_wait = 0;
	}

	++g_wait;
	if (!inputs_resident())
	{
		if (g_wait < kRetryCap)
			return;
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: inputs not resident after %u frames, building with what is loaded", g_wait);
		for (const terrain_input& in : g_inputs)
		{
			const CTexture* t = in.tex._get();
			if (in.exists && t && (!t->flags.bLoaded || !t->surface_get_raw()))
				RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				    "VK ssfx terrain:   '%s' not loaded", log_name(in));
		}
	}

	if (!build_map())
	{
		g_failed = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: the build pass cannot run, terrain heights stay flat");
		return;
	}

	for (terrain_input& in : g_inputs)
	{
		const CTexture* t = in.tex._get();
		in.built = t ? t->surface_get_raw() : nullptr;
		in.built_token = t ? t->vk_view_token() : 0;
	}
	if (0 == g_builds)
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: built after %u frames", g_wait);
	else
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx terrain: rebuilt after %u frames (inputs changed, build %u)", g_wait, g_builds + 1);
	++g_builds;
	g_dirty = false;
	g_watch = true;
}
