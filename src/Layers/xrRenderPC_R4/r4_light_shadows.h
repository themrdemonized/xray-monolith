#pragma once

#include "r4_tree_profile.h"

extern int ps_r2_mt_render_lights;
extern int ps_r2_mt_render_light_uncached;
extern int ps_r2_mt_render_light_pipeline;
extern int ps_r2_mt_render_light_retained;
extern int ps_r2_mt_render_light_grass;
bool check_grass_shadow(light* L, CFrustum VB);

// Sun and rain have submitted their lists. Reserve one shadow context for
// render-thread capture and use the others for static geometry and grass.
class LocalShadowAtlas
{
    static constexpr u32 MinMapsPerWorker = 3;
    using Pool = CDSGraphManagerPool;
    using ID = Pool::GraphContextID;
    static constexpr u32 MaxWorkers = Pool::WorkerContextCount - 1;
    CRender& renderer;
    struct Capture
    {
        xr_concurrency_event ready;
        bool record = false;
    };
    static constexpr u32 Cached = u32(-1);
    struct StaticShadow
    {
        light* source;
        u32 capture = Cached;
        const CDetailManager::LocalGrass* grass = nullptr;
    };
    struct Plan
    {
        xr_vector<StaticShadow> jobs;
        std::unique_ptr<Capture[]> captures;
        u32 fresh = 0;
        u32 count = 0;
        u32 batches = 0;
    };
    struct RetainedAtlas
    {
        Plan plan;
        CBackend::CommandList lists[MaxWorkers];
        xr_atomic_u32 remaining{0};
        xr_concurrency_event ready;
    };
    struct Job
    {
        u32 atlas;
        u32 batch;
    };

    Plan single;
    std::unique_ptr<RetainedAtlas[]> retained;
    // Each worker gets its first batch by value. Only the render thread
    // touches the remaining queue until it publishes the complete package.
    xr_vector<Job> queued_jobs;
    xr_concurrency_event package_ready;
    xr_atomic_u32 next_job{0};
    u32 current = 0;
    u32 next_static = 0;
    u32 fresh_recorded = 0;
    u32 workers = 0;
    u32 immediate_draws_before = 0;

    const Plan& active() const
    {
        return retained ? retained[current].plan : single;
    }

    static ID id(u32 index)
    {
        VERIFY(index < Pool::WorkerContextCount);
        return static_cast<ID>(Pool::ContextSunCascade0 + index);
    }

    static bool can_record_static(light* L)
    {
        // Translucent casters must retain pass order.
        const auto& graph = L->GMLight.RGraph;
        if (graph.mapStaticPasses[0][0].empty() ||
            !graph.mapStaticPasses[1][0].empty() || !graph.mapStaticSorted.Sorted.empty())
            return false;

        STextureList* previous = nullptr;
        for (const auto& queue : graph.mapStaticPasses[0])
        {
            for (const auto& packet : queue)
            {
                const auto type = packet.item.pVisual->Type;
                if (type != MT_NORMAL && type != MT_PROGRESSIVE && type != MT_TREE_ST && type != MT_TREE_PM)
                    return false;
                if (!packet.pTextures || packet.pTextures == previous)
                    continue;
                previous = packet.pTextures;
                for (const auto& entry : *previous)
                    if (auto* texture = entry.second._get(); texture && !texture->can_bind_async())
                        return false;
            }
        }
        return true;
    }

    void prepare_grass(Plan& plan)
    {
        auto* details = renderer.Details;
        if (plan.jobs.size() == plan.fresh || !ps_r2_mt_render_light_grass || !details || !details->dtSlots ||
            !renderer.pOutdoorSector || !details->CanRecordAsync())
            return;

        PROF_EVENT("Local grass: prepare", PROF_CAT(Rendering));
        u32 faces = 0;
        for (auto& job : plan.jobs)
        {
            // A fresh capture can still turn out to be empty or require a serial draw.
            if (job.capture != Cached)
                continue;
            light* L = job.source;
            // is_sector_visible always accepts the traversal's starting sector.
            // Other lights need the per-face portal result from calculate_light.
            if (L->SpatialComponent->spatial.sector != renderer.pOutdoorSector ||
                !L->flags.bShadow || !check_grass_shadow(L, renderer.ViewBase))
                continue;
            job.grass = details->PrepareLocalGrass(*L, true);
            if (job.grass && !job.grass->instances.empty())
                ++faces;
        }
        PROF_TAG("Local grass faces on workers", faces);
    }

