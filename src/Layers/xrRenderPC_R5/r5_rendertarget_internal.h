// r5_rendertarget_internal.h - declarations shared by the r5_rendertarget*.cpp translation units.
// Private to them: include it after stdafx.h and r5_rendertarget.h, never from anywhere else.
//
// Objects with constructors or destructors (ref_texture, ref_geom, R_constant_table) stay
// file-static in the one translation unit that owns them and are reached through the accessors
// below; only plain pointers and handles are declared extern here. Their teardown stays in the
// owner's own release function, reached from CRenderTarget::Destroy() or r5_composite_shutdown().

#pragma once

//	Lazy one-shot setup of a pass's mounted resources. `init` runs the first time the pass is
//	reached; the outcome is latched in the pass's own `ready`/`failed` pair, so a failing setup is
//	neither retried nor reported every frame. `on_fail` runs once, on the attempt that failed,
//	after `failed` is set. Returns whether the stage is ready.
template <class Init, class OnFail>
inline bool r5_stage_ensure(BOOL& ready, BOOL& failed, Init&& init, OnFail&& on_fail)
{
	if (!ready && !failed)
	{
		ready = init();
		if (!ready)
		{
			failed = TRUE;
			on_fail();
		}
	}
	return ready != FALSE;
}

template <class Init>
inline bool r5_stage_ensure(BOOL& ready, BOOL& failed, Init&& init)
{
	return r5_stage_ensure(ready, failed, static_cast<Init&&>(init), [] {});
}

//	As r5_stage_ensure, but a failed attempt is not latched: the next call retries. For a
//	prewarm that only stands the stage up early and must leave the first real use free to decide
//	whether to give up.
template <class Init>
inline bool r5_stage_ensure_unlatched(BOOL& ready, const BOOL& failed, Init&& init)
{
	if (!ready && !failed)
		ready = init();
	return ready != FALSE;
}

// One image's side of r5_transfer_blit: the layout, stage and access it is in when the blit starts
// and the ones it is handed back in. When the layout transition discards the contents (a capture
// destination), `stage_before`/`access_before` are still the producer of whatever the image holds,
// which the transfer's read/write has to order after.
struct r5_blit_side
{
	VkImage image;
	u32 w, h;
	VkImageLayout layout_before, layout_after;
	VkPipelineStageFlags2 stage_before, stage_after;
	VkAccessFlags2 access_before, access_after;
};

//	Defined in r5_rendertarget.cpp.
extern SVS* g_comp_vs;

//	Defined in r5_rendertarget.cpp.
ref_geom& r5_shared_screen_geom();
ref_texture& r5_shared_env0();
ref_texture& r5_shared_env1();

//	Defined in r5_rendertarget.cpp.
//	`depth_read` binds `zb` for depth tests only (RCache.set_ZB_Read): the scope may keep it in a read-only depth
//	layout, and a draw that writes depth there reopens it writable. Pass it only for a scope whose draws do not
//	write the scene depth.
void r5_set_single_RT(ID3DRenderTargetView* rt, ID3DDepthStencilView* zb, bool depth_read = false);
void r5_set_dual_RT(ID3DRenderTargetView* rt0, ID3DRenderTargetView* rt1, ID3DDepthStencilView* zb,
                    bool depth_read = false);
BOOL r5_screen_geom_ensure();
void r5_screen_quad_draw(float w, float h, const Fvector2& p0, const Fvector2& p1,
	u32 C, float z = EPS_S);
void r5_screen_quad_draw_kd(float w, float h, const Fvector2& p0, const Fvector2& p1);
void r5_set_pass(ID3DState* state, VkShaderModule ps, LPCSTR name,
	R_constant_table* table, STextureList* tex);
void r5_set_accum_recon_constants(const Fmatrix& inv_view);
void r5_destroy_module(VkShaderModule& m);
void r5_release_state(vkState*& s);
void r5_set_sampler(SimulatorStates& code, u32 slot, u32 filter,
	u32 addr = D3DTADDRESS_CLAMP);
VkShaderModule r5_comp_compile(LPCSTR src, LPCSTR target, u32 stage,
	VK_StageReflection& out, R_constant_table& table,
	LPCSTR debug_name,
	const xr_vector<std::pair<shared_str, shared_str>>* defines = nullptr);
