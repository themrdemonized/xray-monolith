// r5_loader.cpp : level geometry loading. Port of r4_loader.cpp.
//
// What it loads: the shader table, level.geom / level.geomx into the static
// vertex and index buffers, the slide windows, the visual list, the occluder
// set (HOM.Load below - the walk tests against it from the first frame), the
// sector/portal graph (LoadSectors, load and store only: no detect or traverse
// yet, so getSector/detectSector still answer null), the build.lights chunk-1
// static-hemi set (CRender::v_hemi), and fsL_LIGHT_DYNAMIC's static-point
// records plus sun-existence flag (CRender::v_static / m_has_sun_record,
// read by LoadStaticLights below the way R4's CLight_DB::Load reads them).
//
// What it does not load: the rain light. R4 reads no record for one either -
// it builds one synthetically from the environment every frame, and R5's own
// env-driven rain xform already does the same, so there is nothing to port.
//
// The buffers come out of dx10BufferUtils, which under USE_VK means one
// device-local allocation per buffer with a staging upload. Each starts at one
// reference, held by the vector here; every visual cut from it takes its own
// on load, so a buffer outlives level_Unload if a model is still holding it.

#include "stdafx.h"
#include "r5.h"
#include "r5_bus_lifecycle.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRenderDX10/dx10BufferUtils.h"
#include "../xrRender/DetailManager.h"
#include "../xrRender/FVisual.h"
#include "../xrRender/FTreeVisual.h"
#include "../xrRender/FHierrarhyVisual.h"
#include "../xrRender/SkeletonCustom.h" // CKinematics::m_lod, PrewarmPipelines pass 4
#include "../xrRender/FLOD.h" // FLOD::geom, PrewarmPipelines pass 2
#include "../xrRender/DetailModel.h" // CDetail::shader, PrewarmPipelines pass 3
#include "../xrRender/ModelPool.h" // CModelPool::Models, PrewarmPipelines pass 4
#include "../xrRender/ParticleEffectDef.h" // PS::CPEDef::m_CachedShader, PrewarmPipelines pass 4
#include "../xrRender/FVF.h" // FVF::F_LIT, the particle vertex layout
#include "../xrRenderVK/vkVertexDecl.h"
#include "../xrRenderVK/vkStreamline.h"
#include "../xrRenderVK/vkVertexLayout.h" // VK_VertexLayout::DeclContradictsVS / FirstUnfedInput - the warm's declaration guards
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_tasks_resume/_stop_and_wait
#include "../xrRenderVK/vkResidency.h" // r5_vk_residency_resume/_stop_and_wait
//	Pre-warm only: the PSO cache, the state object the key names, and the target
//	registry the phase formats come out of.
#include "../xrRenderVK/vkPipeline.h"
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkLog.h"
#include "r5_rendertarget.h"
#include "r5_bus_textures.h"
#include "r5_bus_passes.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_ssfx_terrain.h"
#include "r5_fluid.h"
#include "../../xrEngine/fmesh.h"
#include "../../xrEngine/xrLevel.h"
#include "../../xrEngine/x_ray.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrCore/stream_reader.h"
//	R_Light: the on-disk build.lights record the hemi load below reads, the
//	same struct CLight_DB::LoadHemi reads on R2/R3/R4.
#include "../../Include/R_light.h"
//	Flight: the on-disk fsL_LIGHT_DYNAMIC record LoadStaticLights below reads,
//	the same struct CLight_DB::Load reads on R2/R3/R4 - not R_Light above,
//	which is build.lights' unrelated record shape.
//	NO_XR_VDECLARATOR: the header's trailing VDeclarator section calls
//	D3DX9 helpers (D3DXDeclaratorFromFVF/D3DXGetDeclLength) this VK build
//	has no headers for; the guard excises that section only - Flight and
//	Fmaterial are plain structs and unaffected.
#define NO_XR_VDECLARATOR
#include "../../xrEngine/_d3d_extensions.h"

#pragma warning(push)
#pragma warning(disable:4995)
#include <malloc.h>
#pragma warning(pop)

// ---------------------------------------------------------------------------
// Static-hemi grid.
//
// A light is listed in every cell its range box touches and a query visits the cells its box touches. For a light L and an
// object at p with radius r, the range test accepts only when |p.x - L.x| < r + range (a 3D distance is never smaller than
// its X component), so the intervals [p.x - r, p.x + r] and [L.x - range, L.x + range] overlap, and the same holds for Z.
// axis_cell is monotone in its argument, so the cell of any shared point lies inside both cell ranges: the query reaches
// every light the range test can accept. The query box is padded to absorb the float rounding of the sqrt-based test the
// grid replaces.
// ---------------------------------------------------------------------------
namespace
{
	constexpr float k_hemi_query_pad = 0.05f;
}

u32 CRender::HemiGrid::axis_cell(float v, float origin, u32 n) const
{
	float f = (v - origin) * inv;
	if (!(f > 0.f))
		f = 0.f;
	const float last = float(n - 1);
	if (f > last)
		f = last;
	return u32(f);
}

void CRender::HemiGrid::clear()
{
	nx = nz = 0;
	xr_vector<u32>().swap(start);
	xr_vector<u32>().swap(items);
}

void CRender::HemiGrid::build(const xr_vector<SHemiLight>& lights)
{
	clear();
	if (lights.empty())
		return;

	float min_x = lights[0].position.x, max_x = min_x;
	float min_z = lights[0].position.z, max_z = min_z;
	double range_sum = 0.0;
	for (const SHemiLight& L : lights)
	{
		min_x = _min(min_x, L.position.x);
		max_x = _max(max_x, L.position.x);
		min_z = _min(min_z, L.position.z);
		max_z = _max(max_z, L.position.z);
		range_sum += _max(L.range, 0.f);
	}

	//	Cells about one light range wide, so a light spans a few cells and a query a
	//	few lights' worth; doubled until the grid holds no more cells than 4x the
	//	light count, which bounds the offset table for sparse or huge levels.
	const u32 count = u32(lights.size());
	const double max_cells = double(_max(count * 4u, 64u));
	cell = _max(float(range_sum / double(count)), 1.f);
	for (;;)
	{
		const double cx = std::floor(double(max_x - min_x) / cell) + 1.0;
		const double cz = std::floor(double(max_z - min_z) / cell) + 1.0;
		if (cx * cz <= max_cells)
		{
			nx = u32(cx);
			nz = u32(cz);
			break;
		}
		cell *= 2.f;
	}
	ox = min_x;
	oz = min_z;
	inv = 1.f / cell;

	//	Count, prefix-sum, then fill in light order so each cell's list ascends.
	start.assign(size_t(nx) * nz + 1, 0u);
	auto for_cells = [&](const SHemiLight& L, auto&& fn)
	{
		const float r = _max(L.range, 0.f);
		const u32 x0 = axis_cell(L.position.x - r, ox, nx), x1 = axis_cell(L.position.x + r, ox, nx);
		const u32 z0 = axis_cell(L.position.z - r, oz, nz), z1 = axis_cell(L.position.z + r, oz, nz);
		for (u32 z = z0; z <= z1; z++)
			for (u32 x = x0; x <= x1; x++)
				fn(z * nx + x);
	};
	for (const SHemiLight& L : lights)
		for_cells(L, [&](u32 c) { start[c + 1]++; });
	for (size_t c = 1; c < start.size(); c++)
		start[c] += start[c - 1];
	items.resize(start.back());
	xr_vector<u32> fill;
	fill.assign(start.begin(), start.end() - 1);
	for (u32 i = 0; i < count; i++)
		for_cells(lights[i], [&](u32 c) { items[fill[c]++] = i; });
}

void CRender::HemiGrid::query(const Fvector& p, float reach, xr_vector<u32>& out) const
{
	out.clear();
	if (start.empty())
		return;

	reach += k_hemi_query_pad;
	const u32 x0 = axis_cell(p.x - reach, ox, nx), x1 = axis_cell(p.x + reach, ox, nx);
	const u32 z0 = axis_cell(p.z - reach, oz, nz), z1 = axis_cell(p.z + reach, oz, nz);
	for (u32 z = z0; z <= z1; z++)
		for (u32 x = x0; x <= x1; x++)
		{
			const u32 c = z * nx + x;
			out.insert(out.end(), items.begin() + start[c], items.begin() + start[c + 1]);
		}

	//	One cell is already ascending and duplicate-free; several cells interleave
	//	and repeat the lights that span them.
	if (x1 > x0 || z1 > z0)
	{
		std::sort(out.begin(), out.end());
		out.erase(std::unique(out.begin(), out.end()), out.end());
	}
}

// ---------------------------------------------------------------------------
// Pipeline pre-warm.
//
// A VkPipeline bakes shaders, blend/raster state, the vertex input layout and the attachment formats into one immutable
// object, and R5 creates it lazily: CBackend::PrepareDrawVK misses the cache, calls VK_PipelineManager::GetGraphics, and
// vkCreateGraphicsPipelines runs on the render thread inside the frame - a multi-millisecond stall for every material first
// seen mid-traversal (terrain and detail slots streaming in). The disk VkPipelineCache removes the driver's compile cost but
// not the create call, and not the first run's compile.
//
// KEYS COME FROM Visuals[], NOT FROM THE SHADER TABLE. VK_PipelineKey carries the vertex declaration (set per draw from
// SGeometry) and the attachment formats (from whichever render scope is open); a key built without those matches no real draw
// and warms nothing. The level's visuals carry a real SDeclaration through rm_geom and the phase targets carry the real
// formats, so the keys built below are the same bytes PrepareDrawVK will build.
//
// PASSES, in priority order, all inside the one r__vk_prewarm_ms budget:
//   1. Visuals[] against the G-buffer scope and the shadow scope (the base
//      pass);
//   2. Visuals[] elements pass 1 had to skip because render_scene_static routes
//      them elsewhere - forward/strict-B2F (and water when ssfx_water is off),
//      the ssfx water override, wallmarks, the E[4] emissive element - plus the
//      MT_LOD billboards. Each is warmed against ITS OWN scope's formats;
//   3. the grass/detail models (Details->objects, hw_Geom's declaration);
//   4. dynamic models (every mesh leaf of the model pool's base visuals) and
//      the particle effect library.
// Every pass shares one VK_PipelineKey set so a combination reachable from more
// than one pass (a dynamic model sharing a static mesh's shader and layout, a
// hundred particle effects on one blender) calls GetGraphics once.
//
// WHAT IT CANNOT WARM, deliberately:
//   - the UI, and the distortion elements (they draw into rt_Distort);
//   - anything first created after this walk: spawned actors/NPCs/weapons,
//     visuals streamed in later, and the ssfx water override until its first
//     draw resolves it (Target->s_ssfx_water is created lazily). Those still
//     build in-frame on first appearance;
//   - elements carrying a 3DSS scope-lens routing (iScopeLense), which draw
//     into the scope's own targets.
// Threading: every pass WALKS on the thread that calls PrewarmPipelines (the level-load thread, straight after
// Details->Load()), because shaders, passes, declarations and render-target formats are resolved from main-thread engine
// state. Details, the model pool and the particle library are read, never written, and the pool is walked under its shared
// lock. The walk does not build: each distinct key is appended, in priority order, to an R5WarmQueue (key and
// VK_PipelineBuildInfo by value - the info's pointers name SPass/SVS/SDeclaration/R_constant_table objects owned by the
// level's shaders, the resource manager and the model/particle pools, all of which outlive this call). The queue is then
// drained by up to min(8, logical CPUs) threads, the caller included, each doing only PipelineManagerVK.GetGraphics
// (r5_warm_run), which is built for concurrent callers: the driver compile runs outside its lock. PrewarmPipelines returns
// only after every worker has finished.
// ---------------------------------------------------------------------------

