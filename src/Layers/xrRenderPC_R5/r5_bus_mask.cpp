// Shader bus object masks on R5. Contract and overview in r5_bus_mask.h.
//
// Targets are CRTs named `$user$bus_engine_*`, the names gamedata/shaders/r3/bus_mask.h samples
// as `bus_engine_mask` and its siblings; they live outside the engine's own target set, owned
// here, created lazily while a bit is live and dropped when none is.
//
// Descriptor layout: R5 builds a draw's descriptor layout from the constant table bound with it
// (RCache.set_Constants), so swapping only the pixel shader over a pass would leave the layout
// of the pass's own pixel shader behind. Each mask draw binds a table merged from the pass's
// vertex-side shaders and the mask pixel shader instead, with the pass's per-draw constant
// handlers carried over by name, so the layout is exactly the one of (the pass's VS, the mask PS).
//
// Blending: the mask pixel shader writes 1.0 and the derived state blends it with the constant
// factor `tag * 2^-24`, which R32F holds exactly for tags below 2^24 (r5_set_blend_constants).

#include "stdafx.h"
#include <map>
#include <tuple>
#include "r5_bus_mask.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "r5_sectors.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/FVF.h"
#include "r5_custom_fov.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_Recorder.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"     // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkLog.h"
#include "../../Include/xrRender/Kinematics.h"
#include "../../xrEngine/bone.h"
#include "../../xrEngine/xr_object.h"
#include "../../xrEngine/IRenderable.h"
#include "../../xrEngine/shader_bus.h"

// Declared by vkDraw.h: the blend factor the next draws use, and back to zero.
void r5_set_blend_constants(const float rgba[4]);
void r5_blend_constants_reset();
void vk_sync_sampler_generation();

bool g_r5_bus_mask_on = false;
bool g_r5_bus_hud = false;
u32 g_r5_bus_live = 0;
u32 g_r5_bus_layer = 0;
u32 g_r5_bus_forward = 0;
u32 g_r5_bus_hidden = 0;
bool g_r5_bus_particle = false;

namespace
{
constexpr float k_tag_scale = 1.f / 16777216.f;

// The R32F targets, in the order of their bits in mask_state::exist.
enum target_slot : u32
{
	t_mask,
	t_ids,
	t_layer,
	t_cover,
	t_cover_ids,
	t_cover_layer,
	t_particle,
	t_count
};

const char* const k_target_names[t_count] = {
	"$user$bus_engine_mask",
	"$user$bus_engine_object_id",
	"$user$bus_engine_mask_layer",
	"$user$bus_engine_cover_mask",
	"$user$bus_engine_cover_object_id",
	"$user$bus_engine_cover_layer",
	"$user$bus_engine_particle_mask",
};

// The mask pixel shader a pass draws with: the plain one, or for a mesh whose base alpha shapes its
// silhouette the cutout (clips at the pass's alpha reference) or blend (drops fully transparent
// texels) variant, which sample the pass's base texture.
//
// A particle draws with the particle variants, which run the particle's own pixel shader (soft
// fade, clip, fog) and keep what it covers: an additive particle where it adds light, any other
// where its alpha reaches half.
enum mask_kind : u32
{
	mk_plain,
	mk_cutout,
	mk_blend,
	mk_particle,
	mk_particle_add,
	mk_particle_alpha_add,
	mk_count
};

const char* const k_mask_ps_names[mk_count] = {"bus_mask",          "bus_mask_cutout",       "bus_mask_blend",
                                               "bus_mask_particle", "bus_mask_particle_add", "bus_mask_particle_alpha_add"};

// The depth state of a mask draw. Opaque draws test EQUAL against the depth their colour draw
// wrote; forward meshes keep the pass's own depth test over the scene depth; neither writes depth.
// A hidden object's depth pass keeps the pass's own state but writes depth, tested LESSEQUAL.
enum depth_mode : u32
{
	dm_equal,
	dm_own,
	dm_write
};

// The most hidden tagged objects drawn into the mask per frame, the nearest kept.
constexpr u32 k_hidden_max = 16;

// Hash of the tuple keys of the three caches below: every element is an integer or a pointer, mixed
// in order (xr_unordered_map's own table mixes the result again).
struct tuple_key_hash
{
	template <class... T>
	size_t operator()(const std::tuple<T...>& key) const noexcept
	{
		u64 h = 0;
		std::apply([&h](const auto&... v) { ((h = mix(h, as_u64(v))), ...); }, key);
		return size_t(h);
	}

private:
	template <class V>
	static u64 as_u64(const V& v) noexcept
	{
		if constexpr (std::is_pointer_v<V>)
			return u64(reinterpret_cast<uintptr_t>(v));
		else
			return u64(v);
	}
	static u64 mix(u64 h, u64 v) noexcept
	{
		h = (h ^ v) * 0x9E3779B97F4A7C15ull;
		return h ^ (h >> 32);
	}
};

// The merged constant table of one (pass vertex-side shaders, mask pixel shader) pair. The
// shaders are held so the pointers it is keyed on cannot be reused while the entry lives.
struct merged_entry
{
	ref_vs vs;
	ref_gs gs;
	ref_hs hs;
	ref_ds ds;
	ref_ps ps;
	// the pass's own table, whose handlers the merged table overlays
	ref_ctable pass_table;
	ref_ctable table;
};
typedef std::tuple<const void*, const void*, const void*, const void*, const void*, const void*> merged_key;

// A derived state with the pass pixel shader its key names held, so that pointer cannot be reused
// by another shader while the entry lives.
struct derived_entry
{
	UniqueVkState state;
	ref_ps via;
	// SamplerCacheVK.Generation() the state's samplers were last copied from the pass state at;
	// u32(-1) before the first copy (a generation never gets there)
	u32 sampler_gen = u32(-1);
};

// The pass's texture list with the mask pixel shader's textures at the slots it declares them:
// each is the texture the pass's own pixel shader binds under the same name (slot for slot when
// the pass has no such name). Held with its sources for the same reason as merged_entry.
struct textures_entry
{
	ref_texture_list pass_list;
	ref_ps pass_ps;
	ref_ps mask_ps;
	ref_texture_list list;
};
typedef std::tuple<const void*, const void*, const void*> textures_key;

// The derived state: (pass state uid, depth mode, mask kind, the pass's pixel shader when the mask
// samples through it, else null). The pixel shader decides which of the pass's sampler slots the
// mask pixel shader's samplers read.
typedef std::tuple<u64, u32, u32, const void*> derived_key;

// Which walk of the records runs: the tag, the game object's id, or the layer bits.
enum walk_kind : u32
{
	walk_tag,
	walk_id,
	walk_layer
};

// How a list's records draw: an opaque record redraws every pass of its element with the plain mask
// pixel shader and depth EQUAL; a forward record redraws the first pass, with the variant its alpha
// asks for and the pass's own depth test.
enum list_style : u32
{
	style_opaque,
	style_opaque_first_pass,
	style_forward,
	style_particle
};

// Whether a record's own field of view also takes the near depth range, as at its colour draw in R4:
// the queue draws (opaque world, R4's packet draw) take it, a draw inside a HUD or cam bracket holds
// it already, and a forward leaf takes it unless its element is strictly sorted (R4's bus_leaf_render).
enum fov_range : u32
{
	fov_range_held,
	fov_range_queue,
	fov_range_leaf
};

inline bool fov_takes_near(fov_range range, const R5BusMaskDraw& d)
{
	return range == fov_range_queue || (range == fov_range_leaf && !d.e->flags.bStrictB2F);
}

// Compiles the hidden depth resolve over the stock screen space vertex shader, reading the position
// target (R4's CBlender_bus_hidden_resolve, which is DX-only).
class CBlender_bus_hidden_resolve : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: shader bus hidden depth resolve"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		C.r_Pass("stub_screen_space", "bus_hidden_resolve", FALSE, TRUE, TRUE);
		C.r_dx10Texture("s_position", r2_RT_P);
		C.r_End();
	}
};

