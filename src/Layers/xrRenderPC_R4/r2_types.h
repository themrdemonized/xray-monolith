#pragma once


// r3xx code-path (MRT)
#define		r2_RT_depth			"$user$depth"			      // MRT
#define		r2_RT_MSAAdepth	"$user$msaadepth"	         // MRT
#define		r2_RT_P				"$user$position"		      // MRT
#define		r2_RT_N				"$user$normal"			      // MRT
#define		r2_RT_albedo		"$user$albedo"			      // MRT

// other
#define		r2_RT_accum			"$user$accum"			// ---	16 bit fp or 16 bit fx
#define		r2_RT_accum_temp	"$user$accum_temp"		// ---	16 bit fp - only for HW which doesn't feature fp16 blend

#define		r2_T_envs0			"$user$env_s0"			// ---
#define		r2_T_envs1			"$user$env_s1"			// ---

#define		r2_T_sky0			"$user$sky0"
#define		r2_T_sky1			"$user$sky1"

#define 	r2_RT_sunshafts0	"$user$sun_shafts0"		// first rt
#define		r2_RT_sunshafts1	"$user$sun_shafts1"		// second rt


#define		r2_RT_ssao_temp		"$user$ssao_temp"		//temporary rt for ssao calculation
#define		r2_RT_half_depth	"$user$half_depth"		//temporary rt for ssao calculation

#define		r2_RT_generic0		"$user$generic0"		// ---
#define		r2_RT_generic0_r	"$user$generic0_r"	// ---
#define		r2_RT_generic1		"$user$generic1"		// ---
#define		r2_RT_generic1_r	"$user$generic1_r"	// ---
#define		r2_RT_generic2		"$user$generic2"		// ---	//	Igor: for volumetric lights
#define		r2_RT_generic		"$user$generic"		// ---

#define		r2_RT_bloom1		"$user$bloom1"			// ---
#define		r2_RT_bloom2		"$user$bloom2"			// ---

#define		r2_RT_luminance_t64	"$user$lum_t64"			// --- temp
#define		r2_RT_luminance_t8	"$user$lum_t8"			// --- temp

#define		r2_RT_luminance_src	"$user$tonemap_src"		// --- prev-frame-result
#define		r2_RT_luminance_cur	"$user$tonemap"			// --- result
#define		r2_RT_luminance_pool "$user$luminance"		// --- pool

#define		r2_RT_smap_surf		"$user$smap_surf"		// --- directional
#define		r2_RT_smap_depth	"$user$smap_depth"		// ---directional
#define		r2_RT_smap_depth_minmax	"$user$smap_depth_minmax"

#define		r2_RT_sun_smap_depth0	"$user$sun_smap_depth0"		// ---directional
#define		r2_RT_sun_smap_depth1	"$user$sun_smap_depth1"		// ---directional
#define		r2_RT_sun_smap_depth2	"$user$sun_smap_depth2"		// ---directional

#define		r2_material			"$user$material"		// ---
#define		r2_ds2_fade			"$user$ds2_fade"		// ---

#define		r2_jitter			"$user$jitter_"			// --- dither
#define		r2_jitter_mipped	"$user$jitter_mipped"			// --- dither
#define		r2_sunmask			"sunmask"

#define		r2_RT_secondVP		"$user$viewport2"		// --#SM+#-- +SecondVP+ Рендер-таргет для второго вьюпорта

#define		r2_RT_blur_h_2	"$user$blur_h_2"
#define		r2_RT_blur_2	"$user$blur_2"

#define		r2_RT_blur_h_4	"$user$blur_h_4"
#define		r2_RT_blur_4	"$user$blur_4"

#define		r2_RT_blur_h_8	"$user$blur_h_8"
#define		r2_RT_blur_8	"$user$blur_8"

#define		r2_RT_pp_bloom	"$user$pp_bloom"

#define 	r4_RT_HDR10_halfres0 "$user$hdr10_halfres0"
#define 	r4_RT_HDR10_halfres1 "$user$hdr10_halfres1"

