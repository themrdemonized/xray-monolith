#include "stdafx.h"
#pragma hdrstop

#include "TextureStreaming.h"

#if defined(USE_DX11)

#include "ResourceManager.h"
#include "dxRenderDeviceRender.h"
#include "TextureResidency.h"
#include "FBasicVisual.h"
#include "FVisual.h"
#include "FTreeVisual.h"
#include "FLOD.h"
#include "FHierrarhyVisual.h"
#include "../../xrEngine/fmesh.h"
#include "../../xrEngine/bone.h"
#include "../../xrEngine/xrLevel.h"
#include "../../xrCore/stream_reader.h"
#include "../../xrCore/tex_load_context.h"
#include "../xrRenderDX10/TextureMips.h"

#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(default:4995)

// The renderer's distance thresholds (r__dsgraph_build.cpp, R_calculate.cpp, r4.cpp)
extern float r_ssaDISCARD;
extern float r_ssaLOD_B;
extern float r_dtex_range;

std::atomic<u32>* g_res_stream_stamps = nullptr;
bool g_res_stream_sample_frame = false;

namespace
{
// The nearest a visual's surface counts as, in metres: closer than this, every texture
// wants its top mip anyway
constexpr float near_distance = 0.5f;
// Demand is kept as log2 of the texels per UV unit a texture needs, in 1/16 mip steps,
// offset so 0 means "no demand": q = (log2(N) + q_offset) * 16
constexpr float q_offset = 32.f;
constexpr u16 q_steps = 16;

u16 quantize(float texels)
{
	if (!(texels > 0.f))
		return 0;
	const float q = (std::log2(texels) + q_offset) * float(q_steps);
	if (q < 1.f)
		return 1;
	if (q > 65535.f)
		return 65535;
	return u16(q);
}

float dequantize_log2(u16 q)
{
	return float(q) / float(q_steps) - q_offset;
}

enum stream_source : u8
{
	tss_none = 0,
	tss_vis,
	tss_prox,
	tss_dyn
};

// One window's maximum for one source. Valid while win is the current window or the one
// before it.
struct window_slot
{
	u32 win = u32(-1);
	u16 q = 0;
};

IC void slot_put(window_slot (&slots)[2], u32 win, u16 q)
{
	window_slot& s = slots[win & 1];
	if (s.win != win)
	{
		s.win = win;
		s.q = 0;
	}
	if (q > s.q)
		s.q = q;
}

IC u16 slot_max(const window_slot (&slots)[2], u32 win)
{
	u16 q = 0;
	for (const window_slot& s : slots)
	{
		if ((s.win == win || s.win + 1 == win) && s.q > q)
			q = s.q;
	}
	return q;
}

// A texture referenced by the table. Render thread only; the worker writes only its own
// pass arrays.
struct stream_texture
{
	CTexture* T = nullptr;
	ref_texture hold;		// keeps T while the table names it
	float k_min = 1.f;		// the smallest tiling it was drawn with (dynamic records)
	bool candidate = false;
	window_slot vis[2], prox[2], dyn[2];
	// The frame a demotion's condition started to hold (0: it doesn't)
	u32 demote_since = 0;
	// A candidate never loaded has no surface to size it by: its file header, read at the
	// table build. log2 of the top size, the normal lod and the most a load skips (at
	// least normal).
	bool probed = false;
	u32 probe_w = 0, probe_h = 0, probe_mips = 0, probe_format = 0;
	float probe_log2_w = 0.f;
	u8 probe_normal = 0;
	u8 probe_most = 0;
	// After the last merge: each source's maximum over the window, the effective demand,
	// its source and the wanted lod (0xFF: none)
	u16 m_vis = 0, m_prox = 0, m_dyn = 0, m_eff = 0;
	u8 source = tss_none;
	u8 wanted = 0xFF;
};

struct stream_target
{
	u32 tex;
	float k;
};

struct target_span
{
	u32 first = 0;
	u32 count = 0;
};

// Element slots: rimp_select_sh_static picks E[0] (HQ) or E[1] (LQ), and for SSS terrain
// E[3] past 240 m
constexpr u32 element_slots = 3;
constexpr u32 element_ids[element_slots] = {0, 1, 3};

struct stream_instance
{
	Fvector P;
	float R;
	float D;				// world metres per base UV unit
	u32 lod_parent;			// index in lod_parents, -1 if none
	target_span spans[element_slots];
	bool landscape;
	bool no_discard;		// eIgnoreOptimization or an emissive element: never SSA-discarded
};

struct lod_parent
{
	Fvector P;
	float R;
	float lod_factor;
};

// What the worker reads besides the table: taken on the render thread when a pass starts
struct pass_snapshot
{
	Fvector cam;
	float E;
	float ssa_discard;
	float ssa_lod_b;
	float dtex_range;
	float terrain_hq;
	u32 frame;
	u32 window;
};

struct stream_table
{
	xr_vector<stream_instance> instances;
	xr_vector<lod_parent> lod_parents;
	xr_vector<stream_target> targets;
	xr_vector<stream_texture> textures;
	std::unique_ptr<std::atomic<u32>[]> stamps;
	// The worker's results, owned by it from start to done
	xr_vector<u16> pass_vis, pass_prox;
	pass_snapshot pass;
};

std::unique_ptr<stream_table> g_table;
bool g_level_ready = false;
// Set when a build was attempted for this level, so a failure isn't retried every frame
bool g_build_attempted = false;

xr_task_group g_worker_group;
std::atomic<bool> g_worker_busy{false};
std::atomic<bool> g_worker_done{false};

// Eye distance: screen pixels per metre at 1 m, for the main view and the scope viewport
float g_e_main = 0.f;
float g_e_svp = 0.f;
u32 g_e_svp_frame = 0;
Fvector g_cam_main = {0.f, 0.f, 0.f};

float eye_distance()
{
	const float half_fov = deg2rad(Device.fFOV) * 0.5f;
	const float t = std::tan(half_fov);
	return t > EPS ? float(Device.dwHeight) * 0.5f / t : 0.f;
}

float transform_scale(const Fmatrix& m)
{
	const float sx = m.i.magnitude();
	const float sy = m.j.magnitude();
	const float sz = m.k.magnitude();
	return _max(sx, _max(sy, sz));
}

float half_to_float(u16 h)
{
	const u32 sign = (h >> 15) & 1;
	const u32 exponent = (h >> 10) & 0x1F;
	const u32 mantissa = h & 0x3FF;
	float v;
	if (exponent == 0)
		v = std::ldexp(float(mantissa), -24);
	else if (exponent == 31)
		v = mantissa ? NAN : INFINITY;
	else
		v = std::ldexp(float(mantissa | 0x400), int(exponent) - 25);
	return sign ? -v : v;
}

// Where POSITION and TEXCOORD0 are in a vertex, and how TEXCOORD0 is stored
struct vertex_layout
{
	u32 stride = 0;
	u32 pos_offset = 0;
	u32 uv_offset = 0;
	u8 uv_type = 0;		// D3DDECLTYPE
	bool valid = false;
	// UV units per integer step of a SHORT2/SHORT4 TEXCOORD0. Static level geometry:
	// 1/1024 (unpack_tc_base: (tc + fraction) * 32 / 32768; the fraction is under one step
	// and is left out). Trees: 1/FTreeVisual_quant, 1/2048 (the tree vertex shaders take
	// tc * consts, and FTreeVisual::Render sets consts.xy to 1/FTreeVisual_quant).
	float short_scale = 1.f / 1024.f;
};

bool uv_type_known(u8 type)
{
	switch (type)
	{
	case D3DDECLTYPE_FLOAT2:
	case D3DDECLTYPE_FLOAT3:
	case D3DDECLTYPE_FLOAT4:
	case D3DDECLTYPE_SHORT2:
	case D3DDECLTYPE_SHORT4:
	case D3DDECLTYPE_FLOAT16_2:
	case D3DDECLTYPE_FLOAT16_4:
		return true;
	default:
		return false;
	}
}

vertex_layout layout_from_decl(const D3DVERTEXELEMENT9* dcl, u32 stride)
{
	vertex_layout l;
	l.stride = stride;
	bool pos = false, uv = false;
	for (const D3DVERTEXELEMENT9* e = dcl; e->Stream != 0xFF; ++e)
	{
		if (e->Stream != 0)
			continue;
		if (e->Usage == D3DDECLUSAGE_POSITION && e->UsageIndex == 0 &&
			(e->Type == D3DDECLTYPE_FLOAT3 || e->Type == D3DDECLTYPE_FLOAT4))
		{
			l.pos_offset = e->Offset;
			pos = true;
		}
		else if (e->Usage == D3DDECLUSAGE_TEXCOORD && e->UsageIndex == 0 && uv_type_known(u8(e->Type)))
		{
			l.uv_offset = e->Offset;
			l.uv_type = u8(e->Type);
			uv = true;
		}
	}
	l.valid = pos && uv && stride > 0;
	return l;
}

IC void read_uv(const u8* v, const vertex_layout& l, float& u, float& w)
{
	const u8* p = v + l.uv_offset;
	switch (l.uv_type)
	{
	case D3DDECLTYPE_SHORT2:
	case D3DDECLTYPE_SHORT4:
	{
		s16 s[2];
		memcpy(s, p, sizeof(s));
		u = float(s[0]) * l.short_scale;
		w = float(s[1]) * l.short_scale;
		break;
	}
	case D3DDECLTYPE_FLOAT16_2:
	case D3DDECLTYPE_FLOAT16_4:
	{
		u16 h[2];
		memcpy(h, p, sizeof(h));
		u = half_to_float(h[0]);
		w = half_to_float(h[1]);
		break;
	}
	default:
	{
		float f[2];
		memcpy(f, p, sizeof(f));
		u = f[0];
		w = f[1];
		break;
	}
	}
}

// World metres per base UV unit over a triangle list, area weighted; 0 if it can't be told
// (no UV area, or nothing valid). vertices: the buffer from vertex 0; indices are relative
// to base_vertex.
float density_of(const u8* vertices, u32 vertex_count, const vertex_layout& l, const u16* indices,
	u32 index_count, u32 base_vertex)
{
	double world = 0.0, uv = 0.0;
	for (u32 i = 0; i + 2 < index_count; i += 3)
	{
		const u32 a = base_vertex + indices[i];
		const u32 b = base_vertex + indices[i + 1];
		const u32 c = base_vertex + indices[i + 2];
		if (a >= vertex_count || b >= vertex_count || c >= vertex_count)
			continue;
		const u8* va = vertices + size_t(a) * l.stride;
		const u8* vb = vertices + size_t(b) * l.stride;
		const u8* vc = vertices + size_t(c) * l.stride;
		Fvector pa, pb, pc;
		memcpy(&pa, va + l.pos_offset, sizeof(Fvector));
		memcpy(&pb, vb + l.pos_offset, sizeof(Fvector));
		memcpy(&pc, vc + l.pos_offset, sizeof(Fvector));
		float ua, wa, ub, wb, uc, wc;
		read_uv(va, l, ua, wa);
		read_uv(vb, l, ub, wb);
		read_uv(vc, l, uc, wc);
		Fvector e1, e2, n;
		e1.sub(pb, pa);
		e2.sub(pc, pa);
		n.crossproduct(e1, e2);
		const double area_world = 0.5 * double(n.magnitude());
		const double area_uv = 0.5 * std::abs(double(ub - ua) * double(wc - wa) - double(uc - ua) * double(wb - wa));
		if (!std::isfinite(area_world) || !std::isfinite(area_uv))
			continue;
		world += area_world;
		uv += area_uv;
	}
	if (uv < 1e-12 || world < 1e-12)
		return 0.f;
	return float(std::sqrt(world / uv));
}

// The texture's top size (geometric mean of width and height at lod 0) as log2, from the
// size of the surface last loaded and the lod it was loaded at. False if no size is known.
bool top_size_log2(const CTexture* T, float& log2_w)
{
	if (!T->res_size_valid.load(std::memory_order_acquire))
		return false;
	const u32 w = T->res_width.load(std::memory_order_relaxed);
	const u32 h = T->res_height.load(std::memory_order_relaxed);
	if (!w || !h)
		return false;
	log2_w = 0.5f * std::log2(float(w) * float(h)) + float(T->res_loaded_lod.load(std::memory_order_relaxed));
	return true;
}

// The wanted lod for a demand q (0xFF if none or no size), clamped to the texture's
// normal lod and its most skippable mips
u8 wanted_lod(const CTexture* T, u16 q, int bias)
{
	float log2_w;
	if (!q || !top_size_log2(T, log2_w))
		return 0xFF;
	int lod = int(std::floor(log2_w - dequantize_log2(q))) + bias;
	const int normal = int(T->res_normal_lod.load(std::memory_order_relaxed));
	const int most = _max(int(T->max_lod), normal);
	clamp(lod, normal, most);
	return u8(lod);
}

// wanted_lod() for a table texture; a never-loaded one is sized by its file header
u8 wanted_for(const stream_texture& st, u16 q, int bias)
{
	const CTexture* T = st.T;
	if (T->res_size_valid.load(std::memory_order_acquire))
		return wanted_lod(T, q, bias);
	if (!q || !st.probed)
		return 0xFF;
	int lod = int(std::floor(st.probe_log2_w - dequantize_log2(q))) + bias;
	clamp(lod, int(st.probe_normal), int(st.probe_most));
	return u8(lod);
}

// A texture's effective demand from its window maxima, with prox counted hidden mips
// coarser; the source that gave it
u16 effective_demand(const stream_texture& st, int hidden, u8& source)
{
	const int prox = st.m_prox ? _max(1, int(st.m_prox) - hidden * int(q_steps)) : 0;
	u16 q = st.m_vis;
	source = q ? tss_vis : tss_none;
	if (st.m_dyn > q)
	{
		q = st.m_dyn;
		source = tss_dyn;
	}
	if (prox > int(q))
	{
		q = u16(prox);
		source = tss_prox;
	}
	return q;
}

// ---------------------------------------------------------------------------------
// Table build
// ---------------------------------------------------------------------------------

bool is_leaf(const dxRender_Visual* V)
{
	switch (V->Type)
	{
	case MT_NORMAL:
	case MT_PROGRESSIVE:
	case MT_TREE_ST:
	case MT_TREE_PM:
		return true;
	default:
		return false;
	}
}

IRender_Mesh* mesh_of(dxRender_Visual* V)
{
	switch (V->Type)
	{
	case MT_NORMAL:
	case MT_PROGRESSIVE:
		return static_cast<Fvisual*>(V);
	case MT_TREE_ST:
	case MT_TREE_PM:
		return static_cast<FTreeVisual*>(V);
	default:
		return nullptr;
	}
}

bool is_tree(const dxRender_Visual* V)
{
	return V->Type == MT_TREE_ST || V->Type == MT_TREE_PM;
}

void mark_lod_children(IRenderVisual* iv, u32 parent, xr_unordered_map<dxRender_Visual*, u32>& lod_of)
{
	dxRender_Visual* V = static_cast<dxRender_Visual*>(iv);
	if (!V)
		return;
	if (is_leaf(V))
	{
		lod_of.emplace(V, parent);
		return;
	}
	if (V->Type == MT_HIERRARHY || V->Type == MT_LOD)
	{
		for (IRenderVisual* child : static_cast<FHierrarhyVisual*>(V)->children)
			mark_lod_children(child, parent, lod_of);
	}
}

bool name_equal(const shared_str& a, const shared_str& b)
{
	return a.size() && b.size() && 0 == _stricmp(a.c_str(), b.c_str());
}

// The stream textures one element draws with, each with its tiling against the base UV:
// a detail texture (or its bump) named by another texture of the element gets that
// texture's detail scale; everything else 1
class span_builder
{
public:
	span_builder(stream_table& table, xr_unordered_map<CTexture*, u32>& index_of)
		: m_table(table), m_index_of(index_of) {}

