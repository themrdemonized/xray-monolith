#pragma once

#include "../xrRender/FSkinned.h"
#include <thread>
#if XRCORE_PROFILER == PROFILER_OPTICK
#include <unordered_set>
#endif

extern int ps_r2_mt_render_static;
extern int ps_r2_mt_render_static_adaptive;
extern int ps_r2_mt_render_static_workers;

// Only the first opaque pass has one packet per static visual (m_static_seen).
// Sort once, then keep the packets alive and read-only through the last join.
class MainScenePass
{
    using Graph = CDSGraphManager;
    using Queue = R_dsgraph::RenderQueue;
    static constexpr u32 MinPackets = CRender::MinStaticPackets;

    using Range = CRender::StaticRange;
    using Plan = CRender::StaticPlan;
    CRender& renderer;
    Graph& graph;
    CBackend& immediate;
    Queue& queue;
    Range* ranges;
    u32& workers;

    static bool static_mesh(u32 type)
    {
        return type == MT_NORMAL || type == MT_PROGRESSIVE || type == MT_TREE_ST || type == MT_TREE_PM;
    }

    static bool textures_ready(STextureList* textures)
    {
        if (textures)
            for (const auto& entry : *textures)
                if (auto* texture = entry.second._get(); texture && !texture->can_bind_async())
                    return false;
        return true;
    }

    // Classify both schedules from the same texture readiness snapshot. A
    // regular worker can span a tree or a late constant, an early list cannot.
    struct EarlyScan
    {
        xr_vector<Range>& runs;
        u32 length = 0;
        bool dds = true;

#if XRCORE_PROFILER == PROFILER_OPTICK
        u32 normal = 0, progressive = 0, trees = 0, other = 0, custom_fov = 0;
        u32 constants = 0, unready = 0, non_dds = 0, safe = 0, longest = 0, usable = 0;
        // Resource names are interned. Emit each name once per queue.
        std::unordered_set<const char*> blocked_constants, blocked_textures;
        const R_constant_table* previous_table = nullptr;
#endif

        explicit EarlyScan(xr_vector<Range>& scratch) : runs(scratch)
        {
            runs.clear();
        }

        bool check_textures(STextureList* textures)
        {
            bool ready = true;
            dds = true;
            if (textures)
                for (const auto& entry : *textures)
                {
                    auto* texture = entry.second._get();
                    if (!texture)
                        continue;
                    const bool async = texture->can_bind_async();
                    const bool regular = texture->regularDDS.load(std::memory_order_acquire);
                    ready &= async;
                    dds &= regular;
#if XRCORE_PROFILER == PROFILER_OPTICK
                    if ((!async || !regular) && texture->cName.c_str())
                        blocked_textures.insert(texture->cName.c_str());
#endif
                }
            return ready;
        }

        void finish_run(u32 end)
        {
            if (length >= MinPackets)
                runs.push_back({end - length, length});
#if XRCORE_PROFILER == PROFILER_OPTICK
            longest = std::max(longest, length);
            if (length >= MinPackets)
                usable += length;
#endif
            length = 0;
        }

        void inspect(const R_dsgraph::RenderPacket& packet, u32 index, bool ready)
        {
            const auto type = packet.item.pVisual->Type;
            const bool supported = !packet.pCS || packet.pCS->early_safe;
            const bool eligible = (type == MT_NORMAL || type == MT_PROGRESSIVE) &&
                                  packet.item.fov == 0.f && supported && ready && dds;
            if (eligible)
                ++length;
            else if (length)
                finish_run(index);
#if XRCORE_PROFILER == PROFILER_OPTICK
            switch (type)
            {
            case MT_NORMAL:
                ++normal;
                break;
            case MT_PROGRESSIVE:
                ++progressive;
                break;
            case MT_TREE_ST:
            case MT_TREE_PM:
                ++trees;
                break;
            default:
                ++other;
                break;
            }
            custom_fov += packet.item.fov != 0.f;
            constants += !supported;
            unready += !ready;
            non_dds += ready && !dds;
            safe += eligible;
            if (!supported && packet.pCS != previous_table)
            {
                previous_table = packet.pCS;
                for (const auto* c : packet.pCS->early_blockers)
                    blocked_constants.insert(c->name.c_str());
            }
#endif
        }

#if XRCORE_PROFILER == PROFILER_OPTICK
        // Optick stores at most 31 bytes per string tag (ShortString).
        static void report_suffix(const char* name)
        {
            const size_t length = strlen(name);
            for (size_t pos = 31; pos < length; pos += 31)
            {
                PROF_TAG("Scene early name continued", name + pos);
            }
        }

