#include "stdafx.h"
#pragma hdrstop

#include "DetailManager.h"
#include "cl_intersect.h"

#ifdef _EDITOR
#include "scene.h"
#include "sceneobject.h"
#include "../utils/ETools/ETools.h"
#endif

//--------------------------------------------------- Decompression
IC float Interpolate(float* base, u32 x, u32 y, u32 size)
{
    float f = float(size);
    float fx = float(x) / f;
    float ifx = 1.f - fx;
    float fy = float(y) / f;
    float ify = 1.f - fy;

    float c01 = base[0] * ifx + base[1] * fx;
    float c23 = base[2] * ifx + base[3] * fx;

    float c02 = base[0] * ify + base[2] * fy;
    float c13 = base[1] * ify + base[3] * fy;

    float cx = ify * c01 + fy * c23;
    float cy = ifx * c02 + fx * c13;
    return (cx + cy) / 2;
}

IC bool InterpolateAndDither(float* alpha255, u32 x, u32 y, u32 sx, u32 sy, u32 size, int dither[16][16])
{
    clamp(x, (u32)0, size - 1);
    clamp(y, (u32)0, size - 1);
    int c = iFloor(Interpolate(alpha255, x, y, size) + .5f);
    clamp(c, 0, 255);

    u32 row = (y + sy) % 16;
    u32 col = (x + sx) % 16;
    return c > dither[col][row];
}

#ifndef _EDITOR
#ifdef DEBUG
//#include "../../Include/xrRender/DebugRender.h"
#include "dxDebugRender.h"
static void draw_obb(const Fmatrix& matrix, const u32& color)
{
    Fvector aabb[8];
    matrix.transform_tiny(aabb[0], Fvector().set(-1, -1, -1)); // 0
    matrix.transform_tiny(aabb[1], Fvector().set(-1, +1, -1)); // 1
    matrix.transform_tiny(aabb[2], Fvector().set(+1, +1, -1)); // 2
    matrix.transform_tiny(aabb[3], Fvector().set(+1, -1, -1)); // 3
    matrix.transform_tiny(aabb[4], Fvector().set(-1, -1, +1)); // 4
    matrix.transform_tiny(aabb[5], Fvector().set(-1, +1, +1)); // 5
    matrix.transform_tiny(aabb[6], Fvector().set(+1, +1, +1)); // 6
    matrix.transform_tiny(aabb[7], Fvector().set(+1, -1, +1)); // 7

    u16 aabb_id[12 * 2] = {
        0, 1, 1, 2, 2, 3, 3, 0, 4, 5, 5, 6, 6, 7, 7, 4, 1, 5, 2, 6, 3, 7, 0, 4};

    rdebug_render->add_lines(aabb, sizeof(aabb) / sizeof(Fvector), &aabb_id[0], sizeof(aabb_id) / (2 * sizeof(u16)), color);
}

bool det_render_debug = false;
#endif
#endif

#include "../../xrEngine/gamemtllib.h"

static inline u32 hash2(u32 x, u32 y)
{
    u64 a = ((u64)x << 32) | (u64)y;
    u64 r = 9199940308585234877ull * a + 9199940308585234877ull;
    return (u32)(r >> 32);
}

