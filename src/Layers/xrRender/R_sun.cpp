#include "stdafx.h"
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/irenderable.h"
#include "FBasicVisual.h"

#include "R_sun_support.h"
#if RENDER == R_R4
#include "../xrRenderPC_R4/r4_tree_profile.h"
#include "../xrRenderDX10/dx10GpuTimeline.h"

static constexpr LPCWSTR sun_map_names[] = {L"SE_SUN_SMAP_NEAR", L"SE_SUN_SMAP_MIDDLE", L"SE_SUN_SMAP_FAR"};
static constexpr LPCWSTR sun_light_names[] = {L"SE_SUN_LIGHT_NEAR", L"SE_SUN_LIGHT_MIDDLE", L"SE_SUN_LIGHT_FAR"};
#endif

static_assert(SE_SUN_NEAR == 0);
static_assert(SE_SUN_MIDDLE == 1);
static_assert(SE_SUN_FAR == 2);
static_assert(light::DirectionalDataCount == SE_SUN_FAR + 1);

float OLES_SUN_LIMIT_27_01_07 = 100.f;

void CRender::init_cacades()
{
    float fBias = -0.0000025f;
    //	float size = MAP_SIZE_START;
    m_sun_cascades[0].reset_chain = true;
    m_sun_cascades[0].size = ps_ssfx_shadow_cascades.x; //20
    m_sun_cascades[0].bias = m_sun_cascades[0].size * fBias;

    m_sun_cascades[1].size = ps_ssfx_shadow_cascades.y; //40
    m_sun_cascades[1].bias = m_sun_cascades[1].size * fBias;

    m_sun_cascades[2].size = ps_ssfx_shadow_cascades.z; //160
    m_sun_cascades[2].bias = m_sun_cascades[2].size * fBias;

    // 	for( u32 i = 0; i < cascade_count; ++i )
    // 	{
    // 		m_sun_cascades[i].size = size;
    // 		size *= MAP_GROW_FACTOR;
    // 	}
    /// 	m_sun_cascades[m_sun_cascades.size()-1].size = 80;
}

#if RENDER == R_R4
static bool needs_sun_shadow_update(const CRender& renderer, u32 i)
{
    return !renderer.o.ssfx_core || renderer.m_sun_frame[i] == 0 || Device.dwFrame > renderer.m_sun_frame[i];
}
#endif

static u32 sun_update_mask(const CRender& renderer)
{
    u32 mask = 0;
    for (u32 i = 0; i < light::DirectionalDataCount; ++i)
    {
#if RENDER == R_R4
        if (!needs_sun_shadow_update(renderer, i))
            continue;
#endif
        mask |= 1u << i;
    }
    return mask;
}

// Only schedule refreshed maps. A single cascade stays on the calling worker.
template <typename Gather>
static u32 gather_sun_graphs(u32 mask, bool parallel, bool far_first, const Gather& gather)
{
    u32 indices[light::DirectionalDataCount];
    u32 count = 0;
    for (u32 i = 0; i < light::DirectionalDataCount; ++i)
        if (mask & (1u << i))
            indices[count++] = i;

    if (parallel && count > 1)
        xr_parallel_for<u32>(0, count, [&](u32 i)
                             {
                                 gather(indices[far_first ? count - 1 - i : i]);
                             });
    else
        for (u32 i = 0; i < count; ++i)
            gather(indices[i]);
    return count;
}

static u32 sun_resolution(const CRender& renderer, u32 i)
{
#if RENDER == R_R4
    if (renderer.o.ssfx_core)
        return renderer.Target->rt_sun_smap_depth[i]->dwWidth;
#endif
    return renderer.o.smapsize;
}

static void allocate_sun_graphs(CRender& renderer)
{
    for (u32 i = 0; i < light::DirectionalDataCount; ++i)
    {
        auto& id = renderer.m_sun_contexts[i];
        VERIFY(id == CDSGraphManagerPool::ContextInvalid);
        id = static_cast<CDSGraphManagerPool::GraphContextID>(u32(CDSGraphManagerPool::ContextSunCascade0) + i);
        renderer.DSGraphPool.acquire_graph(id, u32(0),
                                           u32(STYPE_RENDERABLE + STYPE_RENDERABLESHADOW),
                                           {true, false, false, false, true, false, false}, CRender::PHASE_SMAP);
    }
}

