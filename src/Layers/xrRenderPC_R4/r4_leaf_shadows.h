#pragma once

// CPU-only part of the level loader. Preserve every bit consumed by the
// shadow VS, including the two packed wind components of TEXCOORD0.
namespace LeafShadows
{
    using Vertex = std::array<u32, 5>;

    // Each face must have a matching opposite winding. Use a representative
    // vertex from the original mesh so the compact IB can reuse its VB.
    inline bool compact(const Vertex* vertices, u32 vertex_count, const u16* indices, u32 count, xr_vector<u16>& output)
    {
        if (!vertex_count || vertex_count > 65536 || !count || count % 6)
            return false;

        xr_vector<u16> order(vertex_count), representative(vertex_count);
        for (u32 i = 0; i < vertex_count; ++i)
            order[i] = u16(i);
        std::sort(order.begin(), order.end(), [vertices](u16 a, u16 b)
        {
            return vertices[a] < vertices[b];
        });
        u16 first = order.front();
        for (u16 i : order)
        {
            if (vertices[first] != vertices[i])
                first = i;
            representative[i] = first;
        }

        // Rotate the smallest index to the front, then count the two
        // orientations separately. Equal totals also handle repeated cards.
        xr_unordered_flat_map<u64, int> balance;
        const size_t start = output.size();
        for (u32 i = 0; i < count; i += 3)
        {
            const u16* tri = indices + i;
            if (tri[0] >= vertex_count || tri[1] >= vertex_count || tri[2] >= vertex_count)
            {
                output.resize(start);
                return false;
            }
            const u16 v[] = {representative[tri[0]], representative[tri[1]], representative[tri[2]]};
            const u32 j = u32(std::min_element(v, v + 3) - v);
            const u16 a = v[j], b = v[(j + 1) % 3], c = v[(j + 2) % 3];
            if (a == b || a == c || b == c)
            {
                output.resize(start);
                return false;
            }
            const u64 key = (u64(a) << 32) | (u64(std::min(b, c)) << 16) | std::max(b, c);
            if (b < c)
            {
                ++balance[key];
                output.push_back(v[0]);
                output.push_back(v[1]);
                output.push_back(v[2]);
            }
            else
                --balance[key];
        }
        for (const auto& pair : balance)
        {
            if (pair.second != 0)
            {
                output.resize(start);
                return false;
            }
        }
        return true;
    }
}