SVS* r5_fullscreen_vs();
const ref_texture& r5_white_texture();
const ref_texture& r5_black_texture();
void r5_transfer_blit(VkCommandBuffer cmd, const r5_blit_side& src, const r5_blit_side& dst);
u32 r5_minmax_sm_mode();
SVS* r5_corpus_vs(LPCSTR vs_name, LPCSTR debug_name, R_constant_table& table,
	SVS* reuse = nullptr);

//	Defined in r5_rendertarget_ssfx.cpp.
void r5_ssfxao_shutdown();
STextureList* r5_ssfx_copy_list(const ref_texture& src);
void r5_ssfx_copy_blit(STextureList* src);
BOOL r5_ssfx_copy_direct(const ref_rt& src, const ref_rt& dst);
void r5_ssfxil_shutdown();
void r5_ssfxbloom_shutdown();
void r5_ssfxvolblur_shutdown();
void r5_ssfxssr_shutdown();
void r5_ssfxsss_shutdown();
void r5_ssfxsssext_shutdown();
s8 r5_ssfxsssext_slot_of(CLight_R5* light);
void r5_ssfxwater_shutdown();
void r5_ssfxfog_shutdown();
void r5_ssfxmblur_shutdown();
void r5_ssfxrain_shutdown();
void r5_ssfxtaa_shutdown();

//	Defined in r5_rendertarget_pp.cpp.
VkShaderModule r5_pp_corpus_compile(LPCSTR ps_name, R_constant_table& table, LPCSTR debug_name);
void r5_menu_distort_shutdown();
void r5_ppchain_shutdown();
BOOL r5_table_declares_sampler(const R_constant_table& table);
BOOL r5_pp_prog_samplers(R_constant_table& table, SimulatorStates& code, LPCSTR required);
BOOL r5_pp_fixed_function_state(R_constant_table& table, LPCSTR sampler_req, vkState*& out);

//	Defined in r5_smap.cpp: per-frame shadow-map admission counters, reset and
//	filled by the spot/point shadow passes and read by phase_accumulate.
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

//	Defined in r5_sectors.cpp: sector admission branch counters.
extern u32 g_sector_admission_trivial;
extern u32 g_sector_admission_seed_unresolved;
extern u32 g_sector_admission_walk_empty;
extern u32 g_sector_admission_visible;
extern u32 g_sector_admission_not_visible;

//	Defined in xrRender_console.cpp; the console header does not declare it.
extern Fvector4 ps_ssfx_fog;

//	Defined in r5_rendertarget_accum.cpp.
extern VkShaderModule g_ssfxvolcombine_ps;
extern SVS* g_ssfxvolcombine_vs;
extern vkState* g_ssfxvolcombine_state;
extern STextureList* g_ssfxvolcombine_tex;

//	Defined in r5_rendertarget_accum.cpp.
ref_texture& r5_shared_sunmask();
ref_texture& r5_shared_material_lut();
ref_texture& r5_shared_sun_jitter();
ref_texture& r5_shared_ssao_jitter(u32 index);
ref_texture& r5_shared_ssao_jitter_mipped();
R_constant_table& r5_shared_ssfxvolcombine_table();

//	Defined in r5_rendertarget_accum.cpp.
BOOL r5_material_lut_ensure();
void r5_prog_smp_material(R_constant_table& table, SimulatorStates& code);
BOOL r5_sun_jitter_ensure();
const Fmatrix& r5_sun_clouds_xform(bool advance);
void r5_set_scene_shadow_constants(u32 smap_size, ref_rt* smap, BOOL minmax_generated);
void r5_sun_accum_shutdown();
void r5_vol_spot_shutdown();
void r5_vol_lv_shutdown();
BOOL r5_ssao_jitter_ensure();
void r5_volsun_shutdown();
void r5_sunshafts_shutdown();

// Teardown chunks of r5_composite_shutdown (r5_rendertarget.cpp), called from it in order.
// Defined in r5_rendertarget_pp.cpp.
void r5_pp_release_final();

// Teardown chunks of r5_composite_shutdown (r5_rendertarget.cpp), called from it in order.
// Defined in r5_rendertarget_accum.cpp.
void r5_accum_release_textures();
void r5_accum_release_lights();
void r5_accum_release_rain();

//	Built-in internal pass collectors for CRenderTarget::CollectPrewarmPasses.
void r5_accum_collect_prewarm(CRenderTarget& rt, R5PrewarmEmitFn emit, void* ctx);
void r5_ssfx_collect_prewarm(CRenderTarget& rt, R5PrewarmEmitFn emit, void* ctx);
void r5_pp_collect_prewarm(CRenderTarget& rt, R5PrewarmEmitFn emit, void* ctx);
