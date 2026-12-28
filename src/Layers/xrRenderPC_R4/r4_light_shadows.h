#pragma once

extern int ps_r2_mt_render_lights;
extern int ps_r2_mt_render_light_pipeline;
extern int ps_r2_mt_render_light_grass;
bool check_grass_shadow(light* L, CFrustum VB);

// Sun and rain have submitted their lists by this point. Use their contexts
// for one atlas at a time, keeping at least one for render-thread recording.
class LocalShadowAtlas
{
	static constexpr u32 MinMapsPerWorker = 3;
	using Pool = CDSGraphManagerPool;
	using ID = Pool::GraphContextID;
	CRender& renderer;
	struct CachedShadow
	{
		light* source;
		const CDetailManager::LocalGrass* grass = nullptr;
	};
	xr_vector<CachedShadow> cached;
	u32 next_cached = 0;
	u32 workers = 0;
	u32 prepared_count = 0;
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

	void prepare_grass()
	{
		auto* details = renderer.Details;
		if (!workers || !ps_r2_mt_render_light_grass || !details || !details->dtSlots ||
			!renderer.pOutdoorSector || !details->CanRecordAsync())
			return;

		PROF_EVENT("Local grass: prepare", PROF_CAT(Rendering));
		u32 faces = 0;
		for (auto& job : cached)
		{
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

	void record(u32 index)
	{
		PROF_EVENT("Local shadows: record", PROF_CAT(Rendering));
		auto& graph = renderer.DSGraphPool.get_context(id(index));
		auto& commands = graph.cmd_list;
		PROF_TAG("Local shadow context", commands.context_id);
		for (u32 i = index; i < cached.size(); i += workers)
		{
			const auto& job = cached[i];
			light* L = job.source;
			renderer.Target->phase_smap_spot(commands, L);
			commands.set_xform_view(L->X.S.view);
			commands.set_xform_project(L->X.S.project);
			// Each cache belongs to one light. Only its worker may sort and draw it.
			{
				PROF_EVENT("r_dsgraph_render_static", PROF_CAT(Rendering));
				graph.r_dsgraph_render_graph(L->GMLight.RGraph.mapStaticPasses, 0, false);
			}
			if (job.grass)
			{
				PROF_EVENT("Local grass: record", PROF_CAT(Rendering));
				renderer.Details->Render(commands, CRender::PHASE_SMAP, -1.f, job.grass);
			}
		}
	}

	void prepare(const xr_vector<light*>& source, u32 cache_warmup_frames)
	{
		PROF_EVENT("Local shadows: prepare", PROF_CAT(Rendering));
		VERIFY(!prepared_count && !source.empty());
		cached.clear();
		next_cached = 0;
		const bool parallel = renderer.o.mt_render && ps_r2_mt_render_lights;
		const u16 sid = source.back()->vis.smap_ID;
		for (auto it = source.rbegin(); it != source.rend() && (*it)->vis.smap_ID == sid; ++it)
		{
			++prepared_count;
			if (parallel && (*it)->m_moving_frames >= cache_warmup_frames && can_record_static(*it))
				cached.push_back({*it});
		}

		// Amortize task and command-list overhead over several shadow maps.
		// The render thread owns the last context for all remaining casters.
		workers = std::min(u32(cached.size() / MinMapsPerWorker), Pool::WorkerContextCount - 1);
		if (!workers)
			cached.clear();
		prepare_grass();
		if (!renderer.o.mt_render)
			immediate_draws_before = renderer.get_imm_command_list().stat.calls;
		PROF_TAG("Local shadow workers", workers);
		PROF_TAG("Local shadow maps on workers", u32(cached.size()));
		for (u32 i = 0; i <= workers; ++i)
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
				record(i);
			});
		}
	}

