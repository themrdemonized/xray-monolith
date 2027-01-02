#include "stdafx.h"
#pragma hdrstop

#include "xrCDB.h"
#include "packed_tree.h"
#include "sse_intersect.h"
#include "spatial_octants.h"

using namespace CDB;

namespace
{
    // One lane per triangle. Duplicate the low lanes so unused lanes never divide by zero.
    struct Pair3
    {
        __m128 x, y, z;

        static Pair3 broadcast(const Fvector& v)
        {
            return {_mm_set1_ps(v.x), _mm_set1_ps(v.y), _mm_set1_ps(v.z)};
        }

        static Pair3 load(const Fvector& a, const Fvector& b)
        {
            return {_mm_setr_ps(a.x, b.x, a.x, b.x), _mm_setr_ps(a.y, b.y, a.y, b.y), _mm_setr_ps(a.z, b.z, a.z, b.z)};
        }

        Pair3 operator-(const Pair3& v) const
        {
            return {_mm_sub_ps(x, v.x), _mm_sub_ps(y, v.y), _mm_sub_ps(z, v.z)};
        }

        Pair3 cross(const Pair3& v) const
        {
            return {_mm_sub_ps(_mm_mul_ps(y, v.z), _mm_mul_ps(z, v.y)),
                _mm_sub_ps(_mm_mul_ps(z, v.x), _mm_mul_ps(x, v.z)),
                _mm_sub_ps(_mm_mul_ps(x, v.y), _mm_mul_ps(y, v.x))};
        }

        __m128 dot(const Pair3& v) const
        {
            return _mm_add_ps(_mm_add_ps(_mm_mul_ps(x, v.x), _mm_mul_ps(y, v.y)), _mm_mul_ps(z, v.z));
        }
    };

    struct Intersection
    {
        float range[4], u[4], v[4];
    };

    template <bool Cull>
    unsigned intersect(const PackedTree::Triangle* t, unsigned count, const Fvector* verts,
        const Pair3& origin, const Pair3& direction, Intersection& result)
    {
        const auto corner = [&](unsigned i)
        {
            return Pair3::load(verts[t[0].verts[i]], verts[t[count - 1].verts[i]]);
        };
        const Pair3 p = corner(0);
        const Pair3 edge1 = corner(1) - p;
        const Pair3 edge2 = corner(2) - p;
        const Pair3 cross = direction.cross(edge2);
        const __m128 det = edge1.dot(cross);
        const __m128 zero = _mm_setzero_ps(), one = _mm_set1_ps(1.0f);
        __m128 reject = _mm_cmplt_ps(det, _mm_set1_ps(EPS));
        if (!Cull)
            reject = _mm_and_ps(reject, _mm_cmpgt_ps(det, _mm_set1_ps(-EPS)));

        const __m128 divisor = _mm_or_ps(_mm_and_ps(reject, one), _mm_andnot_ps(reject, det));
        const __m128 inv = _mm_div_ps(one, divisor);
        const Pair3 offset = origin - p;
        const Pair3 q = offset.cross(edge1);
        __m128 u = offset.dot(cross);
        __m128 v = direction.dot(q);
        if (!Cull)
        {
            u = _mm_mul_ps(u, inv);
            v = _mm_mul_ps(v, inv);
        }

        const __m128 limit = Cull ? det : one;
        reject = _mm_or_ps(reject, _mm_or_ps(_mm_cmplt_ps(u, zero), _mm_cmpgt_ps(u, limit)));
        reject = _mm_or_ps(reject, _mm_or_ps(_mm_cmplt_ps(v, zero), _mm_cmpgt_ps(_mm_add_ps(u, v), limit)));
        const unsigned mask = ~_mm_movemask_ps(reject) & ((1u << count) - 1);
        if (mask)
        {
            _mm_storeu_ps(result.range, _mm_mul_ps(edge2.dot(q), inv));
            _mm_storeu_ps(result.u, Cull ? _mm_mul_ps(u, inv) : u);
            _mm_storeu_ps(result.v, Cull ? _mm_mul_ps(v, inv) : v);
        }
        return mask;
    }

