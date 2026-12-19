// Shader bus pixel passes on R5. Contract in r5_bus_passes.h.
//
// The pass shader is compiled through CBlender_Compile (so its constants, `Texture2D bus_*`
// reads and samplers bind exactly as any blender shader's do, shared with the D3D renderers)
// and drawn as one screen quad through the ordinary RCache path: set_Element, set_Geometry,
// Render. Render targets go through RCache.set_RT, which opens R5's dynamic-rendering scope on
// the draw and transitions the previous targets to shader-read; transfers (history copy, scene
// copy, mip generation) close the scope first (r5_rt_close_scope), and the caller's staged
// binding is put back at the end of each stage.

#include "stdafx.h"
#include <algorithm>
#include "r5_bus_passes.h"
#include "r5_bus_targets.h"
#include "r5_bus_buffers.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "r5_upscaler.h" // r5_upscaler_active - decides whether the post stage needs its own scene copy
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FVF.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_Recorder.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"      // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkConstantTable.h"     // r5_vk_resource_index_is_uav / _decompose
#include "../../xrEngine/shader_bus.h"

void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows);
bool bus_slot_fits(u32 slot);
void fix_texture_name(LPSTR fn);

namespace
{
// The copy a pass's `s_image` reads. The scene stage copies rt_scene and the post stage copies rt_pp. They
// have one size while nothing upscales and then share a copy. With an upscaler rt_scene is render-sized and
// rt_pp output-sized, and a copy only takes an image of its own extent, so the post stage gets its own.
enum scene_copy_slot : u32
{
	copy_scene = 0,
	copy_post,
	copy_count
};

LPCSTR const g_copy_names[copy_count] = {"$user$bus_engine_scene_copy", "$user$bus_engine_post_copy"};

u32 bus_copy_slot(u32 stage)
{
	const CRenderTarget* const target = RImplementation.Target;
	return stage == ShaderBus::stage_post && target && target->upscaling() ? copy_post : copy_scene;
}

// The texture a pass's `s_image` reads at a stage, null where the stage has no scene.
LPCSTR bus_image_name(u32 stage)
{
	return (stage == ShaderBus::stage_scene || stage == ShaderBus::stage_post) ? g_copy_names[bus_copy_slot(stage)] : nullptr;
}

// The engine target a pass writes instead of its own bus targets. The registry only takes each
// at its stage (shader_bus.cpp bus_pass_refusal): albedo at gbuffer, light at lighting (blended),
// heat at scene, scene at scene or post.
enum engine_writer : u8
{
	engine_none,
	engine_scene,  // rt_scene at the scene stage, rt_pp (the image the actor post-process presents) at post
	engine_albedo, // rt_Color, alpha holds the gloss
	engine_light,  // rt_Accumulator, alpha holds the specular
	engine_heat    // rt_Heat
};

engine_writer bus_engine_writer(const ShaderBus::pass_spec& p)
{
	if (p.output_count != 1)
		return engine_none;
	LPCSTR id = p.outputs[0].c_str();
	if (!xr_strcmp(id, "scene"))
		return engine_scene;
	if (!xr_strcmp(id, "albedo"))
		return engine_albedo;
	if (!xr_strcmp(id, "light"))
		return engine_light;
	return !xr_strcmp(id, "heat") ? engine_heat : engine_none;
}

// Compiles one script pass from its own pixel shader over the stock screen-space vertex shader,
// or from its compute shader.
class CBlender_bus_pass : public IBlender
{
public:
	const ShaderBus::pass_spec* spec = nullptr;
	engine_writer engine = engine_none;
	LPCSTR image = nullptr;
	shared_str reason;
	bool reads_image = false;
	// compute passes: what each output's `bus_<id>` UAV reflected as. The index is the engine resource
	// index (class, stage and slot, vkConstantTable.h) the dispatch binder reads the texture from.
	u16 uav_index[ShaderBus::max_pass_outputs] = {};
	u8 uav_return[ShaderBus::max_pass_outputs] = {};
	u8 uav_dimension[ShaderBus::max_pass_outputs] = {};
	u8 uav_components[ShaderBus::max_pass_outputs] = {};

