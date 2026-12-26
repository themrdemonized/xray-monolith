#pragma once

extern int ps_r2_mt_render_lights;

// Sun and rain have submitted their lists by this point. Use their contexts
// for one atlas at a time, keeping at least one for render-thread recording.
class LocalShadowAtlas
{
	using Pool = CDSGraphManagerPool;
	using ID = Pool::GraphContextID;
	CRender& renderer;
	xr_vector<light*> cached;
	u32 next_cached = 0;
	u32 workers = 0;
	u32 contexts = 0;
	u32 immediate_draws_before = 0;

	static ID id(u32 index)
	{
		VERIFY(index < Pool::WorkerContextCount);
		return static_cast<ID>(Pool::ContextSunCascade0 + index);
	}

	static bool can_record_static(light* L)
	{
		// Decorative lights replace the cache, and translucent casters must retain pass order.
		const auto& graph = L->GMLight.RGraph;
		if (graph.mapStaticPasses[0][0].empty() ||
			!graph.mapStaticPasses[1][0].empty() || !graph.mapStaticSorted.Sorted.empty())
			return false;
		for (auto* object : L->decor_object)
			if (object)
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

	void record_static(u32 index)
	{
		PROF_EVENT("Local shadows: record static", PROF_CAT(Rendering));
		auto& graph = renderer.DSGraphPool.get_context(id(index));
		auto& commands = graph.cmd_list;
		PROF_TAG("Local shadow context", commands.context_id);
		for (u32 i = index; i < cached.size(); i += workers)
		{
			light* L = cached[i];
			renderer.Target->phase_smap_spot(commands, L);
			commands.set_xform_view(L->X.S.view);
			commands.set_xform_project(L->X.S.project);
			// Each cache belongs to one light. Only its worker may sort and draw it.
			PROF_EVENT("r_dsgraph_render_static", PROF_CAT(Rendering));
			graph.r_dsgraph_render_graph(L->GMLight.RGraph.mapStaticPasses, 0, false);
		}
	}

public:
	explicit LocalShadowAtlas(CRender& owner) : renderer(owner) {}

	void begin(const xr_vector<light*>& source, bool parallel_calculation, u32 cache_warmup_frames)
	{
		PROF_EVENT("Local shadows: prepare", PROF_CAT(Rendering));
		cached.clear();
		next_cached = 0;
		const bool parallel = renderer.o.mt_render && ps_r2_mt_render_lights;
		const u16 sid = source.back()->vis.smap_ID;
		u32 count = 0;
		for (auto it = source.rbegin(); it != source.rend() && (*it)->vis.smap_ID == sid; ++it)
		{
			++count;
			if (parallel && (*it)->m_moving_frames >= cache_warmup_frames && can_record_static(*it))
				cached.push_back(*it);
		}

		// Amortize task and command-list overhead over several shadow maps.
		// Parallel graph capture needs at least two of the remaining contexts.
		const u32 reserve = parallel_calculation ? 2u : 1u;
		workers = std::min(u32(cached.size() / 3), Pool::WorkerContextCount - reserve);
		if (!workers)
			cached.clear();
		contexts = workers + (parallel_calculation ? std::min(count, Pool::WorkerContextCount - workers) : 1u);
		if (!renderer.o.mt_render)
			immediate_draws_before = renderer.get_imm_command_list().stat.calls;
		PROF_TAG("Local shadow workers", workers);
		PROF_TAG("Local shadow maps on workers", u32(cached.size()));
		for (u32 i = 0; i < contexts; ++i)
		{
			renderer.DSGraphPool.allocate_shadow_context(id(i), 0, STYPE_RENDERABLE | STYPE_RENDERABLESHADOW,
				{ true, false, false, false, true, false, false }, CRender::PHASE_SMAP);
			if (renderer.o.mt_render)
				renderer.DSGraphPool.get_context(id(i)).cmd_list.stat = {};
		}
		for (u32 i = 0; i < workers; ++i)
		{
			renderer.light_render_tasks[i].run([this, i, caller = GetCurrentThreadId()]
			{
				if (caller != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
				record_static(i);
			});
		}
	}

	u32 batch_size() const { return contexts - workers; }
	ID capture_context(u32 index) const { return id(workers + index); }

	bool take_static(light* L)
	{
		if (next_cached == cached.size() || cached[next_cached] != L)
			return false;
		++next_cached;
		return true;
	}

	void finish()
	{
		VERIFY(next_cached == cached.size());
		if (workers)
		{
			PROF_EVENT("Local shadows: join", PROF_CAT(Rendering));
			for (u32 i = 0; i < workers; ++i)
				renderer.light_render_tasks[i].wait();
		}
		// Opaque static depth precedes the remaining casters. Accumulation
		// reads this atlas before the immediate context clears the next one.
		PROF_EVENT("Local shadows: submit", PROF_CAT(Rendering));
		u32 draws = renderer.o.mt_render ? 0 : renderer.get_imm_command_list().stat.calls - immediate_draws_before;
		u32 lists = 0;
		for (u32 i = 0; i < contexts; ++i)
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
		PROF_TAG("Local shadow command lists", lists);
		PROF_TAG("Local shadow draws", draws);
	}
};