    static bool capture_static(CDSGraphManager& graph, light* L)
    {
        PROF_EVENT("Local shadows: capture static", PROF_CAT(Visibility));
        // Traverse independently of the dynamic graph. Reuse this light's queue storage
        // and return it even if the material or mesh requires a render-thread draw.
        CFrustum frustum = L->X.S.frustum;
        graph.traverse((CSector*)L->SpatialComponent->spatial.sector,
                       frustum, L->position, L->X.S.combine);
        L->GMLight.RGraph.clear_static<false>();
        {
            ScopedStaticGraphTransfer transfer(L->GMLight, graph, true);
            graph.r_dsgraph_capture_static();
        }
        // Only the static passes and sorted queues belong to the cache.
        graph.RGraph.mapWater.clear();
        graph.RGraph.mapLOD.clear();
        return can_record_static(L);
    }

    void record(CDSGraphManager& graph, const Plan& plan, u32 batch)
    {
        PROF_EVENT("Local shadows: record", PROF_CAT(Rendering));
        auto& commands = graph.cmd_list;
        PROF_TAG("Local shadow context", commands.context_id);
        for (u32 i = batch; i < plan.jobs.size(); i += plan.batches)
        {
            const auto& job = plan.jobs[i];
            light* L = job.source;
            if (job.capture != Cached)
            {
                auto& capture = plan.captures[job.capture];
                const bool draw = capture_static(graph, L);
                // Publish before recording. On fallback only the render thread touches
                // the queue from here on. Otherwise the worker owns it until finish().
                capture.record = draw;
                capture.ready.set();
                if (!draw)
                    continue;
            }
            renderer.Target->phase_smap_spot(commands, L);
            commands.set_xform_view(L->X.S.view);
            commands.set_xform_project(L->X.S.project);
            // Each cache belongs to one light. Only its worker may sort and draw it.
            {
                PROF_EVENT("r_dsgraph_render_static", PROF_CAT(Rendering));
#if XRCORE_PROFILER == PROFILER_OPTICK
                TreeInstanceProfile::local(L->GMLight.RGraph.mapStaticPasses, true);
#endif
                graph.r_dsgraph_render_graph(L->GMLight.RGraph.mapStaticPasses, 0, false);
            }
            if (job.grass)
            {
                PROF_EVENT("Local grass: record", PROF_CAT(Rendering));
                renderer.Details->Render(commands, CRender::PHASE_SMAP, -1.f, job.grass);
            }
        }
    }

    void build(Plan& plan, const xr_vector<light*>& source, u32 end, u32 cache_warmup_frames)
    {
        PROF_EVENT("Local shadows: prepare", PROF_CAT(Rendering));
        VERIFY(!plan.count && end);
        plan.jobs.clear();
        plan.fresh = 0;
        const bool parallel = renderer.o.mt_render && ps_r2_mt_render_lights;
        // The portal diagnostics use shared, non-atomic counters.
        const bool gather = parallel && renderer.o.mt_calculate && ps_r2_mt_render_light_uncached &&
                            psDeviceFlags.test(rsDrawStatic) && !PortalTraverseDbg_Enabled();
        const u16 sid = source[end - 1]->vis.smap_ID;
        while (end && source[end - 1]->vis.smap_ID == sid)
        {
            light* L = source[--end];
            ++plan.count;
            if (!parallel || std::any_of(std::begin(L->decor_object), std::end(L->decor_object),
                                         [](CObject* object)
                                         {
                                             return object != nullptr;
                                         }))
                continue;
            if (L->m_moving_frames < cache_warmup_frames)
            {
                if (gather && L->SpatialComponent->spatial.sector)
                    plan.jobs.push_back({L, plan.fresh++});
            }
            else if (can_record_static(L))
                plan.jobs.push_back({L});
        }

        plan.batches = std::min(u32(plan.jobs.size() / MinMapsPerWorker), MaxWorkers);
        if (!plan.batches)
        {
            plan.jobs.clear();
            plan.fresh = 0;
        }
        if (plan.fresh)
            plan.captures = std::make_unique<Capture[]>(plan.fresh);
        prepare_grass(plan);
    }

