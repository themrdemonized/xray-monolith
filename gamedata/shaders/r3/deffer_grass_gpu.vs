// GPU grass (grass_gpu.h): deffer_detail_w_flat.vs of Screen Space Shaders (deffer_detail_s_flat.vs for the still models) for the blades of a
// list of the cull, one instance each (the input assembler reads it)
#define SSFX_WIND_ISGRASS

#include "common.h"
#include "check_screenspace.h"

#include "screenspace_mvectors.h"
#include "grass_gpu.h"

#ifdef SSFX_WIND
#include "screenspace_wind.h"
#endif

uniform float4 ssfx_floravariation; // Grass Int, Grass Freq, Foliage Int, Foliage Freq

float4 benders_pos[32];
float4 benders_prevpos[32];
float4 benders_setup;
int grass_align;

cbuffer grass_gpu_draw
{
	float4 gg_draw; // 1: no waving, 1 / the near distance, the
	                // model's largest scale (with r__detail_height), -
	float4 gg_draw_eye; // the camera of the cull, -
	float4 gg_light; // shadow of a light: its position, squared range (w <= 0: no light)
	float4 gg_benders; // the box of the benders: min x, z, max x, z
}

struct v_grass_gpu
{
	float4 pos : POSITION; // the vertex of the model; the fraction of the petals that open before its own (DetailGPU::CreatePetals)
	float2 tc : TEXCOORD0;
	float4 petal : TEXCOORD1; // across its petal from the middle to the vertex; 1 / the fraction of the petals that open with it
	float2 petal_tc : TEXCOORD2; // the texture along it
	float3 b_pos : COLOR0; // the instance (GG_INSTANCE): the ground point
	uint2 b_data : COLOR1; // hemi, sun, yaw, petals kept, scale (of gg_draw.z); the ground normal
};

// The shadow maps (deffer_grass_gpu_depth.vs) need where the blade is only
#ifdef GG_DEPTH
struct v2p_grass_gpu
{
	float2 tcdh : TEXCOORD0;
	float4 hpos : SV_Position;
};
#else
#define v2p_grass_gpu v2p_bumped
#endif

// INTERACTIVE GRASS - SSS Update 15.4
// https://www.moddb.com/mods/stalker-anomaly/addons/screen-space-shaders/
void bend(inout float3 pos, float H, const bool prev)
{
#if defined(SSFX_INTER_GRASS) && SSFX_INT_GRASS > 0
	[branch]
	if (all(pos.xz > gg_benders.xy) && all(pos.xz < gg_benders.zw))
	{
		for (int b = 0; b < SSFX_INT_GRASS + 1; b++)
		{
			const float4 P = prev ? benders_prevpos[b] : benders_pos[b], D = prev ? benders_prevpos[b + 16] : benders_pos[b + 16];

			// Direction, Radius & Bending Strength, Distance and Height Limit
			float3 dir = D.xyz;
			float3 rstr = float3(P.w, D.ww);
			bool non_dynamic = rstr.x <= 0;
			float dist = distance(pos.xz, P.xz);
			float height_limit = 1.0f - saturate(abs(pos.y - P.y) / (non_dynamic ? 2.0f : rstr.x));
			height_limit *= H;

			// Adjustments ( Fix Radius or Dynamic Radius )
			rstr.x = non_dynamic ? benders_setup.x : rstr.x;
			rstr.yz *= non_dynamic ? benders_setup.yz : 1.0f;

			// Strength through distance and bending direction.
			float bend = 1.0f - saturate(dist / (rstr.x + 0.001f));
			float3 bend_dir = normalize(pos.xyz - P.xyz) * bend;
			float3 dir_limit = dir.y >= -1 ? saturate(dot(bend_dir.xyz, dir.xyz) * 5.0f) : 1.0f; // Limit if nedeed

			// Apply direction limit
			bend_dir.xz *= dir_limit.xz;

			// Apply vertex displacement
			pos.xz += bend_dir.xz * 2.0f * rstr.yy * height_limit; // Horizontal
			pos.y -= bend * 0.6f * rstr.z * height_limit * dir_limit.y; // Vertical
		}
	}
#endif
}

