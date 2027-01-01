#include "stdafx.h"
#include "../xrRender/FBasicVisual.h"
#include <imgui.h>

extern float ps_r__hom_auto_distance;
extern float ps_r__hom_auto_min_area;
extern int ps_r__hom_auto_max_triangles;

namespace
{
    bool opaque_wall(const ShaderElement* element)
    {
        if (!element || element->passes.size() != 1 || element->flags.bStrictB2F ||
            element->flags.bDistort || element->flags.bEmissive || element->flags.bWmark ||
            element->flags.isLandscape || element->flags.isWater)
            return false;

        const auto* pass = element->passes[0]._get();
        if (!pass || !pass->state || !pass->state->bus_zwrite || pass->bus_aref ||
            !pass->vs || !pass->ps || !pass->gs || !pass->hs || !pass->ds ||
            pass->gs->gs || pass->hs->sh || pass->ds->sh)
            return false;
        const auto& rs = pass->state->state_code;
        return !rs.get_RS(D3DRS_ALPHABLENDENABLE, FALSE) && !rs.get_RS(D3DRS_ALPHATESTENABLE, FALSE) &&
               rs.get_RS(D3DRS_CULLMODE, D3DCULL_CCW) == D3DCULL_CCW &&
               !strncmp(pass->vs->cName.c_str(), "deffer_base_", 12) &&
               !strncmp(pass->ps->cName.c_str(), "deffer_base_", 12);
    }
}

void AutoHOM::add(const Geometry& geometry, dxRender_Visual* visual, IReader& chunk)
{
    const auto* shader = visual->shader._get();
    if (!shader || !opaque_wall(shader->E[SE_R2_NORMAL_HQ]._get()) ||
        !opaque_wall(shader->E[SE_R2_NORMAL_LQ]._get()) || chunk.find_chunk(OGF_GCONTAINER) < 6 * sizeof(u32))
        return;

    const u32 vb = chunk.r_u32(), base = chunk.r_u32(), vertices = chunk.r_u32();
    const u32 ib = chunk.r_u32(), first = chunk.r_u32(), indices = chunk.r_u32();
    if (vb >= geometry.vertices.size() || ib >= geometry.indices.size())
        return;
    const auto& positions = geometry.vertices[vb];
    const auto& faces = geometry.indices[ib];
    if (base > positions.size() || vertices > positions.size() - base ||
        first > faces.size() || indices > faces.size() - first || indices % 3)
        return;

    const u32 start = u32(walls.size());
    // Pair triangles only across the exact reversed index edge. This removes
    // cracks along a wall's diagonal without ever bridging a window or doorway.
    xr_unordered_flat_map<u32, u32> edges;
    for (u32 i = first; i < first + indices; i += 3)
    {
        const u16* id = &faces[i];
        if (id[0] >= vertices || id[1] >= vertices || id[2] >= vertices)
            continue;
        const auto& a = positions[base + id[0]];
        const auto& b = positions[base + id[1]];
        const auto& c = positions[base + id[2]];
        Fvector ab, ac, normal;
        normal.crossproduct(ab.sub(b, a), ac.sub(c, a));
        const float area = 0.5f * normal.magnitude();
        if (!(area >= 0.25f && _abs(normal.y) <= 0.2f * area))
            continue;

        bool paired = false;
        for (u32 edge = 0; edge < 3; ++edge)
        {
            const u32 key = (u32(id[(edge + 1) % 3]) << 16) | id[edge];
            const auto match = edges.find(key);
            if (match == edges.end())
                continue;
            auto& wall = walls[match->second / 3];
            if (wall.count != 3)
                continue;
            const u32 j = match->second % 3;
            // The common diagonal is 0--2. Keep the original winding of both faces.
            const Fvector p = wall.points[j];
            const Fvector q = wall.points[(j + 1) % 3];
            const Fvector r = wall.points[(j + 2) % 3];
            wall = {{p, positions[base + id[(edge + 2) % 3]], q, r}, {area, wall.area[0]}, 4};
            paired = true;
            break;
        }
        if (!paired)
        {
            for (u32 edge = 0; edge < 3; ++edge)
                edges[(u32(id[edge]) << 16) | id[(edge + 1) % 3]] = u32(walls.size()) * 3 + edge;
            walls.push_back({{a, b, c, {}}, {area, 0.f}, 3});
        }
    }
    if (walls.size() > start)
        ranges.emplace(visual, Range{start, u32(walls.size()) - start, shader});
}

void AutoHOM::finish_load()
{
    Msg("* Automatic HOM: %u wall polygons from %u static visuals", u32(walls.size()), u32(ranges.size()));
}

void AutoHOM::unload()
{
    active = false;
    ranges.clear();
    walls.clear_and_free();
    candidates.clear_and_free();
}