    void acquire(u32 index)
    {
        renderer.DSGraphPool.allocate_shadow_context(id(index), 0, STYPE_RENDERABLE | STYPE_RENDERABLESHADOW,
                                                     {true, false, false, false, true, false, false}, CRender::PHASE_SMAP);
        if (renderer.o.mt_render)
            renderer.DSGraphPool.get_context(id(index)).cmd_list.stat = {};
    }

    void start_worker(u32 index, Job first)
    {
        acquire(index);
        renderer.light_render_tasks[index].run([this, index, first, caller = GetCurrentThreadId()]
                                               {
                                                   if (caller != GetCurrentThreadId())
                                                   {
                                                       PROF_THREAD("X-Ray PPL Thread")
                                                   }
                                                   auto& graph = renderer.DSGraphPool.get_context(id(index));
                                                   if (!retained)
                                                   {
                                                       record(graph, single, first.batch);
                                                       return;
                                                   }

                                                   const u32 context = graph.cmd_list.context_id;
                                                   record_retained(graph, first);
                                                   {
                                                       PROF_EVENT("Local shadows: wait for package", PROF_CAT(Rendering));
                                                       package_ready.wait();
                                                   }
                                                   for (;;)
                                                   {
                                                       const u32 i = next_job.fetch_add(1, std::memory_order_relaxed);
                                                       if (i >= queued_jobs.size())
                                                           break;
                                                       graph.cmd_list.context_id = context; // finish() invalidates the backend.
                                                       record_retained(graph, queued_jobs[i]);
                                                   }
                                               });
    }

    void prepare(const xr_vector<light*>& source, u32 cache_warmup_frames)
    {
        build(single, source, source.size(), cache_warmup_frames);
        workers = single.batches;
        if (!renderer.o.mt_render)
            immediate_draws_before = renderer.get_imm_command_list().stat.calls;
        PROF_TAG("Local shadow workers", workers);
        acquire(workers);
        for (u32 i = 0; i < workers; ++i)
            start_worker(i, {0, i});
    }

    void record_retained(CDSGraphManager& graph, Job job)
    {
        PROF_EVENT("Local shadows: retained batch", PROF_CAT(Rendering));
        PROF_TAG("Local shadow atlas", job.atlas);
        auto& atlas = retained[job.atlas];
        record(graph, atlas.plan, job.batch);
        {
            PROF_EVENT("Local shadows: finalize", PROF_CAT(Rendering));
            graph.cmd_list.finish(atlas.lists[job.batch]);
        }
        if (atlas.remaining.fetch_sub(1, std::memory_order_acq_rel) == 1)
            atlas.ready.set();
    }

public:
    explicit LocalShadowAtlas(CRender& owner) : renderer(owner)
    {
    }

    ~LocalShadowAtlas()
    {
        if (!retained)
            return;
        for (u32 i = 0; i < workers; ++i)
        {
            renderer.light_render_tasks[i].wait();
            renderer.DSGraphPool.release_context(id(i));
        }
    }

