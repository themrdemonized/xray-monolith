#include "stdafx.h"
#pragma hdrstop

#include "xrCDB.h"
#include "packed_tree.h"
#include "frustum.h"

using namespace CDB;
using namespace Opcode;

class _MM_ALIGN16 cform_frustum_collider
{
public:
    COLLIDER* dest;
    TRI* tris;
    Fvector* verts;

    const CFrustum* F;

    Fvector mM[2];

    sPoly Src, Dst;

    bool bClass3 = false;

    bool bFirst = false;

    cform_frustum_collider(bool bClass, bool bFrst)

        : bClass3(bClass), bFirst(bFrst)
    {
    }

    IC void _init(COLLIDER* CL, Fvector* V, TRI* T, const CFrustum* _F)
    {
        dest = CL;
        tris = T;
        verts = V;
        F = _F;
    }

    IC void SetByVerts(Fvector* Val, DWORD prim)
    {
        Val[0] = verts[tris[prim].verts[0]];
        Val[1] = verts[tris[prim].verts[1]];
        Val[2] = verts[tris[prim].verts[2]];
    }

    IC EFC_Visible Box(const Fvector& C, const Fvector& E, u32& mask)
    {
        mM[0].sub(C, E);
        mM[1].add(C, E);
        return F->testAABB(&mM[0].x, mask);
    }

    void Prim(DWORD InPrim)
    {
        if (bClass3)
        {
            Src.resize(3);
            SetByVerts(Src.begin(), InPrim);
            if (F->ClipPoly(Src, Dst))
            {
                RESULT& R = dest->r_add();
                R.id = InPrim;
                R.verts[0] = verts[tris[InPrim].verts[0]];
                R.verts[1] = verts[tris[InPrim].verts[1]];
                R.verts[2] = verts[tris[InPrim].verts[2]];
                R.dummy = tris[InPrim].dummy;
            }
        }
        else
        {
            RESULT& R = dest->r_add();
            R.id = InPrim;
            R.verts[0] = verts[tris[InPrim].verts[0]];
            R.verts[1] = verts[tris[InPrim].verts[1]];
            R.verts[2] = verts[tris[InPrim].verts[2]];
            R.dummy = tris[InPrim].dummy;
        }
    }
};

void COLLIDER::frustum_query(const MODEL* m_def, const CFrustum& F)
{
    PROF_EVENT("COLLIDER::frustum_query", PROF_CAT(Physics))
    if (!m_def)
        return;
    const_cast<MODEL*>(m_def)->syncronize();

    r_clear();

    cform_frustum_collider BC(!!(frustum_mode & OPT_FULL_TEST), !!(frustum_mode & OPT_ONLYFIRST));
    BC._init(this, m_def->verts, m_def->tris, &F);
    if (m_def->tree)
        m_def->tree->query(F.getMask(),
            [&](const Fvector& c, const Fvector& e, u32& mask) { return BC.Box(c, e, mask) != fcvNone; },
            [&](u32 id)
            {
                BC.Prim(id);
                return BC.bFirst && r_count();
            });
}