struct mask_state
{
	ref_rt rt[t_count];
	ref_rt hidden_depth;
	ref_ps ps[mk_count];

	u32 width = 0;
	u32 height = 0;
	// one bit per existing colour target
	u32 exist = 0;
	// the targets cleared this frame; a target clears on its first use and loads afterwards
	u32 cleared = 0;
	// what the last update latched
	u32 live = 0;
	u32 layer = 0;
	u32 hidden = 0;
	u32 forward = 0;
	// the HUD lane is declared and the mask target exists
	bool hud = false;
	bool active = false;
	u32 epoch = u32(-1);
	// the engine lanes, registered by the first update
	u32 lane_hud = 0;
	u32 lane_ids = 0;
	// -1 unknown, 0 the device cannot blend into R32_SFLOAT, 1 it can
	int blend_ok = -1;
	bool clear_failed_logged = false;
	bool msaa_logged = false;
	// the frame of the last update, and what the shaders sampled then (see r5_bus_mask_refresh)
	u32 update_frame = u32(-1);
	u32 sample_signature = 0;
	u32 log_signature = 0;

	xr_unordered_map<derived_key, derived_entry, tuple_key_hash> derived;
	xr_unordered_map<merged_key, merged_entry, tuple_key_hash> merged;
	xr_unordered_map<textures_key, textures_entry, tuple_key_hash> textures;
	xr_vector<R5BusMaskDraw> world;
	xr_vector<R5BusMaskDraw> hud_list;
	xr_vector<R5BusMaskDraw> forward_list;
	xr_vector<R5BusMaskDraw> forward_hud;
	xr_vector<R5BusMaskDraw> cam_list;
	xr_vector<R5BusMaskDraw> particles;
	// the leaves of the hidden tagged objects this frame and the screen rectangles (pixels) of those
	// with a mesh leaf, where the scene depth is resolved
	xr_vector<R5BusMaskDraw> hidden_list;
	xr_vector<Fvector4> hidden_rects;
	bool hidden_truncated = false;
	// the hidden depth resolve and the quads it draws
	ref_shader resolve;
	ref_geom quad;

	// Diagnostic counters, printed and reset about every 10 s
	u32 stat_world = 0;
	u32 stat_hud = 0;
	u32 stat_forward = 0;
	u32 stat_cam = 0;
	u32 stat_particle = 0;
	u32 stat_hidden = 0;
	u32 stat_ids = 0;
	u32 stat_layer = 0;
	u32 stat_derived_new = 0;
	u32 stat_next_log = 0;
};
mask_state g;

// The state a mask draw uses over a pass's own: depth test EQUAL (or the pass's own) with no depth
// write, no stencil, no alpha to coverage, and the blend factor as source over a zero destination.
// The hidden depth pass (dm_write) instead keeps the pass's own blend and writes depth, LESSEQUAL;
// nothing is attached for colour there. Everything else, including the samplers, is the pass's.
vkState* derive_state(const vkState* src, depth_mode mode)
{
	SimulatorStates code;
	vkState* d = vkState::Create(code);
	d->fill_mode = src->fill_mode;
	d->cull_mode = src->cull_mode;
	d->scissor = src->scissor;

	d->z_enable = mode == dm_write ? TRUE : src->z_enable;
	d->z_write = mode == dm_write ? TRUE : FALSE;
	d->z_func = mode == dm_equal ? D3DCMP_EQUAL : mode == dm_write ? D3DCMP_LESSEQUAL : src->z_func;
	d->stencil_enable = FALSE;
	d->stencil_mask = src->stencil_mask;
	d->stencil_writemask = src->stencil_writemask;
	d->stencil_fail = src->stencil_fail;
	d->stencil_zfail = src->stencil_zfail;
	d->stencil_pass = src->stencil_pass;
	d->stencil_func = src->stencil_func;
	d->stencil_ccw_fail = src->stencil_ccw_fail;
	d->stencil_ccw_zfail = src->stencil_ccw_zfail;
	d->stencil_ccw_pass = src->stencil_ccw_pass;
	d->stencil_ccw_func = src->stencil_ccw_func;
	d->stencil_ref = src->stencil_ref;
	d->alpha_ref = src->alpha_ref;

	d->a2c = FALSE;
	if (mode == dm_write)
	{
		d->blend_enable = src->blend_enable;
		d->blend_src = src->blend_src;
		d->blend_dst = src->blend_dst;
		d->blend_op = src->blend_op;
		d->blend_src_a = src->blend_src_a;
		d->blend_dst_a = src->blend_dst_a;
		d->blend_op_a = src->blend_op_a;
		for (u32 i = 0; i < 4; ++i)
			d->write_mask[i] = src->write_mask[i];
		return d;
	}
	d->blend_enable = TRUE;
	d->blend_src = D3DBLEND_BLENDFACTOR;
	d->blend_dst = D3DBLEND_ZERO;
	d->blend_op = D3DBLENDOP_ADD;
	d->blend_src_a = D3DBLEND_ONE;
	d->blend_dst_a = D3DBLEND_ZERO;
	d->blend_op_a = D3DBLENDOP_ADD;
	for (u32 i = 0; i < 4; ++i)
		d->write_mask[i] = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE |
			D3DCOLORWRITEENABLE_ALPHA;
	return d;
}