    void plan_package(const xr_vector<light*>& source, u32 cache_warmup_frames)
    {
        if (!renderer.o.mt_render || !ps_r2_mt_render_lights || !ps_r2_mt_render_light_pipeline ||
            !ps_r2_mt_render_light_retained || source.size() <= MinMapsPerWorker ||
            source.front()->vis.smap_ID == source.back()->vis.smap_ID)
            return;

        PROF_EVENT("Local shadows: plan package", PROF_CAT(Rendering));
        // Packing assigns consecutive IDs starting at zero, in reverse vector order.
        const u32 count = u32(source.front()->vis.smap_ID) + 1;
        retained = std::make_unique<RetainedAtlas[]>(count);
        queued_jobs.reserve((count - 1) * MaxWorkers);
        u32 end = source.size();
        for (u32 i = 0; i < count; ++i)
        {
            VERIFY(end && source[end - 1]->vis.smap_ID == i);
            auto& atlas = retained[i];
            build(atlas.plan, source, end, cache_warmup_frames);
            end -= atlas.plan.count;
            atlas.remaining = atlas.plan.batches;
            // This plan and its grass entries are now immutable. Start recording
            // immediately, even when the first eligible atlas fills only one lane.
            for (u32 batch = 0; batch < atlas.plan.batches; ++batch)
            {
                if (workers < MaxWorkers)
                    start_worker(workers++, {i, batch});
                else
                    queued_jobs.push_back({i, batch});
            }
        }
        VERIFY(!end);
        if (workers)
            package_ready.set();
        PROF_TAG("Local shadow workers", workers);
        PROF_TAG("Local shadow retained batches", workers + u32(queued_jobs.size()));
    }

    // Legacy lookahead starts after finish() releases the previous contexts.
    // Retained workers already have every eligible batch in their queue.
    void prepare_next(const xr_vector<light*>& source, u32 cache_warmup_frames)
    {
        if (retained || !renderer.o.mt_render || !ps_r2_mt_render_lights || !ps_r2_mt_render_light_pipeline ||
            source.size() < MinMapsPerWorker ||
            source[source.size() - MinMapsPerWorker]->vis.smap_ID != source.back()->vis.smap_ID)
            return;

        PROF_EVENT("Local shadows: lookahead", PROF_CAT(Rendering));
        prepare(source, cache_warmup_frames);
        PROF_TAG("Local shadow maps pipelined", u32(single.jobs.size()));
    }

    u32 begin(const xr_vector<light*>& source, u32 cache_warmup_frames)
    {
        if (retained)
        {
            VERIFY(current == source.back()->vis.smap_ID);
            acquire(workers);
        }
        else if (!single.count)
            prepare(source, cache_warmup_frames);
        next_static = fresh_recorded = 0;
        return active().count;
    }

    ID capture_context() const
    {
        return id(workers);
    }

    bool has_static_job(light* L) const
    {
        const auto& jobs = active().jobs;
        return next_static < jobs.size() && jobs[next_static].source == L;
    }

    bool take_static(light* L, bool& grass_recorded)
    {
        VERIFY(has_static_job(L));
        const auto& job = active().jobs[next_static++];
        if (job.capture != Cached)
        {
            PROF_EVENT("Local shadows: wait for capture", PROF_CAT(Rendering));
            auto& capture = active().captures[job.capture];
            capture.ready.wait();
            ++L->m_moving_frames;
            if (!capture.record)
                return false;
            ++fresh_recorded;
        }
        grass_recorded = job.grass != nullptr;
        return true;
    }

