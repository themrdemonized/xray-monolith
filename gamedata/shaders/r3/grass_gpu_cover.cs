// GPU grass (grass_gpu.h): once per detail model, the area it covers seen from the side, for grass_gpu_cull.cs: of the rays over its box, each
// at its own yaw, the ones that meet a petal where the texture passes the alpha test. One group per mip of the texture: with the distance
// the holes between the blades of grass close or grow.

#include "common_defines.h"
#include "grass_gpu.h"

cbuffer grass_gpu_cover
{
    float4 gg_model; // indices, the first index, the first vertex, the first element of gg_cover
    float4 gg_box; // half width, height above the ground, -, -
}

Buffer<float> gg_vertices : register(t0); // DetailManager_GPU.cpp Vertex: 12 floats
Buffer<uint> gg_indices : register(t1);
Texture2D gg_base : register(t2);

RWStructuredBuffer<uint> gg_cover : register(u0);

groupshared uint gs_hits;

float gg_cross(const float2 a, const float2 b) { return a.x * b.y - a.y * b.x; }

[numthreads(64, 1, 1)]
void main(uint tid : SV_GroupThreadID, uint3 group : SV_GroupID)
{
    if (tid == 0)
        gs_hits = 0;
    GroupMemoryBarrierWithGroupSync();

    uint w, h, mips;
    gg_base.GetDimensions(0, w, h, mips);
    const uint mip = min(group.x, mips - 1);
    gg_base.GetDimensions(mip, w, h, mips);

    uint hits = 0;
    for (uint k = tid; k < GG_COVER_RAYS; k += 64)
    {
        // An even sequence over the width, the height and the yaw
        const float3 at = frac((float(k) + 0.5) * float3(0.7548777, 0.5698403, 0.3819660));
        const float2 ray = float2(at.x * 2.0 - 1.0, at.y) * gg_box.xy;
        float s, c;
        sincos(at.z * 6.2831853, s, c);

        bool hit = false;
        for (uint i = 0; i < (uint)gg_model.x && !hit; i += 3)
        {
            float2 p[3], uv[3];
            for (uint j = 0; j < 3; ++j)
            {
                const uint v = (gg_indices[(uint)gg_model.y + i + j] + (uint)gg_model.z) * 12;
                p[j] = float2(gg_vertices[v] * c + gg_vertices[v + 2] * s, gg_vertices[v + 1]) - ray;
                uv[j] = float2(gg_vertices[v + 4], gg_vertices[v + 5]);
            }
            const float3 b = float3(gg_cross(p[1], p[2]), gg_cross(p[2], p[0]), gg_cross(p[0], p[1]));
            const float area = b.x + b.y + b.z;
            if (area != 0.0 && all(b * area >= 0.0))
            {
                const float2 tc = (uv[0] * b.x + uv[1] * b.y + uv[2] * b.z) / area;
                hit = gg_base.Load(int3(frac(tc) * float2(w, h), mip)).a >= def_aref;
            }
        }
        hits += hit;
    }
    InterlockedAdd(gs_hits, hits);
    GroupMemoryBarrierWithGroupSync();

    if (tid == 0)
        gg_cover[(uint)gg_model.w + group.x] = gs_hits;
}