    spatial_octants::Interval slab(const float* axis, __m128 origin, __m128 inverse)
    {
        const __m128 packed = _mm_load_ps(axis);
        const __m128 extents = _mm_xor_ps(_mm_movehl_ps(packed, packed), _mm_setr_ps(-0.f, -0.f, 0.f, 0.f));
        const __m128 sides = _mm_add_ps(_mm_movelh_ps(packed, packed), extents);
        return spatial_octants::slabs(sides, origin, inverse);
    }

    template <bool Cull>
    void trace(COLLIDER& dest, const PackedTree& tree, const Fvector* verts, const TRI* tris,
        const ray_t& ray, float range, u32 mode)
    {
        const bool first = (mode & OPT_ONLYFIRST) != 0;
        const bool nearest = (mode & OPT_ONLYNEAREST) != 0;
        const Pair3 origin = Pair3::broadcast(ray.pos);
        const Pair3 direction = Pair3::broadcast(ray.fwd_dir);
        const Pair3 inverse = Pair3::broadcast(ray.inv_dir);
        const auto children = [&](const PackedTree::Fork& fork, float, float* next)
        {
            const auto x = slab(fork.axis[0], origin.x, inverse.x);
            const auto y = slab(fork.axis[1], origin.y, inverse.y);
            const auto z = slab(fork.axis[2], origin.z, inverse.z);
            const __m128 enter = _mm_max_ps(_mm_max_ps(x.enter, y.enter), z.enter);
            const __m128 leave = _mm_min_ps(_mm_min_ps(x.leave, y.leave), z.leave);
            const unsigned inRange = _mm_movemask_ps(_mm_cmple_ps(enter, _mm_set1_ps(range)));
            next[0] = _mm_cvtss_f32(enter);
            next[1] = _mm_cvtss_f32(_mm_shuffle_ps(enter, enter, 0x55));
            return spatial_octants::hits(enter, leave) & inRange & 3;
        };

        // Defer material and vertex copies until the final nearest hit is known.
        const PackedTree::Triangle* best = nullptr;
        float bestU = 0, bestV = 0;
        const auto emit = [&](const PackedTree::Triangle& t, float distance, float u, float v)
        {
            RESULT& result = dest.r_add();
            result.id = t.id;
            result.range = distance;
            result.u = u;
            result.v = v;
            for (unsigned i = 0; i < 3; ++i)
                result.verts[i] = verts[t.verts[i]];
            result.dummy = tris[t.id].dummy;
        };
        const auto leaf = [&](const PackedTree::Triangle* t, unsigned count)
        {
            Intersection result;
            unsigned hits = intersect<Cull>(t, count, verts, origin, direction, result);
            while (hits)
            {
                const unsigned i = spatial_octants::pop(hits);
                const float distance = result.range[i];
                if (distance <= 0 || distance > range || (best && distance >= range))
                    continue;
                if (nearest)
                {
                    best = t + i;
                    range = distance;
                    bestU = result.u[i];
                    bestV = result.v[i];
                }
                else
                    emit(t[i], distance, result.u[i], result.v[i]);
                if (first)
                    return true;
            }
            return false;
        };

        tree.walk(0.f, children, leaf, [&](float entry) { return entry > range; });
        if (best)
            emit(*best, range, bestU, bestV);
    }
}

void COLLIDER::ray_query(const MODEL* m_def, const Fvector& r_start, const Fvector& r_dir, float r_range)
{
    PROF_EVENT("COLLIDER::ray_query", PROF_CAT(Physics));
    if (!m_def)
        return;

    if (!_finite(r_start.x) || !_finite(r_start.y) || !_finite(r_start.z))
    {
        VERIFY("![COLLIDER::ray_query] r_start has NaN members, abort ray_query");
        return;
    }

    const_cast<MODEL*>(m_def)->syncronize();
    r_clear();
    if (!m_def->tree)
        return;
    const auto& tree = *m_def->tree;
    ray_t ray;
    ray.pos.set(r_start);
    ray.inv_dir.set(1.f, 1.f, 1.f).div(r_dir);
    ray.fwd_dir.set(r_dir);
    float entry;
    if (!_box_sse(ray, tree.center, tree.extent, entry) || entry > r_range)
        return;
    if (ray_mode & OPT_CULL)
        trace<true>(*this, tree, m_def->verts, m_def->tris, ray, r_range, ray_mode);
    else
        trace<false>(*this, tree, m_def->verts, m_def->tris, ray, r_range, ray_mode);
}