    void finish()
    {
        const auto& plan = active();
        VERIFY(plan.count && next_static == plan.jobs.size());
        PROF_TAG("Local shadow fresh captures", plan.fresh);
        PROF_TAG("Local shadow fresh on workers", fresh_recorded);
        PROF_TAG("Local shadow maps on workers", next_static - plan.fresh + fresh_recorded);
        if (plan.batches)
        {
            PROF_EVENT("Local shadows: join", PROF_CAT(Rendering));
            if (retained)
                retained[current].ready.wait();
            else
                for (u32 i = 0; i < workers; ++i)
                    renderer.light_render_tasks[i].wait();
        }
        // Opaque static and grass depth precede the remaining casters. Accumulation
        // reads this atlas before the immediate context clears the next one.
        PROF_EVENT("Local shadows: submit", PROF_CAT(Rendering));
        u32 draws = renderer.o.mt_render ? 0 : renderer.get_imm_command_list().stat.calls - immediate_draws_before;
        u32 lists = 0;
        if (retained)
        {
            for (u32 i = 0; i < plan.batches; ++i)
                draws += retained[current].lists[i].execute();
            lists = plan.batches;
            ++current;
        }
        for (u32 i = retained ? workers : 0; i <= workers; ++i)
        {
            if (renderer.o.mt_render)
            {
                auto& commands = renderer.DSGraphPool.get_context(id(i)).cmd_list;
                if (commands.stat.calls)
                {
                    draws += commands.stat.calls;
                    ++lists;
                    commands.submit();
                }
                else
                    commands.discard();
            }
            renderer.DSGraphPool.release_context(id(i));
        }
        single.count = 0;
        PROF_TAG("Local shadow command lists", lists);
        PROF_TAG("Local shadow draws", draws);
    }
};

// Main-scene lists have already been submitted. Reuse those contexts while
// the shadow contexts are still recording the rest of the same atlas.
extern int ps_r2_mt_render_spots;
extern int ps_r2_mt_render_spots_volumetric;

class LocalSpotAccumulation
{
    static constexpr u32 MinLights = 4;
    // Spot batching reuses the first three contexts independently of the scene worker limit.
    static constexpr u32 MaxWorkers = 3;
    static_assert(MaxWorkers <= RenderContext::SceneStaticCount);
    static constexpr u32 MaxMarker = 255;
    struct Batch
    {
        u32 first;
        u32 count;
        u32 marker;
    };

    CRender& renderer;
    xr_vector<light*>& lights;
    Batch batches[MaxWorkers];
    // Recording stops at the first stencil wrap. Each light consumes two
    // marker values, so this fixed storage covers every possible batch.
    CRenderTarget::SpotVolume volumes[MaxMarker / 2];
    u32 workers = 0;
    u32 next = 0;
    u32 pending = 0;
    u32 batch_size = 0;
    u32 limit = 0;

    void flush(u32 end)
    {
        if (pending < MinLights)
        {
            pending = 0;
            return;
        }

        const u32 index = workers++;
        const u32 first = end - pending;
        const Batch batch = {first, pending, renderer.Target->dwLightMarkerID + 2 * first};
        batches[index] = batch;
        pending = 0;

        auto& backend = renderer.scene_static_cmd_lists[index];
        backend.context_id = RenderContext::SceneStaticFirst + index;
        backend.stat = {};
        const auto& camera = renderer.get_imm_command_list().xforms;
        backend.set_xform_world_prev(Fidentity);
        backend.set_xform_view_prev(camera.m_v_prev);
        backend.set_xform_project_prev(camera.m_p_prev);

        // begin() reserved the entire atlas. The producer only appends beyond
        // this span, and each light's translucent flag is final.
        light* const* span = lights.data() + first;
        renderer.scene_static_tasks[index].run([this, index, batch, span, caller = GetCurrentThreadId()]
                                               {
                                                   if (caller != GetCurrentThreadId())
                                                   {
                                                       PROF_THREAD("X-Ray PPL Thread")
                                                   }
                                                   PROF_EVENT("Local spots: record", PROF_CAT(Rendering));
                                                   PROF_TAG("Local spot batch size", batch.count);
                                                   auto& commands = renderer.scene_static_cmd_lists[index];
                                                   for (u32 i = 0; i < batch.count; ++i)
                                                   {
                                                       // A volume switches both the target and the viewport.
                                                       if (!i || volumes[batch.first + i - 1].draw)
                                                           renderer.Target->phase_accumulator(commands);
                                                       renderer.Target->draw_spot(commands, span[i], batch.marker + 2 * i);
                                                       const auto& volume = volumes[batch.first + i];
                                                       if (volume.draw)
                                                           renderer.Target->draw_spot_volume(commands, span[i], volume.intensity);
                                                   }
                                               });
    }

public:
    LocalSpotAccumulation(CRender& owner, xr_vector<light*>& queue) : renderer(owner), lights(queue)
    {
    }