// Build the complete ray chain, including cached maps. Only the regular sun task
// publishes the resulting transforms to the light, after validating the view.
static void prepare_sun_chain(CRender& renderer, sun::cascade* cascades, const Fmatrix& inverse,
                              const Fvector& eye, const Fvector& view_dir, const Fvector& position, const Fvector& direction)
{
    sun::cascade_frame frame;
    frame.cascades = cascades;
    frame.fullxform_inv = inverse;
    frame.eye = eye;
    frame.view_dir = view_dir;
    frame.light_dir = direction;
    frame.L_pos = position;
    frame.L_dir.set(direction).normalize();

    Fvector L_right;
    L_right.set(1, 0, 0);
    if (_abs(L_right.dotproduct(frame.L_dir)) > .99f)
        L_right.set(0, 0, 1);
    frame.L_up.crossproduct(frame.L_dir, L_right).normalize();
    L_right.crossproduct(frame.L_up, frame.L_dir).normalize();
    frame.mdir_View.build_camera_dir(frame.L_pos, frame.L_dir, frame.L_up);

    Fplane light_top_plane;
    light_top_plane.build_unit_normal(frame.L_pos, frame.L_dir);
    frame.light_distance = light_top_plane.classify(eye);
    for (u32 i = 0; i < light::DirectionalDataCount; ++i)
        renderer.calculate_sun_cascade(i, frame);
}

#if RENDER == R_R4
void CRender::start_early_sun()
{
    VERIFY(!early_sun.active && !m_sun_pending);
    if (!pOutdoorSector || !Lights.sun_original || !Lights.sun_adapted || o.sunstatic ||
        !ps_r2_ls_flags.test(R2FLAG_SUN) || Core.ParamsData.test(ECoreParams::r4_dev))
        return;

    const auto& env = *g_pGamePersistent->Environment().CurrentEnv;
    if (env.sun_dir.y >= 0.f || u_diffuse2s(
                                    env.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
                                    env.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
                                    env.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z) <= EPS)
        return;

    auto& staged = early_sun;
    staged.update_mask = sun_update_mask(*this);
    if (!staged.update_mask)
        return;

    PROF_EVENT("Early sun: launch", PROF_CAT(Visibility));
    staged.sector = pOutdoorSector;
    Fvector direction;
    CLight_DB::sun_transform(early.camera->eye, env.sun_dir, direction, staged.position);
    staged.direction.normalize(direction); // Match light::set_rotation.
    for (u32 i = 0; i < staged.cascades.size(); ++i)
    {
        auto& cascade = staged.cascades[i];
        cascade.size = m_sun_cascades[i].size;
        cascade.reset_chain = m_sun_cascades[i].reset_chain;
        cascade.resolution = sun_resolution(*this, i);
        staged.ready[i].reset();
    }
    staged.cascades.back().reset_chain |= Target->need_to_render_sunshafts();
    allocate_sun_graphs(*this);
    staged.active = true;

    // Both halves belong to the same group, submitted and joined on the main
    // thread. Each late gather waits only for the graph it will append to.
    sun_calculate_task.run([this, camera = early.camera, check_textures = bool(o.support_rt_arrays)]
                           {
                               PROF_EVENT("Early sun: static", PROF_CAT(Visibility));
                               auto& staged = early_sun;
                               prepare_sun_chain(*this, staged.cascades.data(), camera->inv_transform, camera->eye,
                                                 camera->direction, staged.position, staged.direction);
                               PROF_TAG("Early sun update mask", staged.update_mask);
                               gather_sun_graphs(staged.update_mask, true, true, [this, camera, check_textures](u32 i)
                                                 {
                                                     PROF_EVENT("Early sun: gather cascade", PROF_CAT(Visibility));
                                                     PROF_TAG("Sun cascade index", i);
                                                     auto& cascade = early_sun.cascades[i];
                                                     auto& graph = DSGraphPool.get_context(m_sun_contexts[i]);
                                                     graph.staged_view = camera;
                                                     graph.shadow_textures_ready = check_textures;
                                                     graph.traverse(early_sun.sector, cascade.cull_frustum, cascade.cull_COP, cascade.cull_xform);
                                                     graph.r_dsgraph_capture_static();
                                                     graph.staged_view = nullptr;
                                                     early_sun.ready[i].set();
                                                 });
                           });
}

