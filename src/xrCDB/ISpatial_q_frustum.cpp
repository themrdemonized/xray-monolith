#include "stdafx.h"
#include "ISpatial.h"
#include "frustum.h"

#include "spatial_octants.h"

extern Fvector c_spatial_offset[8];

class _MM_ALIGN16 spatial_frustum_walker
{
public:
    u32 mask;
    const CFrustum* F;
    spatial_octants::Planes groups[(FRUSTUM_MAXPLANES + 3) / 4];
    ISpatial_DB* space;
    Fbox BB;

public:
    spatial_frustum_walker(ISpatial_DB* _space, u32 _mask, const CFrustum* _F)
    {
        mask = _mask;
        F = _F;
        for (int i = 0; i < F->p_count; i += 4)
            groups[i / 4].load(F->planes + i, F->p_count - i);
        space = _space;
    }

    void walk(xr_vector<ISpatialShared>& R, ISpatial_NODE* N, Fvector& n_C, float n_R, u32 fmask)
    {
        // box
        float n_vR = 2 * n_R;
        BB.set(n_C.x - n_vR, n_C.y - n_vR, n_C.z - n_vR, n_C.x + n_vR, n_C.y + n_vR, n_C.z + n_vR);

        if (fcvNone == F->testAABB(BB.data(), fmask))
            return;

        visit(R, N, n_C, n_R, fmask);
    }

    bool outside(const Fsphere& sphere, u32 planes) const
    {
        for (unsigned i = 0; planes; ++i, planes >>= 4)
            if ((planes & 15) && (groups[i].outside(sphere.P, sphere.R) & planes))
                return true;
        return false;
    }

    void visit(xr_vector<ISpatialShared>& R, ISpatial_NODE* N, Fvector& n_C, float n_R, u32 fmask)
    {
        // test items
        for (const ISpatialShared& S : N->items)
        {
            if (!S.get())
                continue;
            if (0 == (S->spatial.type & mask))
                continue;

            if (outside(S->spatial.sphere, fmask))
                continue;

            R.push_back(S);
        }

        unsigned left = N->child_mask;
        if (!left)
            return;
        const float c_R = n_R * 0.5f;
        unsigned masks[8];
        if (fmask)
        {
            std::fill_n(masks, 8, fmask);
            for (unsigned shift = 0; left && (fmask >> shift); shift += 4)
            {
                const unsigned active = (fmask >> shift) & 15;
                if (active)
                    left = groups[shift / 4].children(n_C, c_R, left, shift, active, masks);
            }
        }
        while (left)
        {
            const unsigned octant = spatial_octants::pop(left);
            Fvector c_C;
            c_C.mad(n_C, c_spatial_offset[octant], c_R);
            visit(R, N->children[octant], c_C, c_R, fmask ? masks[octant] : 0);
        }
    }
};

void ISpatial_DB::q_frustum(xr_vector<ISpatialShared>& R, u32 _o, u32 _mask, const CFrustum& _frustum)
{
    PROF_EVENT("ISpatial_DB::q_frustum", PROF_CAT(Visibility));
    xrSRWLockGuard guard(&db_lock, true);
    if (!m_root)
        return;

    R.clear();
    spatial_frustum_walker W(this, _mask, &_frustum);
    W.walk(R, m_root, m_center, m_bounds, _frustum.getMask());
}
