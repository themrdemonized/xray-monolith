// R5.cpp - CRender for the Vulkan renderer: creation and teardown, device reset, the model and buffer accessors, shader
// compilation and element selection, the per-frame calculation, the shader-constant binders and the sun queries for game
// logic. Declarations and member lists live in r5.h. The shadow-map passes are in r5_smap.cpp, the frame entry
// (CRender::Render) and the scene walks in r5_scene.cpp; what the three share is in r5_internal.h.

#include "stdafx.h"
#include "r5.h"
#include "r5_engine_interface.h"
#include "../xrRender/sun_direction.h"
#include "r5_vk_demand.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRender/DetailManager.h"
#include "../xrRender/DetailModel.h"
#include "r5_rendertarget.h"
#include "r5_upscaler.h"
#include "r5_ui3d_atlas.h"
#include "r5_fluid.h"
#include "r5_hdr10.h"
#include "r5_bus_mask.h"
#include "r5_ssfx_water_data.h"
#include "../xrRenderPC_R4/r2_types.h"
#include "../../xrEngine/environment.h"
#include "../../xrEngine/GameFont.h"
#include "r5_create_shader.h"
#include "../xrRender/FHierrarhyVisual.h"
#include "../xrRender/SkeletonCustom.h"
#include "../xrRender/flod.h"
#include "../xrRender/ParticleGroup.h"
#include "../xrRender/ParticleEffect.h"
#include "../xrRender/CHudInitializer.h"
#include "r5_custom_fov.h"
#include "../../xrEngine/xr_ioconsole.h" // Console (r5-only walk/cull switches below)
#include "../../xrEngine/xr_ioc_cmd.h"
#include "../../xrEngine/CustomHUD.h"
#include "../../xrParticles/ParticlesAsyncManager.h"
#include "../../xrCDB/ISpatial.h"
#include "../../xrEngine/IRenderable.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRenderVK/vkState.h" // vkState::z_enable/z_write/z_func (pass legality)
#include "../xrRenderVK/vkLog.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_prefetch_stage - models_Prefetch below
#include "../xrRender/LightTrack.h"
#include "../../xrEngine/xr_object.h"
#include "r5_internal.h"

CRender RImplementation;
R5_ShaderOptions& r5_o = RImplementation.o;

//	Engine dims, not the swapchain extent. Every caller is a screen-pixel-space UI consumer (ui_core::pp_start incl.
//	g_current_font_scale, GameFont's DI2PX/DI2PY, CHUDCrosshair, CHUDTarget) and must agree with screen_res = Device.dwWidth,
//	the number the UI vertex shader divides by (cl_screen_res in Blender_Recorder_StandartBinding.cpp feeding
//	stub_notransform_t.vs). Under borderless render-scale the swapchain is the monitor while Device is the vid_mode, so
//	answering from the swapchain would lay the menu out in monitor pixels at twice the NDC it should occupy. R4 answers the same:
//	its dwWidth/dwHeight is the bound RT (u_setrt), which at menu time is Device.dwWidth.
u32 CRenderTargetR5::get_width() { return Device.dwWidth; }
u32 CRenderTargetR5::get_height() { return Device.dwHeight; }

//	The actor/camera post-process state: written by CCameraManager::ApplyDevice through the setters above, read by
//	CRenderTarget::phase_pp.
R5_PPParams r5_pp;

CLight_R5::CLight_R5()
{
	//	Same registration light::light() does (light.cpp). Required: the ISpatialOwner destructor calls
	//	SpatialComponent->OwnerReset() with no null check, so a light that never registered crashes on delete.
	ISpatialOwner::spatial_create(g_SpatialSpaceLights, this, STYPE_LIGHTSOURCE);
}

CLight_R5::~CLight_R5()
{
	//	Deactivate and unregister in the destructor, as ~light() does (light.cpp). The list erase cannot live only in destroy():
	//	resptr_base::_dec (xrCore/xr_resource.h) releases the last ref_light reference with a raw xr_delete that never reaches
	//	destroy(), so a light freed that way would stay in v_all_lights and phase_accumulate would dereference the freed pointer.
	set_active(false);
	//	No pending occlusion query may keep naming this light: harvest dereferences entry.light, and a later light allocated at
	//	this address would inherit the dead light's results.
	RImplementation.occq_forget_light(this);
	RImplementation.v_all_lights.erase(
		std::remove(RImplementation.v_all_lights.begin(),
		            RImplementation.v_all_lights.end(), this),
		RImplementation.v_all_lights.end());
	//	Shadow slots are not keyed by light pointer, so no freed-address identity is left for a later light to inherit.
}

//	Lazy per-light shadow-caster seed sector (contract in r5.h on the fields it reads). Out of line because RImplementation
//	(declared after CLight_R5 in r5.h) is the only way to reach CRender::detectSector, like the ctor/dtor/destroy above.
CSector_R5* CLight_R5::resolve_smap_sector() const
{
	if (m_smap_sector_dirty || m_smap_sector_gen != RImplementation.m_sectors_generation)
	{
		//	detectSector(const Fvector&) (r5_sectors.cpp) is the call xrCDB/ISpatial.cpp's spatial_updatesector() makes for every
		//	other spatial owner (objects, sounds, R4's own lights).
		m_smap_sector = static_cast<CSector_R5*>(RImplementation.detectSector(stored_position));
		m_smap_sector_gen = RImplementation.m_sectors_generation;
		m_smap_sector_dirty = false;
	}
	return m_smap_sector;
}

void CLight_R5::destroy(bool /*deffered*/)
{
	//	R4 defers this into the renderer's delete queue because a light can die while a shadow pass still references it. R5 has
	//	no pass holding one.
	set_active(false);
	xr_delete(this);
}

//	How far a visual may be and still get its high-detail element, and the parallax depth-texel scale the cl_parallax binder
//	feeds the shader. R4 recomputes it every frame in R_calculate.cpp from screen area and FOV
//	(ps_r2_df_parallax_range * g_fSCREEN / (1024*768)); R5 does the same in Calculate() below. The 50.f initializer is R4's
//	pre-Calculate value. Declared before the binder block that references it, as in R4.
float r_dtex_range = 50.f;

//	R4's progressive-mesh LOD band (calcLOD in r__dsgraph_render.cpp). Defined and computed in Calculate() alongside
//	r_ssaLOD_A/B; declared here for calcLOD below.
extern float r_ssaGLOD_start, r_ssaGLOD_end;

//////////////////////////////////////////////////////////////////////////
//	Constant set-ups ported from r4.cpp. Every one of these constants is declared by shipped Anomaly shaders; without a
//	binder a shader reads whatever the previous draw left in the constant ring (black geometry for pos_decompression_params,
//	white water for water_intensity). The maths are R4's, verbatim: a plausible-looking rewrite that packs components
//	differently reconstructs positions that look almost right. Four binders read live game state (sun shafts, water intensity,
//	hemi/wet surfaces) as R4 does, through g_pGamePersistent->Environment(). The DEV macro in dxRenderDeviceRender.h maps to
//	r5_resources(), R5's own CResourceManager created by CRenderDeviceRenderR5 (r5_device_render.cpp).
//	cl_LOD (triLOD) drives R4's set_LOD curve from a per-draw signal (see CRender::set_LOD and calcLOD): every leaf draw in the
//	static walk, the dynamic walk (add_Dynamic) and the three shadow walks computes calcLOD(ssa, R) and calls CRender::set_LOD
//	just before Visual::Render(LOD), as r__dsgraph_render.cpp does per item.
//	m_AlphaRef (cl_alpha_ref) uploads the live per-pass alpha reference from RCache, standing in for R4's StateManager.

static class cl_parallax : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float h = ps_r2_df_parallax_h;
		RCache.set_c(C, h, -h / 2.f, 1.f / r_dtex_range, 1.f / r_dtex_range);
	}
} binder_parallax;

//	R5's per-draw LOD driver: R4's R_Backend_LOD.cpp (R_LOD) without the separate RCache.LOD wrapper class. R4 splits
//	registration (`R_LOD::set_LOD(R_constant*)`, the setup callback from CBackend::set_Constants whenever the constant table
//	changes, which stores the handle) from the per-draw write (`R_LOD::set_LOD(float)`, once per draw item). This binder's
//	setup() is the first role; CRender::set_LOD below is the second, called directly by every draw site. The handle lives on
//	the backend (RCache.lod_constant) so set_Constants drops it with the table it belongs to, as R4's LOD.unmap() does.
static class cl_LOD : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.lod_constant = C; }
} binder_LOD;

//	R4's R_LOD::set_LOD(float) (R_Backend_LOD.cpp, same curve). Every walk that draws a leaf visual calls this immediately
//	before Visual::Render(LOD) with the same LOD value, so the shader constant and the geometry slide window this drives
//	(FProgressive::Render) agree on the detail level drawn.
void CRender::set_LOD(float LOD)
{
	//	With no bound table (after Invalidate) the handle may name a freed table: set_Constants drops the handle on a table
	//	switch, but Invalidate only clears ctable.
	if (!RCache.lod_constant || !RCache.get_ctable())
		return;
	float factor = clampr<float>(ceil(LOD * LOD * LOD * LOD * LOD * 8.0f), 1, 7);
	RCache.set_c(RCache.lod_constant, factor);
}