bool CRender::early_sun_matches() const
{
    const auto& staged = early_sun;
    const auto* sun_light = static_cast<const light*>(Lights.sun_adapted._get());
    if (staged.sector != pOutdoorSector || staged.update_mask != sun_update_mask(*this) ||
        memcmp(&early.camera->inv_transform, &Device.mInvFullTransform, sizeof(Device.mInvFullTransform)) ||
        memcmp(&staged.direction, &sun_light->direction, sizeof(Fvector)) ||
        memcmp(&staged.position, &sun_light->position, sizeof(Fvector)))
        return false;

    const bool shafts = Target->need_to_render_sunshafts();
    for (u32 i = 0; i < staged.cascades.size(); ++i)
    {
        const auto& cascade = staged.cascades[i];
        const bool reset = m_sun_cascades[i].reset_chain || (i == SE_SUN_FAR && shafts);
        if (cascade.reset_chain != reset || cascade.size != m_sun_cascades[i].size ||
            cascade.resolution != sun_resolution(*this, i))
            return false;
    }
    return true;
}

void CRender::discard_early_sun()
{
    PROF_EVENT("Early sun: discard", PROF_CAT(Visibility));
    VERIFY(early_sun.active && !m_sun_pending);
    sun_calculate_task.wait();
    for (auto& id : m_sun_contexts)
    {
        DSGraphPool.reset_context(id);
        DSGraphPool.release_context(id);
        id = CDSGraphManagerPool::ContextInvalid;
    }
    early_sun.active = false;
}
#endif

void CRender::calculate_sun_cascades()
{
    PROF_EVENT("calculate_sun_cascades", PROF_CAT(Rendering))
    VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

    const float grass_cascades = Details && Details->dtSlots && psDeviceFlags2.test(rsGrassShadow)
                                     ? ps_ssfx_grass_shadows.x
                                     : 0.f;
    const float grass_shadow_fade = dm_fade * dm_fade * ps_ssfx_grass_shadows.y;
    for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
    {
        m_sun_cascades[cascade_ind].draw_grass = cascade_ind < grass_cascades;
        m_sun_cascades[cascade_ind].grass_shadow_fade = grass_shadow_fade;
    }

    light* sun_light = (light*)Lights.sun_adapted._get();
    u32 update_mask;
#if RENDER == R_R4
    if (early_sun.active)
        update_mask = early_sun.update_mask; // Only these graphs will signal readiness.
    else
#endif
    {
        update_mask = sun_update_mask(*this);
        allocate_sun_graphs(*this);
        for (u32 i = 0; i < m_sun_cascades.size(); ++i)
            m_sun_cascades[i].resolution = sun_resolution(*this, i);
        const bool reset = m_sun_cascades.back().reset_chain;
        m_sun_cascades.back().reset_chain |= Target->need_to_render_sunshafts();
        prepare_sun_chain(*this, m_sun_cascades.data(), Device.mInvFullTransform, Device.vCameraPosition,
                          Device.vCameraDirection, sun_light->position, sun_light->direction);
        m_sun_cascades.back().reset_chain = reset;
    }

    const auto gather_cascade = [this](u32 cascade_ind)
    {
        PROF_EVENT("Gather Cascade", PROF_CAT(Rendering));
        PROF_TAG("Sun cascade index", cascade_ind);
        VERIFY(cascade_ind < light::DirectionalDataCount);

        CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
        sun::cascade& cascade = m_sun_cascades[cascade_ind];

#if RENDER == R_R4
        if (early_sun.active)
        {
            {
                PROF_EVENT("Early sun: join cascade", PROF_CAT(Visibility));
                early_sun.ready[cascade_ind].wait();
            }
            // Static capture already checked its textures. Preserve any veto.
            dsgraph.r_dsgraph_capture_dynamic();
            return;
        }
        // Each gather owns its graph until the parallel capture joins.
        dsgraph.shadow_textures_ready = o.mt_render && o.support_rt_arrays;
#endif
        dsgraph.traverse(pOutdoorSector, cascade.cull_frustum, cascade.cull_COP, cascade.cull_xform);
        dsgraph.r_dsgraph_capture(false, true);
    };

    for (u32 i = 0; i < m_sun_cascades.size(); ++i)
        m_sun_cascades[i].update_shadow = (update_mask & (1u << i)) != 0;

    const u32 gather_count = gather_sun_graphs(update_mask, o.mt_calculate, false, gather_cascade);
    PROF_TAG("Sun cascades gathered", gather_count);

    // An early batch always refreshes at least one map. Each ready signal
    // follows preparation of the whole chain, including the cached transforms.
    for (u32 i = 0; i < m_sun_cascades.size(); ++i)
    {
        auto& cascade = m_sun_cascades[i];
#if RENDER == R_R4
        if (early_sun.active)
        {
            // Frame begin installed the immediate pipeline defaults after this
            // graph was acquired. Clear only the backend, keeping both queues.
            DSGraphPool.get_context(m_sun_contexts[i]).cmd_list.Invalidate();
            const auto& staged = early_sun.cascades[i];
            cascade.resolution = staged.resolution;
            cascade.xform = staged.xform;
            cascade.cull_xform = staged.cull_xform;
        }
        // Bind after OnFrameBegin for every cascade, including cached maps
        // whose accumulation still records into a dedicated command list.
        if (o.mt_render)
            DSGraphPool.bind_shadow_backend(m_sun_contexts[i]);
#endif
        auto& map = sun_light->X.D[i];
        map.minX = map.minY = 0;
        map.maxX = map.maxY = s32(cascade.resolution) - 1;
        map.combine = cascade.cull_xform;
    }
}