	virtual LPCSTR getComment() { return "INTERNAL: shader bus pass"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	// Binds the texture when the pass declares the name as a texture in range, else keeps the reason.
	void bind(CBlender_Compile& C, LPCSTR name, LPCSTR texture)
	{
		R_constant* c = C.r_Constant(name);
		if (!c)
			return;
		if (c->type != RC_dx10texture)
			reason.printf("'%s' is not a texture", name);
		else if (!bus_slot_fits(c->samp.index))
			reason.printf("'%s' is bound past the texture slots its shader stage has", name);
		else
			C.r_dx10Texture(name, texture);
	}

	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		// element 0 is the output, element 1 a pingpong pass's partner
		if (C.iElement > (spec->pingpong.size() ? 1 : 0))
			return;

		const BOOL blend = spec->blend != ShaderBus::blend_none;
		const D3DBLEND src = spec->blend == ShaderBus::blend_alpha ? D3DBLEND_SRCALPHA : D3DBLEND_ONE;
		const D3DBLEND dst = spec->blend == ShaderBus::blend_alpha ? D3DBLEND_INVSRCALPHA : D3DBLEND_ONE;
		if (spec->cs.size())
		{
			C.r_ComputePass(spec->cs.c_str());
			for (u32 i = 0; i < spec->output_count; ++i)
			{
				string64 own;
				xr_sprintf(own, "bus_%s", spec->outputs[i].c_str());
				R_constant* u = C.r_Constant(own);
				uav_return[i] = u ? u->return_type : 0;
				uav_dimension[i] = u ? u->dimension : 0;
				uav_components[i] = u ? u->components : 0;
				R5_VK_StageOrdinal stage = R5_VK_STAGE_PIXEL;
				u32 slot = 0;
				if (!u || u->type != RC_dx11UAV)
					reason.printf("output '%s' is not a RWTexture2D or RWBuffer of the pass", own);
				else if (!r5_vk_resource_index_is_uav(u->samp.index) ||
				         !r5_vk_resource_index_decompose(u->samp.index, stage, slot) || stage != R5_VK_STAGE_COMPUTE)
					reason.printf("'%s' is not a compute shader UAV", own);
				else if (slot >= 8) // the u0 to u7 the bus documents, the same on every renderer
					reason.printf("'%s' sits past slot u7", own);
				else
					uav_index[i] = u16(u->samp.index);
			}
		}
		else
		{
			C.r_Pass("stub_screen_space", spec->ps.c_str(), FALSE, FALSE, FALSE, blend, src, dst);
			// alpha holds the gloss, the pass keeps it
			if (engine == engine_albedo)
				C.r_ColorWriteEnable(true, true, true, false);
			// alpha holds the specular, an alpha blended light pass keeps it
			if (engine == engine_light && spec->blend == ShaderBus::blend_alpha)
				C.r_ColorWriteEnable(true, true, true, false);

			// an engine target's name is not a bus lane, nothing to read back from it
			for (u32 i = 0; engine == engine_none && !spec->pingpong.size() && i < spec->output_count; ++i)
			{
				string64 own;
				xr_sprintf(own, "bus_%s", spec->outputs[i].c_str());
				if (C.r_Constant(own))
					reason.printf("it reads its own output '%s'", spec->outputs[i].c_str());
			}
			// a pingpong pass reads the run before, the partner in element 0 and the output in element 1
			if (spec->pingpong.size())
			{
				string64 own, texture;
				xr_sprintf(own, "bus_%s", spec->outputs[0].c_str());
				bus_alias(texture, sizeof(texture), C.iElement ? spec->outputs[0].c_str() : spec->pingpong.c_str(), false, false);
				bind(C, own, texture);
				xr_sprintf(own, "bus_%s", spec->pingpong.c_str());
				if (C.r_Constant(own))
					reason.printf("it reads its pingpong target '%s'", spec->pingpong.c_str());
			}
		}

		bool lists_image = false;
		for (u32 i = 0; i < spec->inputs.size(); ++i)
		{
			bind(C, spec->inputs[i].hlsl.c_str(), spec->inputs[i].texture.c_str());
			lists_image = lists_image || !xr_strcmp(spec->inputs[i].hlsl.c_str(), "s_image");
		}
		reads_image = image && !lists_image && C.r_Constant("s_image");
		if (reads_image)
			bind(C, "s_image", image);
		else if (image && lists_image)
			reason = "s_image is the image before the pass at this stage";
		else if (!lists_image && C.r_Constant("s_image"))
			reason = "s_image has no scene at this stage";

		static LPCSTR samplers[] = {"smp_nofilter", "smp_rtlinear", "smp_linear", "smp_base", "smp_material",
		                            "smp_smap", "smp_jitter", "smp_linear2", "smp_point"};
		for (LPCSTR name : samplers)
		{
			R_constant* c = C.r_Constant(name);
			if (c && c->type != RC_sampler)
				reason.printf("'%s' is not a sampler", name);
			else if (c)
				C.r_dx10Sampler(name);
		}
		C.r_End();
	}
};

// One pass as the runner sees it, with the state that outlives a rebuild.
struct bus_pass_run
{
	ShaderBus::pass_spec spec;
	ref_shader shader;
	bool reads_image = false;
	// the engine target it writes instead of its own bus targets
	engine_writer engine = engine_none;
	// a compute pass into a buffer lane, and whether it writes that lane one uint an element (RWBuffer<uint>)
	bool writes_buffer = false;
	bool scalar = false;
	// a compute pass's UAV resource index per output, from the blender
	u16 uav_index[ShaderBus::max_pass_outputs] = {};
	// outputs with a mip chain, a bit each
	u8 mips = 0;
	u32 enables = 0;
	u32 clears = 0;
	u32 runs = 0;
	u32 last_frame = 0;
	double last_clock = 0.0;
};

xr_vector<bus_pass_run> g_runs[ShaderBus::stage_count];
u32 g_runs_serial = u32(-1);
bool g_runs_any = false;
double g_clock = 0.0;
ref_rt g_scene_copy[copy_count];
ref_geom g_geom;
// the texture list a compute pass binds: its own inputs plus its output UAVs, which are only known at the run
STextureList* g_cs_list = nullptr;
// the failed passes by id and enable count, so each failure logs once
xr_vector<std::pair<shared_str, u32>> g_failed;

bool bus_pass_less(const bus_pass_run& a, const bus_pass_run& b)
{
	if (a.spec.order != b.spec.order)
		return a.spec.order < b.spec.order;
	const int owner = xr_strcmp(a.spec.owner, b.spec.owner);
	if (owner)
		return owner < 0;
	return xr_strcmp(a.spec.id, b.spec.id) < 0;
}

// The live spec of a target id, null for none.
const ShaderBus::target_spec* bus_target_spec(const xr_vector<ShaderBus::target_spec>& targets, const shared_str& id)
{
	for (const ShaderBus::target_spec& t : targets)
		if (t.id == id && !t.released)
			return &t;
	return nullptr;
}

// Why a pass cannot run before it compiles, empty when it can. `l` is the buffer lane a compute pass
// writes, null for none.
void bus_pass_check(const bus_pass_run& r, const ShaderBus::lane* l, const xr_vector<ShaderBus::target_spec>& targets,
                    shared_str& reason)
{
	const ShaderBus::pass_spec& p = r.spec;
	if (p.cs.size() && r.engine != engine_none)
	{
		reason = "compute passes cannot write the scene, albedo, light or heat";
		return;
	}
	if (r.engine != engine_none && p.pingpong.size())
	{
		reason = "repeated pixel passes cannot write the scene, albedo, light or heat";
		return;
	}

	// what an input must not name: the engine target the pass draws into (a read of the image
	// being written is undefined). The post stage writes rt_pp, the image its s_image copy is of.
	LPCSTR self_read = nullptr;
	switch (r.engine)
	{
	case engine_scene: self_read = p.stage == ShaderBus::stage_post ? "$user$pp" : r2_RT_generic0; break;
	case engine_albedo: self_read = r2_RT_albedo; break;
	case engine_light: self_read = r2_RT_accum; break;
	case engine_heat: self_read = r2_RT_heat; break;
	default: break;
	}

	string_path file;
	strconcat(sizeof(file), file, ::Render->getShaderPath(), p.cs.size() ? p.cs.c_str() : p.ps.c_str(),
	          p.cs.size() ? ".cs" : ".ps");
	if (!FS.exist("$game_shaders$", file))
	{
		reason.printf("'%s' is missing", file);
		return;
	}

	for (const ShaderBus::pass_input& in : p.inputs)
	{
		// the texture manager drops these extensions, so the compare does too
		string_path name;
		xr_strcpy(name, in.texture.c_str());
		fix_texture_name(name);
		if (self_read && !xr_strcmp(name, self_read))
		{
			if (r.engine == engine_scene)
				reason.printf("it reads the scene it writes through '%s'", in.texture.c_str());
			else
				reason.printf("it reads its own output '%s'", p.outputs[0].c_str());
			return;
		}
		for (u32 o = 0; o < p.output_count && r.engine == engine_none; ++o)
		{
			LPCSTR id = p.outputs[o].c_str();
			string64 own, buf, bufu;
			bus_alias(own, sizeof(own), id, false, false);
			bus_alias(buf, sizeof(buf), id, true, false);
			bus_alias(bufu, sizeof(bufu), id, true, true);
			if (!xr_strcmp(name, own) || !xr_strcmp(name, buf) || !xr_strcmp(name, bufu))
			{
				reason.printf("it reads its own output '%s'", id);
				return;
			}
		}
		if (p.pingpong.size())
		{
			string64 pong;
			bus_alias(pong, sizeof(pong), p.pingpong.c_str(), false, false);
			if (!xr_strcmp(name, pong))
			{
				reason.printf("it reads its pingpong target '%s'", p.pingpong.c_str());
				return;
			}
		}
	}

	if (r.engine != engine_none)
		return;
	if (r.writes_buffer)
	{
		if (l->owner != p.owner)
			reason.printf("output '%s' is not a buffer lane of '%s'", p.outputs[0].c_str(), p.owner.c_str());
		return;
	}
	if (p.grid)
	{
		reason = "a grid, which only a compute pass into a buffer lane takes";
		return;
	}

	CRT* first = r5_bus_target_rt(p.outputs[0], false);
	const ShaderBus::target_spec* own = nullptr;
	for (u32 i = 0; i < p.output_count; ++i)
	{
		const ShaderBus::target_spec* t = bus_target_spec(targets, p.outputs[i]);
		if (i == 0)
			own = t;
		CRT* rt = r5_bus_target_rt(p.outputs[i], false);
		if (!t || !rt || t->owner != p.owner)
			reason.printf("output '%s' is not a target of '%s'", p.outputs[i].c_str(), p.owner.c_str());
		else if (rt->dwWidth != first->dwWidth || rt->dwHeight != first->dwHeight)
			reason = "its outputs differ in size";
		else if (p.svp && t->history)
			reason.printf("svp passes cannot write history target '%s'", p.outputs[i].c_str());
		if (reason.size())
			return;
	}
	if (!p.pingpong.size())
		return;

	// the partner takes every other run, so it matches the output
	const ShaderBus::target_spec* t = bus_target_spec(targets, p.pingpong);
	CRT* rt = r5_bus_target_rt(p.pingpong, false);
	if (!t || !rt || t->owner != p.owner)
		reason.printf("pingpong '%s' is not a target of '%s'", p.pingpong.c_str(), p.owner.c_str());
	else if (rt->dwWidth != first->dwWidth || rt->dwHeight != first->dwHeight || t->format != own->format || t->mips != own->mips)
		reason.printf("pingpong '%s' differs from its output", p.pingpong.c_str());
	else if (p.svp && t->history)
		reason.printf("svp passes cannot write history target '%s'", p.pingpong.c_str());
}

// Moves the run counters of a pass, gives its pass_time and notes it for get_pass_time when note is set.
void bus_pass_time(bus_pass_run& r, Fvector4& t, bool note = true)
{
	const u32 clears = r.engine != engine_none ? 0 : r5_bus_target_clears(r.spec.outputs[0]);
	if (clears != r.clears)
	{
		r.clears = clears;
		r.runs = 0;
	}
	const bool first = !r.runs || r.enables != r.spec.enables;
	const float dt = first ? Device.fTimeDelta : float(g_clock - r.last_clock);
	const float frames = first ? 1.f : float(Device.dwFrame - r.last_frame);
	const float runs_since = float(r.runs);
	const float seed = r.runs ? 0.f : 1.f;
	r.enables = r.spec.enables;
	r.last_clock = g_clock;
	r.last_frame = Device.dwFrame;
	++r.runs;
	t.set(dt, frames, runs_since, seed);
	if (note)
		ShaderBus::set_pass_time(r.spec.id, t, Device.dwFrame);
}

// The scene the passes of a stage read through `s_image` and the post stage writes, null when the
// frame has none. At the scene stage it is rt_scene, the combined scene before the bloom. At the
// post stage it is rt_pp, the image after the final combine and the lens flares that the actor
// post-process presents: it holds that image only on a frame that routed the final combine
// through rt_pp (CRenderTarget::pp_begin, which r5_bus_post_needs_image asks for).
CRT* bus_scene(u32 stage)
{
	CRenderTarget* T = RImplementation.Target;
	if (!T || !T->Valid() || !T->SceneComposited())
		return nullptr;
	if (stage == ShaderBus::stage_post)
		return (T->PostImageInPP() && T->rt_pp) ? &*T->rt_pp : nullptr;
	return T->rt_scene ? &*T->rt_scene : nullptr;
}

// The image the post stage copies, for sizing its copy: rt_pp exists whether or not this frame routed the
// final combine through it.
CRT* bus_post_image()
{
	CRenderTarget* T = RImplementation.Target;
	return T && T->Valid() && T->rt_pp ? &*T->rt_pp : nullptr;
}

// The target an engine writer draws into, null when the frame has none. `scene` is bus_scene() of the stage.
CRT* bus_engine_target(engine_writer e, CRT* scene)
{
	if (e == engine_scene)
		return scene;
	CRenderTarget* T = RImplementation.Target;
	if (!T || !T->Valid())
		return nullptr;
	switch (e)
	{
	case engine_albedo: return T->rt_Color ? &*T->rt_Color : nullptr;
	case engine_light: return T->rt_Accumulator ? &*T->rt_Accumulator : nullptr;
	case engine_heat: return T->rt_Heat ? &*T->rt_Heat : nullptr;
	default: return nullptr;
	}
}

// Runs one compute pass into its UAV targets or buffer lane and leaves no compute binding behind.
// R5 differences from the D3D11 runner: a target output is a texture bound at the UAV's engine
// resource index (the dispatch transitions it to GENERAL and back, and a write marks its mip chain
// stale), a buffer lane output is not bound at all (the dispatch resolves its view by the
// `bus_<id>` name, r5_bus_buffers.h), and an indirect dispatch reads a VkBuffer.
void bus_pass_compute(bus_pass_run& r)
{
	// Thread groups one dimension of a dispatch takes on every device (maxComputeWorkGroupCount).
	const u32 max_groups = 65535;
	const u32 gx = r.spec.group_x;
	const u32 gy = r.spec.group_y;

	u32 rows = 0;
	// a buffer without its compute view yet, or with more row groups than one dispatch takes, skips the run
	if (r.writes_buffer && (!r5_bus_buffer_uav(r.spec.outputs[0], r.scalar, rows) ||
	                        (!r.spec.grid && !r.spec.indirect.size() && (rows + gx - 1) / gx > max_groups)))
		return;
	// a pass whose args lane has no buffer or no such row yet skips the run
	VkBuffer args = VK_NULL_HANDLE;
	if (r.spec.indirect.size())
	{
		args = r5_bus_buffer_args(r.spec.indirect, r.spec.owner, r.spec.indirect_row);
		if (VK_NULL_HANDLE == args)
			return;
	}

	// every output must be a live target before anything is rotated or bound
	CRT* out[ShaderBus::max_pass_outputs] = {nullptr, nullptr, nullptr, nullptr};
	for (u32 o = 0; o < r.spec.output_count && !r.writes_buffer; ++o)
	{
		out[o] = r5_bus_target_rt(r.spec.outputs[o], false);
		if (!out[o] || !out[o]->pRT || !out[o]->pTexture)
			return;
	}
	ShaderElement* const element = r.shader ? r.shader->E[0]._get() : nullptr;
	if (!element || element->passes.empty())
		return;
	SPass& P = *element->passes[0];
	if (!P.cs || !P.cs->sh)
		return;

	for (u32 o = 0; o < 4; ++o)
		RCache.set_RT(nullptr, o);
	RCache.set_ZB(nullptr);
	RCache.clear_cs_resources();
	for (u32 o = 0; o < r.spec.output_count && !r.writes_buffer; ++o)
	{
		r5_bus_target_rotate(r.spec.outputs[o]);
		RCache.unbind_texture(&*out[o]->pTexture);
	}

	Fvector4 t;
	bus_pass_time(r, t);
	RCache.set_States(P.state);
	RCache.set_Constants(P.constants);
	// the pass's own inputs, then its output UAVs: a list of its own because the UAV textures are the
	// targets of this run. clear_cs_resources above left no list bound, so set_Textures takes it.
	if (!g_cs_list)
		g_cs_list = xr_new<STextureList>();
	g_cs_list->clear();
	if (P.T)
		for (const std::pair<u32, ref_texture>& e : *P.T)
			g_cs_list->push_back(e);
	for (u32 o = 0; o < r.spec.output_count && !r.writes_buffer; ++o)
		g_cs_list->push_back(std::make_pair(u32(r.uav_index[o]), out[o]->pTexture));
	RCache.set_Textures(g_cs_list);
	RCache.set_CS(P.cs);
	RCache.set_c("pass_time", t.x, t.y, t.z, t.w);

	// each dispatch sees what the one before wrote; a repeated pass keeps its targets in GENERAL between runs
	const bool chain = r.spec.runs > 1;
	if (chain)
		vk_compute_chain_begin();
	for (u32 k = 0; k < r.spec.runs; ++k)
	{
		if (k)
		{
			bus_pass_time(r, t, false);
			RCache.set_c("pass_time", t.x, t.y, t.z, t.w);
		}
		if (VK_NULL_HANDLE != args)
			RCache.ComputeIndirect(args, VkDeviceSize(r.spec.indirect_row) * 16);
		else if (r.spec.grid)
		{
			// the grid follows the target size rule
			u32 w = r.spec.grid_w, h = r.spec.grid_h;
			ShaderBus::target_extent(r.spec.grid_size, w, h);
			RCache.Compute((w + gx - 1) / gx, (h + gy - 1) / gy, 1);
		}
		else if (r.writes_buffer)
			RCache.Compute((rows + gx - 1) / gx, 1, 1);
		else
			RCache.Compute((out[0]->dwWidth + gx - 1) / gx, (out[0]->dwHeight + gy - 1) / gy, 1);
	}
	if (chain)
		vk_compute_chain_end();

	// the dispatch left each written image at shader-read; nothing may stay bound or referenced, a target
	// the list still held would keep its texture registered under the name a recreated target needs
	RCache.clear_cs_resources();
	g_cs_list->clear();
	for (u32 o = 0; o < r.spec.output_count; ++o)
		if (r.mips & (1 << o))
			r5_rt_mips(out[o]);
}

BOOL bus_geom_ensure()
{
	if (g_geom)
		return TRUE;
	g_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_geom || g_geom->vb_stride != sizeof(FVF::TL))
	{
		g_geom.destroy();
		return FALSE;
	}
	return TRUE;
}
} // namespace