        void report(u32 recorded) const
        {
            PROF_TAG("Scene early normal", normal);
            PROF_TAG("Scene early progressive", progressive);
            PROF_TAG("Scene early trees", trees);
            PROF_TAG("Scene early other meshes", other);
            PROF_TAG("Scene early deferred mesh", trees + other);
            PROF_TAG("Scene early custom FOV", custom_fov);
            PROF_TAG("Scene early deferred constants", constants);
            PROF_TAG("Scene early texture unready", unready);
            PROF_TAG("Scene early texture non DDS", non_dds);
            PROF_TAG("Scene early deferred texture", unready + non_dds);
            PROF_TAG("Scene early eligible", safe);
            PROF_TAG("Scene early eligible left", safe - recorded);
            PROF_TAG("Scene early longest run", longest);
            PROF_TAG("Scene early usable runs", u32(runs.size()));
            PROF_TAG("Scene early usable packets", usable);
            for (const auto* name : blocked_constants)
            {
                PROF_TAG("Scene early blocked constant", name);
                report_suffix(name);
            }
            for (const auto* name : blocked_textures)
            {
                PROF_TAG("Scene early blocked texture", name);
                report_suffix(name);
            }
        }
#endif
    };

    // Each command list covers one contiguous run. Keep the longest runs
    // in descending size order, preferring earlier packets on a tie.
    u32 select_runs(u32 begin, u32 end, Range* runs, u32 capacity, u32& eligible, EarlyScan* scan) const
    {
        VERIFY(capacity && capacity <= RenderContext::SceneStaticCount);
        u32 count = 0;
        u32 start = begin;
        const auto finish = [&](u32 stop)
        {
            const u32 length = stop - start;
            eligible += length;
            if (length < MinPackets || (count == capacity && length <= runs[count - 1].count))
                return;

            if (count < capacity)
                ++count;
            u32 pos = count - 1;
            while (pos && runs[pos - 1].count < length)
            {
                runs[pos] = runs[pos - 1];
                --pos;
            }
            runs[pos] = {start, length};
        };

        STextureList* previous = nullptr;
        bool ready = true;
        for (u32 i = begin; i < end; ++i)
        {
            const auto& packet = queue[i];
            if (packet.pTextures != previous || (scan && i == begin))
            {
                previous = packet.pTextures;
                ready = scan ? scan->check_textures(previous) : textures_ready(previous);
            }
            if (scan)
                scan->inspect(packet, i, ready);
            if (!ready || !static_mesh(packet.item.pVisual->Type))
            {
                finish(i);
                start = i + 1;
            }
        }
        finish(end);
        return count;
    }

    void begin(CBackend& commands, u32 id, bool early = false)
    {
        commands.context_id = id;
        commands.stat = {};
        commands.early_static = early;
        commands.set_xform_world(Fidentity);
        if (early)
        {
            const auto& frame = *renderer.early.camera;
            commands.set_xform_view(frame.view);
            commands.set_xform_project(frame.project);
            commands.set_xform_world_prev(Fidentity);
            commands.set_xform_view_prev(frame.prev_view);
            commands.set_xform_project_prev(frame.prev_project);
        }
        else
        {
            const auto& camera = immediate.xforms;
            commands.set_xform_view(camera.m_v);
            commands.set_xform_project(camera.m_p);
            commands.set_xform_world_prev(camera.m_w_prev);
            commands.set_xform_view_prev(camera.m_v_prev);
            commands.set_xform_project_prev(camera.m_p_prev);
        }
        renderer.Target->bind_scene_targets(commands);
        renderer.rmNormal(commands);
    }