public:
	explicit LocalShadowAtlas(CRender& owner) : renderer(owner) {}

	// finish() released the previous atlas's contexts. Only record deferred
	// commands here. The immediate context still needs the previous depth map.
	void prepare_next(const xr_vector<light*>& source, u32 cache_warmup_frames)
	{
		if (!renderer.o.mt_render || !ps_r2_mt_render_lights || !ps_r2_mt_render_light_pipeline ||
			source.size() < MinMapsPerWorker ||
			source[source.size() - MinMapsPerWorker]->vis.smap_ID != source.back()->vis.smap_ID)
			return;

		PROF_EVENT("Local shadows: lookahead", PROF_CAT(Rendering));
		prepare(source, cache_warmup_frames);
		PROF_TAG("Local shadow maps pipelined", u32(cached.size()));
	}

	u32 begin(const xr_vector<light*>& source, u32 cache_warmup_frames)
	{
		if (!prepared_count)
			prepare(source, cache_warmup_frames);
		return prepared_count;
	}

	ID capture_context() const { return id(workers); }

	bool take_static(light* L, bool& grass_recorded)
	{
		grass_recorded = false;
		if (next_cached == cached.size() || cached[next_cached].source != L)
			return false;
		grass_recorded = cached[next_cached].grass != nullptr;
		++next_cached;
		return true;
	}

	void finish()
	{
		VERIFY(prepared_count && next_cached == cached.size());
		if (workers)
		{
			PROF_EVENT("Local shadows: join", PROF_CAT(Rendering));
			for (u32 i = 0; i < workers; ++i)
				renderer.light_render_tasks[i].wait();
		}
		// Opaque static and grass depth precede the remaining casters. Accumulation
		// reads this atlas before the immediate context clears the next one.
		PROF_EVENT("Local shadows: submit", PROF_CAT(Rendering));
		u32 draws = renderer.o.mt_render ? 0 : renderer.get_imm_command_list().stat.calls - immediate_draws_before;
		u32 lists = 0;
		for (u32 i = 0; i <= workers; ++i)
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
		prepared_count = 0;
		PROF_TAG("Local shadow command lists", lists);
		PROF_TAG("Local shadow draws", draws);
	}
};

// Main-scene lists have already been submitted. Reuse those contexts while
// the shadow contexts are still recording the rest of the same atlas.
extern int ps_r2_mt_render_spots;

class LocalSpotAccumulation
{
	static constexpr u32 MinLights = 4;
	struct Batch
	{
		u32 first;
		u32 count;
		u32 marker;
	};

	CRender& renderer;
	xr_vector<light*>& lights;
	Batch batches[RenderContext::SceneStaticCount];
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
		const Batch batch = { first, pending, renderer.Target->dwLightMarkerID + 2 * first };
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
			if (caller != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
			PROF_EVENT("Local spots: record", PROF_CAT(Rendering));
			PROF_TAG("Local spot batch size", batch.count);
			auto& commands = renderer.scene_static_cmd_lists[index];
			renderer.Target->phase_accumulator(commands);
			for (u32 i = 0; i < batch.count; ++i)
				renderer.Target->draw_spot(commands, span[i], batch.marker + 2 * i);
		});
	}

public:
	LocalSpotAccumulation(CRender& owner, xr_vector<light*>& queue) : renderer(owner), lights(queue) {}

	void begin(u32 count)
	{
		VERIFY(next == workers && lights.empty());
		workers = next = pending = limit = 0;
		if (!renderer.o.mt_render || !ps_r2_mt_render_spots || count < MinLights ||
			ps_r2_ls_flags.test(R2FLAG_GI))
			return;

		// A stencil wrap draws a fullscreen quad from the immediate vertex
		// stream. Leave the wrapping light and the rest of this atlas inline.
		const u32 max_marker = renderer.o.dx10_msaa ? 127u : 255u;
		limit = (max_marker - renderer.Target->dwLightMarkerID) / 2;
		if (limit < MinLights)
		{
			limit = 0;
			return;
		}
		lights.reserve(count);
		batch_size = std::max(8u, (count + RenderContext::SceneStaticCount - 1) / RenderContext::SceneStaticCount);
	}

	void consider(light* L)
	{
		if (lights.size() > limit || workers == RenderContext::SceneStaticCount)
			return;
		VERIFY(lights.back() == L);
		const u32 end = u32(lights.size());
		if ((L->flags.bVolumetric && renderer.o.advancedpp && ps_r2_ls_flags.is(R2FLAG_VOLUMETRIC_LIGHTS)) ||
			!renderer.Target->can_record_spot(L))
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
		for (u32 i = 0; i < workers; ++i)
		{
			renderer.scene_static_tasks[i].wait();
			count += batches[i].count;
		}
		PROF_TAG("Local spots on workers", count);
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
