#include "stdafx.h"
#include "../../xrEngine/xr_object.h"
#include "FBasicVisual.h"
#include "SkeletonCustom.h"

extern int ps_r2_shadow_omnipart_vischeck;

static constexpr u32 StaticCacheWarmupFrames = 32;

namespace
{
    void swap_static_graph(CDSGraphManager& first, CDSGraphManager& second)
    {
        std::swap(first.RGraph.mapStaticPasses, second.RGraph.mapStaticPasses);
        std::swap(first.RGraph.mapStaticSorted, second.RGraph.mapStaticSorted);
    }

    class ScopedStaticGraphTransfer
    {
    public:
        ScopedStaticGraphTransfer(CDSGraphManager& cache, CDSGraphManager& context, bool enabled)
            : m_cache(cache), m_context(context), m_enabled(enabled)
        {
            if (m_enabled)
                swap_static_graph(m_cache, m_context);
        }

        ~ScopedStaticGraphTransfer()
        {
            if (m_enabled)
                swap_static_graph(m_cache, m_context);
        }

        ScopedStaticGraphTransfer(const ScopedStaticGraphTransfer&) = delete;
        ScopedStaticGraphTransfer& operator=(const ScopedStaticGraphTransfer&) = delete;

    private:
        CDSGraphManager& m_cache;
        CDSGraphManager& m_context;
        bool m_enabled;
    };

    constexpr u32 ShadowSpatialMask = STYPE_RENDERABLE | STYPE_RENDERABLESHADOW;

    // Spatial database reads need no graph or D3D context. Keep all portal traversal,
    // object callbacks and queue construction in the original atlas order.
    class LocalShadowQueries
    {
        struct Query
        {
            light* source;
            CFrustum frustum;
            xr_vector<ISpatialShared> candidates;
        };

        xr_vector<Query> queries;
        xr_task_group tasks;
        u32 count = 0;
        u32 next = 0;
        bool pending = false;

        void query_range(u32 first, u32 end)
        {
            for (u32 i = first; i < end; ++i)
            {
                auto& query = queries[i];
                g_SpatialSpace->q_frustum(query.candidates, ISpatial_DB::O_ORDERED, ShadowSpatialMask, query.frustum);
            }
        }

        void join()
        {
            if (!pending)
                return;
            PROF_EVENT("Local queries: join", PROF_CAT(Visibility));
            tasks.wait();
            pending = false;
        }

    public:
        void begin(const xr_vector<light*>& source, bool enabled)
        {
            VERIFY(!pending);
            count = next = 0;
            if (!enabled || !psDeviceFlags.test(rsDrawDynamic))
                return;

            PROF_EVENT("Local queries: prepare", PROF_CAT(Visibility));
            const u16 sid = source.back()->vis.smap_ID;
            for (auto it = source.rbegin(); it != source.rend() && (*it)->vis.smap_ID == sid; ++it)
            {
                light* L = *it;
                if (!L->SpatialComponent->spatial.sector ||
                    std::any_of(std::begin(L->decor_object), std::end(L->decor_object), [](CObject* obj)
                                {
                                    return obj != nullptr;
                                }))
                    continue;

                if (count == queries.size())
                    queries.emplace_back();
                queries[count++].source = L;
            }

            // One range stays on the render thread. Avoid scheduling tiny tasks.
            constexpr u32 minPerRange = 3;
            const u32 ranges = std::min(count / minPerRange, u32(ps_r2_mt_light_query_workers) + 1);
            if (ranges < 2)
            {
                count = 0;
                return;
            }

            const u32 mainCount = count / ranges;
            const bool overlap = ps_r2_mt_light_query_overlap != 0;
            next = overlap ? mainCount : 0;
            PROF_TAG("Local query workers", ranges - 1);
            PROF_TAG("Local queries on workers", count - mainCount);
            PROF_TAG("Local query overlap", u32(overlap));
            for (u32 i = next; i < count; ++i)
                queries[i].frustum = queries[i].source->X.S.frustum;

            pending = true;
            for (u32 range = 1; range < ranges; ++range)
            {
                const u32 first = count * range / ranges;
                const u32 end = count * (range + 1) / ranges;
                tasks.run([this, first, end]()
                          {
                              PROF_EVENT("Local queries: batch", PROF_CAT(Visibility));
                              query_range(first, end);
                          });
            }

            // With overlap enabled the first lights query inline as part of normal
            // capture. Otherwise complete all queries before the first callback.
            if (!overlap)
            {
                {
                    PROF_EVENT("Local queries: main batch", PROF_CAT(Visibility));
                    query_range(0, mainCount);
                }
                join();
            }
        }