static class cl_pos_decompress_params : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float VertTan = -1.0f * tanf(deg2rad(Device.fFOV / 2.0f));
		float HorzTan = - VertTan / Device.fASPECT;

		RCache.set_c(C, HorzTan, VertTan, (2.0f * HorzTan) / (float)Device.dwWidth,
		             (2.0f * VertTan) / (float)Device.dwHeight);
	}
} binder_pos_decompress_params;

static class cl_pos_decompress_params2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, (float)Device.dwWidth, (float)Device.dwHeight, 1.0f / (float)Device.dwWidth,
		             1.0f / (float)Device.dwHeight);
	}
} binder_pos_decompress_params2;

static class cl_water_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fWaterIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_water_intensity;

static class cl_sun_shafts_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fSunShaftsIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_sun_shafts_intensity;

static class cl_alpha_ref : public R_constant_setup
{
	//	R4 uploads the active pass's alpha-reference token, normalized by 255 (dx10StateManager.cpp SetAlphaRef/BindAlphaRef).
	//	R5's state decoder records the same token (tss_def.cpp's D3DRS_ALPHAREF case fills vkState::alpha_ref and set_States
	//	seeds CBackend::alpha_ref from it on every applied state), so RCache.get_AlphaRef() is the live per-pass value. A constant
	//	0.0f would make clip(res - 0) never discard, passing every low-alpha texel R4 discards.
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, float(RCache.get_AlphaRef()) / 255.0f);
	}
} binder_alpha_ref;

static class cl_meatchunks_stuff : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue1 = E.m_fHemiVibrance;
		float fValue2 = E.m_fHemiContrast;
		float fValue3 = E.m_fWetSurfaces;

		RCache.set_c(C, fValue1, fValue2, fValue3, 0);
	}
} binder_meatchunks_stuff;

//	Halton low-discrepancy sequence, R4's helper (r4.cpp), which R5 does not compile.
static float r5_halton(int index, int base)
{
	float f = 1.f, r = 0.f;
	while (index > 0)
	{
		f = f / base;
		r = r + f * (index % base);
		index = index / base;
	}
	return r;
}

//	The camera jitter table the shared ssfx_jitter binder reads while an upscaler is active, filled as R4 fills it (r4.cpp,
//	with the option probes): bases 2 and 3, centred on zero.
static void r5_fill_halton_jitter()
{
	for (int i = 0; i < 72; ++i)
	{
		Device.HaltonJittering[i].x = r5_halton(i + 1, 2) - 0.5f;
		Device.HaltonJittering[i].y = r5_halton(i + 1, 3) - 0.5f;
	}
}

//	An upscaled frame needs the motion vectors of the SSS G-buffer shaders and the SSS post path (R4 refuses the same way,
//	r4.cpp). Must run after r5_setup_shader_options and before a CRenderTarget is built, because the targets are sized by it.
static void r5_refuse_upscaler_without_sss()
{
	if (ps_ssfx_upscaler <= Device.Upscalers::NONE)
		return;
	if (LPCSTR blocker = r5_upscaler_blocker())
		r5_upscaler_refuse(blocker);
}

//	Create() fails only when the base targets could not be built. The Target stays allocated (as for a failed swapchain
//	recreate) and Valid() keeps every scene phase off it: frames draw no scene until a reset builds a working set. A later
//	reset_begin drops it like any other Target.
static void r5_create_target(CRenderTarget& target)
{
	if (!target.Create())
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK targets: the render target set is unusable, frames draw no scene until a reset rebuilds it");
}

//////////////////////////////////////////////////////////////////////////
//	Model pool. The same two lines r4.cpp runs, minus the render-path members (render target, occlusion, dsgraph, particle
//	library) R5 has no counterpart for. The pool is what makes model_Create real, so the OGF loaders above it are reachable.

void CRender::create()
{
	//	Re-run the option probes here, where r4.cpp create() does them. The device Create() call happens before the game's
	//	archives are mounted, so every FS.exist() probe there answers FALSE and the whole SSFX family (water, fog, terrain,
	//	glass) reports unavailable. The function resets the struct first, so running it twice is harmless.
	r5_setup_shader_options();
	r5_fill_halton_jitter();
	Models = xr_new<CModelPool>();
	//	Right after the model pool, as in r4.cpp's component order, so RImplementation.Details is never null: MT_CALC dereferences
	//	it from a worker thread. level_Load (r5_loader.cpp) replaces it with a fresh instance before every Load, as R4 builds one
	//	per level, because the constructor snapshots the detail radius, density and cache sizes; the swap happens while Unload has
	//	removed the MT_CALC hook. So each instance sees exactly one Load.
	Details = xr_new<CDetailManager>();
	//	Wallmark engine (bullet holes, blood, decals). Created here, not in the CRender constructor: RImplementation is a static
	//	global whose constructor runs before the device exists, and CWallmarksEngine's constructor captures RCache's dynamic VB,
	//	which is null until the device layer creates it, so the engine would hold null geometry forever and every wallmark draw
	//	would bind nothing.
	//	This instance is the process-start bootstrap. R4 creates/deletes Wallmarks per level, and R5's level_Load replaces
	//	m_wallmarks_engine and level_Unload deletes it (r5_loader.cpp), so stale cross-level decals never reference freed
	//	geometry. The bootstrap instance gives the unguarded accessors (add_StaticWallmark, clear_static_wallmarks,
	//	update_Wallmarks et al., r5.h) something valid to dereference before the first level_Load. Like R4's, they rely on
	//	Wallmarks being non-null only while a level is loaded.
	m_wallmarks_engine = xr_new<CWallmarksEngine>();
	PSLibrary.OnCreate();
	r5_refuse_upscaler_without_sss();
	Target = xr_new<CRenderTarget>();
	r5_create_target(*Target);
	Device.ModelDefferClear = xr_make_delegate(Models, &CModelPool::DeleteQueuedDeffer);
	//	Same registration and priority as r4.cpp. Without it OnFrame never fires and ModelsToDelete never drains.
	Device.seqFrame.Add(this, REG_PRIORITY_HIGH + 0x12345678);

	//	Shader-constant registrations, as r4.cpp. The resource manager (r5_resources()) was created with the device render in
	//	r5_device_render.cpp, before ::Render->create(), so it is alive here. Without these binders every shader that names one
	//	of these constants reads whatever the previous draw left in the constant ring.
	CResourceManager* RM = r5_resources();
	RM->RegisterConstantSetup("parallax", &binder_parallax);
	RM->RegisterConstantSetup("water_intensity", &binder_water_intensity);
	RM->RegisterConstantSetup("sun_shafts_intensity", &binder_sun_shafts_intensity);
	RM->RegisterConstantSetup("m_AlphaRef", &binder_alpha_ref);
	RM->RegisterConstantSetup("pos_decompression_params", &binder_pos_decompress_params);
	RM->RegisterConstantSetup("pos_decompression_params2", &binder_pos_decompress_params2);
	RM->RegisterConstantSetup("triLOD", &binder_LOD);
	RM->RegisterConstantSetup("hmodel_stuff", &binder_meatchunks_stuff);

}

//	r5_loader.cpp: forgets the per-model pipeline warm memo.
void r5_model_warm_reset_seen();

void CRender::destroy()
{
	Device.seqFrame.Remove(this);
	drop_ui_queues();
	Device.ModelDefferClear = nullptr;
	xr_delete(Target);
	xr_delete(Models);
	if (Details)
		Details->Unload();
	xr_delete(Details);
	xr_delete(m_wallmarks_engine);
	PSLibrary.OnDestroy();
	//	Release the interned apply_lmaterial keys while the shared_str container is still alive (see r5.h).
	lmat_keys_release();
}

//	R4's reset pair (r4.cpp CRender::reset_begin/reset_end) minus what R5 does not have: no HWOCC to destroy/recreate, and
//	Details is owned for the renderer's lifetime (see create()) rather than reloaded on a detail-option change, so only the
//	screen-sized target set turns over.
//	CResourceManager::reset_begin calls this first, so the Target's ref_rt handles drop before the survivor loop walks what
//	remains in the map. The bodies live here (declaration comment in r5.h) so the downcast sees the complete CKinematics and
//	adjusts past the FHierrarhyVisual subobject.
void CRender::add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray,
                                   const Fvector& start, const Fvector& dir, float size, float ttl, bool ignore_opt)
{
	dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
	ref_shader* pShader = pWMA->dxGenerateWallmark();
	if (pShader)
		m_wallmarks_engine->AddSkeletonWallmark(xf, static_cast<CKinematics*>(obj), *pShader,
		                                        start, dir, size, ttl, ignore_opt);
}

void CRender::remove_SkeletonWallmarksFromObject(IKinematics* obj)
{
	m_wallmarks_engine->RemoveSkeletonWallmarksFromObject(static_cast<CKinematics*>(obj));
}

