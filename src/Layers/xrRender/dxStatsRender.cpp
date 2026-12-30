#include "stdafx.h"
#include "dxStatsRender.h"
#include "../../xrEngine/GameFont.h"
#include "dxRenderDeviceRender.h"

void dxStatsRender::Copy(IStatsRender& _in)
{
    *this = *((dxStatsRender*)&_in);
}

void dxStatsRender::OutData1(CGameFont& F)
{
    F.OutNext("VERT:        %d/%d", RCache.stat.verts, RCache.stat.calls ? RCache.stat.verts / RCache.stat.calls : 0);
    F.OutNext("POLY:        %d/%d", RCache.stat.polys, RCache.stat.calls ? RCache.stat.polys / RCache.stat.calls : 0);
    F.OutNext("DIP/DP:      %d", RCache.stat.calls);
}

void dxStatsRender::OutData2(CGameFont& F)
{
#ifdef DEBUG
    F.OutNext("SH/T/M/C:    %d/%d/%d/%d", RCache.stat.states, RCache.stat.textures, RCache.stat.matrices, RCache.stat.constants);
    F.OutNext("RT/PS/VS:    %d/%d/%d", RCache.stat.target_rt, RCache.stat.ps, RCache.stat.vs);
    F.OutNext("DCL/VB/IB:   %d/%d/%d", RCache.stat.decl, RCache.stat.vb, RCache.stat.ib);
#endif
}

void dxStatsRender::OutData3(CGameFont& F)
{
    F.OutNext("xforms:      %d", RCache.stat.xforms);
}

void dxStatsRender::OutData4(CGameFont& F)
{
    const auto& scene = RCache.stat.scene;
    const auto& shadow = RCache.stat.shadow;
    F.OutNext("Geometry       %14s  %14s  %14s", "Scene", "Shadow maps", "Total");
    F.OutNext("Verts/1024 and draw calls");
    const auto row = [&F](LPCSTR name, const R_statistics_element& view, const R_statistics_element& smap)
    {
        F.OutNext("%-15s%8.1f/%5u  %8.1f/%5u  %8.1f/%5u", name,
                  view.verts / 1024.f, view.dips, smap.verts / 1024.f, smap.dips,
                  (view.verts + smap.verts) / 1024.f, view.dips + smap.dips);
    };
    row("static:", scene.s_static, shadow.s_static);
    row("flora:", scene.s_flora, shadow.s_flora);
    row("  flora_lods:", scene.s_flora_lods, shadow.s_flora_lods);
    row("dynamic:", scene.s_dynamic, shadow.s_dynamic);
    row("  dynamic_sw:", scene.s_dynamic_sw, shadow.s_dynamic_sw);
    row("  dynamic_inst:", scene.s_dynamic_inst, shadow.s_dynamic_inst);
    row("  dynamic_1B:", scene.s_dynamic_1B, shadow.s_dynamic_1B);
    row("  dynamic_2B:", scene.s_dynamic_2B, shadow.s_dynamic_2B);
    row("  dynamic_3B:", scene.s_dynamic_3B, shadow.s_dynamic_3B);
    row("  dynamic_4B:", scene.s_dynamic_4B, shadow.s_dynamic_4B);
    row("details:", scene.s_details, shadow.s_details);

    if (ps_r__portal_traverse_stats)
    {
        const PortalTraverseDebugStats& pstats = PortalTraverseDbg_Peek();
        F.OutSkip();
        F.OutNext(" **** Portal Traverse (%u) **** ", pstats.frame_id);
        F.OutNext("trv: all[%u] opt[%u] noopt[%u]", pstats.traverse_calls, pstats.traverse_calls_with_options, pstats.traverse_calls_without_options);
        F.OutNext("frustum: push[%u] o[%u] n[%u] max[%u] o[%u] n[%u]", pstats.frustums_pushed, pstats.frustums_pushed_opt,
                  pstats.frustums_pushed_noopt, pstats.max_frustums_in_sector, pstats.max_frustums_in_sector_opt, pstats.max_frustums_in_sector_noopt);
        F.OutNext("portal: chk[%u] o[%u] n[%u] rec[%u] o[%u] n[%u]", pstats.portals_checked, pstats.portals_checked_opt,
                  pstats.portals_checked_noopt, pstats.portals_recursed, pstats.portals_recursed_opt, pstats.portals_recursed_noopt);
        F.OutNext("portal: visSkip[%u]", pstats.portals_skipped_already_visited);
        F.OutNext("rej: sph[%u] sec[%u] ssa[%u] clip[%u] hom[%u]", pstats.portals_rejected_sphere, pstats.portals_rejected_sector,
                  pstats.portals_rejected_ssa, pstats.portals_rejected_clip, pstats.portals_rejected_hom);
        F.OutNext("dbg branch: taken[%u] precedence[%u]", pstats.portals_debug_branch_taken, pstats.portals_debug_branch_precedence_hits);
        F.OutNext("static: sec[%u] o[%u] n[%u] fr[%u] o[%u] n[%u] root[%u] o[%u] n[%u]", pstats.static_sector_nodes,
                  pstats.static_sector_nodes_opt, pstats.static_sector_nodes_noopt, pstats.static_frustum_nodes, pstats.static_frustum_nodes_opt,
                  pstats.static_frustum_nodes_noopt, pstats.static_add_root_calls, pstats.static_add_root_calls_opt, pstats.static_add_root_calls_noopt);
        F.OutNext("dynamic: sp[%u] o[%u] n[%u] tst[%u] o[%u] n[%u]", pstats.dynamic_spatials, pstats.dynamic_spatials_opt,
                  pstats.dynamic_spatials_noopt, pstats.dynamic_frustum_tests, pstats.dynamic_frustum_tests_opt, pstats.dynamic_frustum_tests_noopt);
        F.OutNext("dynamic: hit[%u] o[%u] n[%u] rnd[%u] o[%u] n[%u]", pstats.dynamic_frustum_hits, pstats.dynamic_frustum_hits_opt,
                  pstats.dynamic_frustum_hits_noopt, pstats.dynamic_rendered, pstats.dynamic_rendered_opt, pstats.dynamic_rendered_noopt);
        F.OutNext("queue: st[%u] o[%u] n[%u] dyn[%u] o[%u] n[%u]", pstats.queue_static_packets, pstats.queue_static_packets_opt,
                  pstats.queue_static_packets_noopt, pstats.queue_dynamic_packets, pstats.queue_dynamic_packets_opt, pstats.queue_dynamic_packets_noopt);
        F.OutNext("dedup: seen[%u] o[%u] n[%u] skip[%u] o[%u] n[%u]", pstats.static_dedup_seen, pstats.static_dedup_seen_opt,
                  pstats.static_dedup_seen_noopt, pstats.static_dedup_skipped, pstats.static_dedup_skipped_opt, pstats.static_dedup_skipped_noopt);
    }
}

void dxStatsRender::GuardVerts(CGameFont& F)
{
    if (RCache.stat.verts > 500000)
        F.OutNext("Verts     > 500k: %d", RCache.stat.verts);
}

void dxStatsRender::GuardDrawCalls(CGameFont& F)
{
    if (RCache.stat.calls > 1000)
        F.OutNext("DIP/DP    > 1k:   %d", RCache.stat.calls);
}

void dxStatsRender::SetDrawParams(IRenderDeviceRender* pRender)
{
    dxRenderDeviceRender* pR = (dxRenderDeviceRender*)pRender;

    RCache.set_xform_world(Fidentity);
    RCache.set_Shader(pR->m_SelectionShader);
    RCache.set_c("tfactor", 1, 1, 1, 1);
}
