#pragma once

#include "../xrRender/FSkinned.h"
#include <thread>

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

	struct Range
	{
		u32 start = 0;
		u32 count = 0;
	};

	CRender& renderer;
	Graph& graph;
	CBackend& immediate;
	Queue& queue;
	Range ranges[RenderContext::SceneStaticCount];
	u32 workers = 0;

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

	// Each command list covers one contiguous run. Keep the longest runs
	// in descending size order, preferring earlier packets on a tie.
	u32 select_runs(u32 begin, u32 end, Range* runs, u32 capacity, u32& eligible) const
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
			runs[pos] = { start, length };
		};

		STextureList* previous = nullptr;
		bool ready = true;
		for (u32 i = begin; i < end; ++i)
		{
			const auto& packet = queue[i];
			if (packet.pTextures != previous)
			{
				previous = packet.pTextures;
				ready = textures_ready(previous);
			}
			if (!ready || !static_mesh(packet.item.pVisual->Type))
			{
				finish(i);
				start = i + 1;
			}
		}
		finish(end);
		return count;
	}

	void begin(CBackend& commands, u32 id)
	{
		commands.context_id = id;
		commands.stat = {};
		const auto& camera = immediate.xforms;
		commands.set_xform_world(Fidentity);
		commands.set_xform_view(camera.m_v);
		commands.set_xform_project(camera.m_p);
		commands.set_xform_world_prev(camera.m_w_prev);
		commands.set_xform_view_prev(camera.m_v_prev);
		commands.set_xform_project_prev(camera.m_p_prev);
		renderer.Target->bind_scene_targets(commands);
		renderer.rmNormal(commands);
	}

	void start_range(Range range)
	{
		VERIFY(workers < RenderContext::SceneStaticCount && range.count >= MinPackets);
		VERIFY(!workers || ranges[workers - 1].start + ranges[workers - 1].count <= range.start);
		VERIFY(range.start + range.count <= queue.size());
		const u32 index = workers++;
		ranges[index] = range;
		renderer.scene_static_tasks[index].run([this, index, range, caller = GetCurrentThreadId()]
		{
			if (caller != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
			PROF_EVENT("Scene: record static", PROF_CAT(Rendering));
			auto& commands = renderer.scene_static_cmd_lists[index];
			begin(commands, RenderContext::SceneStaticFirst + index);
			PROF_TAG("Scene static context", commands.context_id);
			PROF_TAG("Scene static range start", range.start);
			PROF_TAG("Scene static packets", range.count);
			Graph::render_queue_range(commands, queue.data() + range.start, range.count, CRender::PHASE_NORMAL, true);
		});
	}

	void start_adaptive_ranges(u32 size, u32 limit, u32& eligible)
	{
		Range runs[RenderContext::SceneStaticCount];
		const u32 count = select_runs(0, size, runs, limit, eligible);
		// Restore queue order before assigning context IDs. finish_static()
		// draws every gap between lists on the immediate context.
		std::sort(runs, runs + count, [](const Range& a, const Range& b) { return a.start < b.start; });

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
				start_range({ start, end - start });
				start = end;
			}
		}
	}

	void start_static(bool sorted)
	{
		PROF_EVENT("Scene: prepare static", PROF_CAT(Rendering));
		const u32 size = u32(queue.size());
		if (!sorted)
			Graph::sort_render_queue(queue);
		const unsigned processLogicalProcessors = CPU::GetProcessThreadCount();
		const unsigned logicalProcessors = processLogicalProcessors ? processLogicalProcessors : std::thread::hardware_concurrency();
		const u32 processorLimit = logicalProcessors > 1 ? logicalProcessors - 1 : 1;
		const u32 requested = std::clamp(ps_r2_mt_render_static_workers, 2, int(RenderContext::SceneStaticCount));
		const u32 limit = std::min(requested, processorLimit);
		PROF_TAG("Scene static logical processors", logicalProcessors);
		PROF_TAG("Scene static worker limit", limit);
		const u32 chunks = std::min(size / MinPackets, limit);
		u32 eligible = 0;
		PROF_TAG("Scene static adaptive", u32(ps_r2_mt_render_static_adaptive));
		if (ps_r2_mt_render_static_adaptive)
			start_adaptive_ranges(size, chunks, eligible);
		else
		{
			for (u32 i = 0; i < chunks; ++i)
			{
				Range range;
				if (select_runs(size * i / chunks, size * (i + 1) / chunks, &range, 1, eligible))
					start_range(range);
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

	void finish_static(bool dynamic_deferred)
	{
		{
			PROF_EVENT("Scene: join static", PROF_CAT(Rendering));
			for (u32 i = 0; i < workers; ++i)
				renderer.scene_static_tasks[i].wait();
		}
		PROF_EVENT("Scene: submit static", PROF_CAT(Rendering));
		u32 cursor = 0;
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
		immediate(graph.cmd_list), queue(graph.RGraph.mapStaticPasses[0][0]) {}

	bool start(bool sorted)
	{
		PROF_TAG("Scene static total", u32(queue.size()));
		const bool split = renderer.o.mt_render && ps_r2_mt_render_static && queue.size() >= MinPackets;
		if (split)
			start_static(sorted);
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