        xr_vector<ISpatialShared>* take(light* L)
        {
            if (next == count || queries[next].source != L)
                return nullptr;
            join();
            return &queries[next++].candidates;
        }

        void finish()
        {
            join();
            VERIFY(next == count);
            // Release spatial references even if a light skipped dynamic capture.
            for (u32 i = 0; i < count; ++i)
                queries[i].candidates.clear();
        }
    };
}

#if RENDER == R_R4
#include "../../xrEngine/Fmesh.h"
#include "../xrRenderPC_R4/r4_light_shadows.h"
#endif

bool check_grass_shadow(light* L, CFrustum VB)
{
    // A zero cascade count also disables local-light grass shadows.
    if (ps_ssfx_grass_shadows.x < 1)
        return false;
    if (!psDeviceFlags2.test(rsGrassShadow) ||
        !ps_r2_ls_flags.test(R2FLAG_LIGHTS_DETAILS))
        return false;

    // Inside the range?
    if (L->vis.distance > ps_ssfx_grass_shadows.z)
        return false;

    // Is in view? L->vis.visible?
    u32 mask = 0xff;
    if (!VB.testSphere(L->position, L->range * 0.6f, mask))
        return false;

    return true;
}

void CRender::render_lights(CBackend& cmd_list, light_Package& LP)
{
    stats.ls_shadowed_in += (u32)LP.v_shadowed.size();
    stats.ls_unshadowed_point_in += (u32)LP.v_point.size();
    stats.ls_unshadowed_spot_in += (u32)LP.v_spot.size();
    stats.ls_shadowed_peak_in = _max(stats.ls_shadowed_peak_in, (u32)LP.v_shadowed.size());
    //////////////////////////////////////////////////////////////////////////

    {
#if defined(USE_DX10) || defined(USE_DX11)
        PIX_EVENT(SHADOWED_LIGHTS);
#endif
        {
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT(PHASE_VIS_UPDATE);
#endif
            xr_vector<light*>& source = LP.v_shadowed;
            source.erase(std::remove_if(source.begin(), source.end(), [](light* L)
                                        {
                                            if (L->m_parent)
                                            {
                                                if (ps_r2_shadow_omnipart_vischeck)
                                                {
                                                    L->vis_update();
                                                }
                                                else if (L->m_parent->omnipart[0] == L)
                                                {
                                                    L->m_parent->vis_update();
                                                    for (int f = 0; f < 6; f++)
                                                    {
                                                        L->m_parent->omnipart[f]->vis.pending = L->m_parent->vis.pending;
                                                        L->m_parent->omnipart[f]->vis.visible = L->m_parent->vis.visible;
                                                    }
                                                }
                                            }
                                            else
                                                L->vis_update();
                                            if (!L->vis.visible)
                                            {
                                                RImplementation.stats.ls_shadowed_invisible_skipped++;
                                                return true;
                                            }

                                            L->optimize_smap_size();

                                            return false;
                                        }),
                         source.end());
            stats.ls_shadowed_after_vis += (u32)source.size();
            stats.ls_shadowed_peak_after_vis = _max(stats.ls_shadowed_peak_after_vis, (u32)source.size());
        }

        {
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT(PHASE_CALC_POOLS);
#endif
            xr_vector<light*>& source = LP.v_shadowed;
            static xr_vector<light*> refactored;
            refactored.clear();
            u32 total = (u32)source.size();

            for (u16 smap_ID = 0; refactored.size() != total; smap_ID++)
            {
                LP_smap_pool.initialize(o.smapsize);
                std::sort(source.begin(), source.end(), [](light* _1, light* _2)
                          {
                              return _1->X.S.size > _2->X.S.size;
                          });
                source.erase(std::remove_if(source.begin(), source.end(), [smap_ID](light* L)
                                            {
                                                SMAP_Rect R;
                                                if (RImplementation.LP_smap_pool.push(R, L->X.S.size))
                                                {
                                                    L->X.S.posX = R.min.x;
                                                    L->X.S.posY = R.min.y;
                                                    L->vis.smap_ID = smap_ID;
                                                    refactored.push_back(L);
                                                    return true;
                                                }
                                                return false;
                                            }),
                             source.end());
            }

            std::reverse(refactored.begin(), refactored.end());
            LP.v_shadowed = refactored;
        }

#ifdef USE_DX11
        if (!LP.v_shadowed.empty())
            Target->rt_smap_depth->set_slice_read(0);
#endif

        //////////////////////////////////////////////////////////////////////////
        // sort lights by importance???
        // while (has_any_lights_that_cast_shadows) {
        //		if (has_point_shadowed)		->	generate point shadowmap
        //		if (has_spot_shadowed)		->	generate spot shadowmap
        //		switch-to-accumulator
        //		if (has_point_unshadowed)	-> 	accum point unshadowed
        //		if (has_spot_unshadowed)	-> 	accum spot unshadowed
        //		if (was_point_shadowed)		->	accum point shadowed
        //		if (was_spot_shadowed)		->	accum spot shadowed
        //	}
        //	if (left_some_lights_that_doesn't cast shadows)
        //		accumulate them
        static xr_vector<light*> L_spot_s;
        static LocalShadowQueries queries;
        const bool parallel_queries = o.mt_calculate && ps_r2_mt_light_queries;
        const auto calculate_light = [](light* L, CDSGraphManager& dsgraph, bool static_planned,
                                        xr_vector<ISpatialShared>* candidates)
        {
            bool decorative = false;
            for (CObject* object : L->decor_object)
            {
                if (object && !object->getDestroy())
                {
                    object->renderable_Render_safed(&dsgraph);
                    decorative = true;
                }
            }

            if (decorative)
                return true;

            dsgraph.traverse((CSector*)L->SpatialComponent->spatial.sector,
                             L->X.S.frustum, L->position, L->X.S.combine);

            if (!static_planned && L->m_moving_frames < StaticCacheWarmupFrames)
            {
                L->GMLight.RGraph.clear_static<false>();
                dsgraph.r_dsgraph_capture_static();
                swap_static_graph(L->GMLight, dsgraph);
                L->m_moving_frames++;
            }

            dsgraph.r_dsgraph_capture_dynamic(L->ignore_object, candidates);
            return false;
        };

#if RENDER == R_R4
        LocalShadowAtlas atlas(*this);
        atlas.plan_package(LP.v_shadowed, StaticCacheWarmupFrames);
        LocalSpotAccumulation spots(*this, L_spot_s);
#endif
        while (!LP.v_shadowed.empty())
        {
            // if (has_spot_shadowed)
            stats.s_used++;
            {
#if defined(USE_DX10) || defined(USE_DX11)
                PIX_EVENT(GENERATE_SHMAPS);
#endif
                // generate spot shadowmap
                Target->phase_smap_spot_clear(cmd_list);
                xr_vector<light*>& source = LP.v_shadowed;
                const u16 sid = source.back()->vis.smap_ID;
#if RENDER == R_R4
                const u32 atlas_size = atlas.begin(source, StaticCacheWarmupFrames);
                spots.begin(atlas_size);
#endif
                queries.begin(source, parallel_queries);
                while (!source.empty() && source.back()->vis.smap_ID == sid)
                {
                    light* L = source.back();
                    source.pop_back();
#if RENDER == R_R4
                    const auto context_id = atlas.capture_context();
                    const bool static_planned = atlas.has_static_job(L);
#else
                    const auto context_id = DSGraphPool.allocate_context(0, ShadowSpatialMask,
                                                                         {true, false, false, false, true, false, false}, PHASE_SMAP);
                    R_ASSERT(context_id != CDSGraphManagerPool::ContextInvalid);
                    const bool static_planned = false;
#endif
                    CDSGraphManager& dsgraph = DSGraphPool.get_context(context_id);
                    const bool decorative = calculate_light(L, dsgraph, static_planned, queries.take(L));
#if RENDER == R_R4
                    // Overlap the worker's static capture with this light's dynamic callbacks.
                    bool grass_recorded = false;
                    const bool static_recorded = static_planned && atlas.take_static(L, grass_recorded);
#else
                    const bool static_recorded = false;
                    const bool grass_recorded = false;
#endif
                    CBackend& shadow_commands = dsgraph.render_backend();

                    {
#if defined(USE_DX10) || defined(USE_DX11)
                        PIX_EVENT_CTX(shadow_commands, RENDER_SHADOWS);
#endif
                        // A worker owns the cached queues until the atlas is joined.
                        ScopedStaticGraphTransfer static_graph(L->GMLight, dsgraph, !decorative && !static_recorded);

                        const bool bDeferred_Shadows = static_recorded ||
                                                       dsgraph.RGraph.mapStaticPasses[0][0].size() ||
                                                       dsgraph.RGraph.mapDynamicPasses[0][0].size();
                        const bool bForward_Shadows =
                            dsgraph.RGraph.mapStaticPasses[1][0].size() ||
                            dsgraph.RGraph.mapDynamicPasses[1][0].size() ||
                            dsgraph.RGraph.mapStaticSorted.Sorted.size() ||
                            dsgraph.RGraph.mapDynamicSorted.Sorted.size();

                        const bool bGrassShadows = !grass_recorded && Details && Details->dtSlots && check_grass_shadow(L, ViewBase) &&
                                                   L->flags.bShadow && !decorative;
#if RENDER == R_R2
                        const bool has_casters = bDeferred_Shadows || bForward_Shadows || bGrassShadows;
#else
                        const bool has_casters = bDeferred_Shadows || bForward_Shadows;
#endif
                        if (has_casters)
                        {
                            stats.s_merged++;
                            if (!static_recorded || !dsgraph.RGraph.mapDynamicPasses[0][0].empty() ||
                                bGrassShadows || bForward_Shadows)
                            {
                                Target->phase_smap_spot(shadow_commands, L);
                                shadow_commands.set_xform_world(Fidentity);
                                shadow_commands.set_xform_view(L->X.S.view);
                                shadow_commands.set_xform_project(L->X.S.project);
                                if (!static_recorded)
                                {
#if RENDER == R_R4 && XRCORE_PROFILER == PROFILER_OPTICK
                                    TreeInstanceProfile::local(dsgraph.RGraph.mapStaticPasses, false);
#endif
                                    dsgraph.r_dsgraph_render_static(0, false);
                                }
                                dsgraph.r_dsgraph_render_dynamic(0, true);

                                if (bGrassShadows)
                                {
#if RENDER == R_R4
                                    if (dsgraph.is_sector_visible(pOutdoorSector))
                                        if (const auto* grass = Details->PrepareLocalGrass(*L, false))
                                            Details->Render(shadow_commands, dsgraph.get_phase(), -1.f, grass);
#else
                                    Details->Render(shadow_commands, dsgraph.get_phase(), -1.f, L, &dsgraph);
#endif
                                }
                            }

                            L->X.S.transluent = bForward_Shadows;
                            if (bForward_Shadows)
                            {
                                Target->phase_smap_spot_tsh(shadow_commands, L);
                                dsgraph.r_dsgraph_render_static(1, false);
                                dsgraph.r_dsgraph_render_dynamic(1, true);
                                dsgraph.r_dsgraph_render_sorted();
                            }
                        }

                        if (has_casters || (L->flags.bVolumetric && ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS)))
                        {
                            L_spot_s.push_back(L);
#if RENDER == R_R4
                            spots.consider(L);
#endif
                        }
                        else
                            stats.s_finalclip++;
                    }

#if RENDER == R_R4
                    // Preserve the backend and its recording across lights in this atlas.
                    dsgraph.clear_scene();
#else
                    DSGraphPool.release_context(context_id);
#endif
                }
#if RENDER == R_R4
                spots.finish_recording();
#endif
                queries.finish();
#if RENDER == R_R4
                atlas.finish();
#endif
            }
#if RENDER == R_R4
            if (o.mt_render)
                cmd_list.Invalidate();
            cmd_list.set_xform_world(Fidentity);
            cmd_list.set_xform_view(Device.mView);
            cmd_list.set_xform_project(Device.mProject);
            rmNormal(cmd_list);
#else
            cmd_list.Invalidate();
#endif
            //		if (was_spot_shadowed)		->	accum spot shadowed
            if (!L_spot_s.empty())
            {
#if RENDER == R_R4
                // Overlap the next atlas's static and grass recording with this
                // accumulation. Clear, dynamic capture and submission stay in the loop above.
                atlas.prepare_next(LP.v_shadowed, StaticCacheWarmupFrames);
#endif
                PROF_EVENT("ACCUM_SPOT", PROF_CAT(Rendering));
#if RENDER == R_R4
                spots.join();
#endif
#if defined(USE_DX10) || defined(USE_DX11)
                PIX_EVENT(SPOT_LIGHTS_ACCUM_SH);
#endif
                stats.ls_shadowed_rendered += (u32)L_spot_s.size();
                for (u32 cursor = 0; cursor < L_spot_s.size();)
                {
#if RENDER == R_R4
                    if (const u32 submitted = spots.submit_at(cmd_list, cursor))
                    {
                        cursor += submitted;
                        continue;
                    }
#endif
                    light* L = L_spot_s[cursor++];
                    Target->accum_spot(cmd_list, L);
                    render_indirect(cmd_list, L);
#if RENDER == R_R4
                    const auto volume = Target->spot_volume(L);
                    Target->prepare_spot_volume(cmd_list, L, volume);
                    if (volume.draw)
                        Target->draw_spot_volume(cmd_list, L, volume.intensity);
#else
                    if (L->flags.bVolumetric && RImplementation.o.advancedpp && ps_r2_ls_flags.is(R2FLAG_VOLUMETRIC_LIGHTS))
                    {
#ifdef USE_DX10
                        PIX_EVENT(ACCUM_VOLUMETRIC);
#endif
                        if (ps_pfx_volumetric_mode == 1)
                            Target->accum_volumetric_lv(cmd_list, L);
                        else
                            Target->accum_volumetric(cmd_list, L);
                    }
#endif
                }

                L_spot_s.clear();
            }
        }
    }

    {
#if defined(USE_DX10) || defined(USE_DX11)
        PIX_EVENT(UNSHADOWED_LIGHTS);
#else
        PROF_EVENT("UNSHADOWED_LIGHTS");
#endif
        {
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT(POINT_LIGHTS_ACCUM_UNSH);
#endif
            // Point lighting (unshadowed, if left)
            if (!LP.v_point.empty())
            {
                for (light* L : LP.v_point)
                {
                    L->vis_update();
                    if (!L->vis.visible)
                        continue;

                    Target->accum_point(cmd_list, L);
                    ++stats.ls_unshadowed_point_rendered;
                    render_indirect(cmd_list, L);
                }
                LP.v_point.clear();
            }
        }
        {
#if defined(USE_DX10) || defined(USE_DX11)
            PIX_EVENT(SPOT_LIGHTS_ACCUM_UNSH);
#endif
            // Spot lighting (unshadowed, if left)
            if (!LP.v_spot.empty())
            {
                for (light* L : LP.v_spot)
                {
                    L->vis_update();
                    if (!L->vis.visible)
                        continue;

                    Target->accum_spot(cmd_list, L);
                    ++stats.ls_unshadowed_spot_rendered;
                    render_indirect(cmd_list, L);
                }
                LP.v_spot.clear();
            }
        }
    }
}