// The derived state of a pass for a mask pixel shader. Its samplers follow the pass state's on every
// lookup: a console change of the filtering re-resolves the pass state's handles but knows nothing
// of this one, which no blender code created. The mask pixel shader's samplers read the slot the
// pass's own pixel shader declares the same name at (R4 copies the base sampler to slot 0).
vkState* derived_state(const SPass& P, mask_kind kind, depth_mode mode)
{
	const vkState* src = P.state->state;
	const void* via = kind == mk_plain ? nullptr : P.ps._get();
	const derived_key key(src->uid, mode, kind, via);
	auto it = g.derived.find(key);
	if (it == g.derived.end())
	{
		derived_entry entry;
		entry.state = UniqueVkState(derive_state(src, mode));
		entry.via = kind == mk_plain ? ref_ps() : P.ps;
		it = g.derived.emplace(key, std::move(entry)).first;
		++g.stat_derived_new;
	}
	derived_entry& entry = it->second;
	vkState* d = entry.state.get();
	// The pass state's sampler handles change only when the generation does (the sweep that
	// re-resolves them), so the copy is redone only then. Read before the sync: a bump landing
	// after it is then seen as a mismatch on the next lookup.
	const u32 gen = SamplerCacheVK.Generation();
	if (entry.sampler_gen != gen)
	{
		// a console aniso/bias change re-resolves the pass states' samplers at the next draw; do it now
		// so the copy below is not of handles the sweep is about to retire
		vk_sync_sampler_generation();
		CopyMemory(d->samplers, src->samplers, sizeof(d->samplers));
		if (kind != mk_plain)
			for (const ref_constant& m : g.ps[kind]->constants.table)
			{
				if (m->type != RC_sampler)
					continue;
				const R_constant* own = P.ps->constants.get(m->name);
				if (own && own->type == RC_sampler && m->samp.index < R5_MAX_SAMPLER_SLOTS &&
				    own->samp.index < R5_MAX_SAMPLER_SLOTS)
					d->samplers[R5_SS_PIXEL][m->samp.index] = src->samplers[R5_SS_PIXEL][own->samp.index];
			}
		entry.sampler_gen = gen;
	}
	return d;
}

// The constant table for drawing a pass with a mask pixel shader.
R_constant_table* merged_table(const SPass& P, ref_ps& mask)
{
	const merged_key key(P.vs._get(), P.gs._get(), P.hs._get(), P.ds._get(), mask._get(), P.constants._get());
	auto it = g.merged.find(key);
	if (it != g.merged.end())
		return it->second.table._get();

	R_constant_table t;
	t.merge(&P.vs->constants);
	t.merge(&mask->constants);
	if (P.gs)
		t.merge(&P.gs->constants);
	if (P.hs)
		t.merge(&P.hs->constants);
	if (P.ds)
		t.merge(&P.ds->constants);
	// merge copies a constant's slots but not its handler, which the blender recorder assigns after
	// the merge (CBlender_Compile::SetMapping, which _CreateConstantTable does not run). The standard
	// mapping goes on first, so constants only the mask pixel shader declares (the particle shaders'
	// fog, screen and bus_ object lanes) are bound too; then the handlers the pass's own table has
	// overlay it, the per-blender binders the standard mapping does not know.
	CBlender_Compile::ApplyStandardMapping(t);
	if (P.constants)
		for (ref_constant& c : t.table)
			if (R_constant* own = P.constants->get(c->name))
				if (own->handler)
					c->handler = own->handler;

	merged_entry e;
	e.pass_table = P.constants;
	e.vs = P.vs;
	e.gs = P.gs;
	e.hs = P.hs;
	e.ds = P.ds;
	e.ps = mask;
	e.table = DEV->_CreateConstantTable(t);
	return g.merged.emplace(key, std::move(e)).first->second.table._get();
}

// The texture list for drawing a pass with a mask pixel shader that samples textures: the pass's
// own list with the mask's textures put at the slots the mask declares them, taken from the slot the
// pass's pixel shader declares the same name at (slot for slot when it has no such name). R4 binds
// the pass's base texture at slot 0.
STextureList* mask_textures(SPass& P, ref_ps& mask)
{
	const textures_key key(P.T._get(), P.ps._get(), mask._get());
	auto it = g.textures.find(key);
	if (it != g.textures.end())
		return it->second.list._get();

	STextureList list;
	// the slots of the stages past the pixel stage stay the pass's
	if (P.T)
		for (const auto& slot : *P.T)
			if (slot.first >= CTexture::rstVertex)
				list.push_back(slot);
	for (const ref_constant& m : mask->constants.table)
	{
		if (m->type != RC_dx10texture)
			continue;
		const R_constant* own = P.ps->constants.get(m->name);
		const u32 from = own && own->type == RC_dx10texture ? u32(own->samp.index) : u32(m->samp.index);
		if (P.T)
			for (const auto& slot : *P.T)
				if (slot.first == from)
				{
					list.push_back(std::make_pair(u32(m->samp.index), slot.second));
					break;
				}
	}

	textures_entry e;
	e.pass_list = P.T;
	e.pass_ps = P.ps;
	e.mask_ps = mask;
	e.list = DEV->_CreateTextureList(list);
	return g.textures.emplace(key, std::move(e)).first->second.list._get();
}

// Drops the derived states and merged tables. The backend may still have a merged table bound and
// reads the table it replaces when the next draw switches, so it is let go of first.
void drop_draw_resources()
{
	if (!g.merged.empty())
		RCache.set_Constants(static_cast<R_constant_table*>(nullptr));
	g.derived.clear();
	g.merged.clear();
	g.textures.clear();
}

// Records the colour clear of the targets in `bits` (transfers, so no rendering scope may be open;
// this closes it). False with nothing recorded when no frame is being recorded.
bool clear_targets(u32 bits)
{
	if (!r5_rt_close_scope())
		return false;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	static const float zero[4] = {0.f, 0.f, 0.f, 0.f};
	for (u32 i = 0; i < t_count; ++i)
	{
		if (!(bits & (1u << i)) || !g.rt[i] || !g.rt[i]->pRT)
			continue;
		if (!RenderTargetsVK.ClearColor(cmd, (VkImageView)g.rt[i]->pRT, zero) && !g.clear_failed_logged)
		{
			g.clear_failed_logged = true;
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK bus mask: target '%s' could not be cleared, it holds undefined contents until its first draw",
			    k_target_names[i]);
		}
	}
	g.cleared |= bits;
	return true;
}

// A target the rules ask for or not. A resized one is recreated; one the device cannot create
// is dropped and reported. Returns the target's bit when it was created now.
u32 want_target(u32 slot, bool need)
{
	ref_rt& rt = g.rt[slot];
	if (!need)
	{
		rt.destroy();
		return 0;
	}
	if (rt && (rt->dwWidth != g.width || rt->dwHeight != g.height))
		rt.destroy();
	if (rt)
		return 0;
	rt.create(k_target_names[slot], g.width, g.height, D3DFMT_R32F);
	if (!rt || !rt->pRT)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK bus mask: target '%s' could not be created (%ux%u)", k_target_names[slot], g.width, g.height);
		rt.destroy();
		return 0;
	}
	return 1u << slot;
}

// What a tagged draw writes in a walk given the tag it carries, 0 draws nothing.
u32 walk_value(IRenderable* object, u32 tag, walk_kind walk, u32 layer)
{
	if (walk == walk_id)
	{
		if (!tag)
			return 0;
		const u16 id = object ? object->renderable_ObjectID() : u16(-1);
		return id == u16(-1) ? 0 : u32(id) + 1;
	}
	if (walk == walk_layer)
		return tag & layer;
	return tag;
}