	target_span get(ShaderElement* E)
	{
		if (!E)
			return {};
		auto it = m_spans.find(E);
		if (it != m_spans.end())
			return it->second;
		target_span span = build(E);
		m_spans.emplace(E, span);
		return span;
	}

private:
	target_span build(ShaderElement* E)
	{
		xr_vector<CTexture*> textures;
		for (const ref_pass& pass : E->passes)
		{
			if (!pass._get() || !pass->T._get())
				continue;
			for (const auto& slot : *pass->T._get())
			{
				CTexture* T = slot.second._get();
				if (!T || res_always_legacy_name(T->cName.c_str()))
					continue;
				if (std::find(textures.begin(), textures.end(), T) == textures.end())
					textures.push_back(T);
			}
		}

		// Detail associations within the element
		CTextureDescrMngr& descr = dxRenderDeviceRender::Instance().Resources->m_textures_description;
		struct detail { shared_str name, bump, bump_x; float scale; };
		xr_vector<detail> details;
		for (CTexture* T : textures)
		{
			shared_str detail_name;
			const float scale = descr.GetDetailScale(T->cName, detail_name);
			if (scale > 0.f && detail_name.size())
			{
				detail d;
				d.name = detail_name;
				d.bump = descr.GetBumpName(detail_name);
				if (d.bump.size())
				{
					string_path bx;
					xr_strconcat(bx, d.bump.c_str(), "#");
					d.bump_x = bx;
				}
				d.scale = scale;
				details.push_back(d);
			}
		}

		target_span span;
		span.first = u32(m_table.targets.size());
		for (CTexture* T : textures)
		{
			float k = 1.f;
			for (const detail& d : details)
			{
				if (name_equal(T->cName, d.name) || name_equal(T->cName, d.bump) || name_equal(T->cName, d.bump_x))
				{
					k = d.scale;
					break;
				}
			}
			const u32 index = texture_index(T);
			stream_texture& st = m_table.textures[index];
			st.k_min = _min(st.k_min, k);
			m_table.targets.push_back({index, k});
		}
		span.count = u32(m_table.targets.size()) - span.first;
		return span;
	}