    void begin(u32 count)
    {
        VERIFY(next == workers && lights.empty());
        workers = next = pending = limit = 0;
        if (!renderer.o.mt_render || !ps_r2_mt_render_spots || count < MinLights ||
            ps_r2_ls_flags.test(R2FLAG_GI))
            return;

        // A stencil wrap draws a fullscreen quad from the immediate vertex
        // stream. Leave the wrapping light and the rest of this atlas inline.
        const u32 max_marker = renderer.o.dx10_msaa ? 127u : MaxMarker;
        limit = (max_marker - renderer.Target->dwLightMarkerID) / 2;
        if (limit < MinLights)
        {
            limit = 0;
            return;
        }
        lights.reserve(count);
        batch_size = std::max(8u, (count + MaxWorkers - 1) / MaxWorkers);
    }

    void consider(light* L)
    {
        if (lights.size() > limit || workers == MaxWorkers)
            return;
        VERIFY(lights.back() == L);
        const u32 end = u32(lights.size());
        const auto volume = renderer.Target->spot_volume(L);
        volumes[end - 1] = volume;
        if ((volume.enabled && !ps_r2_mt_render_spots_volumetric) ||
            !renderer.Target->can_record_spot(L, volume.draw))
            flush(end - 1);
        else if (++pending == batch_size || end == limit)
            flush(end);
    }

    void finish_recording()
    {
        flush(u32(lights.size()));
    }

    void join()
    {
        PROF_TAG("Local spot command lists", workers);
        if (!workers)
            return;
        PROF_EVENT("Local spots: join", PROF_CAT(Rendering));
        u32 count = 0;
        u32 volumetric = 0;
        for (u32 i = 0; i < workers; ++i)
        {
            renderer.scene_static_tasks[i].wait();
            const Batch& batch = batches[i];
            count += batch.count;
            for (u32 j = 0; j < batch.count; ++j)
                volumetric += volumes[batch.first + j].draw;
        }
        PROF_TAG("Local spots on workers", count);
        PROF_TAG("Local volumetric spots on workers", volumetric);
    }

    u32 submit_at(CBackend& immediate, u32 cursor)
    {
        if (next == workers || batches[next].first != cursor)
            return 0;

        PROF_EVENT("Local spots: submit", PROF_CAT(Rendering));
        const Batch& batch = batches[next];
        VERIFY(renderer.Target->dwLightMarkerID == batch.marker);
        auto& commands = renderer.scene_static_cmd_lists[next++];
        PROF_TAG("Local spot draws", commands.stat.calls);
        for (u32 i = cursor; i < cursor + batch.count; ++i)
            if (volumes[i].enabled)
                renderer.Target->prepare_spot_volume(immediate, lights[i], volumes[i]);
        commands.submit();
#ifdef DEBUG
        // Scissoring is disabled, but the debug sphere list is render-thread only.
        for (u32 i = 0; i < batch.count; ++i)
            renderer.Target->enable_scissor(lights[cursor + i]);
#endif
        renderer.stats.l_visible += batch.count;
        renderer.Target->dwLightMarkerID += 2 * batch.count;

        // ExecuteCommandList(FALSE) drops the immediate pipeline state.
        // Adjacent lists can play back without restoring it in between.
        if (next == workers || batches[next].first != cursor + batch.count)
        {
            immediate.Invalidate();
            immediate.set_xform_world(Fidentity);
            immediate.set_xform_view(Device.mView);
            immediate.set_xform_project(Device.mProject);
            renderer.Target->phase_accumulator(immediate);
        }
        return batch.count;
    }
};
