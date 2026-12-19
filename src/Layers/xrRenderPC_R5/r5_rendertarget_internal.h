//	r5_rendertarget_internal.h - declarations shared between the r5_rendertarget*.cpp
//	translation units. Private to them: include it after stdafx.h and
//	r5_rendertarget.h, never from anywhere else.
//
//	Objects with constructors or destructors (ref_texture, ref_geom,
//	R_constant_table) stay file-static in the one translation unit that owns
//	them and are reached through the accessors below; only plain pointers and
//	handles are declared extern here. Their teardown stays in the owner's own
//	release function, reached from CRenderTarget::Destroy() or
//	r5_composite_shutdown() in the original order.

#pragma once

//	Preserving through the transition (a capture's destination);
//	`stage_before`/`access_before` are then the producer of whatever the image
//	is CURRENTLY thought to hold, which the transfer stage's read/write still
//	has to order after even though the layout transition itself discards it.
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
void r5_set_single_RT(ID3DRenderTargetView* rt, ID3DDepthStencilView* zb);
void r5_set_dual_RT(ID3DRenderTargetView* rt0, ID3DRenderTargetView* rt1, ID3DDepthStencilView* zb);
void r5_readback_barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, BOOL to_transfer);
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
void r5_spot_shadow_probe_shutdown();
void r5_spot_map_stats_shutdown();
void r5_set_scene_shadow_constants(u32 smap_size, ref_rt* smap, BOOL minmax_generated);
void r5_sun_accum_shutdown();
void r5_vol_spot_shutdown();
void r5_vol_lv_shutdown();
BOOL r5_ssao_jitter_ensure();
void r5_volsun_shutdown();
void r5_sunshafts_shutdown();

//	Teardown chunks of r5_composite_shutdown (r5_rendertarget.cpp), run from it in the
//	original order. Defined in r5_rendertarget_pp.cpp.
void r5_pp_release_final();

//	Teardown chunks of r5_composite_shutdown (r5_rendertarget.cpp), run from it in the
//	original order. Defined in r5_rendertarget_accum.cpp.
void r5_accum_release_textures();
void r5_accum_release_lights();
void r5_accum_release_rain();