//	Keys already handed to (or seen by) the pre-warm walk, so no pass enqueues
//	the same pipeline twice.
typedef xr_unordered_set<VK_PipelineKey, VK_PipelineKeyHash> R5WarmSeen;

//	Which counter of the "passes 2-4" line an item feeds. R5W_BASE (pass 1) feeds
//	none; the others are the line's four fields in order.
enum
{
	R5W_BASE = 0,
	R5W_NONGBUF,
	R5W_DETAILS,
	R5W_DYNAMIC,
	R5W_PARTICLES,
	R5W_COUNT
};

//	One deferred GetGraphics call, self-contained by value. `info`'s pointers
//	are not owned: see the Threading note above for what they name and why it
//	outlives the drain.
struct R5WarmItem
{
	VK_PipelineKey key;
	VK_PipelineBuildInfo info;
	u32 category = R5W_BASE;
};

struct R5WarmQueue
{
	//	First occurrence of each key, in the order the passes produced them.
	xr_vector<R5WarmItem> items;
	//	Pass-1 repeats of a key already in `items` (pass 1 never dedupes, so two
	//	visuals sharing shader, layout and blend signature hand GetGraphics the
	//	same key twice). A worker handed one while its first occurrence is still
	//	compiling would only block on it (GetGraphics is single-flight per key),
	//	so repeats are not drained concurrently: the calling thread issues them
	//	after the join, where each is the memo hit it always was.
	xr_vector<R5WarmItem> repeats;
};

//	One key exactly as PrepareDrawVK builds it, from data available at load. The pass supplies the shader modules, the state
//	object and the constant table; the visual the declaration; the caller the phase's formats. The remaining key fields are
//	CBackend overrides that set_States seeds from the state object and does not otherwise touch on this path, plus the topology
//	class, TRIANGLE for every level visual (Fvisual::Render and FTreeVisual::Render both issue D3DPT_TRIANGLELIST).
//
//	Returns true when it queued a GetGraphics call (into q.items, or q.repeats for a pass-1 repeat). `skip_dup` false still
//	records the key, so pass 1 - which never skips - seeds the set the later passes dedupe against.
//
//	`decl_skipped` non-null turns on the declaration guard: a key whose declaration contradicts the VS
//	(VK_VertexLayout::DeclContradictsVS: wrong base type or unmapped type on an input the VS reads) is recorded in `seen`,
//	counted there and NOT queued, so Build never logs its rejection for a pre-warm no correct draw matches. A key that merely
//	leaves a VS input unfed is queued: that pairing still builds and draws. Pass 1 leaves it null.
//
//	Main thread only: P, decl and the formats are engine state. Nothing here calls the pipeline manager.
static bool r5_warm_pass(SPass& P, const SDeclaration* decl,
                         u32 color_count, const VkFormat* color, VkFormat depth,
                         R5WarmSeen& seen, bool skip_dup, R5WarmQueue& q, u32 category,
                         u32* decl_skipped = nullptr)
{
	const vkState* st = P.state ? (const vkState*)P.state->state : nullptr;
	if (!st || !P.vs || !decl || decl->dcl_code.empty())
		return false;
	//	A rejected pixel shader has no module; a prewarm would build the VS-only
	//	pipeline PrepareDrawVK now refuses to draw with.
	if (P.ps && P.ps->vk_compile_failed)
		return false;

	VK_PipelineKey key;
	key.vs = (VkShaderModule)P.vs->vs;
	key.ps = P.ps ? (VkShaderModule)P.ps->ps : VK_NULL_HANDLE;
	key.gs = P.gs ? (VkShaderModule)P.gs->gs : VK_NULL_HANDLE;
	key.hs = P.hs ? (VkShaderModule)P.hs->sh : VK_NULL_HANDLE;
	key.ds = P.ds ? (VkShaderModule)P.ds->sh : VK_NULL_HANDLE;
	if ((VK_NULL_HANDLE != key.hs) != (VK_NULL_HANDLE != key.ds))
		return false;
	key.SetDecl(decl);
	key.SetBlend(st, false, 0);
	key.fill_mode = st->fill_mode;
	const bool tessellated = key.hs && key.ds;
	key.topology_class = r5_topology_class(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, tessellated);
	key.patch_control_points = tessellated ? 3 : 0;
	key.color_count = color_count;
	for (u32 i = 0; i < 4; ++i)
		key.color[i] = (i < color_count) ? color[i] : VK_FORMAT_UNDEFINED;
	key.depth = depth;
	key.samples = VK_SAMPLE_COUNT_1_BIT;

	const bool fresh = seen.insert(key).second;
	if (!fresh && skip_dup)
		return false;

	if (decl_skipped && VK_VertexLayout::DeclContradictsVS(P.vs->signature, decl->dcl_code.data()))
	{
		++*decl_skipped;
		return false;
	}

	R5WarmItem item;
	item.key = key;
	item.category = category;
	VK_PipelineBuildInfo& info = item.info;
	info.vs_inputs = &P.vs->signature;
	info.d3d_elements = decl->dcl_code.data();
	info.debug_name = P.ps ? P.ps->cName.c_str() : P.vs->cName.c_str();
	info.vs_name = P.vs ? P.vs->cName.c_str() : nullptr;
	info.ps_name = P.ps ? P.ps->cName.c_str() : nullptr;
	info.ctable = P.constants._get();
	info.stages = VK_SHADER_STAGE_VERTEX_BIT;
	if (P.ps) info.stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
	if (P.gs) info.stages |= VK_SHADER_STAGE_GEOMETRY_BIT;
	if (key.hs) info.stages |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
	if (key.ds) info.stages |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;

	(fresh ? q.items : q.repeats).push_back(item);
	return true;
}

//	Drains q.items: up to `workers` threads (the caller is one of them) each pull
//	the next index until the queue is empty or the deadline has passed, and do
//	nothing but PipelineManagerVK.GetGraphics. Everything an item points at is
//	read-only for the duration, and GetGraphics is concurrency-safe: it
//	releases m_guard around the driver compile (a thread that meets a key being
//	compiled waits for it; the queue holds each key once, so none does here),
//	and its counters change under m_guard. The deadline is one atomic latch: the first
//	thread to see the budget spent sets it and every thread stops pulling, so
//	what is left is left unbuilt, exactly as the sequential walk's BUDGET
//	REACHED path left it. `executed` receives per-category counts of items
//	actually handed to GetGraphics (merged from per-thread partials after the
//	join). `drained`, when given, receives one flag per item, set once that item's
//	GetGraphics has returned; each flag is written by one thread only. Returns
//	true when the deadline cut the queue short.
static bool r5_warm_run(const xr_vector<R5WarmItem>& items, const CTimer& t, u32 budget_ms,
                        u32 workers, u32 (&executed)[R5W_COUNT], xr_vector<u8>* drained = nullptr)
{
	if (items.empty())
		return false;

	//	One cache line each: every worker bumps its own counters per item, and neighbours sharing
	//	a line would bounce it between cores. std::vector, not xr_vector: xalloc cannot honour an
	//	over-aligned element type, std::allocator allocates it with aligned new.
#pragma warning(push)
#pragma warning(disable : 4324) // padding is the point: one counter block per cache line
	struct alignas(64) Partial { u32 n[R5W_COUNT] = {}; };
#pragma warning(pop)
	static_assert(sizeof(Partial) % 64 == 0, "Partial must fill whole cache lines");
	const u32 thread_count = u32(std::max<size_t>(1, std::min<size_t>(workers, items.size())));
	std::vector<Partial> partial(thread_count);
	std::atomic<size_t> next{0};
	std::atomic<bool> stop{false};

	auto drain = [&](Partial& mine)
	{
		for (;;)
		{
			if (stop.load(std::memory_order_relaxed))
				return;
			//	Nothing left to build: not a budget stop, whatever the clock says.
			if (next.load(std::memory_order_relaxed) >= items.size())
				return;
			if (t.GetElapsed_ms() >= budget_ms)
			{
				stop.store(true, std::memory_order_relaxed);
				return;
			}
			const size_t i = next.fetch_add(1, std::memory_order_relaxed);
			if (i >= items.size())
				return;
			const R5WarmItem& it = items[i];
			PipelineManagerVK.GetGraphics(it.key, it.info);
			++mine.n[it.category];
			if (drained)
				(*drained)[i] = 1;
		}
	};

	//	Seeds the driver cache on this thread so no worker's first GetGraphics
	//	races to create it (LoadDiskCache is itself locked and idempotent).
	PipelineManagerVK.LoadDiskCache();

	if (thread_count > 1)
	{
		xr_task_group group;
		//	The group is waited on every path out of this block, an early return
		//	included: its tasks hold references into this frame. (Exceptions are
		//	off engine-wide, so there is no unwinding path to guard.)
		struct Joiner
		{
			xr_task_group& g;
			bool joined = false;
			~Joiner()
			{
				if (joined)
					return;
				g.wait();
			}
			void join() { joined = true; g.wait(); }
		} joiner{group};

		for (u32 w = 1; w < thread_count; ++w)
			group.run([&drain, &partial, w]() { drain(partial[w]); });
		drain(partial[0]);
		joiner.join();
	}
	else
		drain(partial[0]);

	for (const Partial& p : partial)
		for (u32 c = 0; c < R5W_COUNT; ++c)
			executed[c] += p.n[c];
	return stop.load(std::memory_order_relaxed);
}

//	One attachment set exactly as the VK_RenderScope that draw runs in reports
//	it (ColorCount = highest occupied slot + 1, holes stay UNDEFINED).
struct R5WarmScope
{
	u32 count = 0;
	VkFormat color[4] = {};
	VkFormat depth = VK_FORMAT_UNDEFINED;
	bool ok = false;
};

//	r5_set_single_RT's shape: one colour target in slot 0, the scene depth.
static R5WarmScope r5_single_color_scope(ref_rt& rt, VkFormat depth)
{
	R5WarmScope s;
	if (!rt || !rt->pRT || VK_FORMAT_UNDEFINED == depth)
		return s;
	s.color[0] = RenderTargetsVK.FormatOf((VkImageView)rt->pRT);
	s.count = 1;
	s.depth = depth;
	s.ok = true;
	return s;
}

//	The declaration a mesh leaf draws with, or null for anything that is not a
//	leaf mesh with geometry. Same casts r5_warm_pass's callers and add_Dynamic
//	use for these types.
static const SDeclaration* r5_mesh_decl(dxRender_Visual* V)
{
	IRender_Mesh* M = nullptr;
	switch (V->Type)
	{
	case MT_NORMAL:
	case MT_PROGRESSIVE:
	case MT_SKELETON_GEOMDEF_PM:
	case MT_SKELETON_GEOMDEF_ST: M = static_cast<Fvisual*>(V); break;
	case MT_TREE_ST:
	case MT_TREE_PM: M = static_cast<FTreeVisual*>(V); break;
	default: return nullptr;
	}
	if (!M->rm_geom || !M->rm_geom->dcl)
		return nullptr;
	return M->rm_geom->dcl._get();
}