//#define		DBG_SWITCHOFF_RANDOMIZE
void CDetailManager::cache_Decompress(Slot* S)
{
    VERIFY(S);
    Slot& D = *S;
    D.type = stReady;
    if (D.empty)
        return;

    DetailSlot& DS = QueryDB(D.sx, D.sz);

    // Select polygons
    Fvector bC, bD;
    D.vis.box.get_CD(bC, bD);

#ifdef _EDITOR
    ETOOLS::box_options(CDB::OPT_FULL_TEST);
    // Select polygons
    SBoxPickInfoVec pinf;
    Scene->BoxPickObjects(D.vis.box, pinf, GetSnapList());
    u32 triCount = pinf.size();
#else
    xrc.box_options(CDB::OPT_FULL_TEST);
    xrc.box_query(g_pGameLevel->ObjectSpace.GetStaticModel(), bC, bD);
    u32 triCount = xrc.r_count();
    CDB::TRI* tris = g_pGameLevel->ObjectSpace.GetStaticTris();
    Fvector* verts = g_pGameLevel->ObjectSpace.GetStaticVerts();
#endif

    if (triCount == 0)
    {
        D.empty = true;
        return;
    }

    // Build shading table
    float alpha255[dm_obj_in_slot][4];
    for (int i = 0; i < dm_obj_in_slot; i++)
    {
        alpha255[i][0] = 255.f * float(DS.palette[i].a0) / 15.f;
        alpha255[i][1] = 255.f * float(DS.palette[i].a1) / 15.f;
        alpha255[i][2] = 255.f * float(DS.palette[i].a2) / 15.f;
        alpha255[i][3] = 255.f * float(DS.palette[i].a3) / 15.f;
    }

    // Prepare to selection
    float density = ps_r__Detail_density;
    float jitter = density / 1.7f;
    u32 d_size = iCeil(dm_slot_size / density);
    svector<int, dm_obj_in_slot> selected;

    u32 p_rnd = hash2((u32)D.sx, (u32)D.sz);
    CRandom r_selection(0x12071980 ^ p_rnd);
    CRandom r_jitter(0x12071980 ^ p_rnd);
    CRandom r_yaw(0x12071980 ^ p_rnd);
    CRandom r_scale(0x12071980 ^ p_rnd);

    // Prepare to actual-bounds-calculations
    Fbox Bounds;
    Bounds.invalidate();

    // Decompressing itself
    for (u32 z = 0; z <= d_size; z++)
    {
        for (u32 x = 0; x <= d_size; x++)
        {
            // shift
#ifndef DBG_SWITCHOFF_RANDOMIZE
            u32 shift_x = r_jitter.randI(16);
            u32 shift_z = r_jitter.randI(16);
#else
            u32 shift_x = 8;
            u32 shift_z = 8;
#endif
            // Iterpolate and dither palette
            selected.clear();

#ifndef DBG_SWITCHOFF_RANDOMIZE
            if ((DS.id0 != DetailSlot::ID_Empty) && InterpolateAndDither(
                                                        alpha255[0], x, z, shift_x, shift_z, d_size, dither))
                selected.push_back(0);
            if ((DS.id1 != DetailSlot::ID_Empty) && InterpolateAndDither(
                                                        alpha255[1], x, z, shift_x, shift_z, d_size, dither))
                selected.push_back(1);
            if ((DS.id2 != DetailSlot::ID_Empty) && InterpolateAndDither(
                                                        alpha255[2], x, z, shift_x, shift_z, d_size, dither))
                selected.push_back(2);
            if ((DS.id3 != DetailSlot::ID_Empty) && InterpolateAndDither(
                                                        alpha255[3], x, z, shift_x, shift_z, d_size, dither))
                selected.push_back(3);
#else
            if ((DS.id0 != DetailSlot::ID_Empty))
                selected.push_back(0);
            if ((DS.id1 != DetailSlot::ID_Empty))
                selected.push_back(1);
            if ((DS.id2 != DetailSlot::ID_Empty))
                selected.push_back(2);
            if ((DS.id3 != DetailSlot::ID_Empty))
                selected.push_back(3);
#endif

            // Select
            if (selected.empty())
                continue;
#ifndef DBG_SWITCHOFF_RANDOMIZE
            u32 index;
            if (selected.size() == 1)
                index = selected[0];
            else
                index = selected[r_selection.randI(selected.size())];
#else
            u32 index = selected[0];
#endif

            CDetail* Dobj = objects[DS.r_id(index)];

            // Position (XZ)
            float rx = (float(x) / float(d_size)) * dm_slot_size + D.vis.box.min.x;
            float rz = (float(z) / float(d_size)) * dm_slot_size + D.vis.box.min.z;
            Fvector Item_P;

#ifndef DBG_SWITCHOFF_RANDOMIZE
            Item_P.set(rx + r_jitter.randFs(jitter), D.vis.box.max.y, rz + r_jitter.randFs(jitter));
#else
            Item_P.set(rx, D.vis.box.max.y, rz);
#endif

            // Position (Y)
            float y = D.vis.box.min.y - 5;
            Fvector dir;
            dir.set(0, -1, 0);
            Fvector3 terrain_normal;

            float r_u, r_v, r_range;
            bool no_push = false;
            for (u32 tid = 0; tid < triCount; tid++)
            {
#ifdef _EDITOR
                Fvector verts[3];
                SBoxPickInfo& I = pinf[tid];
                for (int k = 0; k < (int)I.inf.size(); k++)
                {
                    VERIFY(I.s_obj);
                    RDEVICE.Statistic->TEST0.Begin();
                    I.e_obj->GetFaceWorld(I.s_obj->_Transform(), I.e_mesh, I.inf[k].id, verts);
                    RDEVICE.Statistic->TEST0.End();
                    if (CDB::TestRayTri(Item_P, dir, verts, r_u, r_v, r_range, TRUE))
                    {
                        if (r_range >= 0)
                        {
                            float y_test = Item_P.y - r_range;
                            if (y_test > y)
                                y = y_test;
                        }
                    }
                }
#else
                CDB::TRI& T = tris[xrc.r_begin()[tid].id];
                SGameMtl* mtl = GMLib.GetMaterialByIdx(T.material);

                if (mtl->Flags.test(SGameMtl::flPassable))
                    continue;

                //Detect sector
                if (RImplementation.pOutdoorSector)
                {
                    CSector* sector = (CSector*)RImplementation.getSector(T.sector);
                    if (sector != RImplementation.pOutdoorSector)
                    {
                        no_push = true;
                        break;
                    }
                }

                Fvector Tv[3] = {verts[T.verts[0]], verts[T.verts[1]], verts[T.verts[2]]};
                if (CDB::TestRayTri(Item_P, dir, Tv, r_u, r_v, r_range, TRUE))
                {
                    if (r_range >= 0)
                    {
                        float y_test = Item_P.y - r_range;
                        if (y_test > y)
                            y = y_test;
                    }
                    terrain_normal.mknormal(Tv[0], Tv[1], Tv[2]);
                    break;
                }
#endif
            }

            // Slope Limit
            float DotP = terrain_normal.dotproduct(dir);
            if (DotP > -(1.0f - r_scale.randF(ps_ssfx_terrain_grass_slope * 0.8f, ps_ssfx_terrain_grass_slope)))
                continue;

            if (no_push)
                continue;
            if (y < D.vis.box.min.y)
                continue;
            Item_P.y = y;
            SlotItem* ItemP = poolSI.create();
            SlotItem& Item = *ItemP;
            Item.normal = terrain_normal; // Save terrain normal here to feed the grass shader later.

            // Angles and scale
#ifndef DBG_SWITCHOFF_RANDOMIZE
            Item.scale = r_scale.randF(Dobj->m_fMinScale * 0.5f, Dobj->m_fMaxScale * 0.9f);
#else
            Item.scale = (Dobj->m_fMinScale * 0.5f + Dobj->m_fMaxScale * 0.9f) / 2;
            //Item.scale	= 0.1f;
#endif
            Item.scale *= ps_current_detail_height;
            // X-Form BBox
            Fmatrix mScale, mXform;
            Fbox ItemBB;

            Fmatrix mRotY;
#ifndef DBG_SWITCHOFF_RANDOMIZE
            mRotY.rotateY(r_yaw.randF(0, PI_MUL_2));
#else
            mRotY.rotateY(0);
#endif

            // Terrain Alignment
            if (ps_ssfx_terrain_grass_align > 0)
            {
                // Current matrix
                Fmatrix CurrMatrix = mRotY;

                // Align to terrain
                mRotY.j.set(terrain_normal);
                Fvector::generate_orthonormal_basis(mRotY.j, mRotY.i, mRotY.k);

                // Apply random rotation from old matrix
                mRotY.mulB_43(CurrMatrix);
            }

            Item.pos = Item_P;
            mRotY.translate_over(Item_P);
            mScale.scale(Item.scale, Item.scale, Item.scale);
            mXform.mul_43(mRotY, mScale);
            ItemBB.xform(Dobj->bv_bb, mXform);
            Bounds.merge(ItemBB);

#ifndef _EDITOR
#ifdef DEBUG
            if (det_render_debug)
                draw_obb(mXform, color_rgba(255, 0, 0, 255)); //Fmatrix().mul_43( mXform, Fmatrix().scale(5,5,5) )
#endif
#endif

            Item.c_hemi = DS.r_qclr(DS.c_hemi, 15) + EPS;
            Item.c_hemi = DS.r_qclr(DS.c_dir, 15) > 0.07f ? Item.c_hemi : -Item.c_hemi;

            // Vis-sorting
#ifndef DBG_SWITCHOFF_RANDOMIZE
            if (Dobj->m_Flags.is(DO_NO_WAVING))
                Item.vis_ID = 0;
            else
            {
                static thread_local CRandom wave_rng;
                if (wave_rng.randI(0, 3) == 0)
                    Item.vis_ID = 2; // Second wave
                else
                    Item.vis_ID = 1; // First wave
            }
#else
            Item.vis_ID = 0;
#endif

            mRotY.getHPB(Item.hpb);

            // Save it
            D.G[index].items.push_back(ItemP);
        }
    }

    // Density, slope and material filters can reject every sample.
    if (!Bounds.is_valid())
    {
        D.empty = true;
        return;
    }

    // Update bounds to more tight and real ones
    D.vis.clear();
    D.vis.box.set(Bounds);
    D.vis.box.getsphere(D.vis.sphere.P, D.vis.sphere.R);
}