#define		r2_RT_dof			"$user$dof"
#define		r2_RT_ui			"$user$ui"
#define		r2_RT_ui_3d_icons		"$user$ui_3d_icons"
#define		r2_RT_ui_3d_icons_raw	"$user$ui_3d_icons_raw"
#define		r2_RT_ui_3d_icons_raw_msaa "$user$ui_3d_icons_raw_msaa"
#define		r2_RT_ui_3d_icons_depth	"$user$ui_3d_icons_depth"

#define		r2_RT_scopert		"$user$scopeRT" //crookr
#define		r2_RT_heat			"$user$heat" //--DSR-- HeatVision

#define		r2_RT_smaa_edgetex "$user$smaa_edgetex"
#define		r2_RT_smaa_blendtex "$user$smaa_blendtex"

#define		r2_RT_ssfx				"$user$ssfx" // SSS Temp1
#define		r2_RT_ssfx_temp			"$user$ssfx_temp" // SSS Temp2
#define		r2_RT_ssfx_temp2		"$user$ssfx_temp2" // SSS Temp3
#define		r2_RT_ssfx_temp3		"$user$ssfx_temp3"
#define		r2_RT_ssfx_accum		"$user$ssfx_accum" // SSS Volumetric
#define     r2_RT_ssfx_pos_special  "$user$ssfx_pos_special"
#define     r2_RT_ssfx_terrain_h    "$user$ssfx_terrain_h"
//#define		r2_RT_ssfx_hud			"$user$ssfx_hud" // HUD & Velocity Buffer

#define		r2_RT_ssfx_ssr			"$user$ssfx_ssr" // SSR Acc
#define		r2_RT_ssfx_water		"$user$ssfx_water" // Water Acc
#define		r2_RT_ssfx_water_waves	"$user$ssfx_water_waves"
#define		r2_RT_ssfx_water_waves_tmp	"$user$ssfx_water_waves_tmp"
#define		r2_RT_ssfx_ao			"$user$ssfx_ao" // AO Acc
#define		r2_RT_ssfx_il			"$user$ssfx_il" // IL Acc

#define		r2_RT_sceneAA			"$user$scene_aa"
#define		r2_RT_sceneFinal		"$user$scene_final"
#define		r2_RT_upscaled_pos		"$user$upscaled_pos" 
#define		r2_RT_upscaled_pos_pv	"$user$upscaled_pos_pv"
#define		r2_RT_upscaled_heat     "$user$upscaled_heat"
#define		r2_RT_upscaled_data_pv	"$user$upscaled_data_pv"

#define		r2_RT_ssfx_sss			"$user$ssfx_sss" // SSS Acc
#define		r2_RT_ssfx_sss_ext		"$user$ssfx_sss_ext" // SSS Acc
#define		r2_RT_ssfx_sss_ext2		"$user$ssfx_sss_ext2" // SSS Acc
#define		r2_RT_ssfx_sss_tmp		"$user$ssfx_sss_tmp" // SSS Acc
#define		r2_RT_ssfx_bloom1		"$user$ssfx_bloom1" // Bloom
#define		r2_RT_ssfx_bloom_emissive	"$user$ssfx_bloom_emissive" // Bloom
#define		r2_RT_ssfx_bloom_lens	"$user$ssfx_bloom_lens" // Bloom
#define		r2_RT_ssfx_rain			"$user$ssfx_rain" // Rain refraction buffer
#define		r2_RT_ssfx_rain_ripples	"$user$ssfx_rain_ripples" // Rain ripples
#define		r2_RT_ssfx_rain_ripples_prev    "$user$ssfx_rain_ripples_prev" // Rain ripples
#define		r2_RT_ssfx_volumetric	"$user$ssfx_volumetric" // Volumetric
#define		r2_RT_ssfx_volumetric_tmp	"$user$ssfx_volumetric_tmp" // Volumetric

#define		r2_RT_ssfx_bloom_tmp2		"$user$ssfx_bloom_tmp2" // Bloom
#define		r2_RT_ssfx_bloom_tmp4		"$user$ssfx_bloom_tmp4" // Bloom
#define		r2_RT_ssfx_bloom_tmp8		"$user$ssfx_bloom_tmp8" // Bloom
#define		r2_RT_ssfx_bloom_tmp16		"$user$ssfx_bloom_tmp16" // Bloom
#define		r2_RT_ssfx_bloom_tmp32		"$user$ssfx_bloom_tmp32" // Bloom
#define		r2_RT_ssfx_bloom_tmp64		"$user$ssfx_bloom_tmp64" // Bloom