namespace
{
    // Playback executes each shadow map and its lighting together. Keep the
    // same order on the immediate context, including cached cascades.
    bool defer_sun_accumulation(const CRender& renderer)
    {
#if RENDER == R_R4
        return renderer.o.mt_render && renderer.o.support_rt_arrays;
#else
        return renderer.o.support_rt_arrays;
#endif
    }

    bool has_forward_sun_shadows(const CDSGraphManager& dsgraph)
    {
        const auto& graph = dsgraph.RGraph;
        return graph.mapStaticPasses[1][0].size() || graph.mapDynamicPasses[1][0].size() ||
               graph.mapStaticSorted.Sorted.size() || graph.mapDynamicSorted.Sorted.size();
    }

#if RENDER == R_R4
    bool can_record_sun_cascades(CRender& renderer)
    {
        // Check the entire batch before any cascade consumes packets or updates its shadow cache.
        bool draw_grass = false;
        for (u32 i = 0; i < renderer.m_sun_cascades.size(); ++i)
        {
            if (!renderer.m_sun_cascades[i].update_shadow)
                continue;

            const auto& dsgraph = renderer.DSGraphPool.get_context(renderer.m_sun_contexts[i]);
            // The sorted pass also performs an immediate-context copy in render_sorted_hud.
            if (!dsgraph.shadow_textures_ready || has_forward_sun_shadows(dsgraph))
                return false;

            const auto& graph = dsgraph.RGraph;
            if (graph.mapStaticPasses[0][0].empty() && graph.mapDynamicPasses[0][0].empty())
                continue;

            draw_grass |= renderer.m_sun_cascades[i].draw_grass;
        }
        return !draw_grass || renderer.Details->CanBindTexturesAsync();
    }
#endif
}

void CRender::render_sun_cascades()
{
    PROF_EVENT("Sun: record cascades", PROF_CAT(Rendering));
    VERIFY(m_sun_pending);
    VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

    const bool defer_accumulation = defer_sun_accumulation(*this);
    const auto render_cascade = [this, defer_accumulation](u32 cascade_ind)
    {
#if RENDER == R_R4
        VERIFY(!o.mt_render || DSGraphPool.get_context(m_sun_contexts[cascade_ind]).cmd_list.context_id == cascade_ind);
#endif
        render_sun_cascade(cascade_ind);
        if (!defer_accumulation)
            accumulate_cascade(cascade_ind);
    };

#if RENDER == R_R4
    if (defer_accumulation && m_sun_recording != SunRecording::Serial)
    {
        if (can_record_sun_cascades(*this))
        {
            xr_parallel_for<u32>(0, u32(m_sun_cascades.size()), render_cascade);
            return;
        }
        if (m_sun_recording == SunRecording::Async)
        {
            // Leave all graphs intact for the render thread after it joins this task.
            m_sun_recording = SunRecording::Serial;
            return;
        }
    }
#endif
    for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
        render_cascade(cascade_ind);
}