//	R4's reset pair (r4.cpp CRender::reset_begin/reset_end). The Details reload is R4's AVO block verbatim: the condition
//	compares the live detail cvars against the snapshot the CDetailManager constructor took (DetailManager.cpp syncs dm_size
//	and the ps_current_* pair there), so it only fires when the user changed a detail option before this vid_restart; the
//	reload is what makes r__detail_density take effect on restart instead of next level load. Safe against the MT_CALC worker
//	despite create()'s renderer-lifetime ownership: Unload() drops the worker hook off seqParallelRender before the delete, and
//	nothing renders between reset_begin and reset_end.
void CRender::reset_begin()
{
	drop_ui_queues();
	if (b_loaded && Details && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) ||
		(ps_r__Detail_height != ps_current_detail_height)))
	{
		Details->Unload();
		xr_delete(Details);
	}
	//	rt_prev_color is a member of Target, about to be deleted, and m_prev_view/m_prev_project/m_prev_full/m_prev_cam_pos
	//	describe a frame drawn against a Target (and possibly a resolution) that is about to stop existing. Covers vid_restart;
	//	level_Load/level_Unload carry their own resets (r5_loader.cpp). See m_history_valid (r5.h) for the full contract.
	m_history_valid = false;
	//	Pending queries belong to the frame loop this reset is about to rebuild; none may be applied against the new one.
	occq_clear_pending();
	//	The swapchain-reset bracket purges the pipeline cache; the per-model warm memo names those pipelines, so it must not
	//	outlive them.
	r5_model_warm_reset_seen();
	xr_delete(Target);
}

void CRender::reset_end()
{
	//	The reset bracket's CreateSwapchain re-decided HDR10 (it re-reads r4_hdr10_on on a full rebuild), so re-derive
	//	o.dx11_hdr10 before the new CRenderTarget reads it: every target format, the hdr10 targets and the pp_begin claim key on it.
	r5_refresh_hdr10_option();
	//	Two-step as in create(): Create() reads the post-reset Device.dwWidth/dwHeight.
	r5_refuse_upscaler_without_sss();
	Target = xr_new<CRenderTarget>();
	r5_create_target(*Target);
	//	Evaluated before the xr_new below re-syncs the snapshot in the constructor, as R4 requires. Details is null here exactly
	//	when reset_begin's identical condition deleted it.
	if (b_loaded && !Details && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) ||
		(ps_r__Detail_height != ps_current_detail_height)))
	{
		Details = xr_new<CDetailManager>();
		Details->Load();
	}

	//	R4's reset_end: skip the first render frame, because some data (for example the device camera position) is not ready in
	//	it. Consumed by CRender::Render()'s early return (see m_bFirstFrameAfterReset, r5.h).
	m_bFirstFrameAfterReset = true;
}

//	Set by CRender::shader_compile whenever it records a manifest entry; consumed by OnFrame, which writes
//	shaders_cache\vk\manifest.v2 once per burst of compiles (a level's shader load, or a mid-game first appearance) instead
//	of once per shader. ShaderCompilerVK.Destroy() flushes what is left.
static std::atomic<bool> s_manifest_pending{false};

//	Whether a level.details is loaded (r5.h).
bool CRender::has_details() const
{
	return Details && Details->dtSlots;
}

void CRender::OnFrame()
{
	// Drain the model delete queue every frame (R4 does too): without it every model_Delete lands in ModelsToDelete and the
	// discarded models, with the VB/IB they hold, accumulate. The deffer queue has its own hook (ModelDefferClear in create()).
	Models->DeleteQueue();
	//	R4's drain (r4.cpp): the console command only raises the flag; the rebuild runs here, at frame start, outside any render
	//	pass, with the Unload/delete/new/Load sequence reset_begin/reset_end run.
	if (details_reload_pending)
	{
		details_reload_pending = false;
		if (b_loaded)
			details_reload(Details);
	}
	//	Persist the shader manifest once a burst of compiles is over. FlushManifest is a no-op when nothing changed.
	if (s_manifest_pending.exchange(false, std::memory_order_relaxed))
		VK_ShaderCache::FlushManifest();
	//	One "VK FXC link:" summary line once a level's pipeline burst has gone quiet.
	HWVK.PollFxcLinkSummary();
	//	Advances the interactive grass-bender animation the detail shader reads (r4.cpp). Gated on Details as R4 gates it: with no
	//	detail manager nothing samples the result.
	if (Details)
		g_pGamePersistent->GrassBendersUpdateAnimations();

	//	Rain.cpp (xrEngine) reads this to pick the SSFX drop length/width/speed and particle budget; R4 publishes it at the end of
	//	its OnFrame (r4.cpp), and o.ssfx_rain is the file-probe result r5_setup_shader_options computes.
	g_pGamePersistent->ssfx_rain = o.ssfx_rain;

	//	Wall-clock-throttled visual and buffer accounting, printed every ~1 s so live values appear rather than a one-shot
	//	main-menu snapshot. The first four fields are the paired set, with R4's names and order (r4.cpp, debug-gated), so one grep
	//	compares both renderers. The static-buffer census after them is labelled "vk static buffers" because R4 has no
	//	counterpart: D3D11 visual buffers are refcounted per visual and never pooled.
	{
		static CTimer throttle;
		if (RenderDebug::Enabled() && throttle.GetElapsed_sec() > 1.0f)
		{
			throttle.Start();
			u32 blive = 0, bret = 0;
			u64 bbytes = 0;
			HWVK.StaticBufferStats(blive, bret, bbytes);
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK visuals: %u base, %u reg, %u pool, %u queued | vk static buffers %u live, %u retired",
			    u32(Models->Models.size()), u32(Models->Registry.size()),
			    u32(Models->Pool.size()), u32(Models->ModelsToDelete.size()),
			    blive, bret);
		}
	}
}

IRenderVisual* CRender::model_CreatePE(LPCSTR name)
{
	PS::CPEDef* SE = PSLibrary.FindPED(name);
	R_ASSERT3(SE, "Particle effect doesn't exist", name);
	return Models->CreatePE(SE);
}

IRenderVisual* CRender::model_CreateParticles(LPCSTR name)
{
	PS::CPEDef* SE = PSLibrary.FindPED(name);
	if (SE)
		return Models->CreatePE(SE);

	PS::CPGDef* SG = PSLibrary.FindPGD(name);
	R_ASSERT3(SG, "Particle effect or group doesn't exist", name);
	return Models->CreatePG(SG);
}

//	R4's CRender::ExportParticles/ImportParticles (r4.cpp); both bodies drive only PSLibrary, which is renderer-agnostic.
void CRender::ExportParticles()
{
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "Export particles with R5");
	PSLibrary.Reload();
	PSLibrary.Save2();
}

void CRender::ImportParticles()
{
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "Import particles with R5");
	PSLibrary.OnDestroy();
	PSLibrary.Load2();
	PSLibrary.Save();
	PSLibrary.Reload();
}

//	Defined in r5_loader.cpp: warms the pipelines a late-created model (weapon HUD skins and other dynamic models created
//	after the level prewarm ran) will need, so its first draw is a cache hit instead of a 10-60 ms main-thread build.
void r5_prewarm_model(IRenderVisual* iv);

IRenderVisual* CRender::model_Create(LPCSTR name, IReader* data)
{
	IRenderVisual* V = Models->Create(name, data);
	r5_prewarm_model(V);
	return V;
}
IRenderVisual* CRender::model_CreateChild(LPCSTR name, IReader* data) { return Models->CreateChild(name, data); }
IRenderVisual* CRender::model_Duplicate(IRenderVisual* V) { return Models->Instance_Duplicate((dxRender_Visual*)V); }
void CRender::model_Logging(BOOL bEnable) { Models->Logging(bEnable); }
//	IGame_Persistent::Prefetch starts here and ends with ResourcesDeferredUpload (r5_device_render.cpp), which closes the
//	stage this opens (see vkSH_Texture.h).
void CRender::models_Prefetch()
{
	r5_texture_prefetch_stage(true);
	Models->Prefetch();
}
void CRender::models_PrefetchOne(LPCSTR name, bool assert) { Models->Prefetch_One(name, assert); }
void CRender::models_Clear(BOOL b_complete)
{
	//	A partial clear in remove_objects() drains the pool but keeps zero-ref bases. Leave the instances for level_Unload() if it
	//	will perform a full clear; its ClearPool(true) runs ahead of the idle wait and the forced buffer collects.
	if (!b_complete && b_loaded && g_pGameLevel && !g_pGameLevel->bReady &&
		(psDeviceFlags2.test(rsClearModels) || psDeviceFlags2.test(rsClearAllResources)))
		return;

	Models->ClearPool(b_complete);
}
bool CRender::models_Exists(LPCSTR name, bool no_prefetch) { return Models->Exists(name, no_prefetch); }

void CRender::model_Delete(IRenderVisual*& V, BOOL bDiscard)
{
	dxRender_Visual* pVisual = (dxRender_Visual*)V;
	if (Models)
		Models->Delete(pVisual, bDiscard);
	V = nullptr;
}

void CRender::model_Delete_Deffered(IRenderVisual*& V)
{
	dxRender_Visual* pVisual = (dxRender_Visual*)V;
	Models->DeleteDeffered(pVisual);
	V = nullptr;
}

IRender_DetailModel* CRender::model_CreateDM(IReader* F)
{
	CDetail* D = xr_new<CDetail>();
	D->Load(F);
	return D;
}