//	The mesh leaves under one base model, following add_Dynamic's own descent:
//	hierarchy and skeleton roots recurse into children (a skeleton root also
//	into its distant-LOD proxy), everything with geometry is a leaf. Particle
//	visuals are not meshes; the library walk covers them.
static void r5_collect_model_leaves(dxRender_Visual* V, xr_vector<dxRender_Visual*>& out, u32 depth)
{
	if (!V || depth > 16)
		return;
	switch (V->Type)
	{
	case MT_HIERRARHY:
	case MT_SKELETON_ANIM:
	case MT_SKELETON_RIGID:
		for (IRenderVisual* rv : static_cast<FHierrarhyVisual*>(V)->children)
			r5_collect_model_leaves(static_cast<dxRender_Visual*>(rv), out, depth + 1);
		if (V->Type != MT_HIERRARHY)
			r5_collect_model_leaves(static_cast<CKinematics*>(V)->m_lod, out, depth + 1);
		return;
	case MT_NORMAL:
	case MT_PROGRESSIVE:
	case MT_SKELETON_GEOMDEF_PM:
	case MT_SKELETON_GEOMDEF_ST:
	case MT_TREE_ST:
	case MT_TREE_PM: out.push_back(V); return;
	default: return;
	}
}

//	Every attachment set the warm walks draw into, each read off the same targets
//	the owning phase binds. A scope whose target is missing stays !ok and warms
//	nothing.
struct R5WarmScopes
{
	R5WarmScope gbuf, shadow, fwd, fwd_water, wmark, accum, bloom_emissive;
};

//	False when the G-buffer or its depth does not exist (nothing can be warmed).
static bool r5_build_warm_scopes(CRender& R, R5WarmScopes& s)
{
	CRenderTarget* const Target = R.Target;
	if (!Target)
		return false;

	//	The scene phase's attachment set, read off the same targets
	//	CRenderTarget::phase_scene_begin binds, in the same slot order - the scope
	//	takes its formats from exactly these views, VK_RenderScope::Set calling
	//	RenderTargetsVK.FormatOf on each.
	u32 gcount = 0;
	ref_rt* gbuf_rts[4] = {&Target->rt_Position, &Target->rt_Color, &Target->rt_Heat,
	                       &Target->rt_MotionVectors};
	for (ref_rt* rt : gbuf_rts)
	{
		//	continue, not break: the scope packs its colour attachments
		//	contiguously from 0 and skips nulls, so this has to skip them too or
		//	a missing middle target would produce a key with the wrong count.
		if (!*rt || !(*rt)->pRT)
			continue;
		s.gbuf.color[gcount++] = RenderTargetsVK.FormatOf((VkImageView)(*rt)->pRT);
	}
	if (!gcount || !Target->rt_Depth || !Target->rt_Depth->pZRT)
		return false;
	s.gbuf.count = gcount;
	s.gbuf.depth = RenderTargetsVK.FormatOf((VkImageView)Target->rt_Depth->pZRT);
	s.gbuf.ok = true;
	const VkFormat gdepth = s.gbuf.depth;

	//	The shadow phase: zero colour attachments and the cascade's own depth
	//	(phase_smap_begin). All three cascades and the rain map share a format, so
	//	one warm covers every shadow scope.
	s.shadow.depth = (Target->rt_smap[0] && Target->rt_smap[0]->pZRT)
		? RenderTargetsVK.FormatOf((VkImageView)Target->rt_smap[0]->pZRT)
		: VK_FORMAT_UNDEFINED;
	s.shadow.ok = VK_FORMAT_UNDEFINED != s.shadow.depth;

	//	phase_forward_begin: LDR image at slot 0 (rt_scene when the bloom set is
	//	alive, else the swapchain - same VkFormat, vkSH_RT's r5_d3dfmt_to_vk),
	//	rt_Heat at slot 1 for the forward set (with_heat TRUE; a hole for the
	//	water draw, fwd_water), rt_MotionVectors at slot 2, a hole at slot 3,
	//	rt_Depth. Kept in lockstep with phase_forward_begin's own slot ladder:
	//	the scope's per-index formats are part of the PSO key.
	if (Target->rt_scene && Target->rt_scene->pRT)
	{
		const VkFormat f0 = RenderTargetsVK.FormatOf((VkImageView)Target->rt_scene->pRT);
		const bool have_mv = Target->rt_MotionVectors && Target->rt_MotionVectors->pRT;
		const bool have_heat = Target->rt_Heat && Target->rt_Heat->pRT;
		s.fwd.color[0] = s.fwd_water.color[0] = f0;
		s.fwd.count = s.fwd_water.count = 1;
		if (have_mv)
		{
			s.fwd.color[2] = s.fwd_water.color[2] =
				RenderTargetsVK.FormatOf((VkImageView)Target->rt_MotionVectors->pRT);
			s.fwd.count = s.fwd_water.count = 3;
		}
		if (have_heat)
		{
			s.fwd.color[1] = RenderTargetsVK.FormatOf((VkImageView)Target->rt_Heat->pRT);
			if (s.fwd.count < 2)
				s.fwd.count = 2;
		}
		s.fwd.depth = s.fwd_water.depth = gdepth;
		s.fwd.ok = s.fwd_water.ok = true;
	}
	//	phase_wallmarks: rt_Color alone (r5_set_single_RT) with the scene depth.
	s.wmark = r5_single_color_scope(Target->rt_Color, gdepth);
	//	render_scene_emissive: the accumulator, and rt_ssfx_bloom_emissive ahead
	//	of it when ssfx_bloom is on - both single colour + the scene depth.
	s.accum = r5_single_color_scope(Target->rt_Accumulator, gdepth);
	if (R.o.ssfx_bloom)
		s.bloom_emissive = r5_single_color_scope(Target->rt_ssfx_bloom_emissive, gdepth);
	return true;
}

//	One dynamic mesh leaf routed the way add_Dynamic routes it: forward when the
//	priority half or strict-B2F says so, else the G-buffer (wallmark elements to
//	the wallmark scope, emissive ones also to the accumulator), plus
//	E[SE_R2_SHADOW] in the shadow scope. `warm(ShaderElement*, decl, scope)` is
//	the caller's per-element action. Shared by pass 4a and r5_prewarm_model.
template <class WarmFn>
static void r5_route_dynamic_leaf(dxRender_Visual* V, const R5WarmScopes& s, WarmFn&& warm)
{
	if (!V->shader)
		return;
	const SDeclaration* decl = r5_mesh_decl(V);
	if (!decl)
		return;
	//	rimp_select_sh_dynamic's two PHASE_NORMAL picks; dynamics never get E[3].
	static const int dynamic_ids[2] = {SE_R2_NORMAL_HQ, SE_R2_NORMAL_LQ};
	for (int id : dynamic_ids)
	{
		ShaderElement* E = V->shader->E[id]._get();
		if (!E || E->flags.iScopeLense)
			continue;
		if (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F)
		{
			warm(E, decl, s.fwd);
			continue;
		}
		if (E->flags.bEmissive)
		{
			ShaderElement* Ee = V->shader->E[4]._get();
			warm(Ee, decl, s.accum);
			warm(Ee, decl, s.bloom_emissive);
		}
		warm(E, decl, E->flags.bWmark ? s.wmark : s.gbuf);
	}
	warm(V->shader->E[SE_R2_SHADOW]._get(), decl, s.shadow);
}

//	State of the per-model warm below: armed once the level's own PrewarmPipelines
//	has run (before that the pool is still filling and pass 4a covers it), disarmed
//	on unload. `seen` outlives the calls so a model that is created over and over
//	costs key hashing only; keys name uid-stamped state/declaration objects that
//	are never reused, so a stale entry can only suppress a warm, never mis-warm.
static bool s_model_warm_armed = false;
static std::unique_ptr<R5WarmSeen> s_model_warm_seen;
//	The PipelineManagerVK purge epoch the memo was built under: a purge destroys the
//	pipelines the memo names as warm, so an advance forgets the memo.
static u64 s_model_warm_purge_epoch = 0;

static void r5_model_warm_arm(bool on)
{
	s_model_warm_armed = on;
	if (!on)
		s_model_warm_seen.reset();
}

//	Forgets every key the per-model warm has marked. Called where the pipeline
//	cache is purged or the device is destroyed (r5.cpp reset_begin, r5_device_render.cpp
//	OnDeviceDestroy).
void r5_model_warm_reset_seen()
{
	s_model_warm_seen.reset();
}

//	Builds, on the prewarm worker path, the pipelines a model created after the
//	level load will draw with (a weapon's HUD model is first created at its first
//	equip; its deffer_model_hud_* x deffer_base_hud_* pipelines otherwise compile
//	inside the frame that first draws it, a main-thread stall of tens of ms). Same
//	routing, input checks and counters as pass 4a: a
//	declaration that contradicts the VS is skipped and counted, never built.
//	Main thread only (reads engine state like the walk does); the main thread
//	waits for the drain, which on a warm VkPipelineCache is a cache-hit build per
//	pipeline. r__vk_prewarm_ms is the on/off switch; the per-call budget is that
//	value capped at 16 ms (the call runs inside model_Create, in gameplay).
//	Called by CRender::model_Create (r5.cpp) with the visual it just returned.
void r5_prewarm_model(IRenderVisual* iv)
{
	extern int r__vk_prewarm_ms;
	if (!iv || !s_model_warm_armed || r__vk_prewarm_ms <= 0)
		return;
	if (::GetCurrentThreadId() != g_r5_engine_thread_id.load(std::memory_order_relaxed))
		return;
	R5WarmScopes scopes;
	if (!r5_build_warm_scopes(RImplementation, scopes))
		return;
	xr_vector<dxRender_Visual*> leaves;
	r5_collect_model_leaves((dxRender_Visual*)iv, leaves, 0);
	if (leaves.empty())
		return;
	const u64 purge_epoch = PipelineManagerVK.PurgeEpoch();
	if (!s_model_warm_seen || purge_epoch != s_model_warm_purge_epoch)
	{
		s_model_warm_seen = std::make_unique<R5WarmSeen>();
		s_model_warm_purge_epoch = purge_epoch;
	}

	R5WarmQueue queue;
	u32 skipped_decl = 0;
	auto warm = [&](ShaderElement* E, const SDeclaration* decl, const R5WarmScope& sc)
	{
		if (!E || !decl || !sc.ok)
			return;
		for (u32 p = 0; p < E->passes.size(); ++p)
		{
			if (!E->passes[p])
				continue;
			r5_warm_pass(*E->passes[p], decl, sc.count, sc.color, sc.depth, *s_model_warm_seen, true, queue,
			             R5W_DYNAMIC, &skipped_decl);
		}
	};
	for (dxRender_Visual* V : leaves)
		r5_route_dynamic_leaf(V, scopes, warm);
	if (queue.items.empty())
		return;

	CTimer t;
	t.Start();
	const u32 builds_before = PipelineManagerVK.builds;
	const u32 budget_ms = std::min<u32>(u32(r__vk_prewarm_ms), 16u);
	xr_vector<u8> drained(queue.items.size(), 0);
	u32 executed[R5W_COUNT] = {};
	r5_warm_run(queue.items, t, budget_ms, std::min<u32>(8u, std::max<u32>(1u, CPU::ID.n_threads)), executed,
	            &drained);
	//	The walk marked every queued key; only the ones the drain built stay marked, so
	//	an item the budget cut off is warmed when the next model needs it.
	for (size_t i = 0; i < queue.items.size(); ++i)
		if (!drained[i])
			s_model_warm_seen->erase(queue.items[i].key);
	//	Only a call that actually had something to compile is worth a line.
	const u32 built = PipelineManagerVK.builds - builds_before;
	static volatile LONG s_lines = 0;
	if (built && ::InterlockedIncrement(&s_lines) <= 64)
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "VK prewarm hud: %u pipelines, %.1f ms (model '%s', %u skipped for a declaration mismatch)", built,
		    t.GetElapsed_ms_f(), ((dxRender_Visual*)iv)->dbg_name.c_str(), skipped_decl);
}