	u32 texture_index(CTexture* T)
	{
		auto it = m_index_of.find(T);
		if (it != m_index_of.end())
			return it->second;
		const u32 index = u32(m_table.textures.size());
		stream_texture st;
		st.T = T;
		st.hold = ref_texture(T);
		m_table.textures.push_back(st);
		m_index_of.emplace(T, index);
		return index;
	}

	stream_table& m_table;
	xr_unordered_map<CTexture*, u32>& m_index_of;
	xr_unordered_map<ShaderElement*, target_span> m_spans;
};

// Reads level.geom one vertex buffer at a time and sets each instance's density. Instances
// whose buffers can't be read or decoded keep 0.
void compute_densities(stream_table& table, const xr_vector<dxRender_Visual*>& leaves)
{
	PROF_EVENT("res_stream UV density");
	// The buffers each leaf draws from, by index into CRender::nVB/nIB
	xr_unordered_map<ID3DVertexBuffer*, u32> vb_index;
	xr_unordered_map<ID3DIndexBuffer*, u32> ib_index;
	for (u32 i = 0; i < RImplementation.nVB.size(); ++i)
		vb_index.emplace(RImplementation.nVB[i], i);
	for (u32 i = 0; i < RImplementation.nIB.size(); ++i)
		ib_index.emplace(RImplementation.nIB[i], i);

	struct work { u32 instance; u32 ib; };
	xr_vector<xr_vector<work>> by_vb(RImplementation.nVB.size());
	for (u32 i = 0; i < leaves.size(); ++i)
	{
		IRender_Mesh* M = mesh_of(leaves[i]);
		if (!M)
			continue;
		auto v = vb_index.find(M->p_rm_Vertices);
		auto x = ib_index.find(M->p_rm_Indices);
		if (v == vb_index.end() || x == ib_index.end())
			continue;
		by_vb[v->second].push_back({i, x->second});
	}

	CStreamReader* geom = FS.rs_open("$level$", "level.geom");
	if (!geom)
		return;
	CStreamReader* ibs = geom->open_chunk(fsL_IB);
	CStreamReader* vbs = geom->open_chunk(fsL_VB);
	if (!ibs || !vbs)
	{
		if (ibs) ibs->close();
		if (vbs) vbs->close();
		FS.r_close(geom);
		return;
	}

	// Where each index buffer starts in its chunk, and its index count
	const u32 ib_count = ibs->r_u32();
	xr_vector<u32> ib_offset(ib_count), ib_size(ib_count);
	for (u32 i = 0; i < ib_count; ++i)
	{
		ib_size[i] = ibs->r_u32();
		ib_offset[i] = ibs->tell();
		ibs->advance(int(ib_size[i] * 2));
	}

	// Trees share geometry between instances: density once per geometry, at scale 1
	struct geometry_key
	{
		u32 vb, vbase, ib, ibase, icount;
		bool operator==(const geometry_key& o) const
		{
			return vb == o.vb && vbase == o.vbase && ib == o.ib && ibase == o.ibase && icount == o.icount;
		}
	};
	struct geometry_hash
	{
		size_t operator()(const geometry_key& k) const
		{
			size_t h = k.vb;
			h = h * 31 + k.vbase;
			h = h * 31 + k.ib;
			h = h * 31 + k.ibase;
			h = h * 31 + k.icount;
			return h;
		}
	};
	xr_unordered_map<geometry_key, float, geometry_hash> tree_density;

	const u32 vb_count = vbs->r_u32();
	const u32 decl_buffer = (MAXD3DDECLLENGTH + 1) * sizeof(D3DVERTEXELEMENT9);
	D3DVERTEXELEMENT9* dcl = (D3DVERTEXELEMENT9*)_alloca(decl_buffer);
	xr_vector<u8> vertices;
	xr_vector<u16> indices;
	for (u32 vb = 0; vb < vb_count; ++vb)
	{
		// As CRender::LoadBuffers reads it
		vbs->r(dcl, decl_buffer);
		vbs->advance(-int(decl_buffer));
		const u32 dcl_len = D3DXGetDeclLength(dcl) + 1;
		vbs->advance(int(dcl_len * sizeof(D3DVERTEXELEMENT9)));
		const u32 vcount = vbs->r_u32();
		const u32 vsize = D3DXGetDeclVertexSize(dcl, 0);
		const u32 data_size = vcount * vsize;

		if (vb >= by_vb.size() || by_vb[vb].empty())
		{
			vbs->advance(int(data_size));
			continue;
		}
		const vertex_layout layout = layout_from_decl(dcl, vsize);
		vertex_layout tree_layout = layout;
		tree_layout.short_scale = 1.f / float(FTreeVisual_quant);
		if (!layout.valid)
		{
			vbs->advance(int(data_size));
			continue;
		}
		vertices.resize(data_size);
		vbs->r(vertices.data(), data_size);

		for (const work& w : by_vb[vb])
		{
			dxRender_Visual* V = leaves[w.instance];
			IRender_Mesh* M = mesh_of(V);
			if (w.ib >= ib_count || M->iBase + M->iCount > ib_size[w.ib])
				continue;
			const bool tree = is_tree(V);
			geometry_key key = {vb, M->vBase, w.ib, M->iBase, M->iCount};
			float D = 0.f;
			bool cached = false;
			if (tree)
			{
				auto it = tree_density.find(key);
				if (it != tree_density.end())
				{
					D = it->second;
					cached = true;
				}
			}
			if (!cached)
			{
				indices.resize(M->iCount);
				ibs->seek(int(ib_offset[w.ib] + M->iBase * 2));
				ibs->r(indices.data(), M->iCount * 2);
				D = density_of(vertices.data(), vcount, tree ? tree_layout : layout, indices.data(), M->iCount, M->vBase);
				if (tree)
				{
					tree_density.emplace(key, D);
				}
			}
			if (tree && D > 0.f)
				D *= transform_scale(static_cast<FTreeVisual*>(V)->get_xform());
			table.instances[w.instance].D = D;
		}
	}

	ibs->close();
	vbs->close();
	FS.r_close(geom);
}

void arrival_prepare(stream_table& table);

void build_table()
{
	PROF_EVENT("res_stream build_table");

	auto table = std::make_unique<stream_table>();
	const xr_vector<dxRender_Visual*>& visuals = RImplementation.Visuals;

	// Leaves under an MT_LOD are drawn only while the LOD shows its children
	xr_unordered_map<dxRender_Visual*, u32> lod_of;
	for (dxRender_Visual* V : visuals)
	{
		if (!V || V->Type != MT_LOD)
			continue;
		const FLOD* L = static_cast<const FLOD*>(V);
		const u32 parent = u32(table->lod_parents.size());
		table->lod_parents.push_back({V->vis.sphere.P, V->vis.sphere.R, L->lod_factor});
		for (IRenderVisual* child : static_cast<FHierrarhyVisual*>(V)->children)
			mark_lod_children(child, parent, lod_of);
	}

	xr_vector<dxRender_Visual*> leaves;
	xr_unordered_map<CTexture*, u32> index_of;
	span_builder spans(*table, index_of);
	for (dxRender_Visual* V : visuals)
	{
		if (!V || !is_leaf(V) || !V->shader._get())
			continue;
		stream_instance inst = {};
		inst.P = V->vis.sphere.P;
		inst.R = V->vis.sphere.R;
		inst.D = 0.f;
		auto lod = lod_of.find(V);
		inst.lod_parent = lod == lod_of.end() ? u32(-1) : lod->second;
		Shader* S = V->shader._get();
		inst.landscape = S->E[0] && S->E[0]->flags.isLandscape;
		inst.no_discard = V->flags.test(IRenderVisualFlags::eIgnoreOptimization) ||
			(S->E[4] && S->E[4]->flags.bEmissive);
		for (u32 e = 0; e < element_slots; ++e)
			inst.spans[e] = spans.get(S->E[element_ids[e]]._get());
		V->stream_instance = u32(table->instances.size());
		table->instances.push_back(inst);
		leaves.push_back(V);
	}

	compute_densities(*table, leaves);

	// Fallback density for each instance with no computed density
	for (stream_instance& inst : table->instances)
	{
		if (!(inst.D > 0.f))
		{
			inst.D = 2.f * inst.R;
		}
	}

	// Level candidates (the level class): created with level_load innermost, not in another
	// class, loaded through the plain 2D path when it was loaded
	for (u32 i = 0; i < table->textures.size(); ++i)
	{
		stream_texture& st = table->textures[i];
		CTexture* T = st.T;
		T->res_stream_index = i;
		const u8 res_class = T->res_class.load(std::memory_order_relaxed);
		st.candidate = T->res_create_context == tlc_level_load &&
			(res_class == trc_legacy || res_class == trc_level) &&
			(!T->loaded_once || T->res_plain_2d.load(std::memory_order_relaxed));
		// The candidates are the level class (effective while r__tex_res_level is
		// on). Decided here, after every other class had its chance at creation: the
		// first class to claim a texture keeps it.
		if (st.candidate)
			T->res_class.store(trc_level, std::memory_order_relaxed);
	}

	const u32 count = u32(table->instances.size());
	table->stamps.reset(new std::atomic<u32>[count ? count : 1]);
	for (u32 i = 0; i < count; ++i)
		table->stamps[i].store(0, std::memory_order_relaxed);
	table->pass_vis.assign(table->textures.size(), 0);
	table->pass_prox.assign(table->textures.size(), 0);

	g_res_stream_stamps = table->stamps.get();
	// The level load's deferred creations: candidates wait for the arrival,
	// the rest are queued now
	arrival_prepare(*table);
	g_table = std::move(table);
}

// ---------------------------------------------------------------------------------
// Worker pass and merge
// ---------------------------------------------------------------------------------

// One instance as the worker sees it. False if the renderer would not draw it; else the
// element slot it draws with, its surface distance d
// (at least near_distance) and S, its screen pixels per base UV unit.
bool instance_demand(const stream_table& table, const stream_instance& inst, const pass_snapshot& s,
	u32& element, float& d, float& S)
{
	const float dist_sq = s.cam.distance_to_sqr(inst.P) + EPS;
	// As r_dsgraph_insert_static: not drawn under the SSA discard
	if (!inst.no_discard && inst.R * inst.R / dist_sq < s.ssa_discard)
	{
		return false;
	}
	// As add_Static: an MT_LOD shows its billboard, not its children
	if (inst.lod_parent != u32(-1))
	{
		const lod_parent& L = table.lod_parents[inst.lod_parent];
		const float lod_ssa = L.R * L.R / (s.cam.distance_to_sqr(L.P) + EPS) * L.lod_factor;
		if (lod_ssa <= s.ssa_lod_b)
		{
			return false;
		}
	}
	// As rimp_select_sh_static
	const float center = _sqrt(dist_sq);
	const float surface = center - inst.R;
	if (inst.landscape)
		element = surface > 240.f ? 2 : (surface < s.terrain_hq ? 0 : 1);
	else
		element = surface < s.dtex_range ? 0 : 1;
	d = _max(surface, near_distance);
	S = inst.D * s.E / d;
	return true;
}

// The current view and renderer thresholds, as a pass reads them
void fill_snapshot(pass_snapshot& s, u32 frame, u32 window)
{
	s.cam = g_cam_main;
	const bool svp_recent = g_e_svp_frame && frame - g_e_svp_frame <= window;
	s.E = svp_recent ? _max(g_e_main, g_e_svp) : g_e_main;
	s.ssa_discard = r_ssaDISCARD;
	s.ssa_lod_b = r_ssaLOD_B;
	s.dtex_range = r_dtex_range;
	s.terrain_hq = ps_ssfx_terrain_quality.x * 10.f;
	s.frame = frame;
	s.window = window;
}

void worker_pass(stream_table* table)
{
	PROF_EVENT("res_stream worker_pass");
	const pass_snapshot& s = table->pass;
	std::fill(table->pass_vis.begin(), table->pass_vis.end(), u16(0));
	std::fill(table->pass_prox.begin(), table->pass_prox.end(), u16(0));
	const u32 visible_after = s.frame > s.window ? s.frame - s.window : 0;

	for (u32 i = 0; i < table->instances.size(); ++i)
	{
		const stream_instance& inst = table->instances[i];
		u32 element;
		float d, S;
		if (!instance_demand(*table, inst, s, element, d, S))
			continue;
		const target_span& span = inst.spans[element];
		if (!span.count)
			continue;
		const bool visible = table->stamps[i].load(std::memory_order_relaxed) > visible_after;
		xr_vector<u16>& out = visible ? table->pass_vis : table->pass_prox;
		for (u32 t = span.first; t < span.first + span.count; ++t)
		{
			const stream_target& target = table->targets[t];
			const u16 q = quantize(S / target.k);
			if (q > out[target.tex])
				out[target.tex] = q;
		}
	}
	g_worker_done.store(true, std::memory_order_release);
}

// The global level bias the pressure pass sets (+1, then +2) while pressure stays
// above the target once every class tier is spent, and the frames it last changed and a
// merge last ran: it changes again only once a merge has applied it and it has dwelt
// r__tex_stream_bias_dwell frames. Render thread.
struct level_bias_state
{
	int bias = 0;
	u32 change_frame = 0;
	u32 merge_frame = 0;
};
level_bias_state g_level_bias;

// Every bias change goes through here
void bias_change(int bias)
{
	clamp(bias, 0, 2);
	if (bias == g_level_bias.bias)
		return;
	g_level_bias.bias = bias;
	g_level_bias.change_frame = Device.dwFrame;
}

// Render thread: recomputes each texture's window maxima, effective demand and wanted lod
void merge(stream_table& table, bool with_pass)
{
	const u32 window = u32(_max(ps_r__tex_stream_window, 1));
	const u32 frame = with_pass ? table.pass.frame : Device.dwFrame;
	const u32 win = frame / window;
	const u32 now_win = Device.dwFrame / window;
	// The pressure pass's global level bias counts on top of the cvar
	const int bias = ps_r__tex_stream_bias + g_level_bias.bias;
	g_level_bias.merge_frame = Device.dwFrame;
	for (u32 i = 0; i < table.textures.size(); ++i)
	{
		stream_texture& st = table.textures[i];
		if (with_pass)
		{
			if (table.pass_vis[i])
			{
				slot_put(st.vis, win, table.pass_vis[i]);
			}
			if (table.pass_prox[i])
				slot_put(st.prox, win, table.pass_prox[i]);
		}
		st.m_vis = slot_max(st.vis, now_win);
		st.m_prox = slot_max(st.prox, now_win);
		st.m_dyn = slot_max(st.dyn, now_win);
		st.m_eff = effective_demand(st, ps_r__tex_stream_hidden_bias, st.source);
		st.wanted = wanted_for(st, st.m_eff, bias);
		st.T->res_stream_wanted.store(st.wanted, std::memory_order_relaxed);
	}
}

// The promotion byte budget of the level class (r__tex_res_level_swap_mb per frame; negative
// after an overdraft), and the frame it was last topped up
struct level_stats
{
	s64 budget = 0;
	u32 budget_frame = 0;
};
level_stats g_level;

u64 bytes_at(CTexture* T, int target);

// Render thread, after a pass is merged: moves each loaded level-class
// texture towards its wanted lod through the texture swap queue.
// - Promotion as soon as wanted < loaded, with headroom: to max(wanted - margin, normal),
//   so walking towards an object costs one swap per margin + 1 mips, not one per mip.
//   Seen (vis or dyn) with a deficit of 2 or more mips at tlp_now, of 1 at tlp_soon; prox
//   only at tlp_background. Queued by priority, then deficit x bytes, while the byte
//   budget lasts (r__tex_res_level_swap_mb per frame); the rest wait for the next pass.
// - Demotion once wanted >= loaded + 1 has held for r__tex_stream_demote_hold frames, to
//   wanted - margin (never finer than the normal lod); with no demand, to the class floor.
// Apply() promotes only a level texture with no demand recorded.
void level_act(stream_table& table, u32 frame)
{
	if (!ps_r__tex_res_level)
	{
		bias_change(0);
		return;
	}
	const int margin = ps_r__tex_stream_margin;
	const u32 hold = u32(_max(ps_r__tex_stream_demote_hold, 1));
	const int floor = _min(_max(ps_r__tex_res_level_floor, 1), 4);

	// Top up the byte budget for the frames since the last pass, at most two intervals'
	// worth, so a long gap doesn't release a burst
	const s64 cap = s64(ps_r__tex_res_level_swap_mb) * 1024 * 1024;
	const u32 interval = u32(_max(ps_r__tex_stream_interval, 1));
	if (cap > 0)
	{
		const u32 frames = g_level.budget_frame ? _min(frame - g_level.budget_frame, 2 * interval) : interval;
		g_level.budget = _min(g_level.budget + cap * s64(frames), cap * s64(2 * interval));
	}
	g_level.budget_frame = frame;

	struct promotion
	{
		CTexture* T;
		u64 order;		// deficit x bytes at the target
		u64 bytes;
		u8 target;
		texture_load_priority priority;
	};
	xr_vector<promotion> promotions;

	for (stream_texture& st : table.textures)
	{
		CTexture* T = st.T;
		if (T->res_class.load(std::memory_order_relaxed) != trc_level || !T->is_loaded())
		{
			st.demote_since = 0;
			continue;
		}
		const int loaded = int(T->res_loaded_lod.load(std::memory_order_relaxed));
		// Not on the swap path (or no mip chain known), or a swap already on its way
		if (!T->res_plain_2d.load(std::memory_order_relaxed) || !T->mips_full ||
			T->res_pending_state.load(std::memory_order_relaxed) != tps_none)
			continue;

		const int normal = int(T->res_normal_lod.load(std::memory_order_relaxed));
		const int most = _max(int(T->max_lod), normal);
		if (st.wanted != 0xFF && int(st.wanted) < loaded)
		{
			st.demote_since = 0;
			// A promotion from this loaded lod already failed to leave it
			if (loaded == int(T->res_promote_futile.load(std::memory_order_relaxed)))
				continue;
			const bool seen = st.source == tss_vis || st.source == tss_dyn;
			const int deficit = loaded - int(st.wanted);
			const u8 target = u8(_max(int(st.wanted) - margin, normal));
			const u64 bytes = bytes_at(T, target);
			const texture_load_priority priority = !seen ? tlp_background : deficit >= 2 ? tlp_now : tlp_soon;
			promotions.push_back({T, u64(deficit) * bytes, bytes, target, priority});
			continue;
		}
		int target;
		if (st.wanted == 0xFF)
			target = _min(_max(floor, normal), most);
		else if (int(st.wanted) >= loaded + 1)
			target = _max(int(st.wanted) - margin, normal);
		else
			target = loaded;
		if (target <= loaded || T->res_pinned())
		{
			st.demote_since = 0;
			continue;
		}
		if (!st.demote_since)
		{
			st.demote_since = frame ? frame : 1;
			continue;
		}
		if (frame - st.demote_since < hold)
			continue;
		st.demote_since = 0;
		texture_swap_queue(T, u8(target), tlp_background);
	}

	// By priority, then the largest deficit x bytes; the loader takes each priority in
	// the order queued. The first request of a pass with budget left always goes (an
	// overdraft is paid off by the next passes), so no texture is too large to promote.
	std::sort(promotions.begin(), promotions.end(), [](const promotion& a, const promotion& b)
	{
		if (a.priority != b.priority)
			return a.priority < b.priority;
		return a.order > b.order;
	});
	for (const promotion& p : promotions)
	{
		if (cap > 0 && g_level.budget <= 0)
		{
			continue;
		}
		if (!texture_swap_queue(p.T, p.target, p.priority))
			continue;
		if (cap > 0)
			g_level.budget -= s64(p.bytes);
	}
}

void wait_worker()
{
	if (g_worker_busy.load(std::memory_order_acquire))
	{
		g_worker_group.wait();
		g_worker_busy.store(false, std::memory_order_release);
	}
}

// ---------------------------------------------------------------------------------
// The arrival. Level textures created during the level load are not queued;
// the table build queues those that aren't level candidates, reads the candidates' file
// headers, and leaves them waiting. On the first level frame, demand from the camera
// gives each its arrival lod, max(wanted - margin, normal) or the class floor with no
// demand, and each loads straight at it (floor creation, reading only those mips),
// behind the loading screen's settle.
// ---------------------------------------------------------------------------------

// The deferred creations, until the table build takes them. Any thread adds (under
// _CreateTexture's creationGuard); the build and the releases run on the level load's
// thread.
xrCriticalSection g_deferred_lock;
xr_vector<CTexture*> g_deferred;
// From IGame_Level::Load (res_stream_level_load_start) to the table build
std::atomic<bool> g_defer_open{false};

// Empties the list. A texture leaves it in _DeleteTexture before its memory goes, so each
// one named here still exists, but only those with an owner left are returned. The
// references are dropped after the lock, since the last one takes creationGuard.
xr_vector<ref_texture> take_deferred()
{
	xr_vector<ref_texture> taken;
	xrCriticalSectionGuard guard(g_deferred_lock);
	taken.reserve(g_deferred.size());
	for (CTexture* T : g_deferred)
		if (T->add_ref_if_alive())
			taken.push_back(ref_texture(T, false));
	g_deferred.clear();
	return taken;
}

struct arrival_state
{
	bool pending = false;		// candidates wait for the arrival pass
	xr_vector<u32> items;		// their table indices
};
arrival_state g_arrival;

// A deferred texture leaves the deferral and (unless the level is going) is queued for a
// normal load
void release_one(CTexture* T, bool queue = true)
{
	if (!T->res_level_deferred.exchange(false, std::memory_order_relaxed))
		return;
	T->res_create_lod.store(0xFF, std::memory_order_relaxed);
	// Not ready: DeferredUpload loads it, now that it isn't deferred
	if (queue && RDEVICE.b_is_Ready)
		texture_load_queue(T);
}

// Every deferred creation and every candidate still waiting: a normal load, or at a
// level unload none (they load on their next use, as any unloaded texture)
void release_deferred(bool queue = true)
{
	g_defer_open.store(false, std::memory_order_release);
	for (const ref_texture& T : take_deferred())
		release_one(T._get(), queue);
	if (g_table)
	{
		for (u32 i : g_arrival.items)
		{
			CTexture* T = g_table->textures[i].T;
			release_one(T, queue);
		}
	}
	g_arrival.items.clear();
	g_arrival.pending = false;
}

void arrival_prepare(stream_table& table)
{
	g_defer_open.store(false, std::memory_order_release);
	const xr_vector<ref_texture> deferred = take_deferred();
	g_arrival.items.clear();
	g_arrival.pending = false;
	if (deferred.empty())
		return;
	xr_vector<u32> items;
	for (const ref_texture& owned : deferred)
	{
		CTexture* T = owned._get();
		if (!T->res_level_deferred.load(std::memory_order_relaxed))
			continue;
		const u32 i = T->res_stream_index;
		if (i < table.textures.size() && table.textures[i].candidate && !T->loaded_once)
			items.push_back(i);
		else
		{
			release_one(T);
		}
	}
	// The headers, on the loader's threads: a few hundred small reads
	xr_parallel_foreach(items.begin(), items.end(), [&table](u32 i)
	{
		stream_texture& st = table.textures[i];
		texture_load_info info;
		if (!texture_header(st.T->cName.c_str(), info) || info.cube || info.depth != 1 || info.array_size != 1 ||
			!info.width || !info.height)
			return;
		st.probe_w = info.width;
		st.probe_h = info.height;
		st.probe_mips = info.mips_full;
		st.probe_format = info.format;
		st.probe_log2_w = 0.5f * std::log2(float(info.width) * float(info.height));
		st.probe_normal = u8(_min(info.normal_lod, 255u));
		st.probe_most = u8(_min(_max(info.max_lod, info.normal_lod), 255u));
		st.probed = true;
	});
	for (u32 i : items)
	{
		stream_texture& st = table.textures[i];
		if (st.probed)
		{
			g_arrival.items.push_back(i);
		}
		else
		{
			release_one(st.T);
		}
	}
	g_arrival.pending = !g_arrival.items.empty();
}

// ---------------------------------------------------------------------------------
// The shared residency settle: one mechanism for the loading
// screen after a level load and for a fast travel's fade. Done when the textures it
// tracks have loaded, the load queue holds nothing at tlp_now or tlp_soon, and (when
// asked) no swap is queued or waiting; or at its time cap. Checked at every
// Device.Begin (res_frame), every level frame and from the loading screen's hold, so a
// frame that never reaches the scene still checks it. The level load's loads are fed in
// waves of r__tex_stream_settle_inflight_mb in flight, so one frame can't take the whole
// arrival and the cap is checked between waves. The cap measures waiting time only: its
// clock starts at the first check after the settle begins, so the frame the settle begins
// in (the first level frame behind the loading screen, seconds long) is not counted.
// ---------------------------------------------------------------------------------

struct settle_item
{
	u32 tex;		// table texture index
	u32 bytes;		// estimated at its arrival lod, from the header
	texture_load_priority priority;
	bool queued;
};

struct settle_state
{
	bool active = false;
	string32 reason = "";
	bool hold_loading = false;	// the loading screen waits for it (CRenderDevice::End)
	bool wait_swaps = false;
	u64 start = 0;				// CPU::QPC() at the first check: the cap's clock
	bool clock_started = false;
	u32 cap_ms = 0;				// 0: none
	xr_vector<settle_item> tracked;	// the arrival's loads, in feed order
	u32 next = 0;				// the first not fed yet
};
// The script's calls come from the game thread; the rest from the render thread
xrCriticalSection g_settle_lock;
settle_state g_settle;
std::atomic<bool> g_settle_active{false};

double qpc_ms(u64 ticks)
{
	return double(ticks) * 1000.0 / double(CPU::qpc_freq);
}

void settle_begin(LPCSTR reason, u32 cap_ms, bool hold_loading, bool wait_swaps, xr_vector<settle_item>&& tracked)
{
	settle_state& S = g_settle;
	S.active = true;
	xr_strcpy(S.reason, reason);
	S.hold_loading = hold_loading && cap_ms > 0;
	S.wait_swaps = wait_swaps;
	S.clock_started = false;
	S.cap_ms = cap_ms;
	S.tracked = std::move(tracked);
	S.next = 0;
	g_settle_active.store(true, std::memory_order_release);
}

// Queues the next tracked loads while the bytes in flight (fed, not done) are under the
// window; one at least when none is in flight. all: every one left (the settle is over).
void settle_feed(u64 inflight, bool all)
{
	settle_state& S = g_settle;
	if (S.next >= S.tracked.size() || !g_table)
		return;
	const u64 window = u64(_max(ps_r__tex_stream_settle_inflight_mb, 1)) * 1024 * 1024;
	while (S.next < S.tracked.size() && (all || !inflight || inflight < window))
	{
		settle_item& item = S.tracked[S.next++];
		CTexture* T = g_table->textures[item.tex].T;
		item.queued = true;
		// Already loading or loaded (a bind got there first, with the arrival lod), or left
		// the level class (a normal load was queued then)
		if (!T->res_level_deferred.exchange(false, std::memory_order_relaxed))
			continue;
		texture_load_queue(T, item.priority);
		inflight += item.bytes;
	}
}

// Under g_settle_lock: ends the settle. A settle that hit its time cap says so once. feed_rest:
// the loads not fed yet are queued now, untracked (not at a level unload).
void settle_finish(bool capped, bool feed_rest = true)
{
	settle_state& S = g_settle;
	if (feed_rest)
		settle_feed(0, true);
	else if (g_table)
	{
		// The level is going: the loads not fed yet stay unloaded and leave the deferral
		for (u32 n = S.next; n < S.tracked.size(); ++n)
		{
			CTexture* T = g_table->textures[S.tracked[n].tex].T;
			T->res_level_deferred.store(false, std::memory_order_relaxed);
			T->res_create_lod.store(0xFF, std::memory_order_relaxed);
		}
	}
	S.active = false;
	g_settle_active.store(false, std::memory_order_release);
	if (capped)
		Msg("! [TexRes] settle '%s' hit its time cap of %u ms", S.reason, S.cap_ms);
	S.tracked.clear();
	S.next = 0;
}

// Render thread: checks the settle, feeds the next wave, and ends it when done or at its
// cap
void settle_tick()
{
	if (!g_settle_active.load(std::memory_order_acquire))
		return;
	xrCriticalSectionGuard guard(g_settle_lock);
	settle_state& S = g_settle;
	if (!S.active)
		return;
	PROF_EVENT("res_stream texture_settle");
	const u64 now = CPU::QPC();
	// The first check starts the cap's clock
	if (!S.clock_started)
	{
		S.clock_started = true;
		S.start = now;
	}
	const double ms = qpc_ms(now - S.start);
	u32 done = 0;
	u64 inflight = 0;
	for (u32 n = 0; n < S.tracked.size(); ++n)
	{
		const settle_item& item = S.tracked[n];
		if (!g_table || item.tex >= g_table->textures.size())
		{
			++done;
			continue;
		}
		const CTexture* T = g_table->textures[item.tex].T;
		const u8 state = T->flags.load_state.load(std::memory_order_acquire);
		// Loaded, or a load that finished and was undone since (nothing left to wait for)
		if (state == CTexture::lsLoaded || (state == CTexture::lsUnloaded && T->loaded_once))
			++done;
		else if (item.queued)
			inflight += item.bytes;
	}
	const u32 pending = u32(S.tracked.size()) - done;
	const u32 queue_now = texture_loads_waiting(tlp_now);
	const u32 queue_soon = texture_loads_waiting(tlp_soon);
	const u32 swaps = texture_swaps_pending();
	const bool settled = !pending && !queue_now && !queue_soon && (!S.wait_swaps || !swaps);
	if (settled)
		settle_finish(false);
	else if (S.cap_ms && ms >= double(S.cap_ms))
		settle_finish(true);
	else
		settle_feed(inflight, false);
}

// Level unload: a settle still running ends without its result
void settle_abort()
{
	if (!g_settle_active.load(std::memory_order_acquire))
		return;
	xrCriticalSectionGuard guard(g_settle_lock);
	if (g_settle.active)
		settle_finish(false, false);
}

// The bytes a never-loaded texture holds at lod, from its header
u32 probe_bytes_at(const stream_texture& st, int lod)
{
	u64 total = 0;
	for (u32 i = u32(_max(lod, 0)); i < st.probe_mips; ++i)
	{
		total += texture_mips::level_bytes(DXGI_FORMAT(st.probe_format), _max(st.probe_w >> i, 1u), _max(st.probe_h >> i, 1u));
	}
	return u32(_min(total, u64(u32(-1))));
}

// The first level frame: demand from the camera, each waiting candidate's arrival lod,
// and the settle begins with the first wave of their loads
void arrival_run(stream_table& table, u32 frame)
{
	PROF_EVENT("res_stream arrival");
	g_arrival.pending = false;
	// A pass inline, from this frame's camera. Nothing has been drawn yet, so all of it is
	// prox; the arrival counts it as seen (no hidden bias), as the precache frames turn
	// the camera all the way round.
	wait_worker();
	g_worker_done.store(false, std::memory_order_relaxed);
	pass_snapshot& s = table.pass;
	fill_snapshot(s, frame, u32(_max(ps_r__tex_stream_window, 1)));
	if (s.E > 0.f)
	{
		worker_pass(&table);
		g_worker_done.store(false, std::memory_order_relaxed);
		merge(table, true);
	}

	const bool on = ps_r__tex_res_level && ps_r__tex_res_level_arrival;
	const int margin = ps_r__tex_stream_margin;
	const int bias = ps_r__tex_stream_bias + g_level_bias.bias;
	const int floor = _min(_max(ps_r__tex_res_level_floor, 1), 4);
	struct ordered
	{
		settle_item item;
		u16 q;
	};
	xr_vector<ordered> order;
	for (u32 i : g_arrival.items)
	{
		stream_texture& st = table.textures[i];
		CTexture* T = st.T;
		if (!T->res_level_deferred.load(std::memory_order_relaxed) || T->loaded_once)
		{
			continue;
		}
		if (!on || T->res_class.load(std::memory_order_relaxed) != trc_level)
		{
			release_one(T);
			continue;
		}
		u8 source;
		const u16 q = effective_demand(st, 0, source);
		const u8 wanted = wanted_for(st, q, bias);
		const int normal = int(st.probe_normal);
		const int most = int(st.probe_most);
		const int target = wanted == 0xFF ? _min(_max(floor, normal), most) : _max(int(wanted) - margin, normal);
		// Set now, so a load that starts before the texture's wave (a bind) uses it too. The
		// texture stays deferred until its wave queues it.
		T->res_create_lod.store(u8(target), std::memory_order_relaxed);
		const u32 at = probe_bytes_at(st, target);
		order.push_back({{i, at, wanted == 0xFF ? tlp_background : tlp_soon, false}, q});
	}
	g_arrival.items.clear();
	// Fed in this order: textures with demand first, the most demanded first; then the
	// ones at the floor
	std::sort(order.begin(), order.end(), [](const ordered& a, const ordered& b)
	{
		if (a.item.priority != b.item.priority)
			return a.item.priority < b.item.priority;
		return a.q > b.q;
	});
	xr_vector<settle_item> tracked;
	tracked.reserve(order.size());
	for (const ordered& o : order)
		tracked.push_back(o.item);
	xrCriticalSectionGuard guard(g_settle_lock);
	if (g_settle.active)
		settle_finish(false);
	settle_begin("level_load", u32(_max(ps_r__tex_stream_settle_ms, 0)), true, false, std::move(tracked));
	settle_feed(0, false);
}

void drop_table()
{
	wait_worker();
	settle_abort();
	release_deferred(false);
	g_arrival = arrival_state();
	g_level = level_stats();
	g_level_bias = level_bias_state();
	g_worker_done.store(false, std::memory_order_relaxed);
	g_res_stream_stamps = nullptr;
	g_res_stream_sample_frame = false;
	if (!g_table)
		return;
	for (stream_texture& st : g_table->textures)
	{
		CTexture* T = st.T;
		T->res_stream_index = u32(-1);
		T->res_stream_wanted.store(0xFF, std::memory_order_relaxed);
		// Back to legacy: one still below its normal lod is promoted on its next bind
		if (T->res_class.load(std::memory_order_relaxed) == trc_level)
			T->res_class.store(trc_legacy, std::memory_order_relaxed);
	}
	for (dxRender_Visual* V : RImplementation.Visuals)
	{
		if (V)
			V->stream_instance = u32(-1);
	}
	g_table.reset();
}

// Bytes of the live surface's mip chain if it were at lod target (top mips skipped),
// summed from its format; ratio fallback when the format isn't sized
u64 bytes_at(CTexture* T, int target)
{
	const int loaded = int(T->res_loaded_lod.load(std::memory_order_relaxed));
	const u32 w = T->res_width.load(std::memory_order_relaxed);
	const u32 h = T->res_height.load(std::memory_order_relaxed);
	const u32 mips = T->res_mips.load(std::memory_order_relaxed);
	const u64 now = T->flags.MemoryUsage.load(std::memory_order_relaxed);
	const int delta = target - loaded;
	const DXGI_FORMAT format = DXGI_FORMAT(T->res_format.load(std::memory_order_relaxed));
	if (!mips || !w || !h || !texture_mips::level_bytes(format, 4, 4))
		return delta >= 0 ? (now >> (2 * _min(delta, 31))) : (now << (2 * _min(-delta, 15)));

	auto mip_bytes = [format](u32 mw, u32 mh) -> u64
	{
		return texture_mips::level_bytes(format, _max(mw, 1u), _max(mh, 1u));
	};
	u64 total = 0;
	if (delta >= 0)
	{
		const u32 first = _min(u32(delta), mips - 1);
		for (u32 i = first; i < mips; ++i)
			total += mip_bytes(w >> i, h >> i);
	}
	else
	{
		for (u32 i = 0; i < mips; ++i)
			total += mip_bytes(w >> i, h >> i);
		for (int j = 1; j <= -delta && j < 16; ++j)
			total += mip_bytes(w << j, h << j);
	}
	return total ? total : now;
}
} // namespace

