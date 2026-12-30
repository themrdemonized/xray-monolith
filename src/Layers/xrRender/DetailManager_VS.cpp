#include "stdafx.h"
#pragma hdrstop

#include "detailmanager.h"
#include "r__dsgraph_manager.h"

#ifdef _EDITOR
#include "igame_persistent.h"
#include "environment.h"
#else
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"
#endif

#include "../xrRenderDX10/dx10BufferUtils.h"

const int quant = 16384;
const int c_hdr = 10;

static D3DVERTEXELEMENT9 dwDecl[] =
    {
        {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},  // pos
        {0, 12, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}, // uv
        D3DDECL_END()};

#pragma pack(push, 1)
struct vertHW
{
    float x, y, z;
    short u, v, t, mid;
};
#pragma pack(pop)

struct InstanceData
{
    Fvector hpb;
    float scale;
    Fvector pos;
    float hemi;
};
static_assert(sizeof(InstanceData) == 32, "DX9 detail instances must occupy two float4 rows");

short QC(float v)
{
    int t = iFloor(v * float(quant));
    clamp(t, -32768, 32767);
    return short(t & 0xffff);
}

void CDetailManager::hw_Load()
{
    hw_Load_Geom();
    hw_Load_Shaders();
}

void CDetailManager::hw_Load_Geom()
{
    hw_BatchSize = 50;

#ifdef USE_DX11
    hw_BatchSize = 61;
#endif

    // Pre-process objects
    u32 dwVerts = 0;
    u32 dwIndices = 0;
    for (u32 o = 0; o < objects.size(); o++)
    {
        const CDetail& D = *objects[o];
        dwVerts += D.number_vertices * hw_BatchSize;
        dwIndices += D.number_indices * hw_BatchSize;
    }
    u32 vSize = sizeof(vertHW);
    Msg("* [DETAILS] %d v(%d), %d p", dwVerts, vSize, dwIndices / 3);

#if defined(USE_DX11)
    // Skip
#else
#if !defined(USE_DX10) && !defined(USE_DX11)
    // Determine POOL & USAGE
    u32 dwUsage = D3DUSAGE_WRITEONLY;

    // Create VB/IB
    R_CHK(HW.pDevice->CreateVertexBuffer(dwVerts * vSize, dwUsage, 0, D3DPOOL_MANAGED, &hw_VB, 0));
    HW.stats_manager.increment_stats_vb(hw_VB);
    R_CHK(HW.pDevice->CreateIndexBuffer(dwIndices * 2, dwUsage, D3DFMT_INDEX16, D3DPOOL_MANAGED, &hw_IB, 0));
    HW.stats_manager.increment_stats_ib(hw_IB);

#endif //	USE_DX10
    Msg("* [DETAILS] Batch(%d), VB(%dK), IB(%dK)", hw_BatchSize, (dwVerts * vSize) / 1024, (dwIndices * 2) / 1024);

    // Fill VB
    {
        vertHW* pV;
#if defined(USE_DX10) || defined(USE_DX11)
        vertHW* pVOriginal;
        pVOriginal = xr_alloc<vertHW>(dwVerts);
        pV = pVOriginal;
#else  //	USE_DX10
        R_CHK(hw_VB->Lock(0, 0, (void**)&pV, 0));
#endif //	USE_DX10
        for (u32 o = 0; o < objects.size(); o++)
        {
            const CDetail& D = *objects[o];
            for (u32 batch = 0; batch < hw_BatchSize; batch++)
            {
                u32 mid = batch;
                for (u32 v = 0; v < D.number_vertices; v++)
                {
                    const Fvector& vP = D.vertices[v].P;
                    pV->x = vP.x;
                    pV->y = vP.y;
                    pV->z = vP.z;
                    pV->u = QC(D.vertices[v].u);
                    pV->v = QC(D.vertices[v].v);
                    pV->t = QC(vP.y / (D.bv_bb.max.y - D.bv_bb.min.y));
                    pV->mid = short(mid);
                    pV++;
                }
            }
        }
#if defined(USE_DX10) || defined(USE_DX11)
        R_CHK(dx10BufferUtils::CreateVertexBuffer(&hw_VB, pVOriginal, dwVerts * vSize));
        HW.stats_manager.increment_stats_vb(hw_VB);
        xr_free(pVOriginal);
#else  //	USE_DX10
        R_CHK(hw_VB->Unlock());
#endif //	USE_DX10
    }

    // Fill IB
    {
        u16* pI;
#if defined(USE_DX10) || defined(USE_DX11)
        u16* pIOriginal;
        pIOriginal = xr_alloc<u16>(dwIndices);
        pI = pIOriginal;
#else  //	USE_DX10
        R_CHK(hw_IB->Lock(0, 0, (void**)(&pI), 0));
#endif //	USE_DX10
        for (u32 o = 0; o < objects.size(); o++)
        {
            const CDetail& D = *objects[o];
            u16 offset = 0;
            for (u32 batch = 0; batch < hw_BatchSize; batch++)
            {
                for (u32 i = 0; i < u32(D.number_indices); i++)
                    *pI++ = u16(u16(D.indices[i]) + u16(offset));
                offset = u16(offset + u16(D.number_vertices));
            }
        }
#if defined(USE_DX10) || defined(USE_DX11)
        R_CHK(dx10BufferUtils::CreateIndexBuffer(&hw_IB, pIOriginal, dwIndices * 2));
        HW.stats_manager.increment_stats_ib(hw_IB);
        xr_free(pIOriginal);
#else  //	USE_DX10
        R_CHK(hw_IB->Unlock());
#endif //	USE_DX10
    }

    // Declare geometry
    hw_Geom.create(dwDecl, hw_VB, hw_IB);
#endif
}