void CRender::PrewarmPipelines()
{
	//	Budget AND A/B switch, in milliseconds of load time; 0 is off. A pre-warm
	//	that doubles level load is a worse trade than the hitch it removes, so
	//	the walk stops at the budget and says how far it got. A cold
	//	VkPipelineCache is the expensive case and it is the case that runs out;
	//	the next load of the same level reads the driver's compiled blobs back
	//	and finishes well inside the budget.
	extern int r__vk_prewarm_ms;
	if (r__vk_prewarm_ms <= 0 || !Target || Visuals.empty())
		return;

	//	The scopes every pass below draws into (r5_build_warm_scopes has the
	//	phase-by-phase derivation); nothing to warm without a G-buffer.
	R5WarmScopes scopes;
	if (!r5_build_warm_scopes(*this, scopes))
		return;
	const R5WarmScope& gbuf = scopes.gbuf;
	const VkFormat* const gcolor = gbuf.color;
	const u32 gcount = gbuf.count;
	const VkFormat gdepth = gbuf.depth;
	const R5WarmScope& shadow = scopes.shadow;
	const VkFormat sdepth = shadow.depth;

	//	Every element rimp_select_sh_static can hand back in PHASE_NORMAL: HQ, LQ
	//	and E[3], the far-terrain element the landscape arm selects past 240 m.
	//	The shadow walk always gets SE_R2_SHADOW, handled separately below.
	static const int scene_elements[3] = {SE_R2_NORMAL_HQ, SE_R2_NORMAL_LQ, 3};
	//	rimp_select_sh_dynamic's two PHASE_NORMAL picks; dynamics never get E[3].
	static const int dynamic_elements[2] = {SE_R2_NORMAL_HQ, SE_R2_NORMAL_LQ};

	const R5WarmScope& fwd = scopes.fwd;
	const R5WarmScope& fwd_water = scopes.fwd_water;
	const R5WarmScope& wmark = scopes.wmark;
	const R5WarmScope& accum = scopes.accum;
	const R5WarmScope& bloom_emissive = scopes.bloom_emissive;

	CTimer t;
	t.Start();
	const u32 builds_before = PipelineManagerVK.builds;
	const u32 misses_before = PipelineManagerVK.misses;
	const u32 failures_before = PipelineManagerVK.failures;
	const u32 hits_before = PipelineManagerVK.hits;
	const u32 fb_valid_before = PipelineManagerVK.feedback_valid.load();
	const u32 fb_hits_before = PipelineManagerVK.feedback_cache_hits.load();
	u32 visited = 0, attempted = 0;
	u32 skipped_decl = 0;
	bool budget_hit = false;
	R5WarmSeen seen;
	R5WarmQueue queue;
	queue.items.reserve(1024);
	//	Held for the whole call, not scoped to pass 4b: queued keys name the
	//	F_LIT declaration this creates, and the drain runs after the walk.
	ref_geom particle_geom;

	//	One budget for every pass: the first check to see it spent latches
	//	budget_hit and every later pass falls through.
	auto over_budget = [&]() -> bool
	{
		if (!budget_hit && t.GetElapsed_ms() >= u32(r__vk_prewarm_ms))
			budget_hit = true;
		return budget_hit;
	};
	//	The same water routing predicate render_scene_static applies
	//	(o.ssfx_water || ssfx_ice_on()). The ice material resolves lazily, so
	//	on a first load this is usually false and the ordinary path is warmed.
	const bool ice_routed = ssfx_ice_on();
	auto warm_element = [&](ShaderElement* E, const SDeclaration* decl, const R5WarmScope& sc, u32 category)
	{
		if (!E || !decl || !sc.ok)
			return;
		for (u32 p = 0; p < E->passes.size(); ++p)
		{
			if (!E->passes[p])
				continue;
			r5_warm_pass(*E->passes[p], decl, sc.count, sc.color, sc.depth, seen, true, queue, category,
			             &skipped_decl);
		}
	};

	for (dxRender_Visual* V : Visuals)
	{
		if (t.GetElapsed_ms() >= u32(r__vk_prewarm_ms))
		{
			budget_hit = true;
			break;
		}
		if (!V || !V->shader)
			continue;
		//	The declaration lives on the visual's mesh. MT_HIERRARHY carries no
		//	geometry and MT_LOD draws in the impostor pass; everything else in a
		//	level's Visuals[] is one of these two mesh classes.
		IRender_Mesh* M = nullptr;
		switch (V->Type)
		{
		case MT_NORMAL:
		case MT_PROGRESSIVE: M = static_cast<Fvisual*>(V); break;
		case MT_TREE_ST:
		case MT_TREE_PM: M = static_cast<FTreeVisual*>(V); break;
		default: continue;
		}
		if (!M->rm_geom || !M->rm_geom->dcl)
			continue;
		const SDeclaration* decl = M->rm_geom->dcl._get();
		++visited;

		for (int id : scene_elements)
		{
			ShaderElement* E = V->shader->E[id]._get();
			if (!E)
				continue;
			//	render_scene_static's routing, so the G-buffer formats are only
			//	applied to elements that actually draw into the G-buffer.
			if (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F || E->flags.bWmark ||
				(E->flags.isWater && (o.ssfx_water || ice_routed)))
				continue;
			for (u32 p = 0; p < E->passes.size(); ++p)
			{
				if (!E->passes[p])
					continue;
				r5_warm_pass(*E->passes[p], decl, gcount, gcolor, gdepth, seen, false, queue, R5W_BASE);
				++attempted;
			}
		}

		if (VK_FORMAT_UNDEFINED != sdepth)
		{
			//	Fvisual::Render draws the shadow pass from the slim position-only mesh when the level has one,
			//	so that mesh's declaration is the one the shadow pipeline is keyed on.
			const SDeclaration* shadow_decl = decl;
			if (MT_NORMAL == V->Type || MT_PROGRESSIVE == V->Type)
			{
				const Fvisual* FV = static_cast<Fvisual*>(V);
				if (FV->m_fast && FV->m_fast->rm_geom && FV->m_fast->rm_geom->dcl)
					shadow_decl = FV->m_fast->rm_geom->dcl._get();
			}
			if (ShaderElement* E = V->shader->E[SE_R2_SHADOW]._get())
				for (u32 p = 0; p < E->passes.size(); ++p)
				{
					if (!E->passes[p])
						continue;
					r5_warm_pass(*E->passes[p], shadow_decl, 0, nullptr, sdepth, seen, false, queue, R5W_BASE);
					++attempted;
				}
		}
	}

	//	Pass 2 - what pass 1 skipped, each against its own scope. Same routing
	//	order render_scene_static applies to the selected element: water override,
	//	forward (priority half / strict-B2F; ssfx_water-off water lands here),
	//	then emissive (collects E[4] and keeps drawing normally) and wallmark.
	//	Elements carrying a 3DSS scope-lens routing draw into the scope's own
	//	targets and are left alone.
	if (!budget_hit)
	{
		//	Null until the first ssfx water draw resolves it, so on a first
		//	load this arm simply has nothing to warm.
		ShaderElement* ssfx_e = (o.ssfx_water && Target->s_ssfx_water._get())
			? Target->s_ssfx_water->E[0]._get() : nullptr;
		//	Ice water is drawn with its own material into the G-buffer scope
		//	(render_scene_water(true)), not the forward water scope.
		ShaderElement* ice_e = ice_routed ? Target->s_ssfx_ice->E[0]._get() : nullptr;
		for (dxRender_Visual* V : Visuals)
		{
			if (over_budget())
				break;
			if (!V || !V->shader)
				continue;
			if (MT_LOD == V->Type)
			{
				//	render_scene_lods draws E[SE_R1_LMODELS] with the first
				//	impostor's geometry inside the G-buffer scope.
				FLOD* L = static_cast<FLOD*>(V);
				if (L->geom && L->geom->dcl)
					warm_element(V->shader->E[SE_R1_LMODELS]._get(), L->geom->dcl._get(), gbuf, R5W_NONGBUF);
				continue;
			}
			const SDeclaration* decl = nullptr;
			switch (V->Type)
			{
			case MT_NORMAL:
			case MT_PROGRESSIVE:
			case MT_TREE_ST:
			case MT_TREE_PM: decl = r5_mesh_decl(V); break;
			default: break;
			}
			if (!decl)
				continue;

			for (int id : scene_elements)
			{
				ShaderElement* E = V->shader->E[id]._get();
				if (!E || E->flags.iScopeLense)
					continue;
				if (E->flags.isWater && (o.ssfx_water || ice_routed))
				{
					if (ice_routed)
						warm_element(ice_e, decl, gbuf, R5W_NONGBUF);
					else
						warm_element(ssfx_e, decl, fwd_water, R5W_NONGBUF);
					continue;
				}
				if (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F)
				{
					warm_element(E, decl, fwd, R5W_NONGBUF);
					continue;
				}
				if (E->flags.bEmissive)
				{
					ShaderElement* Ee = V->shader->E[4]._get();
					warm_element(Ee, decl, accum, R5W_NONGBUF);
					warm_element(Ee, decl, bloom_emissive, R5W_NONGBUF);
				}
				if (E->flags.bWmark)
					warm_element(E, decl, wmark, R5W_NONGBUF);
			}
		}
	}

	//	Pass 3 - grass/detail models. Details->Load() ran on this thread just
	//	before this call, so objects, their shaders and hw_Geom exist. The draw
	//	(hw_Render_dump) picks E[lod_id] straight off the object's shader: wave0
	//	and wave1 use E[0], the still pass E[1]; the grass shadow draw reuses the
	//	wave dump, i.e. E[0] in the shadow scope. The declaration is the object's
	//	own mesh for a shader that reads its blades by instance, else the batched
	//	buffer's, which exists only when some shader needs it.
	if (!budget_hit && has_details() && psDeviceFlags.is(rsDetails))
	{
		const bool grass_shadow = psDeviceFlags2.test(rsGrassShadow) && ps_ssfx_grass_shadows.x >= 0.f;
		for (CDetail* D : Details->objects)
		{
			if (over_budget())
				break;
			if (!D || !D->shader)
				continue;
			for (u32 lod = 0; lod < 2; ++lod)
			{
				ShaderElement* E = D->shader->E[lod]._get();
				if (!E || E->passes.empty())
					continue;
				R_constant_table* T = E->passes[0]->constants._get();
				const ref_geom& G = (T && T->get("detail_buffer")) ? D->hw_Geom : Details->hw_Geom;
				if (!G || !G->dcl)
					continue;
				warm_element(E, G->dcl._get(), gbuf, R5W_DETAILS);
				if (grass_shadow && 0 == lod)
					warm_element(E, G->dcl._get(), shadow, R5W_DETAILS);
			}
		}
	}

	//	Pass 4a - dynamic models already registered in the model pool (the
	//	leaves are collected under the pool's shared lock, then built outside
	//	it). Elements route as add_Dynamic routes them: forward when the
	//	priority half or strict-B2F says so, else the G-buffer (wallmark
	//	elements go to the wallmark scope, emissive ones also to the
	//	accumulator), plus E[SE_R2_SHADOW] in the shadow scope. A model first
	//	loaded after this point is not here and builds in-frame.
	if (!budget_hit && Models)
	{
		xr_vector<dxRender_Visual*> leaves;
		{
			xrSRWLockGuard g(Models->ModelsLock, true);
			for (auto& def : Models->Models)
				r5_collect_model_leaves(def.model, leaves, 0);
		}
		for (dxRender_Visual* V : leaves)
		{
			if (over_budget())
				break;
			r5_route_dynamic_leaf(V, scopes,
			    [&](ShaderElement* E, const SDeclaration* decl, const R5WarmScope& sc)
			    { warm_element(E, decl, sc, R5W_DYNAMIC); });
		}
	}

	//	Pass 4b - particle effects. CParticleEffect draws with the F_LIT quad
	//	layout; each library effect's cached shader is created with the library
	//	(PSLibrary.OnCreate), long before this point. A pixel shader with more
	//	than one output is the G-buffer (SET blend) class, everything else draws
	//	in the forward scope - the same split r5_route_particle_item makes.
	if (!budget_hit && RCache.Vertex.Buffer() && RCache.QuadIB)
	{
		particle_geom.create(FVF::F_LIT, RCache.Vertex.Buffer(), RCache.QuadIB);
		if (particle_geom && particle_geom->dcl)
		{
			const SDeclaration* pdecl = particle_geom->dcl._get();
			for (PS::PEDIt it = PSLibrary.FirstPED(); it != PSLibrary.LastPED(); ++it)
			{
				if (over_budget())
					break;
				PS::CPEDef* def = *it;
				if (!def || !def->m_CachedShader)
					continue;
				for (int id : dynamic_elements)
				{
					ShaderElement* E = def->m_CachedShader->E[id]._get();
					if (!E || E->passes.empty() || !E->passes[0])
						continue;
					const SPS* ps = E->passes[0]->ps._get();
					//	Names the effect behind a vertex-input gap (the F_LIT quad
					//	declaration has POSITION, not the POSITIONT a *_notransform
					//	screen VS reads - what a missing particle shader's
					//	stub_default fallback pairs it with). One line per effect,
					//	routed element and pass, only when there is a gap.
					for (u32 p = 0; p < E->passes.size(); ++p)
					{
						SPass* P = E->passes[p]._get();
						if (!P || !P->vs || P->vs->signature.empty())
							continue;
						if (const VK_VertexInput* in =
						        VK_VertexLayout::FirstUnfedInput(P->vs->signature, pdecl->dcl_code.data()))
							VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
							    "VK prewarm: particle '%s' (shader '%s', texture '%s') VS '%s' input '%s' is not fed by the particle quad declaration",
							    def->m_Name.c_str(), def->m_ShaderName.c_str(), def->m_TextureName.c_str(),
							    P->vs->cName.c_str(), in->semantic.c_str());
					}
					warm_element(E, pdecl, (ps && ps->ps_outputs > 1) ? gbuf : fwd, R5W_PARTICLES);
				}
			}
		}
	}

	//	Drain. Everything above only queued; this is where the driver compiles
	//	happen, spread over min(8, logical CPUs) threads including this one, and
	//	where the r__vk_prewarm_ms budget is enforced for them (r5_warm_run's
	//	atomic latch). It returns after every worker is done, so the counter
	//	reads below - the manager's own, written under its lock - and the
	//	per-category partials are complete and nothing is still building when
	//	PrewarmPipelines returns (its caller persists pipeline.cache next).
	u32 executed[R5W_COUNT] = {};
	{
		const u32 workers = std::min<u32>(8u, std::max<u32>(1u, CPU::ID.n_threads));
		if (r5_warm_run(queue.items, t, u32(r__vk_prewarm_ms), workers, executed))
			budget_hit = true;
		//	Pass-1 repeats: memo hits, as before. Skipped once the budget is spent,
		//	where the sequential walk had already stopped issuing calls.
		if (!budget_hit)
			for (const R5WarmItem& it : queue.repeats)
				PipelineManagerVK.GetGraphics(it.key, it.info);
	}

	//	MainAndDedicated, NOT gated on RenderDebug::Enabled(): this walk runs once per level load, already bounded by the budget
	//	above, so it is cheap enough to stay visible on a plain run instead of requiring -dxdebug (as vkSH_Texture's "VK vram
	//	skip:" and vkResidency's per-lane records do). "attempted combinations", not "keys": every accepted pass adds one, so the
	//	same VK_PipelineKey can be counted more than once; misses/built/failed below are the actual GetGraphics outcomes for those
	//	attempts, from the manager's own counters (vkPipeline.h). No cumulative build-time counter is added: GetGraphics's build
	//	path has no clock, and this walk's elapsed time already prices the whole warm.
	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK prewarm: %u visuals, %u attempted combinations, %u unique misses, %u built, %u failed in %.0f ms%s",
	    visited, attempted, PipelineManagerVK.misses - misses_before,
	    PipelineManagerVK.builds - builds_before, PipelineManagerVK.failures - failures_before,
	    t.GetElapsed_ms_f(), budget_hit ? " (BUDGET REACHED - the rest build in-frame)" : "");
	//	Passes 2-4 are counted here, not in the line above: that line's
	//	"attempted combinations" stays pass 1's, and its misses/built/failed
	//	deltas already cover every pass. These are GetGraphics calls after
	//	VK_PipelineKey dedup, so a key reachable from two passes counts once.
	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK prewarm passes 2-4 (distinct keys): %u static non-G-buffer, %u details, %u dynamic models, %u particles, %u skipped (decl mismatch)",
	    executed[R5W_NONGBUF], executed[R5W_DETAILS], executed[R5W_DYNAMIC], executed[R5W_PARTICLES],
	    skipped_decl);
	//	Cumulative whole-run totals, deliberately adjacent to the prewarm line
	//	above so the two denominators can be read together: that line's
	//	misses/built/failed are DELTAS over this walk only, these are running
	//	totals since process start and include every in-frame build.
	//	Two different caches sit behind a pipeline create. `memo hits` is the
	//	manager's in-memory key->pipeline memo, counted on every path that can
	//	hit it, so its zero is measured. Reuse of the warm on-disk
	//	VkPipelineCache blob is not a memo hit - such a create still calls
	//	vkCreateGraphicsPipelines and scores as a pair created - and is read
	//	from the 1.3 core VkPipelineCreationFeedback the manager chains into
	//	its creates (APPLICATION_PIPELINE_CACHE_HIT), as hits/valid: `valid`
	//	counts the creates the driver actually reported feedback for, so zero
	//	valid is "no signal" (n/a), not "no reuse".
	const u32 fb_valid_run = PipelineManagerVK.feedback_valid.load();
	const u32 fb_hits_run = PipelineManagerVK.feedback_cache_hits.load();
	const u32 fb_valid_load = fb_valid_run - fb_valid_before;
	const u32 fb_hits_load = fb_hits_run - fb_hits_before;
	char reuse_load[32], reuse_run[32];
	if (fb_valid_load)
		xr_sprintf(reuse_load, sizeof(reuse_load), "%u/%u", fb_hits_load, fb_valid_load);
	else
		xr_strcpy(reuse_load, sizeof(reuse_load), "n/a");
	if (fb_valid_run)
		xr_sprintf(reuse_run, sizeof(reuse_run), "%u/%u", fb_hits_run, fb_valid_run);
	else
		xr_strcpy(reuse_run, sizeof(reuse_run), "n/a");
	VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK pipeline census: this load %u pairs created, %u memo hits, %u failures, disk cache reuse %s;"
	    " whole run %u created, %u memo hits, %u failures, disk cache reuse %s"
	    " (graphics+compute)",
	    PipelineManagerVK.builds - builds_before, PipelineManagerVK.hits - hits_before,
	    PipelineManagerVK.failures - failures_before, reuse_load,
	    u32(PipelineManagerVK.builds), u32(PipelineManagerVK.hits), u32(PipelineManagerVK.failures), reuse_run);
}