// ---------------------------------------------------------------------------------
// Public entry points
// ---------------------------------------------------------------------------------

void res_stream_record_dynamic_impl(dxRender_Visual* V, ShaderElement* sh, float distSQ, const Fmatrix* xform)
{
	stream_table* table = g_table.get();
	if (!table || !sh || !res_stream_on())
		return;

	const float scale = xform ? transform_scale(*xform) : 1.f;
	const float R = V->vis.sphere.R * scale;
	const float D = V->stream_density > 0.f ? V->stream_density * scale : 2.f * R;
	const float d = _max(_sqrt(distSQ) - R, near_distance);
	const float E = Device.m_SecondViewport.IsSVPFrame() ? g_e_svp : g_e_main;
	const float S = D * E / d;
	const u32 win = Device.dwFrame / u32(_max(ps_r__tex_stream_window, 1));
	for (const ref_pass& pass : sh->passes)
	{
		if (!pass._get() || !pass->T._get())
			continue;
		for (const auto& slot : *pass->T._get())
		{
			CTexture* T = slot.second._get();
			if (!T || T->res_stream_index == u32(-1) || T->res_stream_index >= table->textures.size())
				continue;
			stream_texture& st = table->textures[T->res_stream_index];
			slot_put(st.dyn, win, quantize(S / st.k_min));
		}
	}
}

