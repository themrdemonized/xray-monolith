#pragma once

// r3xx code-path (MRT)
#define r2_RT_depth "$user$depth"

#if (RENDER == R_R3 || RENDER == R_R4)
#define r2_RT_MSAAdepth "$user$msaadepth"
#endif

#define r2_RT_P "$user$position"
#define r2_RT_N "$user$normal"
#define r2_RT_albedo "$user$albedo"

// other
#define r2_RT_accum "$user$accum"
#define r2_RT_accum_temp "$user$accum_temp"

#define r2_T_envs0 "$user$env_s0"
#define r2_T_envs1 "$user$env_s1"

#define r2_T_sky0 "$user$sky0"
#define r2_T_sky1 "$user$sky1"

#define r2_RT_sunshafts0 "$user$sun_shafts0"
#define r2_RT_sunshafts1 "$user$sun_shafts1"

#define r2_RT_ssao_temp "$user$ssao_temp"
#define r2_RT_half_depth "$user$half_depth"

#define r2_RT_generic0 "$user$generic0"

#if (RENDER == R_R3 || RENDER == R_R4)
#define r2_RT_generic0_r "$user$generic0_r"
#endif

#define r2_RT_generic1 "$user$generic1"

#if (RENDER == R_R3 || RENDER == R_R4)
#define r2_RT_generic1_r "$user$generic1_r"
#endif

#define r2_RT_generic2 "$user$generic2"

#if (RENDER == R_R3 || RENDER == R_R4)
#define r2_RT_generic "$user$generic"
#endif

#define r2_RT_bloom1 "$user$bloom1"
#define r2_RT_bloom2 "$user$bloom2"

#define r2_RT_luminance_t64 "$user$lum_t64"
#define r2_RT_luminance_t8 "$user$lum_t8"

#define r2_RT_luminance_src "$user$tonemap_src"
#define r2_RT_luminance_cur "$user$tonemap"
#define r2_RT_luminance_pool "$user$luminance"

#define r2_RT_smap_surf "$user$smap_surf"
#define r2_RT_smap_depth "$user$smap_depth"

#if (RENDER == R_R3 || RENDER == R_R4)
#define r2_RT_smap_depth_minmax "$user$smap_depth_minmax"
#endif

#define r2_material "$user$material"
#define r2_ds2_fade "$user$ds2_fade"

#define r2_jitter "$user$jitter_"
#define r2_jitter_mipped "$user$jitter_mipped"
#define r2_sunmask "sunmask"

extern LPCSTR c_lmaterial;
extern LPCSTR c_sbase;

#define r2_RT_secondVP "$user$viewport2"

#define r2_RT_blur_h_2 "$user$blur_h_2"
#define r2_RT_blur_2 "$user$blur_2"

#if RENDER == R_R3
#define r2_RT_blur_2_zb "$user$blur_2_zb"
#endif

#define r2_RT_blur_h_4 "$user$blur_h_4"
#define r2_RT_blur_4 "$user$blur_4"

#if RENDER == R_R3
#define r2_RT_blur_4_zb "$user$blur_4_zb"
#endif

#define r2_RT_blur_h_8 "$user$blur_h_8"
#define r2_RT_blur_8 "$user$blur_8"

#if RENDER == R_R3
#define r2_RT_blur_8_zb "$user$blur_8_zb"
#endif

#define r2_RT_pp_bloom "$user$pp_bloom"

#if RENDER == R_R4
#define r4_RT_HDR10_halfres0 "$user$hdr10_halfres0"
#define r4_RT_HDR10_halfres1 "$user$hdr10_halfres1"
#endif

#define r2_RT_dof "$user$dof"
#define r2_RT_ui "$user$ui"

#if RENDER == R_R4
#define r2_RT_ui_3d_icons "$user$ui_3d_icons"
#define r2_RT_ui_3d_icons_raw "$user$ui_3d_icons_raw"
#define r2_RT_ui_3d_icons_raw_msaa "$user$ui_3d_icons_raw_msaa"
#define r2_RT_ui_3d_icons_depth "$user$ui_3d_icons_depth"
#endif

#define r2_RT_scopert "$user$scopeRT"
#define r2_RT_heat "$user$heat"

#define r2_RT_smaa_edgetex "$user$smaa_edgetex"
#define r2_RT_smaa_blendtex "$user$smaa_blendtex"

#if RENDER == R_R4
#define r2_RT_ssfx "$user$ssfx"
#define r2_RT_ssfx_temp "$user$ssfx_temp"
#define r2_RT_ssfx_temp2 "$user$ssfx_temp2"
#define r2_RT_ssfx_temp3 "$user$ssfx_temp3"
#define r2_RT_ssfx_accum "$user$ssfx_accum"

#define r2_RT_ssfx_ssr "$user$ssfx_ssr"
#define r2_RT_ssfx_water "$user$ssfx_water"
#define r2_RT_ssfx_water_waves "$user$ssfx_water_waves"
#define r2_RT_ssfx_ao "$user$ssfx_ao"
#define r2_RT_ssfx_il "$user$ssfx_il"

#define r2_RT_ssfx_sss "$user$ssfx_sss"
#define r2_RT_ssfx_sss_ext "$user$ssfx_sss_ext"
#define r2_RT_ssfx_sss_ext2 "$user$ssfx_sss_ext2"
#define r2_RT_ssfx_sss_tmp "$user$ssfx_sss_tmp"
#define r2_RT_ssfx_bloom1 "$user$ssfx_bloom1"
#define r2_RT_ssfx_bloom_emissive "$user$ssfx_bloom_emissive"
#define r2_RT_ssfx_bloom_lens "$user$ssfx_bloom_lens"
#define r2_RT_ssfx_rain "$user$ssfx_rain"
#define r2_RT_ssfx_volumetric "$user$ssfx_volumetric"
#define r2_RT_ssfx_volumetric_tmp "$user$ssfx_volumetric_tmp"