//	True when the scene walk has an element to draw this shader with: the
//	NORMAL_HQ element for ordinary visuals, or the LMODELS element for MT_LOD
//	impostors. Vanilla `details\lod` is a l_special-only shader (E[4], no
//	normal/normal_hq), drawn by render_scene_lods through E[SE_R1_LMODELS]; its
//	empty NORMAL_HQ slot is by design, the same on R4.
static bool r5_shader_has_scene_element(Shader* sh)
{
	return sh && (sh->E[SE_R2_NORMAL_HQ]._get() || sh->E[SE_R1_LMODELS]._get());
}

void CRender::level_Load(IReader* fs)
{
	//	History consumers (legacy mblur, SSFX mblur, TAA) must not reproject
	//	across a level transition: an m_prev_full surviving from the outgoing
	//	level would cross-fade into the incoming level's first frames.
	RImplementation.m_history_valid = false;
	R_ASSERT(0 != g_pGameLevel);
	R_ASSERT(!b_loaded);

	// Re-open texture-task admission before the shader table below can
	// create/reload any texture (Shaders[i] = DEV->Create(...) resolves
	// blender texture lists, which can call CResourceManager::_CreateTexture)
	// - level_Unload stopped admission before this level's own teardown
	// began, and it stays stopped otherwise. See vkSH_Texture.h.
	r5_texture_tasks_resume();
	r5_vk_residency_resume(); // same bracket, own task pool
	pApp->LoadBegin();
	DEV->DeferredLoad(TRUE);

	// Shaders. The names are "<shader>/<texture list>" pairs; entry 0 is
	// reserved and left empty.
	g_pGamePersistent->LoadTitle();
	{
		IReader* chunk = fs->open_chunk(fsL_SHADERS);
		R_ASSERT2(chunk, "Level doesn't builded correctly.");
		u32 count = chunk->r_u32();
		Shaders.resize(count);
		for (u32 i = 0; i < count; i++)
		{
			string512 n_sh, n_tlist;
			LPCSTR n = LPCSTR(chunk->pointer());
			chunk->skip_stringZ();
			if (0 == n[0])
				continue;
			xr_strcpy(n_sh, n);
			LPSTR delim = strchr(n_sh, '/');
			*delim = 0;
			xr_strcpy(n_tlist, delim + 1);
			Shaders[i] = DEV->Create(n_sh, n_tlist);

			//	A shader with neither a SE_R2_NORMAL_HQ nor an LMODELS element
			//	cannot draw in the scene phase, and every visual referencing it
			//	is silently dropped by the walk - about a third of visible
			//	geometry on swamps. Naming them here, once at load, is the whole
			//	diagnostic: the per-frame counter can only say how many.
			//	E[2] (shadow) is reported too, because a shader carrying a
			//	shadow element but no normal one points at the blender
			//	emitting only some phases, rather than at a failed compile.
			if (!r5_shader_has_scene_element(Shaders[i]._get()))
				VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK level: shader '%s' / '%s' has no normal-HQ or LMODELS element%s - "
				    "visuals using it will not draw",
				    n_sh, n_tlist,
				    (Shaders[i] && Shaders[i]->E[SE_R2_SHADOW]._get()) ? " (has shadow)" : "");
		}
		chunk->close();
	}

	//	Per-level wallmarks engine rebuild, as R4's per-level Components block (`Wallmarks = xr_new<CWallmarksEngine>();` runs
	//	here, unconditionally, ahead of the !g_dedicated_server branch below). The engine must not outlive the level whose geometry
	//	its pools point at: without the rebuild, bullet holes/blood/decals from an earlier level would sit in m_wallmarks_engine's
	//	pools referencing geometry this level's Visuals[]/nVB/xVB no longer holds. Literal delete/recreate, matching R4's shape
	//	rather than a clear()-style call this engine may not expose.
	xr_delete(m_wallmarks_engine);
	m_wallmarks_engine = xr_new<CWallmarksEngine>();

	if (!g_dedicated_server)
	{
		g_pGamePersistent->LoadTitle();
		{
			CStreamReader* geom = FS.rs_open("$level$", "level.geom");
			R_ASSERT2(geom, "level.geom");
			LoadBuffers(geom, FALSE);
			LoadSWIs(geom);
			FS.r_close(geom);
		}

		// ...and the alternate/fast geometry the shadow pass draws from
		{
			CStreamReader* geom = FS.rs_open("$level$", "level.geomx");
			R_ASSERT2(geom, "level.geomX");
			LoadBuffers(geom, TRUE);
			FS.r_close(geom);
		}

		g_pGamePersistent->LoadTitle();
		IReader* chunk = fs->open_chunk(fsL_VISUALS);
		LoadVisuals(chunk);
		chunk->close();

		//	Static-hemi set. A separate file from `fs` (the level chunk stream
		//	above) - mirrors CLight_DB::LoadHemi: its own $level$\build.lights,
		//	chunk 1, sizeof(R_Light) records, D3DLIGHT_POINT only. A missing
		//	build.lights is NOT an error - R4's own guard is FS.exist plus a
		//	plain return, and levels without one (or without a chunk 1) must
		//	load exactly as they do today, so this block leaves v_hemi empty
		//	rather than asserting.
		v_hemi.clear();
		{
			string_path fn_game;
			if (FS.exist(fn_game, "$level$", "build.lights"))
			{
				IReader* F = FS.r_open(fn_game);
				if (IReader* hemi_chunk = F->open_chunk(1)) // Hemispheric light chunk
				{
					u32 size = hemi_chunk->length();
					u32 element = sizeof(R_Light);
					u32 count = size / element;
					VERIFY(count * element == size);
					v_hemi.reserve(count);
					for (u32 i = 0; i < count; i++)
					{
						R_Light Ldata;
						hemi_chunk->r(&Ldata, sizeof(R_Light));
						if (Ldata.type != D3DLIGHT_POINT)
							continue;
						SHemiLight& L = v_hemi.emplace_back();
						L.position = Ldata.position;
						L.range = Ldata.range;
						L.color.set(Ldata.diffuse.x, Ldata.diffuse.y, Ldata.diffuse.z, 1.f);
						L.attenuation0 = Ldata.attenuation0;
						L.attenuation1 = Ldata.attenuation1;
						L.attenuation2 = Ldata.attenuation2;
						L.falloff = Ldata.falloff;
					}
					hemi_chunk->close();
				}
				FS.r_close(F);
			}
		}
		v_hemi_grid.build(v_hemi);
		if (RenderDebug::Enabled())
		{
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: %u hemi lights", u32(v_hemi.size()));
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK level: hemi grid %ux%u = %u cells, %.1f m cells, %u entries",
				v_hemi_grid.nx, v_hemi_grid.nz, v_hemi_grid.cell_count(), v_hemi_grid.cell, u32(v_hemi_grid.items.size()));
		}

		//	Details. The level's slot grid and detail models come out of
		//	$level$\level.details.
		g_pGamePersistent->LoadTitle();
		//	Rebuilt, not merely reloaded. The constructor is what snapshots
		//	dm_size, the cache line counts, dm_fade and the density/height knobs,
		//	and what sizes the slot cache from them - so the instance create()
		//	built freezes whatever those were at renderer start and never sees the
		//	user move r__detail_radius or the density setting. R4 gets the refresh
		//	for free by building one per level; do it explicitly here. Safe at this
		//	point rather than between levels: Unload() has already removed the
		//	MT_CALC hook and Load() below reinstalls it, so no worker thread holds
		//	the pointer across the swap.
		xr_delete(Details);
		Details = xr_new<CDetailManager>();
		//	The snapshot the rebuild exists to refresh. Nothing else logged moves
		//	with density - the [DETAILS] geometry counts come from the models in
		//	level.details - so without these the rebuild cannot be told apart from
		//	a no-op.
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "[DETAILS] settings - size %u, cache_line %u, cache1_line %u, fade %.1f, "
		    "density %.2f, height %.2f, fast_update %s",
		    dm_size, dm_cache_line, dm_cache1_line, dm_fade,
		    ps_r__Detail_density, ps_r__Detail_height,
		    ps_r2_ls_flags.test(R2FLAG_FAST_DETAILS_UPDATE) ? "on" : "off");
		Details->Load();

		//	SSS24 terrain height map, R4's slot (r4_loader.cpp:99): every visual's shader is
		//	compiled by now, so RImplementation.MapTextures[0..3] hold the last terrain
		//	blender's detail names. The module copies them out and marks the map dirty; it is
		//	built in-frame once those textures are resident. A no-op when gated off.
		r5_ssfx_terrain_level_loaded();

		//	Last, and inside the non-dedicated arm: it needs the visuals, the
		//	shader table and the render targets, and a dedicated server has no
		//	targets to read formats from. Ahead of the summary Msg so the prewarm
		//	line sits next to the visual count it is derived from.
		PrewarmPipelines();
		//	Persist what the warm-up just taught the driver: a kill after load
		//	would otherwise lose it, since Destroy() is the only other writer.
		PipelineManagerVK.SaveDiskCache();
		//	From here a model created in play is warmed as it is created
		//	(r5_prewarm_model, called by model_Create).
		r5_model_warm_arm(true);
	}

	//	Sectors/portals. Outside the !g_dedicated_server block above, matching
	//	R4's own placement - a dedicated server still owns a sector graph
	//	(gameplay/AI code walks it), it just has no Visuals[] to hang a root
	//	on, which CSector_R5::load already accounts for.
	LoadSectors(fs);

	//	level.fog_vol, in R4's own hub order - Load3DFluid runs right after
	//	LoadSectors and before LoadLights, because its sector-attach walk needs
	//	a loaded sector graph and nothing else here depends on it. Outside the
	//	!g_dedicated_server block above too, matching R4's own unconditional
	//	placement - a dedicated server parses the same records, even though
	//	nothing consumes them there yet.
	r5_fluid_load();

	//	fsL_LIGHT_DYNAMIC. Outside the !g_dedicated_server block above too,
	//	matching R4's own unconditional LoadLights(fs) call - a dedicated
	//	server parses the same record set R4 does, even though nothing here
	//	consumes it there yet: UpdateStaticLightFeed only runs inside
	//	CRender::Render, which a dedicated server never calls.
	LoadStaticLights(fs);

	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: %u shaders, %u/%u VB, %u/%u IB, %u SWI, %u visuals",
	    u32(Shaders.size()), u32(nVB.size()), u32(xVB.size()),
	    u32(nIB.size()), u32(xIB.size()), u32(SWIs.size()), u32(Visuals.size()));

	//	The honest VRAM line. Do not trust the engine's `t-report` for this:
	//	IGame_Level::LL_CheckTextures sums per-texture MemoryUsage into a u32,
	//	so a modpack-sized set wraps 4 GiB - a ~12.5 GB load prints as ~218 MB,
	//	which reads as a leak rather than as genuine capacity exhaustion.
	{
		u32 tlive, tret, blive, bret;
		u64 tbytes, bbytes;
		TexturesVK.Stats(tlive, tret, tbytes);
		HWVK.StaticBufferStats(blive, bret, bbytes);
		u32 dimg = 0;
		u64 dbytes = 0;
		TexturesVK.DemotedStats(dimg, dbytes);
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: VRAM held - %u textures %u MB, %u static buffers %u MB, demoted %u (%u MB)",
		    tlive, u32(tbytes >> 20), blive, u32(bbytes >> 20), dimg, u32(dbytes >> 20));
	}

	pApp->LoadEnd();

	//	Occluders, from the level's own level.hom. Ahead of b_loaded, since the
	//	walk starts testing against it on the first frame after that flips.
	HOM.Load();
	m_scene_reports = 0;
	//	Open the diagnostic window here rather than at process start. Loading is
	//	exactly when a texture legitimately has no surface (DeferredLoad), so a
	//	budget spent during a load would leave nothing to catch the faults that
	//	only appear once the level is running. The shared table (vkDraw.h) gets
	//	the same tick: every capped topic - the dead-surface probe, the
	//	one-shot draw gaps - reports per level, not per process.
	r5_report_reset();
	//	add_Dynamic's gap census rides the same window: its two reason counters
	//	must keep matching the occurrence count the table holds for that key,
	//	so they reset with the table, never apart from it. The throttle deadline
	//	goes with them - a deadline carried over from the previous level would
	//	suppress the first census of this one for the whole period.
	m_dyn_gap_no_shader = m_dyn_gap_no_element = 0;
	ZeroMemory(m_dyn_gap_type, sizeof(m_dyn_gap_type));
	m_dyn_gap_next = 0;
	TexturesVK.ResetProbes();
	b_loaded = TRUE;
}