// A pass a forward mesh draws with: whether its base alpha shapes the silhouette, as R4's
// bus_mask_apply_mesh tests it.
mask_kind mesh_kind(const SPass& P)
{
	const bool base = P.vs->bus_uv_first && P.ps->bus_base;
	const bool cutout = base && P.bus_aref;
	const bool blend = base && !cutout && P.state->bus_alpha_blend;
	return cutout ? mk_cutout : blend ? mk_blend : mk_plain;
}

// The mask pixel shader of a particle pass: where it adds light (additive by one or by source alpha),
// else where its alpha reaches half.
mask_kind particle_kind(const SPass& P)
{
	const u8 add = P.state->bus_add_source;
	return add == SState::bus_add_one ? mk_particle_add : add == SState::bus_add_alpha ? mk_particle_alpha_add : mk_particle;
}

// What a record writes in a walk of a list of this style. A forward mesh keeps the bits that reach
// forward meshes, and an additive glow writes nothing.
u32 record_value(const R5BusMaskDraw& d, list_style style, walk_kind walk, u32 layer)
{
	if (style != style_forward)
		return walk_value(d.obj, d.tag, walk, layer);
	const u32 tag = d.tag & g_r5_bus_forward;
	if (!tag || d.e->passes.empty())
		return 0;
	const SPass* P = d.e->passes[0]._get();
	if (!P || !P->state || P->state->bus_additive)
		return 0;
	return walk_value(d.obj, tag, walk, layer);
}

// Binds a pass for a mask draw: its vertex-side shaders and textures, the mask pixel shader, the
// merged constant table and the derived state. R_Backend_Runtime.h's set_Element in the same
// order, minus the pass's own pixel shader, state and table. False when the pass cannot draw.
bool bind_pass(SPass& P, mask_kind kind, depth_mode mode)
{
	ref_ps& mask = g.ps[kind];
	if (!mask || mask->vk_compile_failed || !P.vs || !P.ps || !P.state || !P.state->state ||
	    P.ps->vk_compile_failed)
		return false;
	R_constant_table* table = merged_table(P, mask);
	if (!table)
		return false;
	STextureList* textures = kind == mk_plain ? P.T._get() : mask_textures(P, mask);
	RCache.set_States(derived_state(P, kind, mode));
	RCache.set_PS(mask);
	RCache.set_VS(P.vs);
	RCache.set_GS(P.gs);
	RCache.set_HS(P.hs);
	RCache.set_DS(P.ds);
	RCache.set_CS(P.cs);
	RCache.set_Constants(table);
	RCache.set_Textures(textures);
	return true;
}

// One walk over the records into one target. The scene depth is the test depth unless the walk
// has none.
void run_walk(const xr_vector<R5BusMaskDraw>& list, list_style style, walk_kind walk, CRT* target, bool use_depth,
              u32 layer, u32& draws, fov_range range)
{
	CRenderTarget* T = RImplementation.Target;
	RCache.set_RT(target->pRT, 0);
	for (u32 i = 1; i < 4; ++i)
		RCache.set_RT(nullptr, i);
	RCache.set_ZB(use_depth ? T->rt_Depth->pZRT : nullptr);
	// a particle drawn into a mask keeps its smoothing as the colour draw left it
	RCache.bus_object.redraw = true;

	u32 last = 0;
	for (const R5BusMaskDraw& d : list)
	{
		const u32 value = record_value(d, style, walk, layer);
		if (!value)
			continue;
		if (value != last)
		{
			const float f = float(value) * k_tag_scale;
			const float rgba[4] = {f, f, f, f};
			r5_set_blend_constants(rgba);
			last = value;
		}
		// the record's own field of view over all its passes, set before its world and element
		CCustomFOVInitializer fov_projection(d.fov, fov_takes_near(range, d));
		// an opaque record redraws every pass, a cam-attached or forward one its first
		const u32 passes = style == style_opaque ? u32(d.e->passes.size()) : 1u;
		for (u32 pass = 0; pass < passes && pass < d.e->passes.size(); ++pass)
		{
			SPass* P = d.e->passes[pass]._get();
			if (!P || !P->vs || !P->ps || !P->state)
				continue;
			// world before element, as at the colour draw
			RCache.set_xform_world(d.xform);
			const mask_kind kind = style == style_forward ? mesh_kind(*P) : style == style_particle ? particle_kind(*P) : mk_plain;
			const bool own = style == style_forward || style == style_particle;
			const depth_mode mode = own ? dm_own : dm_equal;
			if (!bind_pass(*P, kind, mode))
				continue;
			RCache.bus_object.apply(d.obj);
			RImplementation.set_LOD(d.lod);
			d.v->Render(d.lod);
			++draws;
		}
	}
}

// Whether a replay can draw at all: a frame is recording and the scene depth exists.
bool replay_possible()
{
	CRenderTarget* T = RImplementation.Target;
	return FrameLoopVK.m_frame_valid && T && T->rt_Depth && T->rt_Depth->pZRT;
}

// What a replay leaves behind: the redraw flag and the blend factor.
void replay_end()
{
	RCache.bus_object.redraw = false;
	r5_blend_constants_reset();
}

// Redraws an opaque record list into the mask targets and drops it. The world records also draw the
// id walk and the layer walk, the HUD and cam-attached records the tag walk alone.
void replay_opaque(xr_vector<R5BusMaskDraw>& list, list_style style, bool world_walks, u32& draws)
{
	if (!replay_possible() || !g.rt[t_mask] || !g.rt[t_mask]->pRT || !g.ps[mk_plain])
	{
		list.clear();
		return;
	}

	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	// the first use of a frame clears every live target, so a later site loads what an earlier drew
	if (g.exist & ~g.cleared)
		clear_targets(g.exist & ~g.cleared);

	// the world records redraw as R4's queue draw, the HUD and cam-attached ones inside their bracket
	const fov_range range = world_walks ? fov_range_queue : fov_range_held;
	run_walk(list, style, walk_tag, g.rt[t_mask]._get(), true, 0, draws, range);
	if (world_walks && g.rt[t_ids])
		run_walk(list, style, walk_id, g.rt[t_ids]._get(), true, 0, g.stat_ids, range);
	// the layer bits draw with no depth test, so walls hide nothing
	if (world_walks && g_r5_bus_layer && g.rt[t_layer])
		run_walk(list, style, walk_layer, g.rt[t_layer]._get(), false, g_r5_bus_layer, g.stat_layer, range);

	replay_end();
	list.clear();
}

// Stages one colour target alone with the given depth (null for none) for the next draws.
void stage_target(CRT* target, ID3DDepthStencilView* zb)
{
	RCache.set_RT(target ? target->pRT : nullptr, 0);
	for (u32 i = 1; i < 4; ++i)
		RCache.set_RT(nullptr, i);
	RCache.set_ZB(zb);
	RCache.bus_object.redraw = true;
}

// A hidden leaf whose own shader sets its coverage through the depth draw: it tests and writes depth
// and does not blend, and is not an additive glow (R4's bus_hidden_writes_depth).
bool hidden_writes_depth(const SPass& P)
{
	return P.state->bus_zwrite && !P.state->bus_alpha_blend && !P.state->bus_additive;
}