namespace
{
    void finish_sun_shadow_map(CRender& renderer, u32 cascade_ind, CDSGraphManager& dsgraph, bool draw_forward)
    {
        CBackend& commands = dsgraph.render_backend();
        const sun::cascade& cascade = renderer.m_sun_cascades[cascade_ind];
        if (cascade.draw_grass)
        {
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT_CTX(commands, SE_SUN_SMAP_GRASS);
#endif
            renderer.Details->Render(commands, dsgraph.get_phase(), cascade.grass_shadow_fade);
        }

        light* sun = (light*)renderer.Lights.sun_adapted._get();
        sun->X.D[cascade_ind].transluent = draw_forward;
        if (draw_forward)
        {
#if RENDER == R_R4
            renderer.begin_smap_pass(cascade_ind, true);
#else
            renderer.Target->phase_smap_direct_tsh(commands, sun, cascade_ind);
#endif
            dsgraph.r_dsgraph_render_graph(1);
            dsgraph.r_dsgraph_render_sorted();
        }
    }
}

void CRender::sync_sun_cascades()
{
    wait_sun_calculation();

    if (!m_sun_pending)
        return;

#if RENDER == R_R4
    if (m_sun_recording != SunRecording::Async)
#endif
        render_sun_cascades();
#if RENDER == R_R4
    m_sun_recording = SunRecording::Pending;
#endif

    flush_sun_cascades();
    m_sun_pending = false;
}

void CRender::flush_sun_cascades()
{
    CBackend& cmd_list = RCache;

#if RENDER == R_R4
    VERIFY(m_sun_cascades.size() == light::DirectionalDataCount);

    if (defer_sun_accumulation(*this))
    {
        for (u32 cascade_ind = 0; cascade_ind < m_sun_cascades.size(); ++cascade_ind)
            accumulate_cascade(cascade_ind);
    }

    // Only command-list playback resets the immediate pipeline.
    if (o.mt_render)
        cmd_list.Invalidate();

#endif

    cmd_list.set_xform_world(Fidentity);
    cmd_list.set_xform_view(Device.mView);
    cmd_list.set_xform_project(Device.mProject);
}