void CRender::level_Unload()
{
	//	Same contract as level_Load above.
	RImplementation.m_history_valid = false;
	RImplementation.drop_ui_queues();
	if (0 == g_pGameLevel)
		return;
	if (!b_loaded)
		return;

	// Close texture-task admission and drain textures_load_tasks BEFORE any
	// of the teardown below - the Visuals[] release just past this point
	// can drop a material's last ref_texture and destroy a CTexture, and
	// further down DEV->UnloadAllTexturesOnLevelUnload() unloads surfaces
	// directly; either racing a worker's in-flight Load() would be a stale
	// publish into a texture this level no longer owns. Never held under
	// any lock - see vkSH_Texture.h.
	r5_texture_tasks_stop_and_wait();
	r5_vk_residency_stop_and_wait(); // same bracket, own task pool

	//	Cull workers (sun cascades, local-light prefetch) read Visuals[],
	//	the walk tables and the sector list. Join both groups before any of
	//	that is torn down or cleared below; both are idempotent no-ops when
	//	nothing is pending.
	sun_cull_join();
	smap_static_join();

	//	Pending occlusion-query entries name lights this level owns;
	//	drop them before the lights are released (the destructor sweep would also
	//	catch each one, this makes the unload explicit).
	occq_clear_pending();

	// Every raw RT/ZB/texture identity RCache is caching may belong to a
	// visual or shader this level owns; clear it before the Visuals/Shaders
	// release below drops those CTexture/shader refs, or a same-address
	// reload could compare a stale cached identity as if it were still
	// bound. Invalidate() directly, not the g_dedicated_server-gated
	// OnFrameEnd(): level unload must invalidate unconditionally.
	RCache.Invalidate();

	//	Shader bus resources the left level can still pin: the lane-texture slots
	//	hold ref_textures (dynamic-model textures a script pointed a lane at), the
	//	pass list holds compiled shaders and the scene scratch, and the script and
	//	mask targets (up to seven R32F masks) sit outside Visuals[] and Shaders,
	//	so nothing below frees them. Same set and order as the device-destroy and
	//	reset paths (r5_bus_lifecycle.cpp): texture aliases first (an alias must not
	//	outlive the target it names), then the passes that sample them, then the
	//	targets, then the engine masks. Each is re-creatable: the next Begin()'s
	//	update functions rebuild whatever the registry still lists (their serial /
	//	epoch latches are reset by these calls). The readback and buffer lanes
	//	are left alone: they hold staging buffers, not level surfaces, and look
	//	their source target up by id at capture time.
	r5_bus_on_level_unload();

	//	The per-model warm names this level's shaders and declarations.
	r5_model_warm_arm(false);

	//	MapTextures[0..3] point into the terrain blenders' name buffers, which die with this
	//	level's shaders: the module drops its copy and zeroes them while they are still valid.
	r5_ssfx_terrain_level_unloaded();

	u32 I;

	//	Static-hemi set, symmetric with the level_Load read above. Levels are
	//	re-entered, and a stale hemi set surviving from the previous level is a
	//	whole-level lighting bug on the second load.
	v_hemi.clear();
	v_hemi_grid.clear();

	//	Occluders go with the level, as in R4.
	HOM.Unload();

	//	Before anything else, matching R4. Unload releases the
	//	detail VB/IB and drops the MT_CALC hook off seqParallelRender - which
	//	has to happen before the level's other buffers go, since a worker still
	//	inside MT_CALC reads the slot cache.
	if (Details)
		Details->Unload();

	//	Sectors/portals, symmetric with the LoadSectors call in level_Load and
	//	in R4's own relative teardown spot, right after Details->Unload().
	//	CSector_R5::root points into Visuals[] but UnloadSectors only ever
	//	drops that pointer, never dereferences it, so running before the
	//	Visuals loop below is safe.
	UnloadSectors();

	//	Symmetric with the r5_fluid_load() call in level_Load, same relative
	//	spot: right after the sector teardown whose data its own sector-attach
	//	records point into.
	r5_fluid_unload();

	//	m_smap_center_prev_valid[]/m_smap_center_prev[] (CRender's sun census
	//	region) otherwise survive a level transition untouched, so the new
	//	level's first build_sun_xform() call would read them as "valid" and
	//	diff its cascade centres against the OLD level's stale positions -
	//	exactly the bogus first-frame delta the "-dxdebug" centre-delta
	//	instrument exists to catch, not to produce. Reset both arrays here,
	//	symmetric with the sector/static-light teardown just above.
	ZeroMemory(m_smap_center_prev_valid, sizeof(m_smap_center_prev_valid));
	ZeroMemory(m_smap_center_prev, sizeof(m_smap_center_prev));
	//	m_sun_rays[] is the same shape of hazard - a stale prior-level ray
	//	chain read by cascade 1/2 if this level's cascade 0/1 somehow does not
	//	run before them. xr_vector, not POD, so cleared per-element rather
	//	than ZeroMemory'd.
	for (u32 sc = 0; sc < R5_SMAP_CASCADES; ++sc)
		m_sun_rays[sc].clear();

	//	Symmetric with the LoadStaticLights call in level_Load, same relative
	//	spot as its sector counterpart just above.
	UnloadStaticLights();

	//	Before the visuals are freed below: the distortion list borrows pointers
	//	into them. A frame drains it, so this only matters when a level unloads
	//	with one still held - but the alternative is a vector of freed pointers
	//	sitting live until the next level's first walk.
	m_distort.clear();

	//	Same hazard as m_distort above, one level deeper: the walk tables index
	//	into Visuals[]. Leaving the level stamp set would let a reload that
	//	reused the freed IGame_Level address keep a table of dead indices.
	m_walk_level = nullptr;
	//	Walk/cull state, cleared after the joins at the top: the CSR walk tables
	//	index into this level's Visuals[] and sectors, the frustum maps and
	//	scratch are keyed by its sector ids/visual count, and the cascade/light
	//	jobs carry visual, element, light and sector pointers.
	//	walk_tables_ready() is already false here (m_walk_level nulled above);
	//	this makes sure nothing holds the old level's data until
	//	render_scene_static rebuilds the tables.
	m_walk_child_begin.clear();
	m_walk_children.clear();
	m_walk_sector_root.clear();
	m_camera_walk_scratch = R5_WalkScratch();
	m_camera_walk_vis.clear();
	m_gather_frustums = R5_SectorFrustums();
	m_gather_scratch = R5_WalkScratch();
	m_camera_sector_frustums = R5_SectorFrustums();
	//	The next level's spatials can reuse this level's addresses.
	hom_dyn_cache_reset();
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		m_sun_work[c] = R5CascadeWork();
	m_sun_xforms_ready = false;
	m_sun_cull_collected = false;
	m_lightpf_jobs.clear();
	m_lightpf_count = 0;
	m_inline_job = R5LightWalkJob();
	//	SunCastableList holds indices, not pointers, so no dangling-pointer
	//	read is possible here - cleared anyway so nothing between this unload
	//	and the next level's first render_scene_static rebuild can read a stale
	//	index count against a Visuals[] that no longer matches it.
	m_sun_castable.clear();

	for (I = 0; I < Visuals.size(); I++)
	{
		Visuals[I]->Release();
		xr_delete(Visuals[I]);
	}
	Visuals.clear();

	for (I = 0; I < SWIs.size(); I++)
		xr_free(SWIs[I].sw);
	SWIs.clear();

	//	_RELEASE drops this vector's reference. A buffer only dies here if no
	//	visual still holds one, and the free is deferred to the frame timeline
	//	either way - the last frames drawn from this level are still in flight.
	for (I = 0; I < nVB.size(); I++) _RELEASE(nVB[I]);
	for (I = 0; I < xVB.size(); I++) _RELEASE(xVB[I]);
	nVB.clear();
	xVB.clear();
	for (I = 0; I < nIB.size(); I++) _RELEASE(nIB[I]);
	for (I = 0; I < xIB.size(); I++) _RELEASE(xIB[I]);
	nIB.clear();
	xIB.clear();
	nDC.clear();
	xDC.clear();

	//	R4's own teardown position - `xr_delete(Details); xr_delete(Wallmarks);`
	//	right here, after the VB/IB releases and ahead of
	//	Shaders.clear_and_free(). No Unload()-style call first (unlike
	//	Details->Unload() near the top of this function): R4 does not call one
	//	on Wallmarks either, straight to delete.
	xr_delete(m_wallmarks_engine);

	Shaders.clear_and_free();
	//	As R1-R4: FBasicVisual PinShader()s shaders the level's
	//	visuals share; drop those references with the level or they live on.
	DEV->ReleasePinnedShaders();

	const bool clearResources = psDeviceFlags2.test(rsClearAllResources);
	if (psDeviceFlags2.test(rsClearModels) || clearResources)
	{
		Models->ClearPool(true);
		Visuals.clear_and_free();
		if (clearResources)
		{
			DEV->UnloadAllTexturesOnLevelUnload();
			dxRenderDeviceRender::Instance().ResourcesDestroyNecessaryTextures();
			DEV->Evict();
		}
		DEV->Dump(false);
	}

	//	Both registries retire GPU allocations against the frame timeline and
	//	free them from the frame loop's Begin(). A level transition runs with
	//	no frames going, so nothing drains them: the level being left would
	//	hold on to every buffer and image while the level being entered
	//	allocates, and the second one runs the heap out. The device is idle
	//	here, so there is nothing left to protect and the drain can be
	//	unconditional.
	if (HWVK.device)
	{
		//	An open upload batch may still name this level's buffers/images:
		//	submit and complete it before the idle wait.
		HWVK.DrainUploads();
		WsiVK.DeviceWaitIdle(HWVK.device);
		//	The PSO cache keys on VkShaderModule handles and its layouts on
		//	R_constant_table addresses. Both kinds of object can die with the
		//	level's shaders, and a driver is free to hand the same handle - or
		//	the allocator the same address - to the level being entered, where a
		//	surviving entry would answer for a shader that no longer exists.
		//	Nothing may be executing when the pipelines go, hence the wait.
		PipelineManagerVK.Invalidate();
		HWVK.CollectStaticBuffers(TRUE);
		TexturesVK.CollectGarbage(TRUE);
		RenderTargetsVK.CollectGarbage(TRUE);
	}

	b_loaded = FALSE;
}

