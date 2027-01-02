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

        // A shared diagonal needs the exact reversed index edge in this mesh.
        const u32 index = u32(walls.size());
        const u32 edge = HOMBuffer::diagonal(a, b, c);
        walls.push_back({{a, b, c}, normal, area, u32(-1), edge, false});
        const u32 from = id[edge], to = id[(edge + 1) % 3];
        const auto match = edges.find((to << 16) | from);
        if (match == edges.end())
            edges[(from << 16) | to] = index;
        else
        {
            walls[index].neighbor = match->second;
            walls[match->second].neighbor = index;
            edges.erase(match);
        }
    }
    if (walls.size() > start)
        ranges.emplace(visual, Range{start, u32(walls.size()) - start, shader});
}

void AutoHOM::finish_load()
{
    Msg("* Automatic HOM: %u wall triangles from %u static visuals", u32(walls.size()), u32(ranges.size()));
}

void AutoHOM::unload()
{
    active = false;
    ranges.clear();
    buffer.release();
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
    const float limit_sq = _sqr(distance);
    const auto& eye = graph.i_vBase;
    {
        PROF_EVENT("HOM: select walls", PROF_CAT(Visibility));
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
            {
                const auto& wall = walls[j];
                if (wall.area < min_area)
                    continue;
                const auto* v = wall.points;
                Fvector to_eye;
                const float facing = wall.normal.dotproduct(to_eye.sub(eye, v[0]));
                if (facing <= 0.f)
                    continue;
                const float d0 = to_eye.square_magnitude();
                const float d1 = eye.distance_to_sqr(v[1]);
                const float d2 = eye.distance_to_sqr(v[2]);
                if (std::min(d0, std::min(d1, d2)) > limit_sq)
                    continue;
                Fbox bounds;
                bounds.set(v[0], v[0]);
                bounds.modify(v[1]);
                bounds.modify(v[2]);
                u32 mask = graph.i_frustum.getMask();
                if (graph.i_frustum.testAABB(bounds.data(), mask) == fcvNone)
                    continue;
                const float depth_sq = (d0 + d1 + d2) / 3.f;
                // Favor large, close, front-facing walls if the budget is tight.
                candidates.push_back({j, depth_sq, facing / (depth_sq * depth_sq)});
            }
        }
        if (candidates.size() > budget)
            std::nth_element(candidates.begin(), candidates.begin() + budget, candidates.end(),
                             [](const Candidate& a, const Candidate& b)
            {
                return a.priority > b.priority;
            });
    }

    const u32 count = std::min(budget, u32(candidates.size()));
    u32 submitted = 0;
    if (count && buffer.begin(graph.i_mXFORM))
    {
        PROF_EVENT("HOM: rasterize walls", PROF_CAT(Visibility));
        std::sort(candidates.begin(), candidates.begin() + count, [](const Candidate& a, const Candidate& b)
        {
            return a.distance_sq < b.distance_sq;
        });
        for (u32 i = 0; i < count; ++i)
            walls[candidates[i].id].selected = true;
        for (u32 i = 0; i < count; ++i)
        {
            const auto& wall = walls[candidates[i].id];
            const u32 shared = wall.neighbor != u32(-1) && walls[wall.neighbor].selected ? 1u << wall.diagonal : 0;
            buffer.add(wall.points[0], wall.points[1], wall.points[2], shared);
        }
        for (u32 i = 0; i < count; ++i)
            walls[candidates[i].id].selected = false;
        submitted = buffer.render(MaskedOcclusionCulling::BACKFACE_CCW);
        active = submitted != 0;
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
            return buffer.hidden(box);
        });
        queue.erase(end, queue.end());
    }
    PROF_TAG("HOM generated candidates", u32(candidates.size()));
    PROF_TAG("HOM generated triangles rasterized", submitted);
    PROF_TAG("HOM static packets avoided", before - u32(queue.size()));
    PROF_TAG("HOM generated coverage percent", active ? buffer.coverage() : 0.f);
}

void AutoHOM::draw_overlay(const CHOM& authored) const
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
    static xr_vector<float> original, generated;
    u32 aw = 0, ah = 0, gw = 0, gh = 0;
    if (authored.enabled())
        authored.depth_buffer().depth_image(original, aw, ah);
    if (active)
        buffer.depth_image(generated, gw, gh);

    // Sample the nearest reciprocal depth at a fixed display resolution.
    // Avoid exceeding the ImGui vertex budget at high MOC resolutions.
    constexpr u32 cols = 128, rows = 72;
    for (u32 y = 0; y < rows; ++y)
        for (u32 x = 0; x < cols; ++x)
        {
            const auto sample = [=](const xr_vector<float>& pixels, u32 w, u32 h)
            {
                if (!w)
                    return 0.f;
                const u32 sx = (2 * x + 1) * w / (2 * cols);
                const u32 sy = (2 * y + 1) * h / (2 * rows);
                return pixels[sy * w + sx];
            };
            const float a = sample(original, aw, ah);
            const float g = sample(generated, gw, gh);
            const float nearest = std::max(a, g);
            if (nearest <= 0.f)
                continue;
            const int value = int(55.f + 200.f / (1.f + 0.05f / nearest));
            const ImU32 color = g > a ? IM_COL32(0, value * 4 / 5, value, 255) : IM_COL32(value, value, value, 255);
            const float x0 = left + x * width / cols, y0 = top + y * height / rows;
            list->AddRectFilled({x0, y0}, {x0 + width / cols, y0 + height / rows}, color);
        }
}