#define r2_RT_ssfx_bloom_tmp2 "$user$ssfx_bloom_tmp2"
#define r2_RT_ssfx_bloom_tmp4 "$user$ssfx_bloom_tmp4"
#define r2_RT_ssfx_bloom_tmp8 "$user$ssfx_bloom_tmp8"
#define r2_RT_ssfx_bloom_tmp16 "$user$ssfx_bloom_tmp16"
#define r2_RT_ssfx_bloom_tmp32 "$user$ssfx_bloom_tmp32"
#define r2_RT_ssfx_bloom_tmp64 "$user$ssfx_bloom_tmp64"

#define r2_RT_ssfx_bloom_tmp32_2 "$user$ssfx_bloom_tmp32_2"
#define r2_RT_ssfx_bloom_tmp16_2 "$user$ssfx_bloom_tmp16_2"
#define r2_RT_ssfx_bloom_tmp8_2 "$user$ssfx_bloom_tmp8_2"
#define r2_RT_ssfx_bloom_tmp4_2 "$user$ssfx_bloom_tmp4_2"

#define r2_RT_ssfx_taa "$user$ssfx_taa"
#define r2_RT_ssfx_prev_frame "$user$ssfx_prev_frame"
#define r2_RT_ssfx_motion_vectors "$user$ssfx_motion_vectors"

#define r2_RT_ssfx_prevPos "$user$ssfx_prev_p"
#endif

#define JITTER(a) r2_jitter #a

const float SMAP_near_plane = .1f;

const u32 SMAP_adapt_min = 768;
const u32 SMAP_adapt_optimal = 768;
const u32 SMAP_adapt_max = 1536;

const u32 TEX_material_LdotN = 128;
const u32 TEX_material_LdotH = 256;

#if (RENDER == R_R3 || RENDER == R_R4)
const u32 TEX_material_Count = 4;
#endif

const u32 TEX_jitter = 64;
const u32 TEX_jitter_count = 5;

const u32 BLOOM_size_X = 256;
const u32 BLOOM_size_Y = 256;
const u32 LUMINANCE_size = 16;

// deffer
#define SE_R2_NORMAL_HQ 0
#define SE_R2_NORMAL_LQ 1
#define SE_R2_SHADOW 2

// spot
#define SE_L_FILL 0
#define SE_L_UNSHADOWED 1
#define SE_L_NORMAL 2
#define SE_L_FULLSIZE 3
#define SE_L_TRANSLUENT 4

// mask
#define SE_MASK_SPOT 0
#define SE_MASK_POINT 1
#define SE_MASK_DIRECT 2
#define SE_MASK_ACCUM_VOL 3
#define SE_MASK_ACCUM_2D 4
#define SE_MASK_ALBEDO 5

// sun
#define SE_SUN_NEAR 0
#define SE_SUN_MIDDLE 1
#define SE_SUN_FAR 2
#define SE_SUN_LUMINANCE 3

#if (RENDER == R_R3 || RENDER == R_R4)
#define SE_SUN_NEAR_MINMAX 4
#define SE_SUN_RAIN_SMAP 5
#endif

extern float ps_r2_gloss_factor;
extern float ps_r2_gloss_min;

#if RENDER == R_R4
extern int ps_ssfx_gloss_method;
extern float ps_ssfx_gloss_factor;
extern Fvector3 ps_ssfx_gloss_minmax;
#endif

IC float u_diffuse2s(float x, float y, float z)
{

#if RENDER == R_R4
    if (ps_ssfx_gloss_method != 0)
    {
        return ps_ssfx_gloss_minmax.x +
               clampr(ps_ssfx_gloss_minmax.y - ps_ssfx_gloss_minmax.x, 0.0f, 1.0f) * ps_ssfx_gloss_factor;
    }
#endif

    float v = (x + y + z) / 3.f;
    return ps_r2_gloss_min + ps_r2_gloss_factor * ((v < 1) ? powf(v, 2.f / 3.f) : v);
}

IC float u_diffuse2s(Fvector3& c)
{
    return u_diffuse2s(c.x, c.y, c.z);
}

#if RENDER == R_R4
// Additional SSS24 render targets.
#define r2_RT_sun_smap_depth0 "$user$sun_smap_depth0" // ---directional
#define r2_RT_sun_smap_depth1 "$user$sun_smap_depth1" // ---directional
#define r2_RT_sun_smap_depth2 "$user$sun_smap_depth2" // ---directional
#define r2_RT_ssfx_pos_special "$user$ssfx_pos_special"
#define r2_RT_ssfx_terrain_h "$user$ssfx_terrain_h"
#define r2_RT_ssfx_water_waves_tmp "$user$ssfx_water_waves_tmp"
#define r2_RT_sceneAA "$user$scene_aa"
#define r2_RT_sceneFinal "$user$scene_final"
#define r2_RT_upscaled_pos "$user$upscaled_pos"
#define r2_RT_upscaled_pos_pv "$user$upscaled_pos_pv"
#define r2_RT_upscaled_heat "$user$upscaled_heat"
#define r2_RT_upscaled_data_pv "$user$upscaled_data_pv"
#define r2_RT_ssfx_rain_ripples "$user$ssfx_rain_ripples"           // Rain ripples
#define r2_RT_ssfx_rain_ripples_prev "$user$ssfx_rain_ripples_prev" // Rain ripples
#define r2_RT_ssfx_taa_pv_frame "$user$ssfx_taa_pv_frame"           // TAA prev Frame
#define r2_RT_ssfx_taa_data "$user$ssfx_rt_ssfx_taa_data"           // TAA data (MV, Depth, MV Len history)
#endif