bool r5_bus_post_needs_image()
{
	const bool svp = Device.m_SecondViewport.IsSVPFrame();
	for (const bus_pass_run& r : g_runs[ShaderBus::stage_post])
		if (r.spec.enabled && (!svp || r.spec.svp) && (r.reads_image || r.engine == engine_scene))
			return true;
	return false;
}

void r5_bus_passes_release()
{
	for (ref_rt& copy : g_scene_copy)
		copy.destroy();
	g_geom.destroy();
	xr_delete(g_cs_list);
	for (u32 s = 0; s < ShaderBus::stage_count; ++s)
		g_runs[s].clear();
	g_runs_serial = u32(-1);
	g_runs_any = false;
}

// Rebuilds the stage lists from the registry.
static void bus_passes_rebuild(u32 serial)
{
	g_runs_serial = serial;

	xr_vector<ShaderBus::target_spec> targets;
	xr_vector<ShaderBus::pass_spec> passes;
	ShaderBus::targets_copy(targets, passes);

	xr_vector<bus_pass_run> old[ShaderBus::stage_count];
	for (u32 s = 0; s < ShaderBus::stage_count; ++s)
		old[s].swap(g_runs[s]);
	xr_vector<std::pair<shared_str, u32>> failed;
	failed.swap(g_failed);

	g_runs_any = false;
	for (const ShaderBus::pass_spec& p : passes)
	{
		if (p.released)
			continue;

		bus_pass_run r;
		r.spec = p;
		r.engine = bus_engine_writer(p);
		// a buffer lane set this frame gets its buffer at the next update, the dispatch asks for it every run
		const ShaderBus::lane* l = p.cs.size() && p.output_count == 1 ? ShaderBus::find(p.outputs[0].c_str()) : nullptr;
		r.writes_buffer = l && l->buffer_rows;
		for (const bus_pass_run& was : old[p.stage])
			if (was.spec.id == p.id)
			{
				r.enables = was.enables;
				r.clears = was.clears;
				r.runs = was.runs;
				r.last_frame = was.last_frame;
				r.last_clock = was.last_clock;
			}

		shared_str reason;
		bus_pass_check(r, l, targets, reason);
		if (!reason.size())
		{
			CBlender_bus_pass blender;
			blender.spec = &r.spec;
			blender.engine = r.engine;
			blender.image = bus_image_name(p.stage);
			r.shader.create(&blender, p.cs.size() ? p.cs.c_str() : p.ps.c_str());
			reason = blender.reason;
			if (p.cs.size())
			{
				ShaderElement* e = r.shader ? r.shader->E[0]._get() : nullptr;
				if (!reason.size() && (!e || 0 == e->passes.size() || !e->passes[0]->cs || !e->passes[0]->cs->sh))
					reason = "its compute shader could not be created";

				// the lane keeps its kind while the pass lives, every CPU write is refused
				const bool uint_lane = r.writes_buffer && l->kind == ShaderBus::kind_uint;
				if (!reason.size() && r.writes_buffer && blender.uav_return[0] != (uint_lane ? D3D_RETURN_TYPE_UINT : D3D_RETURN_TYPE_FLOAT))
					reason.printf("output '%s' returns %s, the lane holds %s", p.outputs[0].c_str(), uint_lane ? "float4" : "uint4",
					              uint_lane ? "uint4" : "float4");
				// a uint lane takes four components a row or one an element, a float lane four. One an element
				// is a RWBuffer<uint>. The shader shim (vkShaderShim.cpp rule 7) names the storage format of
				// an unannotated RWBuffer<T> (r32ui here), so the declaration reflects as a 1 wide buffer and
				// atomics are legal on it; an explicit [[vk::image_format]] is kept as written. Any other
				// width (RWBuffer<uint2>, RWBuffer<float>) is refused by the components check below.
				const u8 components = blender.uav_components[0];
				if (!reason.size() && r.writes_buffer && components != 4 && !(uint_lane && components == 1))
					reason.printf("output '%s' is not a RWBuffer<uint4>, RWBuffer<uint> or RWBuffer<float4>",
					              p.outputs[0].c_str());
				r.scalar = r.writes_buffer && uint_lane && components == 1;
				// a buffer lane takes a RWBuffer, a target a RWTexture2D
				const u8 dimension = r.writes_buffer ? D3D_SRV_DIMENSION_BUFFER : D3D_SRV_DIMENSION_TEXTURE2D;
				for (u32 o = 0; !reason.size() && o < p.output_count; ++o)
					if (blender.uav_dimension[o] != dimension)
						reason.printf("output '%s' is not a %s of the pass", p.outputs[o].c_str(), r.writes_buffer ? "RWBuffer" : "RWTexture2D");
				// a lane a compute pass of the owner writes keeps its kind, other float lanes skip at the dispatch
				const ShaderBus::lane* args = p.indirect.size() ? ShaderBus::find(p.indirect.c_str()) : nullptr;
				bool args_locked = false;
				for (u32 k = 0; args && args->buffer_rows && args->kind != ShaderBus::kind_uint && k < passes.size(); ++k)
					args_locked |= !passes[k].released && passes[k].cs.size() && passes[k].output_count == 1 &&
					               passes[k].outputs[0] == p.indirect && passes[k].owner == p.owner;
				if (!reason.size() && args_locked)
					reason.printf("indirect lane '%s' holds float4 rows, the counts need uint4", p.indirect.c_str());
				// a buffer lane output the device cannot write as a storage texel buffer
				if (!reason.size() && r.writes_buffer && !r5_bus_buffers_gpu_supported())
					reason = "this device has no storage texel buffers with atomics for a buffer lane";
				memcpy(r.uav_index, blender.uav_index, sizeof(r.uav_index));
			}
			else
			{
				// element 0 is the output; a pingpong pass binds element 1 on its alternate runs
				for (u32 el = 0; el < (p.pingpong.size() ? 2u : 1u) && !reason.size(); ++el)
				{
					ShaderElement* e = r.shader ? r.shader->E[el]._get() : nullptr;
					if (!e || 0 == e->passes.size() || !e->passes[0]->ps || e->passes[0]->ps->vk_compile_failed)
						reason = "its pixel shader could not be created";
				}
			}
			r.reads_image = blender.reads_image;
			for (u32 o = 0; o < p.output_count && !reason.size() && !r.writes_buffer; ++o)
			{
				const ShaderBus::target_spec* t = bus_target_spec(targets, p.outputs[o]);
				if (t && t->mips)
					r.mips |= u8(1 << o);
			}
		}

		ShaderBus::gpu_status status = {};
		if (reason.size())
		{
			const std::pair<shared_str, u32> key(p.id, p.enables);
			if (std::find(failed.begin(), failed.end(), key) == failed.end())
				Msg("! [SHADER-BUS] pass '%s' failed, %s", p.id.c_str(), reason.c_str());
			g_failed.push_back(key);
			status.state = ShaderBus::gpu_failed;
			status.reason = reason;
			ShaderBus::set_gpu_status(p.id, status);
			continue;
		}
		status.state = p.enabled ? ShaderBus::gpu_ready : ShaderBus::gpu_off;
		ShaderBus::set_gpu_status(p.id, status);
		g_runs[p.stage].push_back(r);
		g_runs_any = true;
	}

	for (u32 s = 0; s < ShaderBus::stage_count; ++s)
		std::sort(g_runs[s].begin(), g_runs[s].end(), bus_pass_less);
}