    void add_range(Range range)
    {
        VERIFY(workers < RenderContext::SceneStaticCount && range.count >= MinPackets);
        VERIFY(!workers || ranges[workers - 1].start + ranges[workers - 1].count <= range.start);
        VERIFY(range.start + range.count <= queue.size());
        ranges[workers++] = range;
    }

    void record_range(u32 index)
    {
        PROF_EVENT("Scene: record static", PROF_CAT(Rendering));
        const Range& range = ranges[index];
        auto& commands = renderer.scene_static_cmd_lists[index];
        begin(commands, RenderContext::SceneStaticFirst + index, range.early);
        PROF_TAG("Scene static context", commands.context_id);
        PROF_TAG("Scene static range start", range.start);
        PROF_TAG("Scene static packets", range.count);
        PROF_TAG("Scene static recorded early", u32(range.early));
        Graph::render_queue_range(commands, queue.data() + range.start, range.count, CRender::PHASE_NORMAL, true);
        commands.early_static = false;
    }

    static Plan balance(const Plan& spans, u32 limit)
    {
        Plan result;
        const Range* runs = spans.ranges;
        const u32 count = spans.workers;
        // Cover each selected run first. Spend spare contexts on the largest
        // remaining share, keeping at least MinPackets in every list.
        u32 parts[RenderContext::SceneStaticCount];
        std::fill_n(parts, count, 1u);
        for (u32 used = count; used < limit; ++used)
        {
            u32 best = 0, largest = 0;
            for (u32 i = 0; i < count; ++i)
            {
                if (runs[i].count < (parts[i] + 1) * MinPackets)
                    continue;
                const u32 share = (runs[i].count + parts[i] - 1) / parts[i];
                if (share > largest)
                {
                    best = i;
                    largest = share;
                }
            }
            if (!largest)
                break;
            ++parts[best];
        }

        for (u32 i = 0; i < count; ++i)
        {
            const Range& run = runs[i];
            u32 start = run.start;
            for (u32 part = 1; part <= parts[i]; ++part)
            {
                const u32 end = run.start + u32(u64(run.count) * part / parts[i]);
                result.ranges[result.workers++] = {start, end - start};
                start = end;
            }
        }
        return result;
    }

    struct Score
    {
        u32 early = 0, peak = 0;
    };

    // Both lists are sorted. A command list must fit entirely inside a safe run.
    static Score mark_early(Plan& plan, const xr_vector<Range>& safe)
    {
        Score result;
        for (u32 i = 0; i < plan.workers; ++i)
        {
            auto& range = plan.ranges[i];
            const auto it = std::upper_bound(safe.begin(), safe.end(), range.start,
                                             [](u32 start, const Range& run)
                                             {
                                                 return start < run.start + run.count;
                                             });
            range.early = it != safe.end() && it->start <= range.start &&
                          range.start + range.count <= it->start + it->count;
            if (range.early)
                result.early += range.count;
            result.peak = std::max(result.peak, range.count);
        }
        return result;
    }

