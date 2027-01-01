#pragma once

#include "../xrRender/occRasterizer.h"

// Camera-space depth for cells entirely covered by an opaque wall.
struct AutoHOMRaster
{
    struct Wall
    {
        Fvector points[4];
        float area[2]; // Faces 0-1-2 and 0-2-3, in square metres.
        u32 count;
    };
    struct Candidate
    {
        Fvector points[4]; // screen x/y in cells, positive view depth
        u32 count;
        float score;
        float depth;
    };

    float depth[occ_dim_0][occ_dim_0];

    void clear()
    {
        for (auto& row : depth)
            std::fill_n(row, occ_dim_0, FLT_MAX);
    }

    // The main perspective transform gives view-space depth in clip W.
    // Reject near-plane crossings and ill-conditioned projections before division.
    static bool project_point(const Fmatrix& m, const Fvector& v, Fvector& out)
    {
        const float w = v.x * m._14 + v.y * m._24 + v.z * m._34 + m._44;
        const float z = v.x * m._13 + v.y * m._23 + v.z * m._33 + m._43;
        if (!(w > EPS && z > EPS && z < w))
            return false;
        const float scale = (occ_dim_0 * 0.5f) / w;
        out.set(occ_dim_0 * 0.5f + (v.x * m._11 + v.y * m._21 + v.z * m._31 + m._41) * scale,
                occ_dim_0 * 0.5f - (v.x * m._12 + v.y * m._22 + v.z * m._32 + m._42) * scale, w);
        return _abs(out.x) < 4096.f && _abs(out.y) < 4096.f;
    }

    static float signed_area(const Fvector& a, const Fvector& b, const Fvector& c)
    {
        return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
    }

    template <typename Emit>
    static void project(const Wall& wall, const Fmatrix& transform, const Fvector& eye,
                        float distance_sq, float min_area, Emit emit)
    {
        const auto* v = wall.points;
        bool first = wall.area[0] >= min_area;
        bool second = wall.count == 4 && wall.area[1] >= min_area;
        if (!first && !second)
            return;

        // Both faces share the diagonal. Each must qualify on its own, even
        // when only the other face has a vertex inside the distance limit.
        if (v[0].distance_to_sqr(eye) > distance_sq && v[2].distance_to_sqr(eye) > distance_sq)
        {
            first = first && v[1].distance_to_sqr(eye) <= distance_sq;
            second = second && v[3].distance_to_sqr(eye) <= distance_sq;
            if (!first && !second)
                return;
        }

        Fvector p[4];
        if (!project_point(transform, v[0], p[0]) || !project_point(transform, v[2], p[2]))
            return;
        const float a = first && project_point(transform, v[1], p[1]) ? signed_area(p[0], p[1], p[2]) : 0.f;
        const float b = second && project_point(transform, v[3], p[3]) ? signed_area(p[0], p[2], p[3]) : 0.f;

        // The rasterizer intersects edge half-planes, which only covers the
        // whole polygon for a convex outline. Check both ends of the diagonal
        // in screen space, since even a shallow fold can change the outline.
        if (a > 0.f && b > 0.f && signed_area(p[1], p[2], p[3]) > 0.f && signed_area(p[3], p[0], p[1]) > 0.f)
        {
            submit({{p[0], p[1], p[2], p[3]}, 4}, a + b, emit);
            return;
        }
        if (a > 0.f)
            submit({{p[0], p[1], p[2], {}}, 3}, a, emit);
        if (b > 0.f)
            submit({{p[0], p[2], p[3], {}}, 3}, b, emit);
    }

    template <typename Emit>
    static void submit(Candidate candidate, float twice_area, Emit emit)
    {
        float left = occ_dim_0, top = occ_dim_0, right = 0.f, bottom = 0.f;
        for (u32 i = 0; i < candidate.count; ++i)
        {
            const auto& p = candidate.points[i];
            candidate.depth = std::max(candidate.depth, p.z);
            left = std::min(left, p.x);
            top = std::min(top, p.y);
            right = std::max(right, p.x);
            bottom = std::max(bottom, p.y);
        }
        const float width = std::min(right, float(occ_dim_0)) - std::max(left, 0.f);
        const float height = std::min(bottom, float(occ_dim_0)) - std::max(top, 0.f);
        if (width < 1.f || height < 1.f)
            return;
        candidate.score = std::min(twice_area * 0.5f, width * height) / candidate.depth;
        emit(candidate);
    }

    bool rasterize(const Candidate& candidate)
    {
        // A row covers [y,y+1]. Intersect the inward-facing half-planes at
        // the worse of the two ends of the row, leaving a small edge margin.
        float top = occ_dim_0, bottom = 0.f;
        for (u32 i = 0; i < candidate.count; ++i)
        {
            top = std::min(top, candidate.points[i].y);
            bottom = std::max(bottom, candidate.points[i].y);
        }
        bool written = false;
        const int last = std::min(occ_dim_0, iFloor(bottom));
        for (int y = std::max(0, iCeil(top)); y < last; ++y)
        {
            float left = 0.f, right = occ_dim_0;
            for (u32 i = 0; i < candidate.count; ++i)
            {
                const auto& a = candidate.points[i];
                const auto& b = candidate.points[i + 1 == candidate.count ? 0 : i + 1];
                const float dx = b.x - a.x, dy = b.y - a.y;
                const float margin = 0.05f * (_abs(dx) + _abs(dy));
                const float edge = dx * (float(y) - a.y) + std::min(dx, 0.f) - margin;
                if (dy > 0.f)
                    right = std::min(right, a.x + edge / dy);
                else if (dy < 0.f)
                    left = std::max(left, a.x + edge / dy);
                else if (edge < 0.f)
                    right = 0.f;
            }
            if (right - left < 1.f)
                continue;
            const int end = iFloor(right);
            for (int x = iCeil(left); x < end; ++x)
            {
                // Farthest vertex bounds the entire surface, including sloped walls.
                depth[y][x] = std::min(depth[y][x], candidate.depth);
                written = true;
            }
        }
        return written;
    }

    bool hidden(const Fbox& bounds, const Fmatrix& transform) const
    {
        float left = occ_dim_0, top = occ_dim_0, right = 0.f, bottom = 0.f, nearest = FLT_MAX;
        for (int i = 0; i < 8; ++i)
        {
            Fvector point, p;
            bounds.getpoint(i, point);
            if (!project_point(transform, point, p))
                return false;
            left = std::min(left, p.x);
            top = std::min(top, p.y);
            right = std::max(right, p.x);
            bottom = std::max(bottom, p.y);
            nearest = std::min(nearest, p.z);
        }
        if (left >= occ_dim_0 || top >= occ_dim_0 || right <= 0.f || bottom <= 0.f)
            return false;

        const int x0 = std::max(0, iFloor(left - 0.1f)), x1 = std::min(occ_dim_0, iCeil(right + 0.1f));
        const int y0 = std::max(0, iFloor(top - 0.1f)), y1 = std::min(occ_dim_0, iCeil(bottom + 0.1f));
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                if (depth[y][x] >= nearest - 0.1f)
                    return false;
        return true;
    }
};
