#pragma once

#include <intrin.h>
#include <limits>

namespace spatial_octants
{
    // Bit 0 selects positive X, bit 1 positive Y, bit 2 positive Z.
    inline unsigned pop(unsigned& bits)
    {
        unsigned long index;
        _BitScanForward(&index, bits);
        bits &= bits - 1;
        return index;
    }

    // Each child has a loose bounding box of twice its radius.
    inline unsigned box_axis(float c, float half, float lo, float hi, unsigned positive)
    {
        const float reach = half + half;
        const float a = c - half, b = c + half;
        unsigned bits = 0xff;
        if (a + reach < lo || a - reach > hi)
            bits &= positive;
        if (b + reach < lo || b - reach > hi)
            bits &= ~positive;
        return bits;
    }

    struct Interval
    {
        __m128 enter, leave;
    };

    // Four slab endpoints: lower sides of two boxes, then their upper sides.
    // Filter 0 * infinity as in isect_sse for rays parallel to a box face.
    inline Interval slabs(__m128 sides, __m128 origin, __m128 inverse)
    {
        const __m128 t = _mm_mul_ps(_mm_sub_ps(sides, origin), inverse);
        const __m128 inf = _mm_set1_ps(std::numeric_limits<float>::infinity());
        const __m128 hi = _mm_min_ps(t, inf);
        const __m128 lo = _mm_max_ps(t, _mm_sub_ps(_mm_setzero_ps(), inf));
        return {_mm_min_ps(lo, _mm_movehl_ps(lo, lo)), _mm_max_ps(hi, _mm_movehl_ps(hi, hi))};
    }

    inline Interval axis(float center, float half, float origin, float inverse)
    {
        const float a = center - half, b = center + half, r = half + half;
        return slabs(_mm_setr_ps(a - r, b - r, a + r, b + r), _mm_set1_ps(origin), _mm_set1_ps(inverse));
    }

    inline unsigned hits(__m128 enter, __m128 leave)
    {
        return _mm_movemask_ps(_mm_and_ps(_mm_cmpge_ps(leave, _mm_setzero_ps()), _mm_cmpge_ps(leave, enter)));
    }

    template <class Vector>
    inline unsigned ray_children(const Vector& center, float half, const Vector& origin, const Vector& inverse,
        float* distances)
    {
        const auto x = axis(center.x, half, origin.x, inverse.x);
        const auto y = axis(center.y, half, origin.y, inverse.y);
        const auto z = axis(center.z, half, origin.z, inverse.z);
        const __m128 enter = _mm_max_ps(_mm_movelh_ps(x.enter, x.enter), _mm_unpacklo_ps(y.enter, y.enter));
        const __m128 leave = _mm_min_ps(_mm_movelh_ps(x.leave, x.leave), _mm_unpacklo_ps(y.leave, y.leave));
        const __m128 near0 = _mm_max_ps(enter, _mm_shuffle_ps(z.enter, z.enter, 0));
        const __m128 near1 = _mm_max_ps(enter, _mm_shuffle_ps(z.enter, z.enter, 0x55));
        _mm_storeu_ps(distances, near0);
        _mm_storeu_ps(distances + 4, near1);
        return hits(near0, _mm_min_ps(leave, _mm_shuffle_ps(z.leave, z.leave, 0))) |
            (hits(near1, _mm_min_ps(leave, _mm_shuffle_ps(z.leave, z.leave, 0x55))) << 4);
    }

    // Test four frustum planes together. Reuse each axis product across four siblings.
    struct Planes
    {
        __m128 x, y, z, d;

        template <class Plane>
        void load(const Plane* p, unsigned count)
        {
            const auto& a = p[0];
            const auto& b = p[count > 1 ? 1 : 0];
            const auto& c = p[count > 2 ? 2 : 0];
            const auto& e = p[count > 3 ? 3 : 0];
            x = _mm_setr_ps(a.n.x, b.n.x, c.n.x, e.n.x);
            y = _mm_setr_ps(a.n.y, b.n.y, c.n.y, e.n.y);
            z = _mm_setr_ps(a.n.z, b.n.z, c.n.z, e.n.z);
            d = _mm_setr_ps(a.d, b.d, c.d, e.d);
        }

        __m128 classify(__m128 a, __m128 b, __m128 c) const
        {
            return _mm_add_ps(_mm_add_ps(_mm_add_ps(a, b), c), d);
        }

        template <class Vector>
        unsigned outside(const Vector& center, float radius) const
        {
            const __m128 dist = classify(_mm_mul_ps(x, _mm_set1_ps(center.x)), _mm_mul_ps(y, _mm_set1_ps(center.y)),
                _mm_mul_ps(z, _mm_set1_ps(center.z)));
            return _mm_movemask_ps(_mm_cmpgt_ps(dist, _mm_set1_ps(radius)));
        }

        struct Products
        {
            __m128 low, high;
            Products(__m128 normal, float center, float reach)
            {
                const __m128 a = _mm_mul_ps(normal, _mm_set1_ps(center - reach));
                const __m128 b = _mm_mul_ps(normal, _mm_set1_ps(center + reach));
                low = _mm_min_ps(a, b);
                high = _mm_max_ps(a, b);
            }
        };

        template <class Vector>
        unsigned children(const Vector& center, float half, unsigned occupied, unsigned shift,
            unsigned active, unsigned* masks) const
        {
            const float r = half + half;
            const Products px[] = {{x, center.x - half, r}, {x, center.x + half, r}};
            const Products py[] = {{y, center.y - half, r}, {y, center.y + half, r}};
            const Products pz[] = {{z, center.z - half, r}, {z, center.z + half, r}};
            unsigned visible = occupied;
            while (occupied)
            {
                const unsigned i = pop(occupied);
                const auto& a = px[i & 1];
                const auto& b = py[(i >> 1) & 1];
                const auto& c = pz[i >> 2];
                const auto nearest = classify(a.low, b.low, c.low);
                if (_mm_movemask_ps(_mm_cmpgt_ps(nearest, _mm_setzero_ps())) & active)
                    visible &= ~(1u << i);
                else
                {
                    const auto farthest = classify(a.high, b.high, c.high);
                    masks[i] &= ~(unsigned(_mm_movemask_ps(_mm_cmple_ps(farthest, _mm_setzero_ps()))) << shift);
                }
            }
            return visible;
        }
    };
}