void CRender::render_indirect(CBackend& cmd_list, light* L)
{
    if (!ps_r2_ls_flags.test(R2FLAG_GI))
        return;

    light LIGEN;
    LIGEN.set_type(IRender_Light::REFLECTED);
    LIGEN.set_shadow(false);
    LIGEN.set_cone(PI_DIV_2 * 2.f);

    xr_vector<light_indirect>& Lvec = L->indirect;
    if (Lvec.empty())
        return;
    float LE = L->color.intensity();
    for (u32 it = 0; it < Lvec.size(); it++)
    {
        light_indirect& LI = Lvec[it];

        // energy and color
        float LIE = LE * LI.E;
        if (LIE < ps_r2_GI_clip)
            continue;
        Fvector T;
        T.set(L->color.r, L->color.g, L->color.b).mul(LI.E);
        LIGEN.set_color(T.x, T.y, T.z);

        // geometric
        Fvector L_up, L_right;
        L_up.set(0, 1, 0);
        if (_abs(L_up.dotproduct(LI.D)) > .99f)
            L_up.set(0, 0, 1);
        L_right.crossproduct(L_up, LI.D).normalize();
        LIGEN.SpatialComponent->spatial.sector = LI.S;
        LIGEN.set_position(LI.P);
        LIGEN.set_rotation(LI.D, L_right);

        // range
        // dist^2 / range^2 = A - has infinity number of solutions
        // approximate energy by linear fallof Emax / (1 + x) = Emin
        float Emax = LIE;
        float Emin = 1.f / 255.f;
        float x = (Emax - Emin) / Emin;
        if (x < 0.1f)
            continue;
        // Set directly, set_range skips a change under 10%
        LIGEN.range = x;
        LIGEN.spatial_move();

        // Clear the frame guard so xform_calc runs for each reflected light
        LIGEN.m_parent_u_frame = 0;
        LIGEN.xform_calc();

        Target->accum_reflected(cmd_list, &LIGEN);
    }
}