void res_stream_model_density(dxRender_Visual* V, IReader* data)
{
	if (!res_stream_on() || !V || !data)
		return;
	const int position = data->tell();
	// Level geometry: the table build reads it from level.geom
	if (data->find_chunk(OGF_GCONTAINER))
	{
		data->seek(position);
		return;
	}
	float D = 0.f;
	u32 type = 0;
	const u32 vsize = data->find_chunk(OGF_VERTICES);
	if (vsize >= 8)
	{
		type = data->r_u32();
		const u32 count = data->r_u32();
		const u8* vertices = (const u8*)data->pointer();
		vertex_layout layout;
		if (V->Type == MT_SKELETON_GEOMDEF_PM || V->Type == MT_SKELETON_GEOMDEF_ST)
		{
			// Skinned types as CSkeletonX::_Load takes them: it also takes 1-4 for 1-4 links
			switch (type)
			{
			case OGF_VERTEXFORMAT_FVF_1L:
			case 1:
				layout = {sizeof(vertBoned1W), u32(offsetof(vertBoned1W, P)), u32(offsetof(vertBoned1W, u)), u8(D3DDECLTYPE_FLOAT2), true};
				break;
			case OGF_VERTEXFORMAT_FVF_2L:
			case 2:
				layout = {sizeof(vertBoned2W), u32(offsetof(vertBoned2W, P)), u32(offsetof(vertBoned2W, u)), u8(D3DDECLTYPE_FLOAT2), true};
				break;
			case OGF_VERTEXFORMAT_FVF_3L:
			case 3:
				layout = {sizeof(vertBoned3W), u32(offsetof(vertBoned3W, P)), u32(offsetof(vertBoned3W, u)), u8(D3DDECLTYPE_FLOAT2), true};
				break;
			case OGF_VERTEXFORMAT_FVF_4L:
			case 4:
				layout = {sizeof(vertBoned4W), u32(offsetof(vertBoned4W, P)), u32(offsetof(vertBoned4W, u)), u8(D3DDECLTYPE_FLOAT2), true};
				break;
			default:
				break;
			}
		}
		else
		{
			// An FVF, as Fvisual::Load reads it
			D3DVERTEXELEMENT9 dcl[MAX_FVF_DECL_SIZE];
			if (SUCCEEDED(D3DXDeclaratorFromFVF(type, dcl)))
				layout = layout_from_decl(dcl, D3DXGetFVFVertexSize(type));
		}
		if (layout.valid && u64(count) * layout.stride <= u64(vsize - 8))
		{
			const u32 isize = data->find_chunk(OGF_INDICES);
			if (isize >= 4)
			{
				const u32 icount = data->r_u32();
				if (u64(icount) * 2 <= u64(isize - 4))
					D = density_of(vertices, count, layout, (const u16*)data->pointer(), icount, 0);
			}
		}
	}
	data->seek(position);
	V->stream_density = D;
}