v2p_grass_gpu main(v_grass_gpu v)
{
	float scale = gg_draw.z * float(v.b_data.x >> 22) * (1.0 / 1023.0);

	// The petals are cut to the kept fraction around their middle, the ones of the far list last: the texture stays where it was, the stalks
	// appear one by one and never move
	const float kept = float((v.b_data.x >> 14) & 255) * (1.0 / 255.0);
	const float cut = saturate((kept - v.pos.w) * v.petal.w) - 1.0;
	const float3 shape = v.pos.xyz + v.petal.xyz * cut;
	const float2 tc = v.tc + v.petal_tc * cut;

	// The shadows of a light: the fade of CDetailManager::LocalGrassCache; out of its range a point, nothing drawn
	if (gg_light.w > 0)
	{
		const float3 to_light = v.b_pos - gg_light.xyz;
		scale *= dot(to_light, to_light) < gg_light.w ? saturate(1.0 - dot(to_light.xz, to_light.xz) * 0.005) : 0.0;
	}

	// The frame of CDetailManager::cache_Decompress: up = the ground normal when aligned (ssfx_terrain_grass_align), a random yaw around it
	const float3 n = gg_unpack_normal(v.b_data.y);
	const float3 J = grass_align ? n : float3(0, 1, 0);
	const float3 to_eye = gg_draw_eye.xyz - v.b_pos;
	const float3 T0 = abs(J.x) >= abs(J.y) ? float3(-J.z, 0, J.x) * rsqrt(J.x * J.x + J.z * J.z) : float3(0, J.z, -J.y) * rsqrt(J.y * J.y + J.z * J.z);
	const float3 B0 = cross(T0, J);
	float s, c;
	sincos(float((v.b_data.x >> 5) & 511) * (6.28318530 / 512.0), s, c);
	const float3 X = c * T0 - s * B0;
	const float3 Z = s * T0 + c * B0;
	// Beyond the near distance a blade stands for (d / near)^2 cells: wider as d / near (GG_WIDEN), the cover does not fade with the thinning
	const float wide = scale * clamp(length(to_eye) * gg_draw.y, 1.0, GG_WIDEN);

	const float3 local = X * (shape.x * wide) + J * (shape.y * scale) + Z * (shape.z * wide);
	const float H = shape.y * scale; // height of vertex (scaled)
	const float3 P = v.b_pos + local;
	float3 pos = P;

	const bool waving = !gg_draw.x;
#ifdef SSFX_WIND
	const wind_setup wind = ssfx_wind_setup();
	if (waving)
		pos += ssfx_wind_grass(P, H, wind, false);
#endif
	if (waving)
		bend(pos, H, false);

	v2p_grass_gpu O;
#ifdef GG_DEPTH
	O.tcdh = tc;
	O.hpos = mul(m_WVP, float4(pos, 1));
#else
	// The previous frame: its wind, its benders
	float3 prev = P;
#ifdef SSFX_WIND
	if (waving)
		prev += ssfx_wind_grass(P, H, wind, true);
#endif
	if (waving)
		bend(prev, H, true);

	const float hemi = max(float(v.b_data.x & 15) * (1.0 / 15.0), 0.05); // as deffer_grass.vs
	const float sun = float((v.b_data.x >> 4) & 1) * 0.5;

	// The terrain normal; the still models: from their shape
	const float3 N = mul((float3x3)m_WV, waving ? n : lerp(normalize(local + float3(0, 0.75, 0)), v.pos.xyz, 0.25));

	O = (v2p_grass_gpu)0;
	O.tcdh = float4(tc, hemi, sun);
	O.position = float4(mul(m_WV, float4(pos, 1)).xyz, hemi);
	// Opaque: the blades thin out instead. The heading of the blade (xy), its angle and lean: for deffer_grass.ps of the mods that light by them
	const float2 heading = normalize(X.xz);
	const float phi = atan2(heading.y, heading.x);
	O.M1 = float3(1, 0, N.x);
	O.M2 = float3(heading, N.y);
	O.M3 = float3(phi, 2.5 + 0.5 * sin(phi * 3.0), N.z);

	// Free - Free - Color Hash - Height
	O.sss_extra = float4(0, 0, hash12(floor((v.b_pos.xz + X.xx * 2.0f) * ssfx_floravariation.y)), H);

	// Values to calc motion vectors
	O.hpos = mul(m_WVP, float4(pos, 1));
	O.vel_curr = O.hpos;
	O.vel_prev = mul(m_vp_prev, float4(prev, 1));
	O.hpos.xy = ssfx_taa_jitter(O.hpos);
#endif
	return O;
}