// The model space box of a visual in its current pose, a skeleton's from its visible bones as the
// engine builds it (R4's bus_hidden_box).
Fbox3 hidden_box(dxRender_Visual* V)
{
	IKinematics* K = V->dcast_PKinematics();
	if (!K)
		return V->vis.box;
	Fbox3 box;
	box.invalidate();
	bool any = false;
	for (u16 b = 0; b < K->LL_BoneCount(); ++b)
	{
		if (!K->LL_GetBoneVisible(b))
			continue;
		const Fobb& obb = K->GetBoneData(b).get_obb();
		Fmatrix to_box, X;
		obb.xform_get(to_box);
		X.mul_43(K->LL_GetTransform(b), to_box);
		const Fvector& s = obb.m_halfsize;
		for (int i = 0; i < 8; ++i)
		{
			Fvector a, p;
			a.set((i & 1) ? s.x : -s.x, (i & 2) ? s.y : -s.y, (i & 4) ? s.z : -s.z);
			X.transform_tiny(p, a);
			box.modify(p);
		}
		any = true;
	}
	return any ? box : V->vis.box;
}

// The screen rectangle in pixels a world box covers, the whole viewport when the box reaches past
// the near plane (R4's bus_hidden_rect).
Fvector4 hidden_rect(const Fbox3& box)
{
	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	Fvector4 r = {w, h, 0.f, 0.f};
	for (int i = 0; i < 8; ++i)
	{
		Fvector p;
		box.getpoint(i, p);
		const Fvector4 v = {p.x, p.y, p.z, 1.f};
		Fvector4 c;
		Device.mFullTransform.transform(c, v);
		if (c.z < 0.f)
			return {0.f, 0.f, w, h};
		const float x = (c.x / c.w + 1.f) * 0.5f * w;
		const float y = (1.f - c.y / c.w) * 0.5f * h;
		r.set(_min(r.x, x), _min(r.y, y), _max(r.z, x), _max(r.w, y));
	}
	return {_max(floorf(r.x), 0.f), _max(floorf(r.y), 0.f), _min(ceilf(r.z), w), _min(ceilf(r.w), h)};
}

// The scene depth into the hidden depth inside the rectangles, the near plane (0) elsewhere: one
// quad per rectangle, or their bounding rectangle when it covers less than their sum. Zero colour
// attachments; the pixel shader writes the depth. False when the resolve could not be made.
bool hidden_resolve()
{
	if (!g.resolve)
	{
		CBlender_bus_hidden_resolve blender;
		g.resolve.create(&blender, "bus_hidden_resolve");
	}
	if (!g.quad)
	{
		g.quad.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
		if (!g.quad || g.quad->vb_stride != sizeof(FVF::TL))
		{
			g.quad.destroy();
			return false;
		}
	}
	ShaderElement* e = g.resolve ? g.resolve->E[0]._get() : nullptr;
	if (!e || e->passes.empty() || !e->passes[0] || !e->passes[0]->ps || e->passes[0]->ps->vk_compile_failed)
		return false;

	const xr_vector<Fvector4>& rects = g.hidden_rects;
	Fvector4 all = rects[0];
	float sum = 0.f;
	for (const Fvector4& r : rects)
	{
		all.set(_min(all.x, r.x), _min(all.y, r.y), _max(all.z, r.z), _max(all.w, r.w));
		sum += (r.z - r.x) * (r.w - r.y);
	}
	const bool one = (all.z - all.x) * (all.w - all.y) <= sum;
	const u32 quads = one ? 1 : u32(rects.size());
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);
	u32 offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(quads * 4, g.quad->vb_stride, offset);
	for (u32 i = 0; i < quads; ++i)
	{
		const Fvector4& r = one ? all : rects[i];
		pv->set(r.x, r.w, EPS_S, 1.0f, 0, r.x / sw, r.w / sh); pv++;
		pv->set(r.x, r.y, EPS_S, 1.0f, 0, r.x / sw, r.y / sh); pv++;
		pv->set(r.z, r.w, EPS_S, 1.0f, 0, r.z / sw, r.w / sh); pv++;
		pv->set(r.z, r.y, EPS_S, 1.0f, 0, r.z / sw, r.y / sh); pv++;
	}
	RCache.Vertex.Unlock(quads * 4, g.quad->vb_stride);

	// depth only: the hidden depth opens cleared to 0, forced open so the clear is not skipped
	// The scope is closed first: Set() returns without consuming the clear when the open scope is
	// already (no colour, hidden depth), and the armed latch would then wipe the scene depth at the
	// next unrelated open.
	r5_rt_close_scope();
	RenderScopeVK.ClearDepthNextOpen("shader bus hidden depth", 0.f);
	stage_target(nullptr, g.hidden_depth->pZRT);
	RCache.set_RT_apply();
	RCache.set_Element(e, 0);
	RCache.set_ZFunc(D3DCMP_ALWAYS);
	RCache.set_Stencil(FALSE);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Geometry(g.quad);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, quads * 4, 0, quads * 2);
	return true;
}

// The hidden leaves of this walk that write depth, with their own elements into the hidden depth and
// no colour target.
void hidden_depth_pass(walk_kind walk, u32 layer)
{
	stage_target(nullptr, g.hidden_depth->pZRT);
	u32 draws = 0;
	for (const R5BusMaskDraw& d : g.hidden_list)
	{
		SPass* P = d.e->passes.empty() ? nullptr : d.e->passes[0]._get();
		if (!P || !P->vs || !P->ps || !P->state || !P->state->state || !hidden_writes_depth(*P) ||
		    !walk_value(d.obj, d.tag, walk, layer))
			continue;
		CCustomFOVInitializer fov_projection(d.fov, fov_takes_near(fov_range_leaf, d));
		RCache.set_xform_world(d.xform);
		RCache.set_Element(d.e, 0);
		RCache.set_States(derived_state(*P, mk_plain, dm_write));
		RCache.bus_object.apply(d.obj);
		RImplementation.set_LOD(d.lod);
		d.v->Render(d.lod);
		++draws;
	}
	g.stat_hidden += draws;
}

// The hidden leaves into a colour target over the hidden depth: a leaf that writes depth draws where it
// is nearest, one that does not keeps its own depth test.
void hidden_redraw(walk_kind walk, u32 layer, CRT* target)
{
	stage_target(target, g.hidden_depth->pZRT);
	u32 last = 0;
	for (const R5BusMaskDraw& d : g.hidden_list)
	{
		SPass* P = d.e->passes.empty() ? nullptr : d.e->passes[0]._get();
		if (!P || !P->vs || !P->ps || !P->state || P->state->bus_additive)
			continue;
		const u32 value = walk_value(d.obj, d.tag, walk, layer);
		if (!value)
			continue;
		if (value != last)
		{
			const float f = float(value) * k_tag_scale;
			const float rgba[4] = {f, f, f, f};
			r5_set_blend_constants(rgba);
			last = value;
		}
		CCustomFOVInitializer fov_projection(d.fov, fov_takes_near(fov_range_leaf, d));
		RCache.set_xform_world(d.xform);
		const bool writes = hidden_writes_depth(*P);
		if (!bind_pass(*P, writes ? mk_plain : mesh_kind(*P), writes ? dm_equal : dm_own))
			continue;
		RCache.bus_object.apply(d.obj);
		RImplementation.set_LOD(d.lod);
		d.v->Render(d.lod);
		++g.stat_hidden;
	}
}