#if RENDER == R_R4
void CRender::begin_smap_pass(u32 cascade_ind, bool translucent_shadows)
{
    VERIFY(cascade_ind < light::DirectionalDataCount);
    CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
    CBackend& cmd_list = dsgraph.render_backend();
    VERIFY(cmd_list.context_id == (o.mt_render ? cascade_ind : CHW::IMM_CTX_ID));

    if (translucent_shadows)
    {
        cmd_list.set_ColorWriteEnable();
        RImplementation.rmNormal(cmd_list);
        FLOAT ColorRGBA[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        cmd_list.ClearRT(cmd_list.get_RT(), ColorRGBA);
    }
    else
    {
        ref_rt shadow_rt = o.ssfx_core ? Target->rt_sun_smap_depth[cascade_ind] : Target->rt_smap_depth;
        shadow_rt->set_slice_write(cmd_list.context_id, o.ssfx_core ? 0 : cascade_ind);
        ID3DDepthStencilView* const zb = shadow_rt->get_ZB(cmd_list.context_id);
        cmd_list.set_pass_targets(Target->rt_smap_surf, nullptr, nullptr, shadow_rt);
        cmd_list.ClearZB(zb, 1.0f);
        cmd_list.set_Stencil(FALSE);
    }
}
#endif

void CRender::calculate_sun_cascade(u32 cascade_ind, sun::cascade_frame& frame)
{
    PROF_EVENT("Calculate Cascade", PROF_CAT(Rendering));
    VERIFY(cascade_ind < light::DirectionalDataCount);
    sun::cascade& cascade = frame.cascades[cascade_ind];

    CFrustum& cull_frustum = cascade.cull_frustum;
    xr_vector<Fplane> cull_planes;
    Fvector3& cull_COP = cascade.cull_COP;
    Fmatrix& cull_xform = cascade.cull_xform;
    const float view_dim = float(cascade.resolution);
    Fmatrix m_viewport = {
        view_dim / 2.f, 0.f, 0.f, 0.f,
        0.f, -view_dim / 2.f, 0.f, 0.f,
        0.f, 0.f, 1.f, 0.f,
        view_dim / 2.f, view_dim / 2.f, 0.f, 1.f};
    Fmatrix m_viewport_inv;
    m_viewport_inv.invert(m_viewport);

    {
        PROF_EVENT("Render Cascade: Prepass", PROF_CAT(Rendering));

        // Compute volume(s) - something like a frustum for infinite directional light
        // Also compute virtual light position and sector it is inside
        {
            FPU::m64r();
            //******************************* Need to be placed after cuboid built **************************

            // COP - 100 km away
            cull_COP.mad(frame.eye, frame.light_dir, -tweak_COP_initial_offs);

            // Create approximate ortho-xform
            // view: auto find 'up' and 'right' vectors
            Fmatrix mdir_View, mdir_Project;
            mdir_View = frame.mdir_View;

            //////////////////////////////////////////////////////////////////////////
#ifdef _DEBUG
            typedef FixedConvexVolume<true> t_cuboid;
#else
            typedef FixedConvexVolume<false> t_cuboid;
#endif

            t_cuboid light_cuboid;
            light_cuboid.view_frustum_rays.clear();
            {
                // Initialize the first cascade rays, then each cascade will initialize rays for next one.
                if (cascade_ind == 0 || cascade.reset_chain)
                {
                    Fvector3 near_p, edge_vec;
                    for (int p = 0; p < 4; p++)
                    {
                        near_p = wform(frame.fullxform_inv, sun::corners[sun::facetable[4][p]]);

                        edge_vec = wform(frame.fullxform_inv, sun::corners[sun::facetable[5][p]]);
                        edge_vec.sub(near_p);
                        edge_vec.normalize();

                        light_cuboid.view_frustum_rays.push_back(sun::ray(near_p, edge_vec));
                    }
                }
                else
                    light_cuboid.view_frustum_rays = cascade.rays;

                light_cuboid.view_ray.P = frame.eye;
                light_cuboid.view_ray.D = frame.view_dir;
                light_cuboid.light_ray.P = frame.L_pos;
                light_cuboid.light_ray.D = frame.L_dir;
            }

            float map_size = cascade.size;
            D3DXMatrixOrthoOffCenterLH((D3DXMATRIX*)&mdir_Project, -map_size * 0.5f, map_size * 0.5f, -map_size * 0.5f,
                                       map_size * 0.5f, 0.1, frame.light_distance + map_size);

            // snap view-position to pixel
            cull_xform.mul(mdir_Project, mdir_View);
            Fmatrix cull_xform_inv;
            cull_xform_inv.invert(cull_xform);

            //		light_cuboid.light_cuboid_points.reserve		(9);
            for (int p = 0; p < 8; p++)
                light_cuboid.light_cuboid_points[p] = wform(cull_xform_inv, sun::corners[p]);

            // only side planes
            for (int plane = 0; plane < 4; plane++)
            {
                for (int pt = 0; pt < 4; pt++)
                    light_cuboid.light_cuboid_polys[plane].points[pt] = sun::facetable[plane][pt];
            }

            Fvector lightXZshift;
            light_cuboid.compute_caster_model_fixed(cull_planes, lightXZshift, cascade.size, cascade.reset_chain);

            // Initialize rays for the next cascade
            if (cascade_ind < light::DirectionalDataCount - 1)
                frame.cascades[cascade_ind + 1].rays = light_cuboid.view_frustum_rays;

#ifdef _DEBUG
            static bool draw_debug = false;
            if (draw_debug && cascade_ind == 0)
                for (u32 it = 0; it < cull_planes.size(); it++)
                    RImplementation.Target->dbg_addplane(cull_planes[it], it * 0xFFF);
#endif

            Fvector cam_shifted = frame.L_pos;
            cam_shifted.add(lightXZshift);

            // rebuild the view transform with the shift.
            mdir_View.identity();
            mdir_View.build_camera_dir(cam_shifted, frame.L_dir, frame.L_up);
            cull_xform.identity();
            cull_xform.mul(mdir_Project, mdir_View);
            cull_xform_inv.invert(cull_xform);

            // Create frustum for query
            cull_frustum._clear();
            for (u32 p = 0; p < cull_planes.size(); p++)
                cull_frustum._add(cull_planes[p]);

            {
                Fvector cam_proj = frame.eye;
                const float align_aim_step_coef = 4.f;
                cam_proj.set(floorf(cam_proj.x / align_aim_step_coef) + align_aim_step_coef / 2,
                             floorf(cam_proj.y / align_aim_step_coef) + align_aim_step_coef / 2,
                             floorf(cam_proj.z / align_aim_step_coef) + align_aim_step_coef / 2);
                cam_proj.mul(align_aim_step_coef);
                Fvector cam_pixel = wform(cull_xform, cam_proj);
                cam_pixel = wform(m_viewport, cam_pixel);
                Fvector shift_proj = lightXZshift;
                cull_xform.transform_dir(shift_proj);
                m_viewport.transform_dir(shift_proj);

                const float align_granularity = 4.f;
                shift_proj.x = shift_proj.x > 0 ? align_granularity : -align_granularity;
                shift_proj.y = shift_proj.y > 0 ? align_granularity : -align_granularity;
                shift_proj.z = 0;

                cam_pixel.x = cam_pixel.x / align_granularity - floorf(cam_pixel.x / align_granularity);
                cam_pixel.y = cam_pixel.y / align_granularity - floorf(cam_pixel.y / align_granularity);
                cam_pixel.x *= align_granularity;
                cam_pixel.y *= align_granularity;
                cam_pixel.z = 0;

                cam_pixel.sub(shift_proj);

                m_viewport_inv.transform_dir(cam_pixel);
                cull_xform_inv.transform_dir(cam_pixel);
                Fvector diff = cam_pixel;
                static float sign_test = -1.f;
                diff.mul(sign_test);
                Fmatrix adjust;
                adjust.translate(diff);
                cull_xform.mulB_44(adjust);
            }

            cascade.xform = cull_xform;

            // full-xform
            FPU::m24r();
        }
    }
}

void CRender::render_sun_cascade(u32 cascade_ind)
{
    PROF_EVENT("Render Cascade", PROF_CAT(Rendering));
    light* fuckingsun = (light*)Lights.sun_adapted._get();
    CDSGraphManager& dsgraph = DSGraphPool.get_context(m_sun_contexts[cascade_ind]);
#if RENDER == R_R4
    if (o.ssfx_core)
    {
        const bool update_shadow = m_sun_cascades[cascade_ind].update_shadow;
        if (update_shadow)
        {
            m_sun_frame[cascade_ind] = Device.dwFrame + u32(ps_ssfx_sun_delay[cascade_ind]);
            m_sun_savematrix[cascade_ind] = m_sun_cascades[cascade_ind].cull_xform;
        }
        fuckingsun->X.D[cascade_ind].combine = m_sun_savematrix[cascade_ind];
        if (!update_shadow)
            return; // Accumulation still runs and releases this graph context.
    }
#endif

    // Finalize & Cleanup
    {
        PROF_EVENT("Render Cascade: SMAP Finalize", PROF_CAT(Rendering));

        // Render shadow-map
        //. !!! We should clip based on shrinked frustum (again)
        {
            bool bDeffered_Shadows = dsgraph.RGraph.mapStaticPasses[0][0].size() || dsgraph.RGraph.mapDynamicPasses[0][0].size();
            const bool bForward_Shadows = has_forward_sun_shadows(dsgraph);
            // Clear every refreshed map, even if this cascade has no casters.
            CBackend& commands = dsgraph.render_backend();
#if RENDER == R_R4
            dxPixEventWrapper map_scope(commands, sun_map_names[cascade_ind]);
            begin_smap_pass(cascade_ind, false);
#else
            Target->phase_smap_direct(commands, fuckingsun, cascade_ind);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT_CTX(commands, SE_SUN_SMAP);
#endif
#if RENDER == R_R2
            if (bDeffered_Shadows || bForward_Shadows || m_sun_cascades[cascade_ind].draw_grass)
#else
            if (bDeffered_Shadows || bForward_Shadows)
#endif
            {
                commands.set_xform_world(Fidentity);
                commands.set_xform_view(Fidentity);
                commands.set_xform_project(fuckingsun->X.D[cascade_ind].combine);
#if RENDER == R_R4 && XRCORE_PROFILER == PROFILER_OPTICK
                TreeInstanceProfile::sun(dsgraph.RGraph.mapStaticPasses, cascade_ind);
#endif
                dsgraph.r_dsgraph_render_graph(0);

#if RENDER == R_R4
                // Keep opaque recording early, then resume on this same cascade
                // context before the translucent pass changes the shadow state.
                if (m_sun_cascades[cascade_ind].draw_grass && m_sun_recording == SunRecording::Async)
                {
                    PROF_EVENT("Sun grass: wait for detail frame", PROF_CAT(Rendering));
                    m_detail_frame_ready.wait();
                    if (m_cancel_sun_details.load(std::memory_order_acquire))
                        return;
                }
#endif
                finish_sun_shadow_map(*this, cascade_ind, dsgraph, bForward_Shadows);
            }
        }

        // End SMAP-render
    }
}

void CRender::accumulate_cascade(u32 cascade_ind)
{
    PROF_EVENT("Render Cascade: Accumulate", PROF_CAT(Rendering));
    VERIFY(cascade_ind < m_sun_cascades.size());

    CDSGraphManagerPool::GraphContextID& context_id = m_sun_contexts[cascade_ind];
    VERIFY(context_id != CDSGraphManagerPool::ContextInvalid);
    CDSGraphManager& dsgraph = DSGraphPool.get_context(context_id);

#if RENDER == R_R4
    CBackend& cmd_list = dsgraph.render_backend();
#else
    CBackend& cmd_list = RCache;
    cmd_list.Invalidate();
    DSGraphPool.release_context(context_id);
    context_id = CDSGraphManagerPool::ContextInvalid;
#endif

#if RENDER == R_R4
    // The worker has finished the map. Append the boundary timestamps before
    // recording lighting, keeping both passes in the same DX11 command list.
    u32 lighting = gpu_timeline::no_scope;
    if (ps_r__gpu_timeline)
    {
        if (o.mt_render && m_sun_cascades[cascade_ind].update_shadow)
        {
            const u32 map = gpu_timeline::scope_begin(sun_map_names[cascade_ind]);
            gpu_timeline::scope_end(map, &cmd_list);
        }
        lighting = gpu_timeline::scope_begin(sun_light_names[cascade_ind], o.mt_render ? &cmd_list : nullptr);
    }
    Target->rt_smap_depth->set_slice_read(cascade_ind);
#endif

#if defined(USE_DX10) || defined(USE_DX11)
    if (Target->use_minmax_sm_this_frame())
    {
        PIX_EVENT_CTX(cmd_list, SE_SUN_NEAR_MINMAX_GENERATE);
#if RENDER == R_R4
        Target->create_minmax_SM(cmd_list, cascade_ind);
#else
        Target->create_minmax_SM(cmd_list);
#endif
    }
#endif

    sun::cascade& cascade = m_sun_cascades[cascade_ind];
    if (cascade_ind == SE_SUN_NEAR)
    {
#if defined(USE_DX10) || defined(USE_DX11)
        PIX_EVENT_CTX(cmd_list, SE_SUN_NEAR);
#endif
        Target->accum_direct_cascade(cmd_list, SE_SUN_NEAR, cascade.xform, cascade.xform, cascade.bias);
    }
    else if (cascade_ind < m_sun_cascades.size() - 1)
    {
#if defined(USE_DX10) || defined(USE_DX11)
        PIX_EVENT_CTX(cmd_list, SE_SUN_MIDDLE);
#endif
        Target->accum_direct_cascade(cmd_list, SE_SUN_MIDDLE, cascade.xform,
                                     m_sun_cascades[cascade_ind - 1].xform, cascade.bias);
    }
    else
    {
#if defined(USE_DX10) || defined(USE_DX11)
        PIX_EVENT_CTX(cmd_list, SE_SUN_FAR);
#endif
        Target->accum_direct_cascade(cmd_list, SE_SUN_FAR, cascade.xform,
                                     m_sun_cascades[cascade_ind - 1].xform, cascade.bias);
    }

#if RENDER == R_R4
    if (o.mt_render)
        cmd_list.submit();
    if (lighting != gpu_timeline::no_scope)
        gpu_timeline::scope_end(lighting);

    DSGraphPool.release_context(context_id);
    context_id = CDSGraphManagerPool::ContextInvalid;
#endif
}