// Keeps the copy in `slot` alive while a pass that reads s_image uses it, in the format and size of the image
// it copies. A null `source` (the scene may not exist yet, as in the menu) keeps what exists.
static void bus_scene_copy_update(u32 slot, bool wanted, const CRT* source)
{
	ref_rt& copy = g_scene_copy[slot];
	if (wanted && source && (!copy || copy->dwWidth != source->dwWidth || copy->dwHeight != source->dwHeight ||
	                         copy->fmt != source->fmt))
	{
		copy.destroy();
		copy.create(g_copy_names[slot], source->dwWidth, source->dwHeight, source->fmt);
	}
	else if (!wanted && copy)
		copy.destroy();
}

void r5_bus_passes_update()
{
	const u32 serial = ShaderBus::targets_serial();
	if (serial != g_runs_serial)
		bus_passes_rebuild(serial);

	// Checked every frame, not only on a rebuild: the scene may not exist yet when a pass registers (the
	// menu) and changes size on a reset.
	bool wanted[copy_count] = {};
	for (u32 s = ShaderBus::stage_scene; s <= ShaderBus::stage_post; ++s)
		for (const bus_pass_run& r : g_runs[s])
			wanted[bus_copy_slot(s)] = wanted[bus_copy_slot(s)] || r.reads_image;
	bus_scene_copy_update(copy_scene, wanted[copy_scene], bus_scene(ShaderBus::stage_scene));
	bus_scene_copy_update(copy_post, wanted[copy_post], bus_post_image());
}