#define		r2_RT_ssfx_bloom_tmp32_2		"$user$ssfx_bloom_tmp32_2" // Bloom
#define		r2_RT_ssfx_bloom_tmp16_2		"$user$ssfx_bloom_tmp16_2" // Bloom
#define		r2_RT_ssfx_bloom_tmp8_2		"$user$ssfx_bloom_tmp8_2" // Bloom
#define		r2_RT_ssfx_bloom_tmp4_2		"$user$ssfx_bloom_tmp4_2" // Bloom

//#define		r2_RT_ssfx_taa				"$user$ssfx_taa" // TAA
#define		r2_RT_ssfx_taa_pv_frame		"$user$ssfx_taa_pv_frame" // TAA prev Frame
#define		r2_RT_ssfx_motion_vectors	"$user$ssfx_motion_vectors" // Motion vectors
#define		r2_RT_ssfx_taa_data	        "$user$ssfx_rt_ssfx_taa_data" // TAA data (MV, Depth, MV Len history)

#define		r2_RT_ssfx_prevPos		"$user$ssfx_prev_p" // Prev Position

#define		JITTER(a) r2_jitter #a

const float SMAP_near_plane = .1f;

const u32 SMAP_adapt_min = 768;
const u32 SMAP_adapt_optimal = 768;
const u32 SMAP_adapt_max = 1536;

const u32 TEX_material_LdotN = 128; // diffuse,		X, almost linear = small res
const u32 TEX_material_LdotH = 256; // specular,	Y
const u32 TEX_material_Count = 4; // Number of materials,	Z
const u32 TEX_jitter = 64;
const u32 TEX_jitter_count = 5; // for HBAO

const u32 BLOOM_size_X = 256;
const u32 BLOOM_size_Y = 256;
const u32 LUMINANCE_size = 16;

// deffer
#define		SE_R2_NORMAL_HQ		0	// high quality/detail
#define		SE_R2_NORMAL_LQ		1	// low quality
#define		SE_R2_SHADOW		2	// shadow generation

// spot
#define		SE_L_FILL			0
#define		SE_L_UNSHADOWED		1
#define		SE_L_NORMAL			2	// typical, scaled
#define		SE_L_FULLSIZE		3	// full texture coverage
#define		SE_L_TRANSLUENT		4	// with opacity/color mask

// mask
#define		SE_MASK_SPOT		0
#define		SE_MASK_POINT		1
#define		SE_MASK_DIRECT		2
#define		SE_MASK_ACCUM_VOL	3
#define		SE_MASK_ACCUM_2D	4
#define		SE_MASK_ALBEDO		5

// sun
#define		SE_SUN_NEAR			0
#define		SE_SUN_MIDDLE		1
#define		SE_SUN_FAR			2
#define		SE_SUN_LUMINANCE	3
#define		SE_SUN_NEAR_MINMAX	4
//	For rain R3 rendering
#define		SE_SUN_RAIN_SMAP	5

extern float ps_r2_gloss_factor;
extern float ps_r2_gloss_min;

extern int ps_ssfx_gloss_method;
extern float ps_ssfx_gloss_factor;
extern Fvector3 ps_ssfx_gloss_minmax;

IC float u_diffuse2s(float x, float y, float z)
{
    if (ps_ssfx_gloss_method == 0)
    {
        float v = (x + y + z) / 3.f;
        return ps_r2_gloss_min + ps_r2_gloss_factor * ((v < 1) ? powf(v, 2.f / 3.f) : v);
    }
    else
    {
        // Remove sun from the equation and clamp value.
        return ps_ssfx_gloss_minmax.x + clampr(ps_ssfx_gloss_minmax.y - ps_ssfx_gloss_minmax.x, 0.0f, 1.0f) * ps_ssfx_gloss_factor;
    }
}

IC float u_diffuse2s(Fvector3& c) { return u_diffuse2s(c.x, c.y, c.z); }