void CRender::model_Delete(IRender_DetailModel*& F)
{
	if (F)
	{
		CDetail* D = (CDetail*)F;
		D->Unload();
		xr_delete(D);
		F = nullptr;
	}
}

//////////////////////////////////////////////////////////////////////////
//	Level geometry accessors: r4.cpp's bodies, with the VERIFY on the id turned into a log-and-null (R4 reads past the vector
//	in release builds, turning a level/engine version mismatch into a crash elsewhere).

D3DVERTEXELEMENT9* CRender::getVB_Format(int id, BOOL _alt)
{
	auto& dc = _alt ? xDC : nDC;
	if (id < 0 || u32(id) >= dc.size())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: vertex format id %d out of range (%u)", id, u32(dc.size()));
		return nullptr;
	}
	return dc[id].begin();
}

ID3DVertexBuffer* CRender::getVB(int id, BOOL _alt)
{
	auto& vb = _alt ? xVB : nVB;
	if (id < 0 || u32(id) >= vb.size())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: vertex buffer id %d out of range (%u)", id, u32(vb.size()));
		return nullptr;
	}
	return vb[id];
}

ID3DIndexBuffer* CRender::getIB(int id, BOOL _alt)
{
	auto& ib = _alt ? xIB : nIB;
	if (id < 0 || u32(id) >= ib.size())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: index buffer id %d out of range (%u)", id, u32(ib.size()));
		return nullptr;
	}
	return ib[id];
}

FSlideWindowItem* CRender::getSWI(int id)
{
	if (id < 0 || u32(id) >= SWIs.size())
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: slide-window id %d out of range (%u)", id, u32(SWIs.size()));
		return nullptr;
	}
	return &SWIs[id];
}

ref_shader CRender::getShader(int id)
{
	VERIFY(id < int(Shaders.size()));
	return Shaders[id];
}

IRenderVisual* CRender::getVisual(int id)
{
	VERIFY(id < int(Visuals.size()));
	return Visuals[id];
}

//	DXC spends three or more physical lines on one warning (location, source line, caret marker). The renderer sink splits a
//	record on every '\n' (log.cpp, SplitLogMessageLines), so a level load with many warning-bearing shaders would bury every
//	other record. The helpers below collapse that to one line per shader, on the cold successful-compile path only: a failed
//	compile logs its whole diagnostic verbatim, because there the text is the fix.
static const char R5_DXC_WARNING_TOKEN[] = "warning:";

struct R5_DxcDigest
{
	u32 warnings = 0;           //	clang-shaped "warning:" diagnostics
	u32 signatures = 0;         //	distinct warning messages among them
	u32 context_lines = 0;      //	source/caret/note lines carrying no warning
	xr_string first_warning;    //	"<file>:<line>:<col>: <message>"
	xr_string first_context;    //	evidence when nothing parsed as a warning
};

//	A renderer record is one physical line of a '|'-delimited log, so the control bytes and '|' the compiler emits must go
//	before the text reaches RendererLog (after, the sink would split the record open again). Bounded too: one shader's
//	evidence is a field of a line, not a page.
static void r5_dxc_make_inline(xr_string& text)
{
	for (char& c : text)
	{
		if (c == '|')
			c = '/';
		else if (static_cast<unsigned char>(c) < 0x20)
			c = ' ';
	}

	const size_t evidence_chars = 240;
	if (text.size() > evidence_chars)
	{
		text.erase(evidence_chars);
		text += "...";
	}
}

//	DXC writes "<file>:<line>:<col>: warning: <message>". Requiring the ": " (or the line start) in front of the token keeps a
//	quoted source line that merely mentions the word out of the diagnostic count.
static LPCSTR r5_dxc_find_warning(LPCSTR begin, LPCSTR end)
{
	const ptrdiff_t token_len = sizeof(R5_DXC_WARNING_TOKEN) - 1;
	for (LPCSTR at = begin; (end - at) >= token_len; ++at)
	{
		if (0 != strncmp(at, R5_DXC_WARNING_TOKEN, size_t(token_len)))
			continue;
		const bool after_location = (at - begin) >= 2 &&
		    (at[-1] == ' ' || at[-1] == '\t') && at[-2] == ':';
		if (at == begin || after_location)
			return at;
	}
	return nullptr;
}

//	"C:\dir\file.hlsl:12:34: warning: msg [-Wflag]" becomes "file.hlsl:12:34: msg [-Wflag]": the absolute path goes (every
//	one comes from the same shader tree) and basename plus line is what a reader acts on. `at` points at the token
//	r5_dxc_find_warning matched.
static xr_string r5_dxc_evidence(LPCSTR begin, LPCSTR at, LPCSTR end)
{
	LPCSTR location_end = at;
	while (location_end > begin && (location_end[-1] == ' ' || location_end[-1] == '\t'))
		--location_end;

	LPCSTR location = begin;
	for (LPCSTR p = begin; p < location_end; ++p)
		if (*p == '\\' || *p == '/')
			location = p + 1;

	LPCSTR message = at + (sizeof(R5_DXC_WARNING_TOKEN) - 1);
	while (message < end && (*message == ' ' || *message == '\t'))
		++message;

	xr_string evidence;
	if (location < location_end)
	{
		evidence.assign(location, size_t(location_end - location));
		evidence += ' ';
	}
	evidence.append(message, size_t(end - message));
	return evidence;
}

//	One pass over the blob DXC handed back, by pointer: no per-line temporary, only the first-evidence strings and the
//	distinct-message list are built.
static R5_DxcDigest r5_dxc_digest_of(const xr_string& diagnostics)
{
	R5_DxcDigest digest;
	xr_vector<xr_string> signatures;

	LPCSTR cursor = diagnostics.c_str();
	while (*cursor)
	{
		LPCSTR eol = strchr(cursor, '\n');
		LPCSTR begin = cursor;
		LPCSTR end = eol ? eol : cursor + xr_strlen(cursor);
		cursor = eol ? eol + 1 : end;

		while (begin < end && static_cast<unsigned char>(*begin) <= ' ')
			++begin;
		while (end > begin && static_cast<unsigned char>(end[-1]) <= ' ')
			--end;
		if (begin == end)
			continue;

		LPCSTR at = r5_dxc_find_warning(begin, end);
		if (at == nullptr)
		{
			++digest.context_lines;
			if (1 == digest.context_lines)
			{
				digest.first_context.assign(begin, size_t(end - begin));
				r5_dxc_make_inline(digest.first_context);
			}
			continue;
		}

		++digest.warnings;
		if (1 == digest.warnings)
		{
			digest.first_warning = r5_dxc_evidence(begin, at, end);
			r5_dxc_make_inline(digest.first_warning);
		}

		//	The signature is the message text, so the same warning raised at twenty call sites counts once. A handful per shader, so a
		//	linear scan beats a hash set.
		LPCSTR message = at + (sizeof(R5_DXC_WARNING_TOKEN) - 1);
		while (message < end && (*message == ' ' || *message == '\t'))
			++message;
		const xr_string signature(message, u32(end - message));
		bool seen = false;
		for (const xr_string& known : signatures)
		{
			if (0 == xr_strcmp(known.c_str(), signature.c_str()))
			{
				seen = true;
				break;
			}
		}
		if (!seen)
			signatures.emplace_back(signature);
	}

	digest.signatures = u32(signatures.size());
	return digest;
}

//	The single record the successful-with-warnings path emits.
static void r5_dxc_report_warnings(LPCSTR name, LPCSTR target, const xr_string& diagnostics)
{
	const R5_DxcDigest digest = r5_dxc_digest_of(diagnostics);

	if (digest.warnings > 0)
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
		    "VK: DXC warning in %s (%s): %u occurrences, %u unique, %u context lines | first: %s",
		    name, target, digest.warnings, digest.signatures, digest.context_lines,
		    digest.first_warning.c_str());
		return;
	}

	//	A successful compile whose diagnostic carries no warning header: notes, remarks, or a wording DXC changed. Still one
	//	line, with the first line verbatim, so a new shape shows up instead of being swallowed.
	if (digest.context_lines > 0)
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
		    "VK: DXC diagnostic in %s (%s): %u lines, no warning header | first: %s",
		    name, target, digest.context_lines, digest.first_context.c_str());
}

//	RenderDebug::Throttled (vkDebugGate.h) for a stamp shared between threads: the stamp moves forward by compare-exchange,
//	so of several callers racing past the same period exactly one wins the line. Same semantics: a zero stamp means "never
//	fired", and the clock is wrap-safe.
static bool r5_shared_throttle(std::atomic<u32>& last_ms, u32 period_ms)
{
	const u32 now = Device.dwTimeGlobal ? Device.dwTimeGlobal : 1;
	u32 last = last_ms.load(std::memory_order_relaxed);
	do
	{
		if (last != 0 && u32(now - last) < period_ms)
			return false;
	} while (!last_ms.compare_exchange_weak(last, now, std::memory_order_relaxed));
	return true;
}