    // Only move boundaries inside the selected worker runs. Never give up a
    // context or send more draws to the immediate thread to start a list early.
    void plan_early(Plan spans, const xr_vector<Range>& safe)
    {
        auto& plan = renderer.scene_plan;
        const Score baseline = mark_early(plan, safe);
        // Guard against trading a balanced split for one oversized list.
        const u32 max_packets = baseline.peak + baseline.peak / 4;
        Score current = baseline;
        while (spans.workers < plan.workers)
        {
            Plan best;
            Score score = current;
            u32 index = 0;
            for (const auto& run : safe)
            {
                while (index < spans.workers && spans.ranges[index].start + spans.ranges[index].count <= run.start)
                    ++index;
                if (index == spans.workers)
                    break;
                const Range& span = spans.ranges[index];
                const u32 end = span.start + span.count;
                if (run.start < span.start || run.start + run.count > end)
                    continue;

                // Leave room for regular lists on either side of the safe interval.
                const u32 first = run.start == span.start ? span.start : std::max(run.start, span.start + MinPackets);
                const u32 last = run.start + run.count == end ? end : std::min(run.start + run.count, end - MinPackets);
                const u32 cuts = (first != span.start) + (last != end);
                if (!cuts || spans.workers + cuts > plan.workers || last < first + MinPackets)
                    continue;

                Plan trial = spans;
                std::copy_backward(trial.ranges + index + 1, trial.ranges + spans.workers,
                                   trial.ranges + spans.workers + cuts);
                trial.workers += cuts;
                u32 pos = index;
                if (first != span.start)
                    trial.ranges[pos++] = {span.start, first - span.start};
                trial.ranges[pos++] = {first, last - first};
                if (last != end)
                    trial.ranges[pos] = {last, end - last};

                Plan candidate = balance(trial, plan.workers);
                if (candidate.workers != plan.workers)
                    continue;
                const Score next = mark_early(candidate, safe);
                if (next.peak > max_packets || next.early <= current.early)
                    continue;
                if (next.early > score.early || (next.early == score.early && next.peak < score.peak))
                {
                    best = trial;
                    score = next;
                    plan = candidate;
                }
            }
            if (!best.workers)
                break;
            spans = best;
            current = score;
        }
        PROF_TAG("Scene early baseline packets", baseline.early);
        PROF_TAG("Scene static baseline peak", baseline.peak);
        PROF_TAG("Scene static planned peak", current.peak);
    }

    void plan_adaptive_ranges(u32 size, u32 limit, u32& eligible, EarlyScan* scan)
    {
        Plan spans;
        spans.workers = select_runs(0, size, spans.ranges, limit, eligible, scan);
        // Restore queue order before assigning context IDs. finish_static()
        // draws every gap between lists on the immediate context.
        std::sort(spans.ranges, spans.ranges + spans.workers, [](const Range& a, const Range& b)
                  {
                      return a.start < b.start;
                  });
        renderer.scene_plan = balance(spans, limit);
        if (scan)
        {
            scan->finish_run(size);
            plan_early(spans, scan->runs);
        }
    }

    void prepare_static(bool sorted, int worker_count, int adaptive, EarlyScan* scan = nullptr)
    {
        PROF_EVENT("Scene: prepare static", PROF_CAT(Rendering));
        const u32 size = u32(queue.size());
        if (!sorted)
            Graph::sort_render_queue(queue);
        const unsigned processLogicalProcessors = CPU::GetProcessThreadCount();
        const unsigned logicalProcessors = processLogicalProcessors ? processLogicalProcessors : std::thread::hardware_concurrency();
        const u32 processorLimit = logicalProcessors > 1 ? logicalProcessors - 1 : 1;
        const u32 requested = std::clamp(worker_count, 2, int(RenderContext::SceneStaticCount));
        const u32 limit = std::min(requested, processorLimit);
        PROF_TAG("Scene static logical processors", logicalProcessors);
        PROF_TAG("Scene static worker limit", limit);
        const u32 chunks = std::min(size / MinPackets, limit);
        u32 eligible = 0;
        PROF_TAG("Scene static adaptive", u32(adaptive));
        if (adaptive)
            plan_adaptive_ranges(size, chunks, eligible, scan);
        else
        {
            for (u32 i = 0; i < chunks; ++i)
            {
                Range range;
                if (select_runs(size * i / chunks, size * (i + 1) / chunks, &range, 1, eligible, scan))
                    add_range(range);
            }
            if (scan)
            {
                scan->finish_run(size);
                mark_early(renderer.scene_plan, scan->runs);
            }
        }
        u32 offloaded = 0;
        for (u32 i = 0; i < workers; ++i)
            offloaded += ranges[i].count;
        PROF_TAG("Scene static workers", workers);
        PROF_TAG("Scene static on workers", offloaded);
        PROF_TAG("Scene static ineligible", size - eligible);
        PROF_TAG("Scene static eligible on main", eligible - offloaded);
    }

