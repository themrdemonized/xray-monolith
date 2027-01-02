#pragma once

#include <emmintrin.h>
#include "../../3rd party/MaskedOcclusionCulling/MaskedOcclusionCulling.h"

extern int ps_r__hom_moc_resolution;

// MOC uses NDC x/y (positive y up) and linear clip W for rectangle queries.
// A single writer prepares each view. All queries after publication are read-only.
class HOMBuffer
{
    using MOC = MaskedOcclusionCulling;
    MOC* moc = nullptr;
    Fmatrix transform;
    float projection_a = 0.f, projection_b = 0.f;
    float near_w = 0.f;
    float pad_x = 0.f, pad_y = 0.f;
    u32 width = 0, height = 0;
    bool populated = false;
    xr_vector<Fvector4> vertices;
    xr_vector<u32> indices;

    static float min_lane(__m128 v)
    {
        v = _mm_min_ps(v, _mm_movehl_ps(v, v));
        return _mm_cvtss_f32(_mm_min_ss(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1))));
    }

    static float max_lane(__m128 v)
    {
        v = _mm_max_ps(v, _mm_movehl_ps(v, v));
        return _mm_cvtss_f32(_mm_max_ss(v, _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1))));
    }

public:
    HOMBuffer() = default;
    HOMBuffer(const HOMBuffer&) = delete;
    HOMBuffer& operator=(const HOMBuffer&) = delete;
    ~HOMBuffer()
    {
        release();
    }

    void release()
    {
        if (moc)
            MOC::Destroy(moc);
        moc = nullptr;
        vertices.clear_and_free();
        indices.clear_and_free();
        populated = false;
        width = height = 0;
    }

    bool begin(const Fmatrix& matrix)
    {
        populated = false;
        vertices.clear_not_free();
        transform = matrix;
        // For the engine's perspective cameras, clip Z = A * clip W + B.
        // Derive both from the same view snapshot used to gather this queue.
        const auto& m = transform;
        const float length_sq = m._14 * m._14 + m._24 * m._24 + m._34 * m._34;
        if (!(length_sq > EPS_S))
            return false;
        projection_a = (m._13 * m._14 + m._23 * m._24 + m._33 * m._34) / length_sq;
        projection_b = m._43 - projection_a * m._44;
        if (!(projection_a > 0.f && projection_b < 0.f))
            return false;
        near_w = -projection_b / projection_a;

        if (!moc)
            moc = MOC::Create(MOC::AVX2);
        // Keep both dimensions aligned to whole tiles for every SIMD variant.
        const u32 requested = u32(std::clamp(ps_r__hom_moc_resolution, 128, 1024) + 64) / 128 * 128;
        if (width != requested)
        {
            width = requested;
            height = width * 9 / 16;
            pad_x = 2.f / width;
            pad_y = 2.f / height;
            moc->SetResolution(width, height);
        }
        moc->SetNearClipPlane(near_w);
        moc->ClearBuffer();
        return true;
    }

    // Pair only mutual longest edges. This preserves a wall's diagonal but
    // prevents chains of thin triangles from sealing a corner or a slit.
    static u32 diagonal(const Fvector& a, const Fvector& b, const Fvector& c)
    {
        const float ab = a.distance_to_sqr(b);
        const float bc = b.distance_to_sqr(c);
        const float ca = c.distance_to_sqr(a);
        if (ab >= bc && ab >= ca)
            return 0;
        return bc >= ca ? 1 : 2;
    }

    // The shared bit identifies the diagonal of a pair submitted together.
    // Inset the remaining edges so narrow openings stay visible.
    void add(const Fvector& a, const Fvector& b, const Fvector& c, u32 shared)
    {
        const auto project = [&](const Fvector& p)
        {
            Fvector4 clip;
            transform.transform(clip, Fvector4{p.x, p.y, p.z, 1.f});
            return clip;
        };
        Fvector4 p[] = {project(a), project(b), project(c)};

        // In homogeneous XYW an edge is a line L = p0 x p1. Evaluating
        // it at the opposite vertex gives the same determinant D for all
        // three edges. A barycentric inset of margin * max(W) / |D|
        // keeps the projected edge at least half a pixel inside the mesh,
        // including when the triangle crosses the near plane.
        const float max_w = std::max(p[0].w, std::max(p[1].w, p[2].w));
        if (max_w <= near_w)
            return;
        float weights[3];
        float det = 0.f;
        for (u32 i = 0; i < 3; ++i)
        {
            const auto& u = p[i];
            const auto& v = p[(i + 1) % 3];
            const float nx = u.y * v.w - u.w * v.y;
            const float ny = u.w * v.x - u.x * v.w;
            if (!i)
                det = _abs(nx * p[2].x + ny * p[2].y + (u.x * v.y - u.y * v.x) * p[2].w);
            weights[(i + 2) % 3] = (shared & (1u << i)) ? 0.f : _abs(nx) * pad_x + _abs(ny) * pad_y;
        }
        if (!(det > EPS_S))
            return;
        const float scale = 0.51f * max_w / det;
        const float remaining = 1.f - scale * (weights[0] + weights[1] + weights[2]);
        if (!(remaining > 0.f))
            return;
        __m128 offset = _mm_setzero_ps();
        for (u32 i = 0; i < 3; ++i)
            offset = _mm_add_ps(offset, _mm_mul_ps(_mm_loadu_ps(&p[i].x), _mm_set1_ps(weights[i] * scale)));
        for (auto& vertex : p)
            _mm_storeu_ps(&vertex.x, _mm_add_ps(offset, _mm_mul_ps(_mm_loadu_ps(&vertex.x), _mm_set1_ps(remaining))));

        for (const auto& vertex : p)
            vertices.push_back(vertex);
    }

    u32 render(MOC::BackfaceWinding winding)
    {
        if (vertices.empty())
            return 0;
        // The sequential index buffer is immutable after reaching its high-water mark.
        const u32 size = u32(vertices.size());
        if (indices.size() < size)
        {
            const u32 start = u32(indices.size());
            indices.resize(size);
            for (u32 i = start; i < size; ++i)
                indices[i] = i;
        }
        static_assert(sizeof(Fvector4) == 4 * sizeof(float));
        moc->RenderTriangles(&vertices.front().x, indices.data(), int(size / 3), nullptr, winding);
        populated = true;
        return size / 3;
    }

    bool hidden_rect(float left, float bottom, float right, float top, float nearest) const
    {
        // Leave ambiguous bounds visible. Expand one sample in each direction
        // and bias depth towards the viewer to protect touching surfaces.
        if (!populated || !(nearest > near_w + 0.1f && left <= right && bottom <= top &&
                            left < 1.f && right > -1.f && bottom < 1.f && top > -1.f))
            return false;
        return moc->TestRect(std::max(-1.f, left - pad_x), std::max(-1.f, bottom - pad_y),
                             std::min(1.f, right + pad_x), std::min(1.f, top + pad_y),
                             nearest - 0.1f) == MOC::OCCLUDED;
    }

    // Use the clipped portal itself. Its world-space box can extend far
    // outside the actual opening when the wall is oblique to the camera.
    template <class Polygon>
    bool hidden_polygon(const Polygon& points) const
    {
        if (!populated || points.empty())
            return false;
        float left = FLT_MAX, bottom = FLT_MAX, nearest = FLT_MAX;
        float right = -FLT_MAX, top = -FLT_MAX;
        for (const auto& point : points)
        {
            Fvector4 p;
            transform.transform(p, Fvector4{point.x, point.y, point.z, 1.f});
            if (!(p.w > near_w + 0.1f))
                return false;
            nearest = std::min(nearest, p.w);
            const float x = p.x / p.w, y = p.y / p.w;
            left = std::min(left, x);
            right = std::max(right, x);
            bottom = std::min(bottom, y);
            top = std::max(top, y);
        }
        return hidden_rect(left, bottom, right, top, nearest);
    }

    bool hidden_screen(const Fbox2& box, float depth) const
    {
        if (!populated || !(depth > 0.f && depth < 1.f && depth < projection_a))
            return false;
        return hidden_rect(2.f * box.min.x - 1.f, 1.f - 2.f * box.max.y,
                           2.f * box.max.x - 1.f, 1.f - 2.f * box.min.y, projection_b / (depth - projection_a));
    }

    bool hidden(const Fbox& box) const
    {
        if (!populated)
            return false;

        // Four XY corner combinations shared between the two Z faces.
        const auto& m = transform;
        const __m128 x = _mm_setr_ps(box.min.x, box.max.x, box.min.x, box.max.x);
        const __m128 y = _mm_setr_ps(box.min.y, box.min.y, box.max.y, box.max.y);
        const auto xy = [=](float a, float b)
        {
            return _mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(a)), _mm_mul_ps(y, _mm_set1_ps(b)));
        };
        const auto face = [](__m128 base, float z, float scale, float offset)
        {
            return _mm_add_ps(base, _mm_set1_ps(z * scale + offset));
        };
        const __m128 w = xy(m._14, m._24);
        const __m128 w0 = face(w, box.min.z, m._34, m._44);
        const __m128 w1 = face(w, box.max.z, m._34, m._44);
        const float nearest = min_lane(_mm_min_ps(w0, w1));
        if (!(nearest > near_w + 0.1f))
            return false;
        const __m128 inv0 = _mm_div_ps(_mm_set1_ps(1.f), w0);
        const __m128 inv1 = _mm_div_ps(_mm_set1_ps(1.f), w1);
        const __m128 px = xy(m._11, m._21);
        const __m128 py = xy(m._12, m._22);
        const __m128 x0 = _mm_mul_ps(face(px, box.min.z, m._31, m._41), inv0);
        const __m128 x1 = _mm_mul_ps(face(px, box.max.z, m._31, m._41), inv1);
        const __m128 y0 = _mm_mul_ps(face(py, box.min.z, m._32, m._42), inv0);
        const __m128 y1 = _mm_mul_ps(face(py, box.max.z, m._32, m._42), inv1);
        return hidden_rect(min_lane(_mm_min_ps(x0, x1)), min_lane(_mm_min_ps(y0, y1)),
                           max_lane(_mm_max_ps(x0, x1)), max_lane(_mm_max_ps(y0, y1)), nearest);
    }

    float coverage() const
    {
        return populated ? 100.f * moc->GetCoveredPixelCount() / float(width * height) : 0.f;
    }

    // Only the debug overlay expands the masked depth buffer.
    void depth_image(xr_vector<float>& pixels, u32& w, u32& h) const
    {
        if (!populated)
        {
            w = h = 0;
            return;
        }
        w = width;
        h = height;
        pixels.resize(w * h);
        moc->ComputePixelDepthBuffer(pixels.data(), false);
    }
};