HRESULT CRender::shader_compile(LPCSTR name, DWORD const* pSrcData, UINT SrcDataLen,
                                LPCSTR pFunctionName, LPCSTR pTarget, DWORD /*Flags*/, void*& result)
{
	if (!ShaderCompilerVK.IsLoaded())
	{
		if (!ShaderCompilerVK.Initialize())
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC init failed for %s", name);
			return E_FAIL;
		}
	}

	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path sh_name;
	r5_build_shader_defines(defines, sh_name);

	//	Per-shader options pushed by the blender around this compile (uber_deffer's TESS_PN / USE_TDETAIL family). Appended after
	//	the global set as R4's shader_compile appends m_ShaderOptions, and so part of the cache key below.
	for (const auto& opt : m_ShaderOptions)
		defines.emplace_back(opt);

	//	Cache-path counters: every call that reaches the Load() of the cold path below falls into exactly one of
	//	`hit`/`load_error`/`miss`. Load() either returns a blob (`hit` if it built, `load_error` if not) or nothing (`miss`). A
	//	warm-path hit (manifest answered, no Prepare) counts as `hit` too; a warm-path attempt that yields no module counts nothing
	//	and falls through to the cold path. `fallback` is a subset of `load_error`: recompiles that then succeeded, so fallback
	//	never exceeds load_error (a gap means the recompile also failed).
	//	Atomics: the callers (CResourceManager::_CreateVS/_CreatePS/CreateShader<T>) do not hold creationGuard across this call,
	//	so shader_compile can be entered from several threads and the counters and their throttle stamp are shared. Relaxed
	//	ordering: diagnostics only, nothing is published through them.
	static std::atomic<u32> s_cache_hit{0}, s_cache_miss{0}, s_cache_load_error{0}, s_cache_fallback{0};
	static std::atomic<u32> s_cache_stats_last{0};
	const auto log_cache_stats = [&]()
	{
		if (RenderDebug::Enabled() && r5_shared_throttle(s_cache_stats_last, 10000))
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK shader cache: hit %u miss %u load_error %u fallback %u",
			    s_cache_hit.load(std::memory_order_relaxed), s_cache_miss.load(std::memory_order_relaxed),
			    s_cache_load_error.load(std::memory_order_relaxed), s_cache_fallback.load(std::memory_order_relaxed));
	};

	//	Warm path: the include-closure manifest names the .spv for this exact (raw source, name, defines, entry, profile,
	//	compiler, options) without running `dxc -P`. A hit needs every recorded include to still resolve to the file hash it had;
	//	anything else (a miss, an edited header, a missing or unusable .spv) falls through to the full Prepare() path below, which
	//	re-records the fresh answer. `fastKey` is set on every call (0 only when the cache is off) so that path records under it.
	u64 fastKey = 0;
	xr_string cacheKey;
	if (VK_ShaderCache::LookupPrepared(name, (LPCSTR)pSrcData, SrcDataLen, pFunctionName, pTarget,
	                                   defines, fastKey, cacheKey))
	{
		u32 warmSize = 0;
		void* warmData = VK_ShaderCache::Load(cacheKey.c_str(), warmSize);
		if (warmData)
		{
			HWVK.NoteShaderOrigin(warmData, warmSize, name, pSrcData, SrcDataLen, pFunctionName, pTarget, defines);
			const HRESULT hr_warm = create_shader_vk(pTarget, warmData, warmSize, name, result);
			xr_free(warmData);
			if (SUCCEEDED(hr_warm))
			{
				RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK: cache hit %s (%s) [manifest]", name, cacheKey.c_str());
				++s_cache_hit;
				log_cache_stats();
				//	Kept so a later cache-key change can rebuild this module off the main thread (VK_ShaderCache::StartRecipeWarm).
				if (VK_ShaderCache::RecordRecipe(name, nullptr, nullptr, pTarget, pFunctionName, defines))
					s_manifest_pending.store(true, std::memory_order_relaxed);
				return hr_warm;
			}
		}
	}

	// Preprocess once: applies the root-aware shim and include chain and folds in the define set, so the cache key and the codegen
	// both see the exact retained bytes DXC would compile, never the raw mounted source and never re-shimmed/re-included later.
	// `closure` gets every include the preprocess resolved, for the manifest record below.
	xr_string prepared, prepErrors;
	VK_IncludeClosure closure;
	const HRESULT hr_prep = ShaderCompilerVK.Prepare(name, (LPCSTR)pSrcData, SrcDataLen,
	                                                 pFunctionName, pTarget, defines,
	                                                 prepared, &prepErrors, &closure);
	//	A 0-byte / whitespace-only stage file: Prepare already warned and skipped DXC. No module exists, so leave `result` as the
	//	resource manager made it (module null, like the "null" shader) and report success.
	if (R5_E_BLANK_SHADER == hr_prep)
		return S_OK;
	if (FAILED(hr_prep))
	{
		if (!prepErrors.empty())
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC error in %s (%s): %s", name, pTarget, prepErrors.c_str());
		else
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC failed for %s (%s) hr=0x%08X", name, pTarget, hr_prep);
		return hr_prep;
	}
	//	A clean preparation can still carry diagnostics (preprocessing warnings/notes): report them now, through the same
	//	successful-warning path codegen uses below, so the later CompilePrepared call's own `errors` cannot displace them.
	if (RenderDebug::Enabled() && !prepErrors.empty())
		r5_dxc_report_warnings(name, pTarget, prepErrors);

	// Compute the cache key from the retained prepared bytes and the same define list, so a mod editing common.h or a changed
	// quality setting invalidates the cached SPIR-V as it invalidated preparation.
	cacheKey.clear();
	VK_ShaderCache::ComputeKey(prepared.c_str(), (UINT)prepared.size(),
	                           pFunctionName, pTarget, defines, cacheKey);

	//	Remember what this Prepare() produced so the next start can skip it. Called only once the .spv for `cacheKey` is known
	//	good on disk (a cache hit that built, or a compile just stored); a zero fastKey is ignored.
	const auto record_manifest = [&]()
	{
		if (!fastKey)
			return;
		VK_ShaderCache::RecordPrepared(fastKey, cacheKey, closure);
		VK_ShaderCache::RecordRecipe(name, nullptr, nullptr, pTarget, pFunctionName, defines);
		s_manifest_pending.store(true, std::memory_order_relaxed);
	};
	bool recovering_load_error = false;

	u32 cachedSize = 0;
	void* cachedData = VK_ShaderCache::Load(cacheKey.c_str(), cachedSize);
	if (cachedData)
	{
		// Same call the fresh-compile path below makes: a cached shader must end up as the same object a compiled one would, or the
		// second run of the game behaves differently from the first.
		HWVK.NoteShaderOrigin(cachedData, cachedSize, name, pSrcData, SrcDataLen, pFunctionName, pTarget, defines);
		const HRESULT hr_cached = create_shader_vk(pTarget, cachedData, cachedSize, name, result);
		xr_free(cachedData);
		if (SUCCEEDED(hr_cached))
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK: cache hit %s (%s)", name, cacheKey.c_str());
			++s_cache_hit;
			record_manifest();
			log_cache_stats();
			return hr_cached;
		}
		//	R4's cache-hit retry (r4.cpp): a module-create failure on a cached blob (stale or corrupt for this driver) falls through to
		//	a fresh compile instead of propagating the failure. No delete-first step: the Store call below overwrites this exact key
		//	once the recompile succeeds. Recompiles the same prepared bytes computed above, never re-shimmed/re-included.
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly, "VK: cache load_error %s (%s), recompiling", name, cacheKey.c_str());
		++s_cache_load_error;
		recovering_load_error = true;
	}
	else
	{
		++s_cache_miss;
	}

	void* spirvData = nullptr;
	u32 spirvSize = 0;
	xr_string errors;

	HRESULT hr = ShaderCompilerVK.CompilePrepared(name, prepared.c_str(), (UINT)prepared.size(),
	                                              pFunctionName, pTarget,
	                                              &spirvData, &spirvSize, &errors);
	if (FAILED(hr))
	{
		if (!errors.empty())
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC error in %s (%s): %s", name, pTarget, errors.c_str());
		else
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK: DXC failed for %s (%s) hr=0x%08X", name, pTarget, hr);
		return hr;
	}

	if (spirvData && spirvSize)
	{
		VK_ShaderCache::Store(cacheKey.c_str(), spirvData, spirvSize);
		record_manifest();
	}

	//	A warning-bearing compile that still succeeded, summarised to one physical line (see r5_dxc_report_warnings). Checks
	//	RenderDebug::Enabled() first: without it the DedicatedOnly record is dropped anyway, so the parse must not run either.
	if (RenderDebug::Enabled() && !errors.empty())
		r5_dxc_report_warnings(name, pTarget, errors);

	RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK: compiled %s (%s), %u bytes [%s]", name, pTarget, spirvSize, cacheKey.c_str());

	HWVK.NoteShaderOrigin(spirvData, spirvSize, name, pSrcData, SrcDataLen, pFunctionName, pTarget, defines);
	const HRESULT hr_create = create_shader_vk(pTarget, spirvData, spirvSize, name, result);
	xr_free(spirvData);
	if (recovering_load_error && SUCCEEDED(hr_create))
		++s_cache_fallback;
	log_cache_stats();
	return hr_create;
}