    // The render thread records the dynamic list while workers draw static
    // meshes. Streamed vertex data can be discarded before playback, so leave
    // particles, software skinning and unknown visuals on the immediate path.
    bool can_record_dynamic() const
    {
        if (!workers || graph.RGraph.mapDynamicPasses[0][0].empty())
            return false;
        for (const auto& pass : graph.RGraph.mapDynamicPasses[0])
        {
            STextureList* previous = nullptr;
            for (const auto& packet : pass)
            {
                auto* visual = packet.item.pVisual;
                switch (visual->Type)
                {
                case MT_SKELETON_GEOMDEF_ST:
                    if (static_cast<const CSkeletonX_ST*>(visual)->uses_software_skinning())
                        return false;
                    break;
                case MT_SKELETON_GEOMDEF_PM:
                    if (static_cast<const CSkeletonX_PM*>(visual)->uses_software_skinning())
                        return false;
                    break;
                case MT_PROGRESSIVE:
                case MT_TREE_PM:
                    // These meshes remember the last LOD in the visual itself.
                    if (graph.m_static_seen.find(visual) != graph.m_static_seen.end())
                        return false;
                    break;
                default:
                    if (!static_mesh(visual->Type))
                        return false;
                }
                if (packet.pTextures != previous && !textures_ready(packet.pTextures))
                    return false;
                previous = packet.pTextures;
            }
        }
        return true;
    }

    void record_dynamic()
    {
        PROF_EVENT("r_dsgraph_render_dynamic", PROF_CAT(Rendering));
        auto& commands = renderer.scene_dynamic_cmd_list;
        begin(commands, RenderContext::SceneDynamic);
        for (auto& pass : graph.RGraph.mapDynamicPasses[0])
        {
            if (pass.empty())
                continue;
            Graph::sort_render_queue(pass);
            Graph::render_queue_range(commands, pass.data(), u32(pass.size()), CRender::PHASE_NORMAL, false);
            if (!graph.bus_mask_runs())
                pass.clear();
        }
        PROF_TAG("Scene dynamic draws", commands.stat.calls);
    }

    void submit(CBackend& commands)
    {
        commands.submit();
    }

    void restore_scene()
    {
        // ExecuteCommandList(FALSE) reset the pipeline. Invalidate preserves
        // the view and projection matrices and drops their constant bindings.
        immediate.Invalidate();
        immediate.set_xform_world(Fidentity);
        renderer.Target->bind_scene_targets(immediate);
        renderer.rmNormal(immediate);
    }

    // The first opaque pass contains each static visual once. Its leading
    // immediate draws have no preceding list to wait for. Keep animated and
    // loading textures on this thread, and leave unknown visuals until the join.
    u32 draw_static_prefix()
    {
        if (!workers || !ranges[0].start)
            return 0;

        u32 count = 0;
        while (count < ranges[0].start && static_mesh(queue[count].item.pVisual->Type))
            ++count;
        if (count)
        {
            PROF_EVENT("Scene: draw static prefix", PROF_CAT(Rendering));
            PROF_TAG("Scene static prefix packets", count);
            immediate.set_xform_world(Fidentity);
            Graph::render_queue_range(immediate, queue.data(), count, CRender::PHASE_NORMAL, true);
        }
        return count;
    }

    void finish_static(bool dynamic_deferred)
    {
        u32 cursor = draw_static_prefix();
        {
            PROF_EVENT("Scene: join static", PROF_CAT(Rendering));
            if (renderer.early.active && renderer.early.record)
                renderer.early.statics.wait();
            for (u32 i = 0; i < workers; ++i)
                if (!ranges[i].early)
                    renderer.scene_static_tasks[i].wait();
        }
        PROF_EVENT("Scene: submit static", PROF_CAT(Rendering));
        for (u32 i = 0; i < workers; ++i)
        {
            const auto& range = ranges[i];
            if (cursor < range.start)
            {
                if (i)
                    restore_scene();
                else
                    immediate.set_xform_world(Fidentity);
                Graph::render_queue_range(immediate, queue.data() + cursor, range.start - cursor, CRender::PHASE_NORMAL, true);
            }
            submit(renderer.scene_static_cmd_lists[i]);
            cursor = range.start + range.count;
        }
        // A second pass may reference the same visual, so it follows all
        // first-pass recordings. Skip the pipeline restore between lists.
        bool extra_pass = false;
        for (u32 i = 1; i < SHADER_PASSES_MAX; ++i)
            extra_pass |= !graph.RGraph.mapStaticPasses[0][i].empty();
        if (workers && (cursor < queue.size() || extra_pass || !dynamic_deferred))
            restore_scene();
        if (cursor < queue.size())
        {
            if (!workers)
                immediate.set_xform_world(Fidentity);
            Graph::render_queue_range(immediate, queue.data() + cursor, u32(queue.size()) - cursor, CRender::PHASE_NORMAL, true);
        }
        queue.clear();
        if (extra_pass)
            graph.r_dsgraph_render_static(0);
    }

public:
    explicit MainScenePass(CRender& owner) : renderer(owner), graph(owner.GMBase),
                                             immediate(graph.cmd_list), queue(graph.RGraph.mapStaticPasses[0][0]),
                                             ranges(owner.scene_plan.ranges), workers(owner.scene_plan.workers)
    {
    }