// Redraws a forward mesh list and, for the world list, the hidden objects into the coverage targets
// and drops them: the tag walk, then the id walk and the layer walk when those targets exist (R4's
// r_dsgraph_render_bus_forward).
void replay_forward(xr_vector<R5BusMaskDraw>& list, bool with_hidden)
{
	bool meshes = false;
	for (const R5BusMaskDraw& d : list)
		meshes = meshes || record_value(d, style_forward, walk_tag, 0) != 0;
	const bool hidden = with_hidden && !g.hidden_list.empty() && !g.hidden_rects.empty() && g.hidden_depth &&
	    g.hidden_depth->pZRT;
	if (!(meshes || hidden) || !replay_possible() || !g.rt[t_cover] || !g.rt[t_cover]->pRT || !g.ps[mk_plain])
	{
		list.clear();
		if (with_hidden)
		{
			g.hidden_list.clear();
			g.hidden_rects.clear();
		}
		return;
	}

	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	if (g.exist & ~g.cleared)
		clear_targets(g.exist & ~g.cleared);

	bool resolved = hidden;

	// the world list redraws as R4's forward leaf, the HUD list inside the HUD bracket
	const fov_range range = with_hidden ? fov_range_leaf : fov_range_held;
	run_walk(list, style_forward, walk_tag, g.rt[t_cover]._get(), true, 0, g.stat_forward, range);
	if (hidden)
	{
		resolved = hidden_resolve();
		if (resolved)
		{
			hidden_depth_pass(walk_tag, 0);
			hidden_redraw(walk_tag, 0, g.rt[t_cover]._get());
		}
	}
	if (g.rt[t_cover_ids])
	{
		run_walk(list, style_forward, walk_id, g.rt[t_cover_ids]._get(), true, 0, g.stat_forward, range);
		if (resolved)
			hidden_redraw(walk_id, 0, g.rt[t_cover_ids]._get());
	}
	if (g_r5_bus_layer && g.rt[t_cover_layer])
	{
		run_walk(list, style_forward, walk_layer, g.rt[t_cover_layer]._get(), false, g_r5_bus_layer, g.stat_forward, range);
		// hidden leaves on the layer cover through walls, so their depth starts empty
		if (resolved)
		{
			// closed first for the same reason as in hidden_resolve
			r5_rt_close_scope();
			RenderScopeVK.ClearDepthNextOpen("shader bus hidden depth", 1.f);
			stage_target(nullptr, g.hidden_depth->pZRT);
			RCache.set_RT_apply();
			hidden_depth_pass(walk_layer, g_r5_bus_layer);
			hidden_redraw(walk_layer, g_r5_bus_layer, g.rt[t_cover_layer]._get());
		}
	}

	replay_end();
	list.clear();
	if (with_hidden)
	{
		g.hidden_list.clear();
		g.hidden_rects.clear();
	}
}

// Redraws the forward-class particles into the particle target, each with its own depth test over
// the scene depth, and drops them.
void replay_particles()
{
	if (!replay_possible() || !g.rt[t_particle] || !g.rt[t_particle]->pRT || !g.ps[mk_particle])
	{
		g.particles.clear();
		return;
	}
	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	if (g.exist & ~g.cleared)
		clear_targets(g.exist & ~g.cleared);
	run_walk(g.particles, style_particle, walk_tag, g.rt[t_particle]._get(), true, 0, g.stat_particle, fov_range_leaf);
	replay_end();
	g.particles.clear();
}

// Which engine mask targets a compiled shader samples, as bits (bit 5: a shader declared the HUD lane,
// which r5_bus_mask_update reads as `hud`; without it the first declarer waited a frame for the refresh).
u32 sample_signature()
{
	return (ShaderBus::samples_object_ids() ? 1u : 0u) | (ShaderBus::samples_particles() ? 2u : 0u) |
	    (ShaderBus::samples_cover() << 2) | (ShaderBus::declared(g.lane_hud) ? 0x20u : 0u);
}

// Drops everything the mask owns; `lanes_off` also tells the shader bus no target holds this
// frame's masks any more.
void teardown(bool lanes_off)
{
	if (lanes_off)
	{
		if (ShaderBus::declared(g.lane_hud))
			ShaderBus::set(g.lane_hud, 0.f, 0.f, 0.f, 0.f);
		if (ShaderBus::declared(g.lane_ids))
			ShaderBus::set(g.lane_ids, 0.f, 0.f, 0.f, 0.f);
		if (const u32 lane_particles = ShaderBus::particle_lane())
			ShaderBus::set(lane_particles, 0.f, 0.f, 0.f, 0.f);
	}
	for (ref_rt& rt : g.rt)
		rt.destroy();
	g.hidden_depth.destroy();
	drop_draw_resources();
	for (ref_ps& ps : g.ps)
		ps = ref_ps();
	g.world.clear();
	g.hud_list.clear();
	g.forward_list.clear();
	g.forward_hud.clear();
	g.cam_list.clear();
	g.particles.clear();
	g.hidden_list.clear();
	g.hidden_rects.clear();
	g.resolve = ref_shader();
	g.quad.destroy();
	g.exist = 0;
	g.cleared = 0;
	g.live = g.layer = g.hidden = g.forward = 0;
	g.hud = false;
	g.width = g.height = 0;
	g.epoch = u32(-1);
	g.log_signature = 0;
	g.active = false;
	g_r5_bus_mask_on = false;
	g_r5_bus_hud = false;
	g_r5_bus_live = 0;
	g_r5_bus_layer = 0;
	g_r5_bus_forward = 0;
	g_r5_bus_hidden = 0;
	g_r5_bus_particle = false;
}
} // namespace

void r5_bus_mask_release()
{
	teardown(false);
}

void r5_bus_mask_refresh()
{
	if (g.active && sample_signature() != g.sample_signature)
		r5_bus_mask_update();
}