void AutoHOM::filter(CDSGraphManager& graph)
{
    active = false;
    auto& queue = graph.RGraph.mapStaticPasses[0][0];
    if (!ps_r__hom_auto || ranges.empty() || queue.empty())
        return;
    PROF_EVENT("HOM: automatic walls", PROF_CAT(Visibility));
    const float distance = ps_r__hom_auto_distance;
    const float min_area = ps_r__hom_auto_min_area;
    const u32 budget = u32(ps_r__hom_auto_max_triangles);
    candidates.clear_not_free();
    u32 triangles = 0;
    {
        PROF_EVENT("HOM: select walls", PROF_CAT(Visibility));
        const auto add_candidate = [&](const Candidate& candidate)
        {
            candidates.push_back(candidate);
            triangles += candidate.count - 2;
        };
        for (const auto& packet : queue)
        {
            auto* visual = packet.item.pVisual;
            if (visual->Type != MT_NORMAL || packet.item.fov || packet.pHS || packet.pDS || packet.pGS)
                continue;
            const auto& sphere = visual->vis.sphere;
            if (sphere.P.distance_to_sqr(graph.i_vBase) > _sqr(distance + sphere.R))
                continue;
            const auto it = ranges.find(visual);
            if (it == ranges.end() || it->second.shader != visual->shader._get())
                continue;
            const Range& range = it->second;
            for (u32 j = range.first; j < range.first + range.count; ++j)
                AutoHOMRaster::project(walls[j], graph.i_mXFORM, graph.i_vBase, _sqr(distance), min_area, add_candidate);
        }
        if (triangles > budget)
        {
            // Only rank as far as the budget can reach, counting both sides of each diagonal.
            const auto end = candidates.begin() + std::min(budget, u32(candidates.size()));
            std::partial_sort(candidates.begin(), end, candidates.end(),
                              [](const Candidate& a, const Candidate& b) { return a.score > b.score; });
        }
    }

    u32 rasterized = 0;
    if (triangles)
    {
        PROF_EVENT("HOM: rasterize walls", PROF_CAT(Visibility));
        raster.clear();
        for (const auto& candidate : candidates)
        {
            if (rasterized == budget)
                break;
            const u32 cost = candidate.count - 2;
            if (cost > budget - rasterized)
                continue;
            rasterized += cost;
            active |= raster.rasterize(candidate);
        }
    }

    const u32 before = u32(queue.size());
    if (active)
    {
        PROF_EVENT("HOM: filter static packets", PROF_CAT(Visibility));
        const auto end = std::remove_if(queue.begin(), queue.end(), [&](const R_dsgraph::RenderPacket& packet)
        {
            const auto* visual = packet.item.pVisual;
            if (packet.item.fov || packet.pHS || packet.pDS || packet.pGS ||
                visual->flags.test(IRenderVisualFlags::eIgnoreOptimization))
                return false;
            Fbox box = visual->vis.box;
            if (visual->Type == MT_TREE_ST || visual->Type == MT_TREE_PM)
                box.grow(2.f); // Allow for wind and benders.
            else if (visual->Type != MT_NORMAL)
                return false;
            return raster.hidden(box, graph.i_mXFORM);
        });
        queue.erase(end, queue.end());
    }
    PROF_TAG("HOM generated candidates", triangles);
    PROF_TAG("HOM generated triangles rasterized", rasterized);
    PROF_TAG("HOM static packets avoided", before - u32(queue.size()));
#if XRCORE_PROFILER == PROFILER_OPTICK
    u32 covered = 0;
    if (active)
        for (const auto& row : raster.depth)
            for (float z : row)
                covered += z < FLT_MAX;
    PROF_TAG("HOM generated coverage percent", 100.f * float(covered) / (occ_dim_0 * occ_dim_0));
#endif
}

void AutoHOM::draw_overlay(bool authored) const
{
    if (!ImGui::GetCurrentContext())
        return;
    auto* list = ImGui::GetForegroundDrawList();
    const auto size = ImGui::GetIO().DisplaySize;
    const float width = size.x * 0.24f, height = size.y * 0.24f;
    const float left = (size.x - width) * 0.5f, top = 32.f;
    list->AddRectFilled({left, top}, {left + width, top + height}, IM_COL32(0, 0, 0, 225));
    list->AddText({left, top - 18}, IM_COL32_WHITE, "HOM  authored");
    list->AddText({left + 110, top - 18}, IM_COL32(60, 220, 255, 255), "automatic");
    const occD* map = Raster.get_depth_level(0);
    for (int y = 0; y < occ_dim_0; ++y)
        for (int x = 0; x < occ_dim_0; ++x)
        {
            const float z = Raster.ds32_2_f(map[y * occ_dim_0 + x]);
            const float original = authored && z < 1.f ? -Device.mProject._43 / (Device.mProject._33 - z) : FLT_MAX;
            const float generated = active ? raster.depth[y][x] : FLT_MAX;
            const float nearest = std::min(original, generated);
            if (nearest == FLT_MAX)
                continue;
            const int value = int(55.f + 200.f / (1.f + nearest * 0.05f));
            const ImU32 color = generated < original ? IM_COL32(0, value * 4 / 5, value, 255) : IM_COL32(value, value, value, 255);
            const float x0 = left + x * width / occ_dim_0, y0 = top + y * height / occ_dim_0;
            list->AddRectFilled({x0, y0}, {x0 + width / occ_dim_0, y0 + height / occ_dim_0}, color);
        }
}