void res_stream_on_changed()
{
	// Turned on with no table: the next level frame builds one
	if (res_stream_on() && !g_table)
		g_build_attempted = false;
}

bool res_stream_defer_create(CTexture* T)
{
	if (!g_defer_open.load(std::memory_order_acquire) || !ps_r__tex_res_level || !ps_r__tex_res_level_arrival)
		return false;
	// The level candidate rule's creation half: level_load innermost, no other class yet
	if (T->res_create_context != tlc_level_load || T->res_class.load(std::memory_order_relaxed) != trc_legacy ||
		res_always_legacy_name(T->cName.c_str()))
		return false;
	T->res_level_deferred.store(true, std::memory_order_relaxed);
	T->res_deferred_listed = true;
	xrCriticalSectionGuard guard(g_deferred_lock);
	g_deferred.push_back(T);
	return true;
}

void res_stream_forget_deferred(CTexture* T)
{
	T->res_level_deferred.store(false, std::memory_order_relaxed);
	xrCriticalSectionGuard guard(g_deferred_lock);
	auto it = std::find(g_deferred.begin(), g_deferred.end(), T);
	if (it != g_deferred.end())
		g_deferred.erase(it);
}

void res_stream_level_load_start()
{
	g_arrival = arrival_state();
	// The window closes at the table build (res_stream_level_load)
	g_defer_open.store(ps_r__tex_res_level != 0 && ps_r__tex_res_level_arrival != 0, std::memory_order_release);
}