void r5_bus_phase(u32 stage)
{
	if (stage == ShaderBus::stage_frame && g_runs_any)
		g_clock += Device.fTimeDelta;

	xr_vector<bus_pass_run>& runs = g_runs[stage];
	if (runs.empty() || !FrameLoopVK.m_frame_valid || !bus_geom_ensure())
		return;

	const bool svp = Device.m_SecondViewport.IsSVPFrame();
	CRT* const scene = bus_scene(stage);
	const ref_rt& scene_copy = g_scene_copy[bus_copy_slot(stage)];

	// what the phases around this one staged (targets, scissor, viewport override) goes back when
	// the phase ends; a run that may close the open scope or stage its own targets marks it touched
	R5StagedTargets staged("shader bus phase", "shader bus phase restore");

	for (bus_pass_run& r : runs)
	{
		if (!r.spec.enabled || (svp && !r.spec.svp))
			continue;

		if (r.reads_image)
		{
			// a scene that has not been drawn yet, or no scratch, skips the run
			if (!scene || !scene_copy || !scene_copy->pRT)
				continue;
			// the copy closes the open scope, even when it then fails
			staged.mark_touched();
			if (!r5_rt_close_scope() ||
			    !RenderTargetsVK.CopyColor(FrameLoopVK.current().cmd, (VkImageView)scene->pRT, (VkImageView)scene_copy->pRT))
				continue;
		}
		if (r.spec.cs.size())
		{
			// a dispatch ends the open scope and stages no targets
			staged.mark_touched();
			bus_pass_compute(r);
			continue;
		}

		// every output must be a live target before anything is copied or bound
		CRT* out[4] = {nullptr, nullptr, nullptr, nullptr};
		bool outputs_ok = true;
		if (r.engine != engine_none)
		{
			// the scene is the image post processing reads, present only on a frame the final combine went
			// through rt_pp; the G-buffer, accumulator and heat targets exist for the whole frame
			out[0] = bus_engine_target(r.engine, scene);
			outputs_ok = out[0] && out[0]->pRT;
		}
		else
			for (u32 o = 0; o < r.spec.output_count; ++o)
			{
				out[o] = r5_bus_target_rt(r.spec.outputs[o], false);
				outputs_ok = outputs_ok && out[o] && out[o]->pRT;
			}
		if (!outputs_ok)
			continue;
		// from here the run rotates (a copy closes the scope) or stages its own targets
		staged.mark_touched();
		for (u32 o = 0; o < r.spec.output_count && r.engine == engine_none; ++o)
			r5_bus_target_rotate(r.spec.outputs[o]);

		// a pingpong pass alternates its output with the partner, an odd count starts the partner as a copy of the output
		CRT* const own = out[0];
		CRT* pong = nullptr;
		if (r.spec.pingpong.size())
		{
			pong = r5_bus_target_rt(r.spec.pingpong, false);
			if (!pong || !pong->pRT)
				continue;
			r5_bus_target_rotate(r.spec.pingpong);
			if ((r.spec.runs & 1) &&
			    (!r5_rt_close_scope() ||
			     !RenderTargetsVK.CopyColor(FrameLoopVK.current().cmd, (VkImageView)own->pRT, (VkImageView)pong->pRT)))
				continue;
		}

		Fvector4 t;
		bus_pass_time(r, t);

		// the quad covers the pass's rectangle in screen pixels, the viewport scales it to the target
		u32 offset = 0;
		const float sw = float(Device.dwWidth);
		const float sh = float(Device.dwHeight);
		const float u0 = r.spec.rect.x;
		const float v0 = r.spec.rect.y;
		const float u1 = _min(u0 + r.spec.rect.z, 1.f);
		const float v1 = _min(v0 + r.spec.rect.w, 1.f);
		FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_geom->vb_stride, offset);
		pv->set(u0 * sw, v1 * sh, EPS_S, 1.0f, 0, u0, v1); pv++;
		pv->set(u0 * sw, v0 * sh, EPS_S, 1.0f, 0, u0, v0); pv++;
		pv->set(u1 * sw, v1 * sh, EPS_S, 1.0f, 0, u1, v1); pv++;
		pv->set(u1 * sw, v0 * sh, EPS_S, 1.0f, 0, u1, v0); pv++;
		RCache.Vertex.Unlock(4, g_geom->vb_stride);

		// the last run is element 0 into the output
		for (u32 k = 0; k < r.spec.runs; ++k)
		{
			const u32 e = pong ? (r.spec.runs - 1 - k) & 1 : 0;
			if (pong)
				out[0] = e ? pong : own;
			for (u32 o = 0; o < 4; ++o)
				RCache.set_RT(out[o] ? out[o]->pRT : nullptr, o);
			RCache.set_ZB(nullptr);
			if (k)
				bus_pass_time(r, t, false);
			RCache.set_Element(r.shader->E[e]);
			RCache.set_CullMode(CULL_NONE);
			RCache.set_c("pass_time", t.x, t.y, t.z, t.w);
			RCache.set_Geometry(g_geom);
			RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
			for (u32 o = 0; o < r.spec.output_count; ++o)
				if (r.mips & (1 << o))
					r5_rt_mips(out[o]);
		}
	}
}
