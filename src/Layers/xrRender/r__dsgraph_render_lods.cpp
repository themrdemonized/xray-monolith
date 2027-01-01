#include "stdafx.h"
#include "flod.h"

#ifdef _EDITOR
#include "igame_persistent.h"
#include "environment.h"
#else
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"
#endif

#ifndef PIX_EVENT_CTX
#define PIX_EVENT_CTX(C, Name) \
    do                         \
    {                          \
    } while (false)
#endif

extern float r_ssaLOD_A;
extern float r_ssaLOD_B;

xr_vector<int> lstLODgroups;
void CDSGraphManager::r_dsgraph_render_lods(bool _setup_zb, bool _clear)
{
    PROF_EVENT("LODS: Render", PROF_CAT(Rendering));
    PIX_EVENT_CTX(cmd_list, dsgraph_render_lods);

#if RENDER == R_R4
    PROF_TAG("Scene LOD billboards", u32(RGraph.mapLOD.size()));
    PROF_TAG("Tree LOD distance", tree_lod_distance);
#endif
    if (RGraph.mapLOD.empty())
        return;

    static auto sortFuncReverse = [](const auto& a, const auto& b)
    {
        return b < a;
    };
    if (_setup_zb)
        std::sort(RGraph.mapLOD.begin(), RGraph.mapLOD.end());
    else
        std::sort(RGraph.mapLOD.begin(), RGraph.mapLOD.end(), sortFuncReverse);

    // *** Fill VB and generate groups
    u32 shid = _setup_zb ? SE_R1_LMODELS : SE_R1_NORMAL_LQ;
    FLOD* firstV = (FLOD*)RGraph.mapLOD[0].pVisual;
    float ssaRange = r_ssaLOD_A - r_ssaLOD_B;
    if (ssaRange < EPS_S)
        ssaRange = EPS_S;

    const u32 uiVertexPerImposter = 4;
    // QuadIB uses 16-bit indices. The legacy backend allocates 4096 quads.
#if defined(USE_DX10) || defined(USE_DX11)
    constexpr u32 maxQuads = 16384;
#else
    constexpr u32 maxQuads = 4096;
#endif
    const u32 quadBytes = firstV->geom->vb_stride * uiVertexPerImposter;
    const u32 uiImpostersFit = _min(maxQuads, u32(dxRenderDeviceRender::Instance().Vertex.GetSize() / quadBytes));
    R_ASSERT(uiImpostersFit);

    //Msg						("dbg_lods: shid[%d],firstV[%X]",shid,u32((void*)firstV));
    //Msg						("dbg_lods: shader[%X]",u32((void*)firstV->shader._get()));
    //Msg						("dbg_lods: shader_E[%X]",u32((void*)cur_S._get()));

    for (u32 i = 0; i < RGraph.mapLOD.size();)
    {
        const u32 iBatchSize = _min((u32)RGraph.mapLOD.size() - i, uiImpostersFit);
        const u32 first = i;
        ref_selement cur_S = RGraph.mapLOD[first].pVisual->shader->E[shid];
        int cur_count = 0;
        u32 vOffset;
        FLOD::_hw* V = (FLOD::_hw*)dxRenderDeviceRender::Instance().Vertex.Lock(iBatchSize * uiVertexPerImposter, firstV->geom->vb_stride,
                                                                                vOffset);

        for (u32 j = 0; j < iBatchSize; ++j, ++i)
        {
            // sort out redundancy
            auto& P = RGraph.mapLOD[i];

            if (P.pVisual->shader->E[shid] == cur_S)
                cur_count++;
            else
            {
                lstLODgroups.push_back(cur_count);
                cur_S = P.pVisual->shader->E[shid];
                cur_count = 1;
            }

            // calculate alpha
            float ssaDiff = P.ssa - r_ssaLOD_B;
            float scale = ssaDiff / ssaRange;
            int iA = iFloor((1 - scale) * 255.f);
            u32 uA = u32(clampr(iA, 0, 255));

            // calculate direction and shift
            FLOD* lodV = (FLOD*)P.pVisual;
            Fvector Ldir, shift;
            Ldir.sub(lodV->vis.sphere.P, Device.vCameraPosition).normalize();
            shift.mul(Ldir, -.5f * lodV->vis.sphere.R);

            // gen geometry
            FLOD::_face* facets = lodV->facets;
            svector<std::pair<float, u32>, 8> selector;
            for (u32 s = 0; s < 8; s++)
                selector.push_back(mk_pair(Ldir.dotproduct(facets[s].N), s));
            static auto sort_pred = [](const std::pair<float, u32>& _1, const std::pair<float, u32>& _2)
            {
                return _1.first < _2.first;
            };
            std::sort(selector.begin(), selector.end(), sort_pred);

            float dot_best = selector[selector.size() - 1].first;
            float dot_next = selector[selector.size() - 2].first;
            float dot_next_2 = selector[selector.size() - 3].first;
            u32 id_best = selector[selector.size() - 1].second;
            u32 id_next = selector[selector.size() - 2].second;

            // Now we have two "best" planes, calculate factor, and approx normal
            float fA = dot_best, fB = dot_next, fC = dot_next_2;
            float alpha = 0.5f + 0.5f * (1 - (fB - fC) / (fA - fC));
            int iF = iFloor(alpha * 255.5f);
            u32 uF = u32(clampr(iF, 0, 255));

            // Fill VB
            FLOD::_face& FA = facets[id_best];
            FLOD::_face& FB = facets[id_next];
            static int vid[4] = {3, 0, 2, 1};
            for (u32 vit = 0; vit < 4; vit++)
            {
                int id = vid[vit];
                V->p0.add(FB.v[id].v, shift);
                V->p1.add(FA.v[id].v, shift);
                V->n0 = FB.N;
                V->n1 = FA.N;
                V->sun_af = color_rgba(FB.v[id].c_sun, FA.v[id].c_sun, uA, uF);
                V->t0 = FB.v[id].t;
                V->t1 = FA.v[id].t;
                V->rgbh0 = FB.v[id].c_rgb_hemi;
                V->rgbh1 = FA.v[id].c_rgb_hemi;
                V++;
            }
        }
        lstLODgroups.push_back(cur_count);
        dxRenderDeviceRender::Instance().Vertex.Unlock(iBatchSize * uiVertexPerImposter, firstV->geom->vb_stride);

        // *** Render
        cmd_list.set_xform_world(Fidentity);
        for (u32 uiPass = 0; uiPass < SHADER_PASSES_MAX; ++uiPass)
        {
            u32 current = first;
            u32 vCurOffset = vOffset;

            for (int& p_count : lstLODgroups)
            {
                u32 uiNumPasses = RGraph.mapLOD[current].pVisual->shader->E[shid]->passes.size();
                if (uiPass < uiNumPasses)
                {
                    cmd_list.set_Element(RGraph.mapLOD[current].pVisual->shader->E[shid], uiPass);
                    cmd_list.set_Geometry(firstV->geom);
                    cmd_list.Render(D3DPT_TRIANGLELIST, vCurOffset, 0, 4 * p_count, 0, 2 * p_count);
                    cmd_list.stat.geometry(i_phase == IRender_interface::PHASE_SMAP).s_flora_lods.add(4 * p_count);
                }
                current += p_count;
                vCurOffset += 4 * p_count;
            }
        }

        lstLODgroups.clear();
    }

    if (_clear)
        RGraph.mapLOD.clear();
}