void CDetailManager::hw_Unload()
{
    // Destroy VS/VB/IB
#if !defined(USE_DX11)
    hw_Geom.destroy();
    HW.stats_manager.decrement_stats_vb(hw_VB);
    HW.stats_manager.decrement_stats_ib(hw_IB);
    _RELEASE(hw_IB);
    _RELEASE(hw_VB);
#endif
}

#if !defined(USE_DX10) && !defined(USE_DX11)
void CDetailManager::hw_Load_Shaders()
{
    // Create shader to access constant storage
    ref_shader S;
    S.create("details\\set");
    R_constant_table& T0 = *(S->E[0]->passes[0]->constants);
    R_constant_table& T1 = *(S->E[1]->passes[0]->constants);
    hwc_consts = T0.get("consts");
    hwc_wave = T0.get("wave");
    hwc_wind = T0.get("dir2D");
    hwc_array = T0.get("array");
    hwc_s_consts = T1.get("consts");
    hwc_s_xform = T1.get("xform");
    hwc_s_array = T1.get("array");
}

void CDetailManager::hw_Render(CBackend& cmd_list, u32 phase, light* L, CDSGraphManager* shadow_graph)
{
    PROF_EVENT("CDetailManager::hw_Render");
#if RENDER == R_R2
    if (phase == CRender::PHASE_SMAP && !psDeviceFlags2.test(rsGrassShadow))
        return;
#endif
    // Render-prepare
    //	Update timer
    //	Can't use RDEVICE.fTimeDelta since it is smoothed! Don't know why, but smoothed value looks more choppy!
    float fDelta = RDEVICE.fTimeGlobal - m_global_time_old;
    if ((fDelta < 0) || (fDelta > 1))
        fDelta = 0.03;
    m_global_time_old = RDEVICE.fTimeGlobal;

    m_time_rot_1 += (PI_MUL_2 * fDelta / swing_current.rot1);
    m_time_rot_2 += (PI_MUL_2 * fDelta / swing_current.rot2);
    m_time_pos += fDelta * swing_current.speed;

    //float		tm_rot1		= (PI_MUL_2*RDEVICE.fTimeGlobal/swing_current.rot1);
    //float		tm_rot2		= (PI_MUL_2*RDEVICE.fTimeGlobal/swing_current.rot2);
    float tm_rot1 = m_time_rot_1;
    float tm_rot2 = m_time_rot_2;

    Fvector4 dir1, dir2;
    dir1.set(_sin(tm_rot1), 0, _cos(tm_rot1), 0).normalize().mul(swing_current.amp1);
    dir2.set(_sin(tm_rot2), 0, _cos(tm_rot2), 0).normalize().mul(swing_current.amp2);

    // Setup geometry and DMA
    cmd_list.set_Geometry(hw_Geom);

    // Wave0
    float scale = 1.f / float(quant);
    Fvector4 wave;
    //wave.set				(1.f/5.f,		1.f/7.f,	1.f/3.f,	RDEVICE.fTimeGlobal*swing_current.speed);
    wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos);
    cmd_list.set_c(&*hwc_consts, scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient); // consts
    cmd_list.set_c(&*hwc_wave, wave.div(PI_MUL_2));                                           // wave
    cmd_list.set_c(&*hwc_wind, dir1);                                                         // wind-dir
    hw_Render_dump(cmd_list, &*hwc_array, 1, 0, c_hdr, phase, L, shadow_graph);

    // Wave1
    //wave.set				(1.f/3.f,		1.f/7.f,	1.f/5.f,	RDEVICE.fTimeGlobal*swing_current.speed);
    wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos);
    cmd_list.set_c(&*hwc_wave, wave.div(PI_MUL_2)); // wave
    cmd_list.set_c(&*hwc_wind, dir2);               // wind-dir
    hw_Render_dump(cmd_list, &*hwc_array, 2, 0, c_hdr, phase, L, shadow_graph);

    // Still
    cmd_list.set_c(&*hwc_s_consts, scale, scale, scale, 1.f);
    cmd_list.set_c(&*hwc_s_xform, RDEVICE.mFullTransform);
    hw_Render_dump(cmd_list, &*hwc_s_array, 0, 1, c_hdr, phase, L, shadow_graph);
}

