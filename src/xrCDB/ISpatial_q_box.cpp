#include "stdafx.h"
#include "ISpatial.h"

#include "spatial_octants.h"

extern Fvector c_spatial_offset[8];

class _MM_ALIGN16 spatial_box_walker
{
public:
    u32 mask;
    Fvector center;
    Fvector size;
    Fbox box;
    ISpatial_DB* space;

    bool bFirst = false;

public:
    spatial_box_walker(ISpatial_DB* _space, u32 _mask, const Fvector& _center, const Fvector& _size)
    {
        mask = _mask;
        center = _center;
        size = _size;
        box.setb(center, size);
        space = _space;
    }

    void walk(xr_vector<ISpatialShared>& R, ISpatial_NODE* N, Fvector& n_C, float n_R)
    {
        // box
        float n_vR = 2 * n_R;
        Fbox BB;
        BB.set(n_C.x - n_vR, n_C.y - n_vR, n_C.z - n_vR, n_C.x + n_vR, n_C.y + n_vR, n_C.z + n_vR);
        if (!BB.intersect(box))
            return;

        visit(R, N, n_C, n_R);
    }

    void visit(xr_vector<ISpatialShared>& R, ISpatial_NODE* N, Fvector& n_C, float n_R)
    {
        // test items
        for (const ISpatialShared& S : N->items)
        {
            if (!S.get())
                continue;
            if (0 == (S->spatial.type & mask))
                continue;

            Fvector& sC = S->spatial.sphere.P;
            float sR = S->spatial.sphere.R;
            Fbox sB;
            sB.set(sC.x - sR, sC.y - sR, sC.z - sR, sC.x + sR, sC.y + sR, sC.z + sR);
            if (!sB.intersect(box))
                continue;

            R.push_back(S);
            if (bFirst)
                return;
        }

        unsigned left = N->child_mask;
        if (!left)
            return;
        const float c_R = n_R * 0.5f;
        left &= spatial_octants::box_axis(n_C.x, c_R, box.min.x, box.max.x, 0xaa);
        left &= spatial_octants::box_axis(n_C.y, c_R, box.min.y, box.max.y, 0xcc);
        left &= spatial_octants::box_axis(n_C.z, c_R, box.min.z, box.max.z, 0xf0);
        while (left)
        {
            const unsigned octant = spatial_octants::pop(left);
            Fvector c_C;
            c_C.mad(n_C, c_spatial_offset[octant], c_R);
            visit(R, N->children[octant], c_C, c_R);
            if (bFirst && !R.empty())
                return;
        }
    }
};

void ISpatial_DB::q_box(xr_vector<ISpatialShared>& R, u32 _o, u32 _mask, const Fvector& _center, const Fvector& _size)
{
    PROF_EVENT(PROF_CAT(Scene));
    xrSRWLockGuard guard(&db_lock, true);
    if (!m_root)
        return;

    R.clear();

    spatial_box_walker W(this, _mask, _center, _size);
    W.bFirst = !!(_o & O_ONLYFIRST);
    W.walk(R, m_root, m_center, m_bounds);
}

void ISpatial_DB::q_sphere(xr_vector<ISpatialShared>& R, u32 _o, u32 _mask, const Fvector& _center, const float _radius)
{
    Fvector _size = {_radius, _radius, _radius};
    q_box(R, _o, _mask, _center, _size);
}