bool res_settle_hold()
{
	settle_tick();
	if (!g_settle_active.load(std::memory_order_acquire))
		return false;
	xrCriticalSectionGuard guard(g_settle_lock);
	return g_settle.active && g_settle.hold_loading;
}

void res_settle_begin(LPCSTR reason, u32 timeout_ms)
{
	xrCriticalSectionGuard guard(g_settle_lock);
	// The level load's settle is not replaced
	if (g_settle.active && g_settle.hold_loading)
	{
		return;
	}
	if (g_settle.active)
		settle_finish(false);
	const u32 cap = timeout_ms ? _min(timeout_ms, 30000u) : u32(_max(ps_r__tex_stream_settle_ms, 0));
	settle_begin(reason && reason[0] ? reason : "script", cap ? cap : 3000, false, true, xr_vector<settle_item>());
}

void res_settle_tick()
{
	settle_tick();
}

bool res_settled()
{
	// Any thread: the render thread checks the settle every level frame
	return !g_settle_active.load(std::memory_order_acquire);
}

void res_stream_level_load()
{
	g_level_ready = true;
	g_build_attempted = false;
	if (res_stream_on())
	{
		g_build_attempted = true;
		build_table();
	}
	// The deferral ends with the build. Without a table nothing would load the
	// deferred textures: a normal load.
	g_defer_open.store(false, std::memory_order_release);
	if (!g_table)
		release_deferred();
}