void r5_bus_mask_update()
{
	// the shader bus says whether masks exist (OnDeviceCreate enabled them when the device can
	// blend into R32_SFLOAT)
	if (!ShaderBus::mask_enabled())
	{
		if (g.active)
			teardown(true);
		return;
	}

	if (!g.lane_hud)
	{
		g.lane_hud = ShaderBus::register_engine(
		    "engine_hud_mask", "x is 1 while the mask target holds this frame's HUD bits, else 0");
		g.lane_ids = ShaderBus::register_engine(
		    "engine_mask_ids", "x is 1 while the id target holds this frame's object ids, else 0");
	}

	g.active = true;
	// the clear bookkeeping is per frame; a refresh inside the frame keeps what was cleared
	if (g.update_frame != Device.dwFrame)
		g.cleared = 0;
	g.update_frame = Device.dwFrame;

	// derived states and merged tables hold shaders; a new level drops them with the shaders
	const u32 epoch = ShaderBus::level_epoch();
	if (epoch != g.epoch)
	{
		drop_draw_resources();
		g.epoch = epoch;
	}

	const bool hud = ShaderBus::declared(g.lane_hud);
	// an engine target exists only while a compiled pass samples its texture
	const bool ids = ShaderBus::samples_object_ids();
	const bool particles = ShaderBus::samples_particles();
	const u32 cover = ShaderBus::samples_cover();
	g.sample_signature = sample_signature();
	u32 layer = 0, hidden = 0, forward = 0;
	const u32 world = ShaderBus::mask_live_bits(&layer, &hidden, &forward);

	// the mask targets need MSAA off (R4's refusal, logged once)
	bool held = hud || world != 0;
	if (held && !ShaderBus::mask_drawable())
	{
		if (!g.msaa_logged)
			Msg("! [SHADER-BUS] mask target refused, it needs MSAA off");
		g.msaa_logged = true;
		held = false;
	}
	// the device must blend into R32_SFLOAT, the mask writes through a blend factor
	if (held && g.blend_ok < 0)
	{
		g.blend_ok = RenderTargetsVK.SupportsColorBlend(VK_FORMAT_R32_SFLOAT) ? 1 : 0;
		if (!g.blend_ok)
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK bus mask: refused, the device cannot blend into R32_SFLOAT targets");
	}
	held = held && g.blend_ok > 0;

	// the extent is the scene depth's, which render scale moves away from Device.dwWidth
	CRenderTarget* T = RImplementation.Target;
	const bool ready = held && T && T->Valid() && T->rt_Depth && T->rt_Depth->pZRT;
	g.width = ready ? T->rt_Depth->dwWidth : 0;
	g.height = ready ? T->rt_Depth->dwHeight : 0;

	if (ready && !g.ps[mk_plain])
		g.ps[mk_plain] = DEV->_CreatePS(k_mask_ps_names[mk_plain]);

	// the id target follows the mask target while a bit is live and a shader reads the ids; the layer
	// target while a bit is on the layer; the coverage targets while a forward or hidden bit is live
	// and a pass samples them; the particle target while a pass samples the particle tags
	const bool need_mask = ready && g.ps[mk_plain];
	const bool need_ids = need_mask && ids && world;
	const bool need_layer = need_mask && layer;
	const bool need_cover = need_mask && cover && (hidden | forward);
	const bool need_cover_ids = need_cover && (cover & ShaderBus::cover_ids);
	const bool need_cover_layer = need_cover && (cover & ShaderBus::cover_layer) && (layer & (hidden | forward));
	const bool need_particle = need_mask && particles && world;
	const bool need_hidden = need_cover && hidden;

	// the variants that mask by base alpha are for forward and hidden meshes, which the coverage
	// targets hold; the particle variants for the particle target
	for (u32 k = mk_cutout; k < mk_count; ++k)
	{
		const bool particle = k >= mk_particle;
		if ((particle ? need_particle : need_cover) && !g.ps[k])
			g.ps[k] = DEV->_CreatePS(k_mask_ps_names[k]);
	}

	u32 created = 0;
	created |= want_target(t_mask, need_mask);
	created |= want_target(t_ids, need_ids);
	created |= want_target(t_layer, need_layer);
	created |= want_target(t_cover, need_cover);
	created |= want_target(t_cover_ids, need_cover_ids);
	created |= want_target(t_cover_layer, need_cover_layer);
	created |= want_target(t_particle, need_particle);

	if (!need_hidden)
		g.hidden_depth.destroy();
	else if (g.hidden_depth && (g.hidden_depth->dwWidth != g.width || g.hidden_depth->dwHeight != g.height))
		g.hidden_depth.destroy();
	if (need_hidden && !g.hidden_depth)
		g.hidden_depth.create("$user$bus_hidden_depth", g.width, g.height, D3DFMT_D24S8);

	g.exist = 0;
	for (u32 i = 0; i < t_count; ++i)
		if (g.rt[i])
			g.exist |= 1u << i;

	// a new target holds nothing defined; clear it now so a pass that reads it before the first
	// draw of the frame sees no mask
	if (created)
		clear_targets(created);

	// the latch the per-Render hooks read, R4's per-frame latch of the live bits
	g.live = world;
	g.layer = g.rt[t_layer] ? layer : 0;
	g.hidden = g.rt[t_cover] ? hidden : 0;
	g.forward = g.rt[t_cover] ? forward : 0;
	if (!g.rt[t_mask])
		g.live = 0;
	g.hud = hud && g.rt[t_mask];

	if (hud)
		ShaderBus::set(g.lane_hud, g.rt[t_mask] ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (ShaderBus::declared(g.lane_ids))
		ShaderBus::set(g.lane_ids, g.rt[t_ids] ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (const u32 lane_particles = ShaderBus::particle_lane())
		ShaderBus::set(lane_particles, g.rt[t_particle] ? 1.f : 0.f, 0.f, 0.f, 0.f);

	if (RenderDebug::Enabled())
	{
		const u32 signature = g.exist | (g.hidden_depth ? 0x100u : 0u) | (g.width << 9);
		if (signature != g.log_signature)
		{
			g.log_signature = signature;
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK bus mask: targets mask=%ux%u ids=%d layer=%d cover=%d particle=%d hidden=%d", g.width, g.height,
			    g.rt[t_ids] ? 1 : 0, g.rt[t_layer] ? 1 : 0, g.rt[t_cover] ? 1 : 0, g.rt[t_particle] ? 1 : 0,
			    g.hidden_depth ? 1 : 0);
		}
		if (Device.dwTimeGlobal >= g.stat_next_log)
		{
			g.stat_next_log = Device.dwTimeGlobal + 10000;
			if (g.exist)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK bus mask: world %u draws, hud %u, cam %u, forward %u, particles %u, hidden %u, ids %u, layer %u "
				    "(pso new %u)",
				    g.stat_world, g.stat_hud, g.stat_cam, g.stat_forward, g.stat_particle, g.stat_hidden, g.stat_ids,
				    g.stat_layer, g.stat_derived_new);
			g.stat_world = g.stat_hud = g.stat_cam = g.stat_forward = g.stat_particle = g.stat_hidden = g.stat_ids =
			    g.stat_layer = g.stat_derived_new = 0;
		}
	}
}