void CDetailManager::hw_Render_dump(CBackend& cmd_list, ref_constant x_array, u32 var_id, u32 lod_id, u32 c_offset, u32 phase,
                                    light* L, CDSGraphManager* shadow_graph)
{
    static shared_str strBlenderMode("m_blender_mode");
    Fvector4 blender_mode = g_pGamePersistent->m_pGShaderConstants->m_blender_mode;
    blender_mode.w = 1.f;

#if RENDER == R_R2
    const bool isShadowPass = phase == CRender::PHASE_SMAP;
    const u32 shaderPass = isShadowPass ? 1 : 0;
    const bool isLocalShadow = isShadowPass && L;
    const float lightRangeSqr = isLocalShadow ? _sqr(L->range) : 0.f;
#else
    const u32 shaderPass = 0;
#endif

    RDEVICE.Statistic->RenderDUMP_DT_Count = 0;

    // Matrices and offsets
    u32 vOffset = 0;
    u32 iOffset = 0;

    vis_list& list = m_visibles[var_id];

    VERIFY(objects.size() <= list.size());

    // Iterate
    for (u32 O = 0; O < objects.size(); O++)
    {
        CDetail& Object = *objects[O];
        VisibleSlotList& vis = list[O];
        if (!vis.empty())
        {
            // Setup matrices + colors (and flush it as nesessary)
            cmd_list.set_Element(Object.shader->E[lod_id], shaderPass);
            cmd_list.apply_lmaterial();
            cmd_list.set_c(strBlenderMode, blender_mode);
            u32 c_base = x_array->vs.index;
            InstanceData* c_storage = (InstanceData*)cmd_list.get_ConstantCache_Vertex().get_array_f().access(c_base);

            u32 dwBatch = 0;

            auto _vI = vis.begin();
            auto _vE = vis.end();
            for (; _vI != _vE; _vI++)
            {
                const SlotItemVec* items = *_vI;
                auto _iI = items->begin();
                auto _iE = items->end();
                for (; _iI != _iE; _iI++)
                {
                    SlotItem& Instance = **_iI;

                    if (!RImplementation.GMBase.is_sector_visible(RImplementation.pOutdoorSector))
                        continue;

#if RENDER == R_R2
                    if (isLocalShadow)
                    {
                        CDSGraphManager& light_graph = shadow_graph ? *shadow_graph : L->GMLight;
                        if (!light_graph.is_sector_visible(RImplementation.pOutdoorSector))
                            continue;

                        if (L->position.distance_to_sqr(Instance.pos) >= lightRangeSqr)
                            continue;
                    }
#endif

                    float scale = Instance.scale_calculated;
#if RENDER == R_R2
                    if (isShadowPass)
                    {
                        float shadowScale = 1.f;
                        if (fade_distance <= -1.f)
                            shadowScale -= Instance.pos.distance_to_xz_sqr(light_position) * 0.005f;
                        else if (Instance.distance > fade_distance)
                            shadowScale -= (Instance.distance - fade_distance) * 0.005f;
                        if (shadowScale <= 0.f)
                            continue;
                        scale *= shadowScale;
                    }
#endif
                    c_storage[dwBatch] = {Instance.hpb, scale, Instance.pos, Instance.c_hemi};

                    dwBatch++;
                    if (dwBatch == hw_BatchSize)
                    {
                        // flush
                        RDEVICE.Statistic->RenderDUMP_DT_Count += dwBatch;
                        u32 dwCNT_verts = dwBatch * Object.number_vertices;
                        u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
                        cmd_list.get_ConstantCache_Vertex().b_dirty = TRUE;
                        cmd_list.get_ConstantCache_Vertex().get_array_f().dirty(c_base, c_base + dwBatch * 2);
                        cmd_list.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
                        cmd_list.stat.geometry(phase == IRender_interface::PHASE_SMAP).s_details.add(dwCNT_verts);

                        // restart
                        dwBatch = 0;
                    }
                }
            }
            // flush if nessecary
            if (dwBatch)
            {
                RDEVICE.Statistic->RenderDUMP_DT_Count += dwBatch;
                u32 dwCNT_verts = dwBatch * Object.number_vertices;
                u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
                cmd_list.get_ConstantCache_Vertex().b_dirty = TRUE;
                cmd_list.get_ConstantCache_Vertex().get_array_f().dirty(c_base, c_base + dwBatch * 2);
                cmd_list.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
                cmd_list.stat.geometry(phase == IRender_interface::PHASE_SMAP).s_details.add(dwCNT_verts);
            }
            // R2 reuses visibility for sun and local-light shadows, then clears it at frame end.
#if RENDER != R_R2
            vis.clear_not_free();
#endif
        }
        vOffset += hw_BatchSize * Object.number_vertices;
        iOffset += hw_BatchSize * Object.number_indices;
    }
}

#endif //	USE_DX10