//	Element selection, as r4.cpp. A blender emits one element per detail level and which ones a visual owns is up to the
//	blender: plenty emit only the low-detail arm, and terrain emits a third for the far distance. Asking every visual for the
//	high-detail element would skip whatever never produced one (about a third of a level) and report "no usable shader".
ShaderElement* CRender::rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq)
{
	int id = SE_R2_SHADOW;
	if (CRender::PHASE_NORMAL == phase)
	{
		const float sec_dist = _sqrt(cdist_sq) - pVisual->vis.sphere.R;
		//	R4 reads the flags off E[0] unguarded. On R5 an element whose only pass failed to build leaves nothing behind, so the read
		//	must be safe; a visual without E[0] takes the non-landscape arm.
		ShaderElement* hq = pVisual->shader->E[SE_R2_NORMAL_HQ]._get();
		if (hq && hq->flags.isLandscape)
		{
			id = (sec_dist < ps_ssfx_terrain_quality.x * 10) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
			//	Terrain past this distance has its own minimal element.
			if (sec_dist > 240)
				id = 3;
		}
		else
			id = (sec_dist < r_dtex_range) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
	}
	return pVisual->shader->E[id]._get();
}

ShaderElement* CRender::rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq)
{
	int id = SE_R2_SHADOW;
	if (CRender::PHASE_NORMAL == phase)
		id = ((_sqrt(cdist_sq) - pVisual->vis.sphere.R) < r_dtex_range) ? SE_R2_NORMAL_HQ
		                                                               : SE_R2_NORMAL_LQ;
	return pVisual->shader->E[id]._get();
}

//	Every SPOT light with is_shadowing() true renders its own shadow map every frame it asks for one, gated at runtime only by
//	m_spot_smap_ok (r5_rendertarget_accum.cpp); there is no per-light cap or kill switch (r__vk_spot_atlas_pack changes only how
//	many lights share one clear of the spot atlas).
//	Console knobs whose CMD4 registration lives in the shared xrRender/xrRender_console.cpp are declared, never defined, in this
//	renderer's files: that file is compiled into every renderer and r5.cpp is not, so defining one here breaks the DX11 link.

//	Capture-tool phase markers (R5PhaseScope's ctor). Static names, one per eR5Phase slot, so a marker costs no formatting or
//	allocation. Single-point labels (vkCmdInsertDebugUtilsLabelEXT), not begin/end regions: the G-buffer VK_RenderScope opened
//	inside R5P_scene_begin stays open across the following phases, so a phase region would begin outside a render-pass instance
//	and end inside it (VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01914) and its end would pop the scope's own label. A
//	marker is legal wherever it lands and nests under whatever pass label is open at that moment.
static const char* const k_r5_phase_marker[] = {
	"R5 phase: hom", "R5 phase: sky layer", "R5 phase: sky motion vectors", "R5 phase: scene begin", "R5 phase: flat",
	"R5 phase: fluid", "R5 phase: dynamic", "R5 phase: particles gbuffer", "R5 phase: hud",
	"R5 phase: lods", "R5 phase: details", "R5 phase: prehud snapshot", "R5 phase: wallmarks", "R5 phase: ssfx data",
	"R5 phase: sun smap",
	"R5 phase: rain", "R5 phase: ssfx sss", "R5 phase: sky depth", "R5 phase: water",
	"R5 phase: distort", "R5 phase: accumulate", "R5 phase: spot smap", "R5 phase: point smap",
	"R5 phase: spot volumetric", "R5 phase: emissive", "R5 phase: ssao",
	"R5 phase: ssfx ao", "R5 phase: ssfx ao blur", "R5 phase: ssfx il", "R5 phase: composite",
	"R5 phase: ssfx ssr", "R5 phase: ssfx water", "R5 phase: ssfx rain", "R5 phase: forward",
	"R5 phase: volumetric sun", "R5 phase: sunshafts", "R5 phase: luminance", "R5 phase: bloom",
	"R5 phase: ssfx fog", "R5 phase: ssfx motion blur", "R5 phase: 3dss reticle", "R5 phase: pp chain",
	"R5 phase: smaa", "R5 phase: ssfx taa", "R5 phase: upscale", "R5 phase: prevpos", "R5 phase: combine final",
	"R5 phase: flares",
	"R5 phase: pp", "R5 phase: ui3d", "R5 phase: ppui",
};
static_assert(sizeof(k_r5_phase_marker) / sizeof(k_r5_phase_marker[0]) == R5P_COUNT,
              "eR5Phase and the phase marker list are out of step");

//	Only reached with RenderDebug::MarkersEnabled(). The frame command buffer is recording exactly between a successful
//	BeginFrame and its EndFrame (m_frame_valid); outside that window (skipped/minimized frame, loading screen without a
//	frame) current().cmd is stale or not recording, so no marker.
void r5_phase_marker(u32 id)
{
	if (!FrameLoopVK.m_frame_valid)
		return;
	HWVK.LabelInsert(FrameLoopVK.current().cmd, k_r5_phase_marker[id]);
}

//	Display names for the GPU timeline, one per eR5Phase slot, so the gpu_timeline window and the 'VK gpu' line read the same.
LPCWSTR r5_phase_wname(u32 id)
{
	static const LPCWSTR k_names[] = {
		L"hom", L"skyL", L"skyMv", L"sceneBg", L"flat", L"fluid", L"dyn",
		L"partG", L"hud", L"lods", L"details", L"prehudSnap", L"wmark", L"ssfxData", L"smap", L"rain",
		L"ssfxSSS", L"skyD", L"water", L"distort", L"accum", L"smapS", L"smapP", L"vspot", L"emis", L"ssao",
		L"ssfxAO", L"ssfxAOb", L"ssfxIL", L"comp", L"ssfxSSR", L"ssfxWat", L"ssfxRain",
		L"fwd", L"volsun", L"shafts", L"lum", L"bloom", L"ssfxFog", L"ssfxMblur", L"3dss", L"ppchain", L"smaa",
		L"ssfxTaa", L"upscale", L"prevPos", L"comb2", L"flares", L"pp", L"ui3d", L"ppui",
	};
	static_assert(sizeof(k_names) / sizeof(k_names[0]) == R5P_COUNT,
	              "eR5Phase and the phase display name list are out of step");
	return k_names[id];
}

//	Narrow display names and category colours for the profiler's GPU timeline (R5ProfPhase in r5.h); one entry per eR5Phase
//	slot, same names as above.
LPCSTR r5_phase_name(u32 id)
{
	static const LPCSTR k_names[] = {
		"hom", "skyL", "skyMv", "sceneBg", "flat", "fluid", "dyn",
		"partG", "hud", "lods", "details", "prehudSnap", "wmark", "ssfxData", "smap", "rain",
		"ssfxSSS", "skyD", "water", "distort", "accum", "smapS", "smapP", "vspot", "emis", "ssao",
		"ssfxAO", "ssfxAOb", "ssfxIL", "comp", "ssfxSSR", "ssfxWat", "ssfxRain",
		"fwd", "volsun", "shafts", "lum", "bloom", "ssfxFog", "ssfxMblur", "3dss", "ppchain", "smaa",
		"ssfxTaa", "upscale", "prevPos", "comb2", "flares", "pp", "ui3d", "ppui",
	};
	static_assert(sizeof(k_names) / sizeof(k_names[0]) == R5P_COUNT,
	              "eR5Phase and the phase profiler name list are out of step");
	return k_names[id];
}

u32 r5_phase_color(u32 id)
{
	using xrProfiler::Category;
	Category c = Category::GPU_Scene;
	switch (id)
	{
	case R5P_smap:
	case R5P_rain:
	case R5P_smap_spot:
	case R5P_smap_point:
		c = Category::GPU_Shadows;
		break;
	case R5P_ssfx_sss:
	case R5P_accum:
	case R5P_vol_spot:
	case R5P_emissive:
	case R5P_ssao:
	case R5P_ssfx_ao:
	case R5P_ssfx_ao_blur:
	case R5P_ssfx_il:
	case R5P_composite:
	case R5P_ssfx_ssr:
	case R5P_volsun:
	case R5P_shafts:
		c = Category::GPU_Lighting;
		break;
	case R5P_water:
	case R5P_distort:
	case R5P_ssfx_water:
		c = Category::GPU_Water;
		break;
	case R5P_ssfx_rain:
	case R5P_lum:
	case R5P_bloom:
	case R5P_ssfx_fog:
	case R5P_ssfx_mblur:
	case R5P_3dss_reticle:
	case R5P_ppchain:
	case R5P_smaa:
	case R5P_ssfx_taa:
	case R5P_upscale:
	case R5P_prevpos:
	case R5P_combine2:
	case R5P_flares:
	case R5P_pp:
		c = Category::GPU_PostFX;
		break;
	case R5P_ui3d:
	case R5P_ppui:
		c = Category::GPU_UI;
		break;
	default:
		break;
	}
	return static_cast<u32>(c);
}

#if XR_PROFILER_ENABLED
//	CPU zone locations for R5ProfPhase, one per eR5Phase slot, named "R5P <phase name>". Built once; Tracy keeps the
//	pointers, so the storage is static.
const xrProfiler::SrcLoc* r5_phase_srcloc(u32 id)
{
	struct Table
	{
		char names[R5P_COUNT][40];
		xrProfiler::SrcLoc locs[R5P_COUNT];
		Table()
		{
			for (u32 i = 0; i < R5P_COUNT; ++i)
			{
				xr_sprintf(names[i], "R5P %s", r5_phase_name(i));
				locs[i] = { names[i], "R5_PHASE", __FILE__, 0, r5_phase_color(i) };
			}
		}
	};
	static const Table table;
	return &table.locs[id];
}
#endif