void res_stream_level_unload()
{
	g_level_ready = false;
	drop_table();
}

void res_stream_frame()
{
	g_res_stream_sample_frame = false;
	settle_tick();
	// The class went off before the arrival: the waiting textures load normally
	if (g_arrival.pending && (!res_stream_on() || !ps_r__tex_res_level || !ps_r__tex_res_level_arrival))
		release_deferred();

	if (!res_stream_on() || !g_level_ready)
		return;
	if (!g_table)
	{
		if (g_build_attempted)
			return;
		g_build_attempted = true;
		build_table();
		if (!g_table)
			return;
	}
	PROF_EVENT("res_stream_frame");
	stream_table& table = *g_table;
	const u32 frame = Device.dwFrame;
	const u32 window = u32(ps_r__tex_stream_window);

	// This frame's view: the scope viewport sets its own FOV on its frames
	const float E = eye_distance();
	if (Device.m_SecondViewport.IsSVPFrame())
	{
		g_e_svp = E;
		g_e_svp_frame = frame;
	}
	else
	{
		g_e_main = E;
		g_cam_main = Device.vCameraPosition;
	}

	g_res_stream_sample_frame = (frame % u32(ps_r__tex_stream_sample)) == 0;

	// The first main-view frame of the level, the camera at the actor: the
	// arrival pass, before any of the level textures waiting for it is bound
	if (g_arrival.pending && !Device.m_SecondViewport.IsSVPFrame())
		arrival_run(table, frame);

	// A finished pass: merge it
	if (g_worker_done.load(std::memory_order_acquire))
	{
		wait_worker();
		g_worker_done.store(false, std::memory_order_relaxed);
		merge(table, true);
		level_act(table, frame);
	}

	// Start the next one
	if ((frame % u32(ps_r__tex_stream_interval)) == 0 && !g_worker_busy.load(std::memory_order_acquire))
	{
		pass_snapshot& s = table.pass;
		fill_snapshot(s, frame, window);
		if (s.E > 0.f)
		{
			g_worker_busy.store(true, std::memory_order_release);
			stream_table* t = &table;
			g_worker_group.run([t]() { worker_pass(t); });
		}
	}
}

void res_stream_wait()
{
	if (!g_table)
		return;
	wait_worker();
	if (g_worker_done.load(std::memory_order_acquire))
	{
		g_worker_done.store(false, std::memory_order_relaxed);
		merge(*g_table, true);
	}
	else
		merge(*g_table, false);
}

bool res_stream_level_excess(CTexture* T, u8& target, u32& saving)
{
	stream_table* table = g_table.get();
	if (!table || !ps_r__tex_res_level || T->res_stream_index >= table->textures.size())
		return false;
	if (T->res_class.load(std::memory_order_relaxed) != trc_level || !T->is_loaded() ||
		!T->res_plain_2d.load(std::memory_order_relaxed) || !T->mips_full ||
		T->res_pinned() ||
		T->res_pending_state.load(std::memory_order_relaxed) != tps_none)
		return false;
	const stream_texture& st = table->textures[T->res_stream_index];
	const int loaded = int(T->res_loaded_lod.load(std::memory_order_relaxed));
	const int normal = int(T->res_normal_lod.load(std::memory_order_relaxed));
	const int most = _max(int(T->max_lod), normal);
	const int floor = _min(_max(ps_r__tex_res_level_floor, 1), 4);
	const int lod = st.wanted == 0xFF ? _min(_max(floor, normal), most)
		: _max(int(st.wanted) - ps_r__tex_stream_margin, normal);
	if (lod <= loaded)
		return false;
	// 0 for a staging copy not drawn yet, which has no video memory to give
	const u64 bytes = T->res_counted_bytes.load(std::memory_order_relaxed);
	const u64 at = bytes_at(T, lod);
	if (at >= bytes)
		return false;
	target = u8(lod);
	saving = u32(_min(bytes - at, u64(u32(-1))));
	return true;
}

int res_stream_level_bias()
{
	return g_level_bias.bias;
}

bool res_stream_level_bias_settled()
{
	return g_level_bias.merge_frame > g_level_bias.change_frame &&
		(!g_level_bias.change_frame ||
			Device.dwFrame - g_level_bias.change_frame >= u32(_max(ps_r__tex_stream_bias_dwell, 0)));
}

void res_stream_level_bias_set(int bias)
{
	bias_change(bias);
}

u64 res_stream_level_growth(int bias)
{
	stream_table* table = g_table.get();
	if (!table || !ps_r__tex_res_level)
		return 0;
	const int total = ps_r__tex_stream_bias + bias;
	u64 growth = 0;
	for (const stream_texture& st : table->textures)
	{
		CTexture* T = st.T;
		if (T->res_class.load(std::memory_order_relaxed) != trc_level || !T->is_loaded() ||
			!T->res_plain_2d.load(std::memory_order_relaxed) || !T->mips_full)
			continue;
		const u8 wanted = wanted_lod(T, st.m_eff, total);
		const int loaded = int(T->res_loaded_lod.load(std::memory_order_relaxed));
		if (wanted == 0xFF || int(wanted) >= loaded)
			continue;
		const int normal = int(T->res_normal_lod.load(std::memory_order_relaxed));
		const u64 at = bytes_at(T, _max(int(wanted) - ps_r__tex_stream_margin, normal));
		const u64 bytes = T->res_counted_bytes.load(std::memory_order_relaxed);
		if (at > bytes)
			growth += at - bytes;
	}
	return growth;
}

#endif // USE_DX11