void r5_bus_mask_frame(bool svp_frame)
{
	if (!g.active)
		return;
	g.world.clear();
	g.hud_list.clear();
	g.forward_list.clear();
	g.forward_hud.clear();
	g.cam_list.clear();
	g.particles.clear();
	g.hidden_list.clear();
	g.hidden_rects.clear();
	g_r5_bus_live = g.live;
	g_r5_bus_hud = g.hud && !svp_frame;
	g_r5_bus_mask_on = g.live != 0 && !svp_frame;
	g_r5_bus_layer = g_r5_bus_mask_on ? g.layer : 0;
	g_r5_bus_forward = g_r5_bus_mask_on ? g.forward : 0;
	g_r5_bus_hidden = g_r5_bus_mask_on && g.hidden_depth ? g.hidden : 0;
	g_r5_bus_particle = g_r5_bus_mask_on && g.rt[t_particle];
}

u32 r5_bus_mask_tag(const IRenderable* object)
{
	return object->renderable.bus_mask & g_r5_bus_live;
}

bool r5_bus_mask_layer_bypass_slow(const IRenderable* object)
{
	return (object->renderable.bus_mask & g_r5_bus_layer) || ShaderBus::layer_root(object);
}

void r5_bus_mask_capture(R5BusMaskList list, dxRender_Visual* v, ShaderElement* e, const Fmatrix& xform,
                         IRenderable* obj, float lod, float fov, u32 tag)
{
	R5BusMaskDraw d;
	d.v = v;
	d.e = e;
	d.obj = obj;
	d.xform = xform;
	d.lod = lod;
	d.fov = fov;
	d.tag = tag;
	// without the HUD lane only the mod bits reach the mask (R4 draws no HUD at all then)
	if ((list == R5_BUSMASK_HUD || list == R5_BUSMASK_CAM) && !g_r5_bus_hud)
		d.tag &= g_r5_bus_live;
	if (!d.tag)
		return;
	xr_vector<R5BusMaskDraw>* lists[] = {&g.world, &g.hud_list, &g.forward_list, &g.forward_hud, &g.cam_list, &g.particles};
	lists[list]->push_back(d);
}

void r5_bus_mask_hidden_add(dxRender_Visual* v, ShaderElement* e, const Fmatrix& xform, IRenderable* obj, float lod,
                            float fov, u32 tag)
{
	if (v->dcast_ParticleCustom())
	{
		r5_bus_mask_capture(R5_BUSMASK_PARTICLE, v, e, xform, obj, lod, fov, tag);
		return;
	}
	R5BusMaskDraw d;
	d.v = v;
	d.e = e;
	d.obj = obj;
	d.xform = xform;
	d.lod = lod;
	d.fov = fov;
	d.tag = tag;
	g.hidden_list.push_back(d);
}

void r5_bus_mask_gather_hidden()
{
	static xr_vector<IRenderable*> holders;
	static xr_vector<std::pair<float, CObject*>> found;
	g.hidden_list.clear();
	g.hidden_rects.clear();
	ShaderBus::mask_holders(g_r5_bus_hidden, holders);
	found.clear();
	for (IRenderable* r : holders)
	{
		CObject* O = r->dcast_CObject();
		ISpatial* S = r->SpatialComponent.get();
		dxRender_Visual* V = (dxRender_Visual*)r->renderable.visual;
		// an object its parent draws, one drawn this frame, or one outside the spatial database is no hidden object
		if (!O || !S || O->H_Parent() || !V || !S->spatial.node_ptr || V->vis.hom_frame == Device.dwFrame)
			continue;
		if (!(S->spatial.type & STYPE_RENDERABLE))
			S->spatial_updatesector();
		CSector_R5* sector = static_cast<CSector_R5*>(S->spatial.sector);
		if (!sector)
			continue;
		const xr_vector<CFrustum>* reached = RImplementation.m_camera_sector_frustums.frustums_of(sector);
		if (!reached)
			continue;
		bool seen = false;
		for (const CFrustum& frustum : *reached)
			if (frustum.testSphere_dirty(S->spatial.sphere.P, S->spatial.sphere.R))
			{
				seen = true;
				break;
			}
		if (!seen)
			continue;
		// occlusion is asked directly: a hidden-layer object is gathered because it is occluded, and an
		// occluded hidden object has no mask to draw. An object on the layer draws through walls.
		if (!(r->renderable.bus_mask & g_r5_bus_hidden & g_r5_bus_layer) &&
		    !RImplementation.HOM.visible(S->spatial.sphere))
			continue;
		found.emplace_back(Device.vCameraPosition.distance_to_sqr(S->spatial.sphere.P), O);
	}
	if (found.empty())
		return;

	std::sort(found.begin(), found.end(),
	          [](const std::pair<float, CObject*>& a, const std::pair<float, CObject*>& b) { return a.first < b.first; });
	if (found.size() > k_hidden_max)
	{
		if (!g.hidden_truncated)
			Msg("! [SHADER-BUS] more than %u hidden tagged objects in view, the farthest draw no mask", k_hidden_max);
		g.hidden_truncated = true;
		found.resize(k_hidden_max);
	}
	// far to near, as R4 lists them
	for (auto it = found.rbegin(); it != found.rend(); ++it)
	{
		CObject* O = it->second;
		dxRender_Visual* V = (dxRender_Visual*)O->renderable.visual;
		RImplementation.set_Object(O);
		RImplementation.val_busTag &= g_r5_bus_hidden;
		Fmatrix xform = O->renderable.xform;
		const size_t listed = g.hidden_list.size();
		RImplementation.m_bus_mask_only = TRUE;
		RImplementation.add_Dynamic(O->renderable.visual, &xform);
		RImplementation.m_bus_mask_only = FALSE;
		// the rectangle of the current pose, for an object whose insert listed a mesh leaf
		if (g.hidden_list.size() > listed)
		{
			Fbox3 box = hidden_box(V);
			box.xform(xform);
			const Fvector4 rect = hidden_rect(box);
			if (rect.x < rect.z && rect.y < rect.w)
				g.hidden_rects.push_back(rect);
		}
		// stamped as drawn and made a crow, so the game updates it like a seen object at any range
		V->vis.hom_frame = Device.dwFrame;
		O->MakeMeCrow();
	}
	RImplementation.set_Object();
}

void r5_bus_mask_replay_world()
{
	if (!g.world.empty())
		replay_opaque(g.world, style_opaque, true, g.stat_world);
}

void r5_bus_mask_replay_hud()
{
	if (!g.hud_list.empty())
		replay_opaque(g.hud_list, style_opaque, false, g.stat_hud);
}

void r5_bus_mask_replay_cam()
{
	if (!g.cam_list.empty())
		replay_opaque(g.cam_list, style_opaque_first_pass, false, g.stat_cam);
}

void r5_bus_mask_replay_forward()
{
	if (!g.forward_list.empty() || !g.hidden_list.empty())
		replay_forward(g.forward_list, true);
}

void r5_bus_mask_replay_forward_hud()
{
	if (!g.forward_hud.empty())
		replay_forward(g.forward_hud, false);
}

void r5_bus_mask_replay_particles()
{
	if (!g.particles.empty())
		replay_particles();
}

void r5_bus_mask_flush()
{
	if (!g.active || !(g.exist & ~g.cleared) || !FrameLoopVK.m_frame_valid)
		return;
	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	clear_targets(g.exist & ~g.cleared);
}