//	RENDER_SCOPE: a debug label region plus, while the gpu_timeline window records, a GPU timestamp scope. Begin returns the
//	nesting depth it opened at and End closes only the scope at the top of the stack, so a scope that neither feature could
//	honour (markers off, no frame recording, timer idle) returns scope_none and End does nothing for it.
//	The label is owned by VK_RenderScope (PushExternalLabel), which ends and re-begins it around every rendering scope
//	boundary so it never straddles one. It also remembers which command buffer the label opened on: the frame can end between
//	Begin and End (device reset inside a scope).
namespace
{
	constexpr u32 k_scope_none = u32(-1);
	constexpr u32 k_scope_max_depth = 16;
	struct ScopeRecord
	{
		u32 gpu; // GpuPhaseTimerVK handle, k_scope_none when not timed
		u32 prof; // vkGpuProfiler scope, vkGpuProfiler::no_scope when inactive
		bool label; // a label slot was taken on RenderScopeVK
	};
	ScopeRecord s_scopes[k_scope_max_depth];
	u32 s_scope_depth = 0;
} // namespace

u32 CRender::ScopeBegin(LPCWSTR name)
{
	if (s_scope_depth >= k_scope_max_depth)
		return k_scope_none;

	const bool label = HWVK.LabelsActive() && FrameLoopVK.m_frame_valid;
	const u32 gpu = ps_r__gpu_timeline ? GpuPhaseTimerVK.BeginScope(name) : k_scope_none;
	//	The profiler's "Vulkan Graphics" timeline is independent of the debug gate and gpu_markers.
	const u32 prof = FrameLoopVK.m_frame_valid ? vkGpuProfiler::BeginScope(FrameLoopVK.current().cmd, name)
	                                           : vkGpuProfiler::no_scope;
	if (!label && k_scope_none == gpu && vkGpuProfiler::no_scope == prof)
		return k_scope_none;

	if (label)
	{
		//	RENDER_SCOPE names are identifiers (L#Name): narrowing is exact.
		char narrow[64];
		u32 n = 0;
		for (; name[n] && n + 1 < sizeof(narrow); ++n)
			narrow[n] = char(name[n]);
		narrow[n] = 0;
		RenderScopeVK.PushExternalLabel(FrameLoopVK.current().cmd, narrow);
	}
	s_scopes[s_scope_depth] = {gpu, prof, label};
	return s_scope_depth++;
}

void CRender::ScopeEnd(u32 scope)
{
	if (k_scope_none == scope)
		return;
	//	Scopes are RAII-nested, so the one closing is the top. Anything else is a caller that leaked a scope: leave the stack as it
	//	is rather than end a scope that belongs to an outer one.
	if (s_scope_depth == 0 || scope != s_scope_depth - 1)
		return;
	const ScopeRecord rec = s_scopes[--s_scope_depth];
	if (k_scope_none != rec.gpu)
		GpuPhaseTimerVK.EndScope(rec.gpu);
	if (vkGpuProfiler::no_scope != rec.prof)
		vkGpuProfiler::EndScope(FrameLoopVK.m_frame_valid ? FrameLoopVK.current().cmd : VK_NULL_HANDLE, rec.prof);
	if (rec.label)
		RenderScopeVK.PopExternalLabel(FrameLoopVK.m_frame_valid ? FrameLoopVK.current().cmd : VK_NULL_HANDLE);
}

//	The rs_stats screen, laid out like R4's (r4.cpp CRender::Statistics). Figures that live on the lights are read from them
//	now; the scene walk and light accumulate leave the rest in frame_stats.
void CRender::Statistics(CGameFont* _F)
{
	CGameFont& F = *_F;

	u32 active = 0, shadowed = 0, unshadowed = 0, occq_tested = 0, occq_culled = 0;
	for (CLight_R5* L : v_all_lights)
	{
		if (!L || !L->get_active())
			continue;
		++active;
		if (L->is_shadowing())
			++shadowed;
		else
			++unshadowed;
		//	A face counts as queried while its verdict is fresh; one whose result went stale is reset to visible by the harvest and is
		//	not a query.
		for (u32 face = 0; face < R5_OCCQ_FACE_SLOTS; ++face)
		{
			const CLight_R5::OccqFace& f = L->occq_face(face);
			if (0 == f.last_result_frame || Device.dwFrame - f.last_result_frame > R5_OCCQ_STALE_FRAMES)
				continue;
			++occq_tested;
			if (!f.visible)
				++occq_culled;
		}
	}

	const R5FrameStats& s = frame_stats;
	F.OutNext(" **** LT:%2u,LV:%2u **** ", active, s.l_point + s.l_spot);
	F.OutNext("    S(%2u)   | (%2u)NS   ", shadowed, unshadowed);
	F.OutNext("LP pt:%u sp:%u sh:%u behind:%u off:%u", s.l_point, s.l_spot, s.l_shadowing, s.l_behind,
	          s.l_offscreen);
	F.OutNext("smap rendered[%2u], casters[%2u], draws[%2u]", s.l_smap_rendered, s.l_smap_casters,
	          s.l_smap_draws);
	F.OutNext("vol spot[%2u], point[%2u]", s.l_vol_spot, s.l_vol_point);
	F.OutSkip();
	F.OutNext(" **** Occ-Q(%03.1f) **** ", 100.f * f32(occq_culled) / f32(occq_tested ? occq_tested : 1));
	F.OutNext(" total  : %2u", occq_tested);
	F.OutNext(" culled : %2u", occq_culled);
	F.OutSkip();
	const u32 cull_culled = s.vis_culled + s.vis_occluded;
	const u32 cull_total = s.vis_drawn + cull_culled;
	F.OutNext(" **** iCULL(%03.1f) **** ", 100.f * f32(cull_culled) / f32(cull_total ? cull_total : 1));
	F.OutNext(" visible: %2u of %u", s.vis_drawn, s.vis_considered);
	F.OutNext(" culled : %2u (frustum %u, hom %u)", cull_culled, s.vis_culled, s.vis_occluded);
	F.OutSkip();
	F.OutNext(" **** Sectors(%u) **** ", s.sectors_reached);
	F.OutNext(" portals clipped: %u, depth: %u", s.walk.portals_clipped, s.walk.max_depth);
	F.OutNext(" rejected sphere %u, ssa %u, hom %u", s.walk.portals_rejected_sphere, s.walk.portals_ssa_rejected,
	          s.walk.portals_rejected_hom);
#ifdef DEBUG
	HOM.stats();
#endif
}

//	Spot/point smap bucket-allocation census (see the extern declaration in r5.h).
u32 g_r5_smap_resizes = 0;

//	Does this pass bind the cl_LOD ('triLOD') binder? Exactly the constants CBackend::set_Constants hands to a handler on bind,
//	so exactly the passes whose set_LOD writes a per-draw value.
bool r5_mdi_table_has_lod(R_constant_table* t)
{
	for (R_constant_table::c_table::iterator c = t->table.begin(); c != t->table.end(); ++c)
	{
		R_constant* Cs = &**c;
		if (Cs && Cs->handler == &binder_LOD)
			return true;
	}
	return false;
}


void CRender::rmNear()
{
	r5_vp_depth_min = 0.f;
	r5_vp_depth_max = 0.02f;
}

void CRender::rmFar()
{
	r5_vp_depth_min = 0.99999f;
	r5_vp_depth_max = 1.f;
}

void CRender::rmNormal()
{
	r5_vp_depth_min = 0.f;
	r5_vp_depth_max = 1.f;
}

//	Screen-space-area discard threshold, in the units every ssa test in the shared layer compares against. R4 computes it in
//	R_calculate.cpp, which R5 does not compile; R5's Calculate() (below) computes r_ssaDISCARD itself, and the camera-sector
//	detection that file also does. The detail manager is the one consumer: UpdateVisibleM rejects a blade whose projected area
//	falls under this, and left at zero nothing would be rejected, so every blade inside the cache radius would be batched at
//	any distance.
float r_ssaDISCARD = 0.f;

//	Screen-space-area thresholds for the MT_LOD billboard substitution, in the same units as r_ssaDISCARD. R4 computes them in
//	R_calculate.cpp, which R5 does not compile; Calculate() below computes them. Zero until the first frame, which the LOD arm
//	reads as "never substitute".
float r_ssaLOD_A = 0.f;
float r_ssaLOD_B = 0.f;
//	Progressive-mesh LOD band (calcLOD in r__dsgraph_render.cpp). Zero until the first frame, like r_ssaLOD_A/B above:
//	calcLOD's clampr denominator is (start - end), so both zero degenerates to a divide the clamp still bounds to [0,1] until
//	Calculate() runs once.
float r_ssaGLOD_start = 0.f;
float r_ssaGLOD_end = 0.f;

//	Screen-area denominator, R4's global (R_calculate.cpp). R1 and R4 each define it in their own translation unit; R5
//	compiles neither, so this is the only definition.
float g_fSCREEN;