    void record_early()
    {
        u32 indices[RenderContext::SceneStaticCount];
        u32 count = 0, packets = 0;
        {
            PROF_EVENT("Scene: plan early static", PROF_CAT(Rendering));
            EarlyScan scan(renderer.early.safe_runs);
            if (renderer.early.sorted)
                prepare_static(true, renderer.early.workers, renderer.early.adaptive, &scan);
#if XRCORE_PROFILER == PROFILER_OPTICK
            else
            {
                // Small queues skip sorting and stay on the immediate context.
                Range unused;
                u32 eligible = 0;
                select_runs(0, u32(queue.size()), &unused, 1, eligible, &scan);
                scan.finish_run(u32(queue.size()));
            }
#endif
            for (u32 i = 0; i < workers; ++i)
                if (ranges[i].early)
                {
                    indices[count++] = i;
                    packets += ranges[i].count;
                }
#if XRCORE_PROFILER == PROFILER_OPTICK
            scan.report(packets);
#endif
            PROF_TAG("Scene early static workers", count);
            PROF_TAG("Scene early static packets", packets);
        }
        // Publish the immutable plan before recording. Render can now dispatch
        // the remaining ranges without waiting for these lists to finish.
        renderer.early.prepared.set();
        if (count)
            xr_parallel_for<u32>(0, count, [&](u32 i)
                                 {
                                     record_range(indices[i]);
                                 });
    }

    bool start(bool sorted)
    {
        PROF_TAG("Scene static total", u32(queue.size()));
        const bool planned = renderer.early.active && renderer.early.record;
        const bool split = planned ? sorted : renderer.o.mt_render && ps_r2_mt_render_static && queue.size() >= MinPackets;
        if (!planned)
        {
            workers = 0;
            if (split)
                prepare_static(sorted, ps_r2_mt_render_static_workers, ps_r2_mt_render_static_adaptive);
        }
        else if (!split)
            renderer.early.statics.wait();

        for (u32 i = 0; i < workers; ++i)
        {
            if (ranges[i].early)
                continue;
            renderer.scene_static_tasks[i].run([this, i, caller = GetCurrentThreadId()]
                                               {
                                                   if (caller != GetCurrentThreadId())
                                                   {
                                                       PROF_THREAD("X-Ray PPL Thread")
                                                   }
                                                   record_range(i);
                                               });
        }
        return split;
    }

    void render(bool split)
    {
        if (!split)
            graph.r_dsgraph_render_static(0);

        const bool dynamic = can_record_dynamic();
        PROF_TAG("Scene dynamic deferred", u32(dynamic));
        if (dynamic)
        {
            if (graph.bus_mask_runs())
                graph.r_dsgraph_bus_keep_xforms();
            record_dynamic();
        }
        if (split)
            finish_static(dynamic);
        if (dynamic)
        {
            PROF_EVENT("Scene: submit dynamic", PROF_CAT(Rendering));
            submit(renderer.scene_dynamic_cmd_list);
            restore_scene();
        }
        else
        {
            if (graph.bus_mask_runs())
                graph.r_dsgraph_bus_keep_xforms();
            graph.r_dsgraph_render_dynamic(0, !graph.bus_mask_runs());
        }
    }
};