//-----------------------------------------------------------------------------
// fsL_LIGHT_DYNAMIC, R4's CLight_DB::Load record walk - same chunk id, same
// `4-byte controller + Flight` element size, same directional/else split. Read
// from `fs`, the level chunk stream (the same stream fsL_SHADERS/fsL_VISUALS
// come off above), NOT build.lights - that is the hemi set's own file and an
// unrelated on-disk record shape (R_Light, not Flight).
//
// What is intentionally NOT ported: the "fake spot" block CLight_DB::Load
// leaves commented out (dead code in R4 too); the controller id, which R4
// reads into a local and never stores either; and the rain light - see this
// file's header comment for why there is nothing to load for it.
//-----------------------------------------------------------------------------
void CRender::LoadStaticLights(IReader* fs)
{
	v_static.clear();
	m_has_sun_record = false;

	IReader* F = fs->open_chunk(fsL_LIGHT_DYNAMIC);
	R_ASSERT2(F, "Level doesn't builded correctly.");

	const u32 size = F->length();
	const u32 element = sizeof(Flight) + 4;
	const u32 count = size / element;
	VERIFY(count * element == size);
	v_static.reserve(count);

	//	Diagnostic tallies, kept separate from the directional/else split
	//	below so an unexpected raw type (a leftover D3DLIGHT_SPOT record,
	//	say) is visible in the -dxdebug summary instead of silently
	//	vanishing into the point count R4's own else-branch would fold it
	//	into regardless.
	u32 n_directional = 0, n_raw_point = 0, n_raw_spot = 0, n_raw_other = 0;

	for (u32 i = 0; i < count; i++)
	{
		u32 controller = 0;
		F->r(&controller, 4);
		Flight Ldata;
		F->r(&Ldata, sizeof(Flight));

		switch (Ldata.type)
		{
		case D3DLIGHT_POINT: n_raw_point++; break;
		case D3DLIGHT_SPOT: n_raw_spot++; break;
		case D3DLIGHT_DIRECTIONAL: break; // counted below with the branch that acts on it
		default: n_raw_other++; break;
		}

		if (Ldata.type == D3DLIGHT_DIRECTIONAL)
		{
			//	R4 keeps this record as sun_original/sun_adapted and
			//	rebuilds sun_adapted's rotation every frame from the
			//	environment (CLight_DB::Update). R5 already recomputes the
			//	identical adapted-direction formula from the same
			//	environment source every frame (CRender::GetSunDirection),
			//	so the record is read here only to confirm a sun exists; its
			//	direction and colour are discarded, never fed into
			//	GetSunDirection/GetSunColor, which would fight the per-frame
			//	recompute instead of seeding it.
			m_has_sun_record = true;
			n_directional++;
		}
		else
		{
			//	R4's static-point branch: position, range, colour only -
			//	rotation is set but POINT ignores it, and no
			//	attenuation/falloff is set either (unlike the hemi branch
			//	above, LoadHemi), which is why SStaticLight carries neither.
			SStaticLight& S = v_static.emplace_back();
			S.position = Ldata.position;
			S.range = Ldata.range;
			S.color = Ldata.diffuse;
		}
	}

	F->close();

	//	R4's own load-time invariant, mirrored rather than newly imposed:
	//	CLight_DB::Load asserts `sun_original && sun_adapted` with
	//	"Where is sun?". Every level the game ships carries a directional
	//	record, and there is nothing to render a sun from otherwise.
	R_ASSERT2(m_has_sun_record, "Where is sun?");

	if (RenderDebug::Enabled())
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: %u light records - %u directional (sun) | %u static "
		    "point (raw: %u point, %u spot, %u other)",
		    count, n_directional, u32(v_static.size()),
		    n_raw_point, n_raw_spot, n_raw_other);
}

