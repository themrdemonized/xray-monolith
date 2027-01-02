// HOM.cpp: implementation of the CHOM class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "HOM.h"
#include "../../xrEngine/GameFont.h"

#include "../../xrCore/profiler.h"

#include "dxRenderDeviceRender.h"

void __stdcall CHOM::MT_RENDER()
{
    PROF_EVENT("Render HOM", PROF_CAT(Visibility));

#if RENDER == R_R4
    // The early job owns this frame, including a possible synchronous retry.
    if (RImplementation.early.frame == Device.dwFrame)
        return;
#endif
    if (g_pGamePersistent->m_pMainMenu && g_pGamePersistent->m_pMainMenu->IsActive())
    {
        MT_frame_rendered.store(Device.dwFrame, std::memory_order_release);
        return;
    }
    RenderView(Device.vCameraPosition, Device.mFullTransform);
}

void CHOM::RenderView(const Fvector& eye, const Fmatrix& transform)
{
    xrCriticalSectionGuard guard(m_mt_render_guard);
    if (MT_frame_rendered.load(std::memory_order_acquire) == Device.dwFrame)
        return;

    // CreateFromMatrix takes a mutable matrix. Keep the published view immutable.
    Fmatrix matrix = transform;
    CFrustum view;
    view.CreateFromMatrix(matrix, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
    m_eye = eye;
    Enable();
    Render(view, matrix);
    MT_frame_rendered.store(Device.dwFrame, std::memory_order_release);
}

void CHOM::InvalidateView()
{
    xrCriticalSectionGuard guard(m_mt_render_guard);
    MT_frame_rendered.store(Device.dwFrame - 1, std::memory_order_release);
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CHOM::CHOM()
{
    bEnabled = FALSE;
    m_pModel = 0;
    MT_frame_rendered.store(0, std::memory_order_relaxed);
#ifdef DEBUG
    Device.seqRender.Add(this, REG_PRIORITY_LOW - 1000);
#endif
}

CHOM::~CHOM()
{
#ifdef DEBUG
    Device.seqRender.Remove(this);
#endif
}

#pragma pack(push, 4)
struct HOM_poly
{
    Fvector v1, v2, v3;
    u32 flags;
};
#pragma pack(pop)

void CHOM::Load()
{
    // Find and open file
    string_path fName;
    FS.update_path(fName, "$level$", "level.hom");
    if (!FS.exist(fName))
    {
        Msg(" WARNING: Occlusion map '%s' not found.", fName);
        return;
    }
    Msg("* Loading HOM: %s", fName);

    IReader* fs = FS.r_open(fName);
    if (!fs)
        return;
    IReader* S = fs->open_chunk(1);

    if (!S || S->length() % sizeof(HOM_poly))
    {
        if (S)
            S->close();
        FS.r_close(fs);
        Msg("! Invalid HOM chunk in '%s'", fName);
        return;
    }

    // Load tris and merge them
    CDB::Collector CL;
    while (!S->eof())
    {
        HOM_poly P;
        S->r(&P, sizeof(P));
        CL.add_face_packed_D(P.v1, P.v2, P.v3, P.flags, 0.01f);
    }

    S->close();
    FS.r_close(fs);
    if (CL.getTS() < 2 || CL.getVS() < 4)
    {
        Msg("! Too few faces or vertices for the HOM tree in '%s'", fName);
        return;
    }

    // Keep the level compiler's face orientation and two-sided flags.
    xr_vector<u32> adjacency;
    CL.calc_adjacency(adjacency);
    triangles.resize(CL.getTS());
    for (u32 i = 0; i < CL.getTS(); ++i)
    {
        const auto& face = CL.getT()[i];
        const auto& a = CL.getV()[face.verts[0]];
        const auto& b = CL.getV()[face.verts[1]];
        const auto& c = CL.getV()[face.verts[2]];
        auto& triangle = triangles[i];
        triangle.plane.build(a, b, c);
        triangle.center.add(a, b).add(c).div(3.f);
        triangle.diagonal = u8(HOMBuffer::diagonal(a, b, c));
        triangle.neighbor = u32(-1);
        triangle.selected = false;
        triangle.two_sided = face.dummy != 0;
    }
    for (u32 i = 0; i < CL.getTS(); ++i)
    {
        auto& triangle = triangles[i];
        const u32 edge = triangle.diagonal;
        const u32 other = adjacency[3 * i + edge];
        if (other == u32(-1) || other == i)
            continue;
        const u32 opposite = triangles[other].diagonal;
        if (adjacency[3 * other + opposite] != i)
            continue;
        triangle.neighbor = other;
        triangle.reversed = CL.getT()[i].verts[edge] == CL.getT()[other].verts[(opposite + 1) % 3];
    }

    // Create AABB-tree
    m_pModel = xr_new<CDB::MODEL>();
    m_pModel->build(CL.getV(), int(CL.getVS()), CL.getT(), int(CL.getTS()));
    bEnabled = TRUE;

    if (ps_r2_ls_flags.test(R2FLAG_EXP_MT_CALC))
    {
        // MT-HOM (@front)
        Device.seqParallelRender.push_back(xr_make_delegate(this, &CHOM::MT_RENDER));
    }
}

void CHOM::Unload()
{
    xr_delete(m_pModel);
    buffer.release();
    triangles.clear_and_free();
    candidates.clear_and_free();
    bEnabled = FALSE;

    auto I = std::find(Device.seqParallelRender.begin(), Device.seqParallelRender.end(), xr_make_delegate(this, &CHOM::MT_RENDER));
    if (I != Device.seqParallelRender.end())
        Device.seqParallelRender.erase(I);
}

void CHOM::Render_DB(CFrustum& base)
{
    xrc.frustum_options(0);
    xrc.frustum_query(m_pModel, base);
    PROF_TAG("HOM authored candidates", u32(xrc.r_count()));

    candidates.clear_not_free();
    for (u32 i = 0; i < xrc.r_count(); ++i)
    {
        const u32 id = xrc.r_begin()[i].id;
        auto& tri = triangles[id];
        tri.front = tri.plane.classify(m_eye) > 0.f;
        if (tri.two_sided || tri.front)
        {
            tri.selected = true;
            candidates.push_back({id, m_eye.distance_to_sqr(tri.center)});
        }
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
    {
        return a.distance_sq < b.distance_sq;
    });

    // The plane test above already handled backfaces. MOC clips the whole
    // batch against the near and side planes of the published view.
    const auto* faces = m_pModel->get_tris();
    const auto* vertices = m_pModel->get_verts();
    for (const auto& candidate : candidates)
    {
        const auto& face = faces[candidate.id];
        const auto& tri = triangles[candidate.id];
        u32 shared = 0;
        if (tri.neighbor != u32(-1))
        {
            // Two-sided faces can fold back over the same side of an edge.
            // Join them only if they cover opposite sides in this view.
            const auto& other = triangles[tri.neighbor];
            if (other.selected && (tri.front == other.front) == tri.reversed)
                shared = 1u << tri.diagonal;
        }
        buffer.add(vertices[face.verts[0]], vertices[face.verts[1]], vertices[face.verts[2]], shared);
    }
    for (const auto& candidate : candidates)
        triangles[candidate.id].selected = false;
    const u32 submitted = buffer.render(MaskedOcclusionCulling::BACKFACE_NONE);
#ifdef DEBUG
    tris_in_frame = xrc.r_count();
    tris_in_frame_visible = submitted;
#endif
    PROF_TAG("HOM authored triangles rasterized", submitted);
}

void CHOM::Render(CFrustum& base, Fmatrix& transform)
{
    if (!bEnabled)
        return;
    PROF_EVENT("CHOM::Render", PROF_CAT(Visibility));
    Device.Statistic->RenderCALC_HOM.Begin();
    if (buffer.begin(transform))
        Render_DB(base);
    PROF_TAG("HOM authored coverage percent", buffer.coverage());
    Device.Statistic->RenderCALC_HOM.End();
}

BOOL CHOM::visible(Fbox3& B)
{
    if (!bEnabled)
        return TRUE;
    if (B.contains(m_eye))
        return TRUE;
    return !buffer.hidden(B);
}

BOOL CHOM::visible(Fbox2& B, float depth)
{
    if (!bEnabled)
        return TRUE;
    return !buffer.hidden_screen(B, depth);
}

BOOL CHOM::visible(Fsphere& S)
{
    Fbox B;
    B.setb(S.P, Fvector().set(S.R, S.R, S.R));
    return visible(B);
}

BOOL CHOM::visible(vis_data& vis)
{
    // Recheck hidden objects every frame. Stagger visible objects across frames.
    const u32 frame_current = Device.dwFrame;
    if (!bEnabled || frame_current < vis.hom_frame)
        return TRUE;

#ifdef DEBUG
    Device.Statistic->RenderCALC_HOM.Begin();
#endif
    BOOL result = !buffer.hidden(vis.box);
    u32 delay = 1;
    if (result)
    {
        // Static HOM tests can overlap dynamic light tracking, which uses ::Random.
        static thread_local CRandom recheck;
        delay = recheck.randI(10, 25);
    }
    vis.hom_frame = frame_current + delay;
    vis.hom_tested = frame_current;
#ifdef DEBUG
    Device.Statistic->RenderCALC_HOM.End();
#endif

    return result;
}

BOOL CHOM::visible(sPoly& P)
{
    if (!bEnabled)
        return TRUE;

    return !buffer.hidden_polygon(P);
}

void CHOM::Disable()
{
    bEnabled = FALSE;
}

void CHOM::Enable()
{
    bEnabled = m_pModel ? TRUE : FALSE;
}

#ifdef DEBUG
void CHOM::OnRender()
{
    static u32 width = 0, height = 0;
    if (!bEnabled || !ps_r2_ls_flags_ext.is(R_FLAGEXT_HOM_DEPTH_DRAW))
        width = 0;
    else
    {
        // Freeze the debug view when leaving the debug camera. Sample a
        // fixed grid so raising the MOC resolution does not add debug draws.
        static xr_vector<float> depth;
        static Fmatrix inverse_view;
        static float scale_x, scale_y;
        constexpr u32 cols = 64, rows = 36;
        if (bDebug || !width)
        {
            buffer.depth_image(depth, width, height);
            inverse_view.invert(Device.mView);
            scale_x = 1.f / (Device.mProject._11 * cols);
            scale_y = 1.f / (Device.mProject._22 * rows);
        }
        Device.SetNearer(TRUE);
        RCache.set_Shader(dxRenderDeviceRender::Instance().m_SelectionShader);
        for (u32 y = 0; y < rows && width; ++y)
            for (u32 x = 0; x < cols; ++x)
            {
                const u32 sx = (2 * x + 1) * width / (2 * cols);
                const u32 sy = (2 * y + 1) * height / (2 * rows);
                const float reciprocal = depth[sy * width + sx];
                if (reciprocal <= 0.f)
                    continue;
                const float z = 1.f / reciprocal;
                Fvector radius = {scale_x * z, scale_y * z, 0.01f};
                Fvector center = {(2.f * x + 1.f - cols) * radius.x, (rows - 1.f - 2.f * y) * radius.y, z};
                Fmatrix box = inverse_view;
                inverse_view.transform_tiny(box.c, center);
                const u32 red = u32(255.f * z / (z + 2.f));
                RCache.dbg_DrawOBB(box, radius, D3DCOLOR_XRGB(red, 255 - red, 0));
            }
        Device.SetNearer(FALSE);
    }

    if (psDeviceFlags.is(rsOcclusionDraw))
    {
        if (m_pModel)
        {
            DEFINE_VECTOR(FVF::L, LVec, LVecIt);
            static LVec poly;
            poly.resize(m_pModel->get_tris_count() * 3);
            static LVec line;
            line.resize(m_pModel->get_tris_count() * 6);
            for (int it = 0; it < m_pModel->get_tris_count(); it++)
            {
                CDB::TRI* T = m_pModel->get_tris() + it;
                Fvector* verts = m_pModel->get_verts();
                poly[it * 3 + 0].set(*(verts + T->verts[0]), 0x80FFFFFF);
                poly[it * 3 + 1].set(*(verts + T->verts[1]), 0x80FFFFFF);
                poly[it * 3 + 2].set(*(verts + T->verts[2]), 0x80FFFFFF);
                line[it * 6 + 0].set(*(verts + T->verts[0]), 0xFFFFFFFF);
                line[it * 6 + 1].set(*(verts + T->verts[1]), 0xFFFFFFFF);
                line[it * 6 + 2].set(*(verts + T->verts[1]), 0xFFFFFFFF);
                line[it * 6 + 3].set(*(verts + T->verts[2]), 0xFFFFFFFF);
                line[it * 6 + 4].set(*(verts + T->verts[2]), 0xFFFFFFFF);
                line[it * 6 + 5].set(*(verts + T->verts[0]), 0xFFFFFFFF);
            }
            RCache.set_xform_world(Fidentity);
            // draw solid
            Device.SetNearer(TRUE);
            RCache.set_Shader(dxRenderDeviceRender::Instance().m_SelectionShader);
            RCache.dbg_Draw(D3DPT_TRIANGLELIST, &*poly.begin(), poly.size() / 3);
            Device.SetNearer(FALSE);
            // draw wire
            if (bDebug)
            {
                RImplementation.rmNear(RCache);
            }
            else
            {
                Device.SetNearer(TRUE);
            }
            RCache.set_Shader(dxRenderDeviceRender::Instance().m_SelectionShader);
            RCache.dbg_Draw(D3DPT_LINELIST, &*line.begin(), line.size() / 2);
            if (bDebug)
            {
                RImplementation.rmNormal(RCache);
            }
            else
            {
                Device.SetNearer(FALSE);
            }
        }
    }
}
void CHOM::stats()
{
    if (m_pModel)
    {
        CGameFont& F = *Device.Statistic->Font();
        F.OutNext(" **** HOM-occ ****");
        F.OutNext("  submitted: %2d", tris_in_frame_visible);
        F.OutNext("  frustum:  %2d", tris_in_frame);
        F.OutNext("    total:  %2d", m_pModel->get_tris_count());
    }
}
#endif