void CRender::Calculate()
{
	IRender_Target* T = getTarget();
	const float fov_factor = _sqr(90.f / Device.fFOV);
	g_fSCREEN = float(T->get_width() * T->get_height()) * fov_factor * (EPS_S + ps_r__LOD);
	r_ssaDISCARD = _sqr(ps_r__ssaDISCARD) / g_fSCREEN;
	//	The LOD thresholds use R4's formula (R_calculate.cpp), so the substitution band scales with resolution as it does there.
	r_ssaLOD_A = _sqr(ps_r2_ssaLOD_A / 3) / g_fSCREEN;
	r_ssaLOD_B = _sqr(ps_r2_ssaLOD_B / 3) / g_fSCREEN;
	//	The HQ/LQ element-switch distance and the parallax depth-texel scale: R4's formula verbatim (R_calculate.cpp). The
	//	progressive-mesh LOD band likewise; it feeds calcLOD (this file, mirrors r__dsgraph_render.cpp), which every leaf draw in
	//	the main static walk, the dynamic walk and the three shadow walks calls before Visual::Render (see CRender::set_LOD).
	//	r_ssaDONTSORT and r_ssaHZBvsTEX feed a sorted-list path and an HZB path R5 does not link, so they stay uncomputed.
	r_ssaGLOD_start = _sqr(ps_r__GLOD_ssa_start / 3) / g_fSCREEN;
	r_ssaGLOD_end = _sqr(ps_r__GLOD_ssa_end / 3) / g_fSCREEN;
	r_dtex_range = ps_r2_df_parallax_range * g_fSCREEN / (1024.f * 768.f);

	//	Camera-sector detection changes callback, R4's R_calculate.cpp timing: same place in Calculate(), same vLastCameraPos
	//	motion gate (detection is skipped while the camera has not moved, so the callback cannot fire while stationary), same "null
	//	keeps last" rule so a probe that misses (a ray that grazes nothing) does not blank the cache.
	//	detectLastSector/translateSector are in r5_sectors.cpp; this is the first caller that drives them from the camera every
	//	frame instead of on demand as ISpatial.cpp and WallmarksEngine.cpp do.
	if (!vLastCameraPos.similar(Device.vCameraPosition, EPS_S))
	{
		CSector_R5* pSector = static_cast<CSector_R5*>(detectLastSector(Device.vCameraPosition));
		if (pSector && pSector != pLastSector)
		{
			const int id = translateSector(pSector);
			g_pGamePersistent->OnSectorChanged(id);

			//	Debug line on the exact edge OnSectorChanged fires on, not a separate poll, so it cannot print more often than the
			//	callback. Wall-clock throttled (RenderDebug::Throttled) against rapid flapping on a portal seam.
			static u32 s_sector_last = 0;
			if (RenderDebug::Enabled() && RenderDebug::Throttled(s_sector_last, 250))
				RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK sector: camera in #%d", id);
		}

		if (!pSector)
			pSector = pLastSector;
		pLastSector = pSector;
		vLastCameraPos.set(Device.vCameraPosition);
	}
}

//	---------------------------------------------------------------------------
//	Sun queries for the game logic, overriding IRender_interface. R4 returns these from the adapted sun light in its light
//	database. This renderer has no light database, so these recompute the values that database would have produced from the
//	current environment.
//	GetSunDirection: the way the sun's light travels, normalized, pointing down. A static sun uses the adapted direction
//	(sun_dir biased toward straight down, so a sun near the horizon still gives a usable shadow transform); a dynamic sun uses
//	the raw one. Two consumers: GetSunPosition below, and the game-side sun-value calculation, which inverts it to get the ray
//	toward the sun.
Fvector CRender::GetSunDirection()
{
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return Fvector().set(0.f, -1.f, 0.f);

	CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector OD; OD.set(E.sun_dir).normalize();

	if (!is_sun_static())
		return OD; // Uses un-adapted direction if not static

	return sun_adapted_direction(E.sun_dir);
}

Fvector CRender::GetSunPosition()
{
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return Fvector().set(0.f, 0.f, 0.f);

	//	Light_DB places the light 500m back along its own direction from the camera; the direction half is GetSunDirection above.
	return Fvector().mad(Device.vCameraPosition, GetSunDirection(), -500.f);
}

Fcolor CRender::GetSunColor()
{
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return Fcolor().set(0.f, 0.f, 0.f, 0.f);

	CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fcolor c;
	c.set(
		E.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
		E.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
		E.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z,
		1.f
	);
	return c;
}

float CRender::GetSunIntensity()
{
	return GetSunColor().intensity();
}

bool CRender::IsSun()
{
	if (o.sunstatic)
		return false;
	//	m_has_sun_record mirrors R4's load-time invariant (Light_DB.cpp, R_ASSERT2(sun_original && sun_adapted, "Where is sun?")):
	//	every level CLight_DB::Load loads carries a directional record, and R4 has nothing to render a sun from otherwise. It only
	//	decides whether a sun exists to recompute; GetSunDirection/GetSunColor above drive every value from the environment, never
	//	from the record.
	if (!m_has_sun_record)
		return false;
	Fcolor c = GetSunColor();
	//	R4's third bSUN term: the generic -r4_dev command-line switch, which also forces noshadows and skips bumpmap loads (an
	//	R4/DX10-era developer shortcut, unconditional on renderer generation), so R5 reads the same flag.
	return (ps_r2_ls_flags.test(R2FLAG_SUN) && (u_diffuse2s(c.r, c.g, c.b) > EPS) &&
	        !Core.ParamsData.test(ECoreParams::r4_dev));
}

//	---------------------------------------------------------------------------
//	Live consumption gate for v_static (r5.h), R5's mirror of CLight_DB::add_light's static arm: if (L->flags.bStatic &&
//	!ps_r2_ls_flags.test(R2FLAG_R1LIGHTS)) return; if (Device.vCameraPosition.distance_to_sqr(...) > _sqr(fog_distance))
//	return; L->export_(). R4 re-runs that gate every frame per light from the dsgraph walk (r__dsgraph_render.cpp's
//	Lights.add_light(L)), so the flag and the fog-distance test are both live. R5 has no per-frame per-light traversal to hang
//	the call on, so this function is it, called once per frame from CRender::Render() ahead of Target->phase_accumulate(), the
//	one reader of v_all_lights for this purpose.
//	v_all_lights only holds CLight_R5 instances, so v_static_feed is the adapter: one CLight_R5 wrapper per live v_static
//	record, created the first frame the flag goes on and destroyed (not merely deactivated) the first frame it goes off, so with
//	the flag at its default OFF, v_all_lights and every counter phase_accumulate derives from it read as without the feature.
void CRender::UpdateStaticLightFeed()
{
	const bool want = ps_r2_ls_flags.test(R2FLAG_R1LIGHTS);

	if (want && v_static_feed.empty() && !v_static.empty())
	{
		v_static_feed.reserve(v_static.size());
		for (const SStaticLight& S : v_static)
		{
			CLight_R5* L = static_cast<CLight_R5*>(light_create());
			L->set_type(IRender_Light::POINT);
			L->set_position(S.position);
			L->set_range(S.range);
			L->set_color(S.color);
			//	R4's static arm, non-R1: always created shadowed, unconditionally (Light_DB.cpp never tests o.noshadows at load time). R4
			//	applies -noshadows/-r4_dev live, every export; R5's equivalent (shadow quality mode 2) lives in CLight_R5::is_shadowing()
			//	(r5.h), read every frame by every consumer downstream of this flag, so set_shadow(true) here is the load-time half of that
			//	split.
			L->set_shadow(true);
			v_static_feed.push_back(L);
		}
	}
	else if (!want && !v_static_feed.empty())
	{
		for (CLight_R5* L : v_static_feed)
			L->destroy();
		v_static_feed.clear();
	}

	if (v_static_feed.empty())
		return;

	//	R4's fog-distance skip, re-tested every frame like the flag above: camera movement, not just the console toggle, has to be
	//	able to bring a fixture in or drop it. R4 reads CurrentEnv unguarded and would crash without one; R5 fails closed: a
	//	missing CurrentEnv gates everything inactive, so a frame between level_Load and the environment's first Update cannot light
	//	fixtures R4 could not have lit either.
	const CEnvDescriptor* env =
		(g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
		? g_pGamePersistent->Environment().CurrentEnv : nullptr;
	if (!env)
	{
		for (CLight_R5* L : v_static_feed)
			L->set_active(false);
		return;
	}
	const float fog_sq = _sqr(env->fog_distance);
	for (CLight_R5* L : v_static_feed)
		L->set_active(Device.vCameraPosition.distance_to_sqr(L->get_position()) <= fog_sq);
}

//	The shared binders and the wallmark pass reach the render targets through these, declared in xrRender_console.h, so they
//	never include r5_rendertarget.h.
bool r5_target_upscaling()
{
	return RImplementation.Target && RImplementation.Target->upscaling();
}

Fvector2 r5_target_upscale_jitter(u32 frames_back)
{
	return RImplementation.Target->upscale_jitter(frames_back);
}

void r5_target_phase_wallmarks_level()
{
	RImplementation.Target->phase_wallmarks_level();
}