//	Symmetric with LoadStaticLights above. UpdateStaticLightFeed owns
//	v_static_feed's frame-to-frame lifetime, but a level can unload with the
//	feed still live (r2_allow_r1_lights left on) - this is the backstop that
//	guarantees no CLight_R5 wrapper outlives the level whose v_static record it
//	was built from.
void CRender::UnloadStaticLights()
{
	for (CLight_R5* L : v_static_feed)
		L->destroy();
	v_static_feed.clear();
	v_static.clear();
	m_has_sun_record = false;
}

//	-vkdebug census of the level vertex buffers per vertex declaration. Buffer i of the chunk is declared by dcl[i], which is also
//	what every visual's rm_geom is built from, so grouping on the declaration here groups the same way the draw-time census
//	(r5_census_flat_runs) sees them. Read-only over what the loader already holds.
template <class DclVec>
static void r5_log_vb_census(const DclVec& dcl, const xr_vector<u64>& vb_bytes, bool fast)
{
	const u32 n = u32(vb_bytes.size());
	xr_vector<u32> group(n, u32(-1));
	u32 groups = 0;
	for (u32 i = 0; i < n; ++i)
	{
		if (group[i] != u32(-1))
			continue;
		group[i] = groups;
		const u32 len = u32(dcl[i].size());
		for (u32 j = i + 1; j < n; ++j)
			if (group[j] == u32(-1) && dcl[j].size() == len &&
			    0 == memcmp(dcl[i].begin(), dcl[j].begin(), len * sizeof(D3DVERTEXELEMENT9)))
				group[j] = groups;
		++groups;
	}
	for (u32 g = 0; g < groups; ++g)
	{
		u32 first = 0, count = 0;
		u64 total = 0, vmin = u64(-1), vmax = 0;
		for (u32 i = 0; i < n; ++i)
		{
			if (group[i] != g)
				continue;
			if (!count)
				first = i;
			++count;
			total += vb_bytes[i];
			vmin = _min(vmin, vb_bytes[i]);
			vmax = _max(vmax, vb_bytes[i]);
		}
		const u32 stride = r5_decl_vertex_size(dcl[first].begin(), 0);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK level census: %s VB decl %u (%u elements, stride %u): %u buffers, %u KB total, min %u KB, max %u KB (%u vertices)",
		    fast ? "fast" : "static", g, u32(dcl[first].size() - 1), stride, count, u32(total / 1024), u32(vmin / 1024),
		    u32(vmax / 1024), stride ? u32(vmax / stride) : 0u);
	}
}

static void r5_log_ib_census(const xr_vector<u64>& ib_bytes, bool fast)
{
	if (ib_bytes.empty())
		return;
	//	<64 KB, <256 KB, <1 MB, <4 MB, >=4 MB
	u32 bins[5] = {};
	u64 total = 0, imin = u64(-1), imax = 0;
	for (u64 b : ib_bytes)
	{
		const u64 kb = b / 1024;
		++bins[kb < 64 ? 0 : kb < 256 ? 1 : kb < 1024 ? 2 : kb < 4096 ? 3 : 4];
		total += b;
		imin = _min(imin, b);
		imax = _max(imax, b);
	}
	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK level census: %s IB: %u buffers, %u KB total, min %u KB, max %u KB | by size <64KB:%u <256KB:%u <1MB:%u <4MB:%u >=4MB:%u",
	    fast ? "fast" : "static", u32(ib_bytes.size()), u32(total / 1024), u32(imin / 1024), u32(imax / 1024),
	    bins[0], bins[1], bins[2], bins[3], bins[4]);
}

void CRender::LoadBuffers(CStreamReader* base_fs, BOOL _alternative)
{
	R_ASSERT2(base_fs, "Could not load geometry. File not found.");
	DEV->Evict();

	xr_vector<VertexDeclarator>& _DC = _alternative ? xDC : nDC;
	xr_vector<ID3DVertexBuffer*>& _VB = _alternative ? xVB : nVB;
	xr_vector<ID3DIndexBuffer*>& _IB = _alternative ? xIB : nIB;

	// Vertex buffers. The declaration is stored in D3D9 element form and is
	// what the pipeline's vertex input is built from at draw time, so it is
	// kept rather than converted here.
	{
		CStreamReader* fs = base_fs->open_chunk(fsL_VB);
		R_ASSERT2(fs, "Could not load geometry. File 'level.geom?' corrupted.");
		u32 count = fs->r_u32();
		_DC.resize(count);
		_VB.resize(count);
		u32 bufferSize = (MAXD3DDECLLENGTH + 1) * sizeof(D3DVERTEXELEMENT9);
		D3DVERTEXELEMENT9* dcl = (D3DVERTEXELEMENT9*)_alloca(bufferSize);
		u32 total_kb = 0;
		xr_vector<u64> census_bytes;
		const bool census = RenderDebug::Enabled();
		for (u32 i = 0; i < count; i++)
		{
			fs->r(dcl, bufferSize);
			fs->advance(-(int)bufferSize);

			//	The declaration scan is capped at the buffer it reads from; a
			//	result at the cap means there was no D3DDECL_END within it.
			const u32 decl_elements = r5_decl_length(dcl);
			R_ASSERT2(decl_elements < R5_DECL_CAPACITY, "Could not load geometry. Vertex declaration has no terminator.");
			u32 dcl_len = decl_elements + 1;
			_DC[i].resize(dcl_len);
			fs->r(_DC[i].begin(), dcl_len * sizeof(D3DVERTEXELEMENT9));

			u32 vCount = fs->r_u32();
			u32 vSize = r5_decl_vertex_size(dcl, 0);
			//	u64: count * stride wraps u32 on a corrupt count, which would
			//	allocate a small buffer and then read the full length into it.
			const u64 vBytes = u64(vCount) * vSize;
			R_ASSERT2(vBytes <= fs->elapsed(), "Could not load geometry. Vertex buffer exceeds the chunk.");
			total_kb += u32(vBytes / 1024);
			if (census)
				census_bytes.push_back(vBytes);

			//	Staged through RAM because the source is a stream reader, which
			//	has no contiguous pointer to hand the upload.
			BYTE* pData = xr_alloc<BYTE>(size_t(vBytes));
			fs->r(pData, u32(vBytes));
			dx10BufferUtils::CreateVertexBuffer(&_VB[i], pData, u32(vBytes));
			xr_free(pData);
		}
		fs->close();
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: %u %s VB, %u KB", count, _alternative ? "fast" : "static", total_kb);
		if (census)
			r5_log_vb_census(_DC, census_bytes, _alternative != FALSE);
	}

	// Index buffers
	{
		CStreamReader* fs = base_fs->open_chunk(fsL_IB);
		u32 count = fs->r_u32();
		_IB.resize(count);
		u32 total_kb = 0;
		xr_vector<u64> census_bytes;
		const bool census = RenderDebug::Enabled();
		for (u32 i = 0; i < count; i++)
		{
			u32 iCount = fs->r_u32();
			const u64 iBytes = u64(iCount) * 2;
			R_ASSERT2(iBytes <= fs->elapsed(), "Could not load geometry. Index buffer exceeds the chunk.");
			total_kb += u32(iBytes / 1024);
			if (census)
				census_bytes.push_back(iBytes);

			BYTE* pData = xr_alloc<BYTE>(size_t(iBytes));
			fs->r(pData, u32(iBytes));
			dx10BufferUtils::CreateIndexBuffer(&_IB[i], pData, u32(iBytes));
			xr_free(pData);
		}
		fs->close();
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: %u %s IB, %u KB", count, _alternative ? "fast" : "static", total_kb);
		if (census)
			r5_log_ib_census(census_bytes, _alternative != FALSE);
	}
}

void CRender::LoadVisuals(IReader* fs)
{
	IReader* chunk = 0;
	u32 index = 0;
	dxRender_Visual* V = 0;
	ogf_header H;

	while ((chunk = fs->open_chunk(index)) != 0)
	{
		chunk->r_chunk_safe(OGF_HEADER, &H, sizeof(H));
		V = Models->Instance_Create(H.type);
		V->Load(0, chunk, 0);
		Visuals.push_back(V);

		chunk->close();
		index++;
	}
}

void CRender::LoadSWIs(CStreamReader* base_fs)
{
	if (base_fs->find_chunk(fsL_SWIS))
	{
		CStreamReader* fs = base_fs->open_chunk(fsL_SWIS);
		u32 item_count = fs->r_u32();

		for (FSlideWindowItem& swi : SWIs)
			xr_free(swi.sw);
		SWIs.clear_not_free();

		SWIs.resize(item_count);
		for (u32 c = 0; c < item_count; c++)
		{
			FSlideWindowItem& swi = SWIs[c];
			swi.reserved[0] = fs->r_u32();
			swi.reserved[1] = fs->r_u32();
			swi.reserved[2] = fs->r_u32();
			swi.reserved[3] = fs->r_u32();
			swi.count = fs->r_u32();
			VERIFY(NULL == swi.sw);
			swi.sw = xr_alloc<FSlideWindow>(swi.count);
			fs->r(swi.sw, sizeof(FSlideWindow) * swi.count);
		}
		fs->close();
	}
}
