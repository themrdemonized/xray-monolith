// r5_debug_render.cpp : the real R5 IDebugRender/CDUInterface. See
// r5_debug_render.h for the design rationale, including the screen-space
// (DrawScreenSpace) replacement for R4's separate FVF::TL vertex format.

#include "stdafx.h"
#include "r5_debug_render.h"

#include "../xrRenderVK/vkHW.h" // HWVK.has_fill_mode_non_solid
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderDX10/dx10BufferUtils.h" // CreateVertexBuffer/CreateIndexBuffer - the five static Ident meshes
#include "../../xrEngine/GameFont.h" // CGameFont: DrawAxis/DrawObjectAxis/dbgDrawPlacement/OutText captions

#include "../xrRender/du_box.h"
#include "../xrRender/du_cone.h"
#include "../xrRender/du_sphere.h"
#include "../xrRender/du_sphere_part.h"
#include "../xrRender/du_cylinder.h"

namespace
{
	// Vulkan core has no VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN at all (spec
	// deliberately omits it - see vkPipeline.h's r5_topology(), which has no
	// D3DPT_TRIANGLEFAN case and would silently misinterpret it as a plain
	// list). D3DUtils.cpp's own DrawPlane draws its quad as a 4-vertex fan
	// (tri0 = v0,v1,v2; tri1 = v0,v2,v3) - this is that fan's exact index
	// decomposition, submitted as an explicit TRIANGLELIST instead.
	const u16* FanQuadIdx()
	{
		static const u16 s_idx[6] = {0, 1, 2, 0, 2, 3};
		return s_idx;
	}

	// D3DUtils.cpp's own w<0/Device.mFullTransform.transform() cull+project
	// pair (dbgDrawPlacement/DrawObjectAxis/OutText all open with this exact
	// check). Device.mFullTransform is Device.mProject*Device.mView
	// (device.cpp) - the SAME composition RCache's world-identity WVP
	// binder produces for any ordinary world-space draw - so the NDC this
	// returns is exactly what R5DebugRender::DrawScreenSpace's identity-VP
	// passthrough needs to land on the identical screen pixel.
	bool ProjectToNdc(const Fvector& world, Fvector& outNdc)
	{
		const float w = world.x * Device.mFullTransform._14 + world.y * Device.mFullTransform._24 +
		                world.z * Device.mFullTransform._34 + Device.mFullTransform._44;
		if (w < 0.f)
			return false;
		Device.mFullTransform.transform(outNdc, world);
		return true;
	}

	// NDC (-1..1, y-up) -> device pixel (0..width/height, y-down), R4's own
	// _x2real/_y2real(-c.y) pair (D3DUtils.cpp) - CGameFont::Out takes pixel
	// coordinates, unlike DrawScreenSpace's geometry which stays in NDC.
	void NdcToPixel(const Fvector& ndc, float& px, float& py)
	{
		px = float(iFloor((ndc.x + 1.f) * float(Device.dwWidth) * 0.5f));
		py = float(iFloor((-ndc.y + 1.f) * float(Device.dwHeight) * 0.5f));
	}

	// Exact inverse of NdcToPixel - DrawAxis/DrawObjectAxis/DrawSelectionRect
	// need to do their corner-nudge/rectangle math in pixel space (matching
	// R4's own _x2real/_y2real-based arithmetic 1:1) and then hand
	// DrawScreenSpace NDC, which is what its identity-VP passthrough wants.
	void PixelToNdc(float px, float py, float& ndcX, float& ndcY)
	{
		ndcX = px / (float(Device.dwWidth) * 0.5f) - 1.f;
		ndcY = 1.f - py / (float(Device.dwHeight) * 0.5f);
	}

	// Position-only vertex declaration for every debug draw. R4's own
	// vs_L/vs_TL formats carry a per-vertex colour, but neither editor.vs nor
	// simple_color.ps ever reads one: the colour arrives as the "tfactor"
	// uniform, one value per draw (D3DUtils.cpp's own DU_DRAW_SH_C macro,
	// dxDebugRender.cpp's per-colour flush and R_Backend_DBG.cpp's
	// dbg_DrawTRI/dbg_DrawOBB/dbg_DrawLINE all upload it that way). editor.vs
	// declares a COLOR0 input it never touches, so leaving it unfed here is
	// exactly as visible as R4 leaving it unread.

	D3DVERTEXELEMENT9 g_R5DebugDecl[] = {
		{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
		D3DDECL_END(),
	};

	// LINE_DIVISION: D3DUtils.cpp's own constant ("не меньше 6!!!!!" - not
	// less than 6), used by DrawLineSphere's three great-circle rings and
	// DrawSpotLight's cone fan.
	const u32 LINE_DIVISION = 32;

	// DrawLineSphere's three unit-circle rings (D3DUtils.cpp OnDeviceCreate's
	// own circledef1/2/3 init loop). CDUInterface has no OnDeviceCreate hook
	// to precompute these at (DrawUtils.h declares only OnDeviceDestroy), so
	// this is a function-local static instead - one-time init, same result.
	struct CircleRings
	{
		Fvector r1[LINE_DIVISION], r2[LINE_DIVISION], r3[LINE_DIVISION];
		CircleRings()
		{
			for (u32 i = 0; i < LINE_DIVISION; ++i)
			{
				const float angle = M_PI * 2.f * (float(i) / float(LINE_DIVISION));
				const float sa = _sin(angle), ca = _cos(angle);
				r1[i].set(ca, sa, 0.f);
				r2[i].set(0.f, ca, sa);
				r3[i].set(sa, 0.f, ca);
			}
		}
	};
	const CircleRings& Rings()
	{
		static CircleRings s_rings;
		return s_rings;
	}

	// DrawBox's own wire template (D3DUtils.cpp's file-scope identboxwire[24]
	// literal, reproduced verbatim - not derived from du_box.h, which is a
	// SEPARATE, coarser 8-vertex box the "Ident" family uses instead).
	const Fvector* IdentBoxWire()
	{
		static const Fvector s_wire[24] = {
			{-0.5f, -0.5f, -0.5f}, {-0.5f, +0.5f, -0.5f}, {-0.5f, +0.5f, -0.5f}, {+0.5f, +0.5f, -0.5f},
			{+0.5f, +0.5f, -0.5f}, {+0.5f, -0.5f, -0.5f}, {+0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, -0.5f},
			{-0.5f, +0.5f, +0.5f}, {+0.5f, +0.5f, +0.5f}, {+0.5f, +0.5f, +0.5f}, {+0.5f, -0.5f, +0.5f},
			{+0.5f, -0.5f, +0.5f}, {-0.5f, -0.5f, +0.5f}, {-0.5f, -0.5f, +0.5f}, {-0.5f, +0.5f, +0.5f},
			{-0.5f, +0.5f, -0.5f}, {-0.5f, +0.5f, +0.5f}, {+0.5f, +0.5f, -0.5f}, {+0.5f, +0.5f, +0.5f},
			{+0.5f, -0.5f, -0.5f}, {+0.5f, -0.5f, +0.5f}, {-0.5f, -0.5f, -0.5f}, {-0.5f, -0.5f, +0.5f},
		};
		return s_wire;
	}

	// DrawSelectionBox's own "jack" template (D3DUtils.cpp OnDeviceCreate's
	// boxvert[48] build loop - 8 corners x 6 stub verts, each stub running
	// 0.25 units in from the corner along one axis).
	IC int SelSign(float x) { return (x < 0) ? -1 : 1; }
	const Fvector* SelectionBoxTemplate()
	{
		static Fvector s_box[48];
		static bool s_ready = false;
		if (!s_ready)
		{
			s_ready = true;
			Fbox bb;
			bb.set(-0.505f, -0.505f, -0.505f, 0.505f, 0.505f, 0.505f);
			for (int i = 0; i < 8; i++)
			{
				Fvector p;
				bb.getpoint(i, p);
				Fvector S = {float(SelSign(p.x)), float(SelSign(p.y)), float(SelSign(p.z))};
				s_box[i * 6 + 0].set(p);
				s_box[i * 6 + 1].set(p.x - S.x * 0.25f, p.y, p.z);
				s_box[i * 6 + 2].set(p);
				s_box[i * 6 + 3].set(p.x, p.y - S.y * 0.25f, p.z);
				s_box[i * 6 + 4].set(p);
				s_box[i * 6 + 5].set(p.x, p.y, p.z - S.z * 0.25f);
			}
		}
		return s_box;
	}
} // namespace

//////////////////////////////////////////////////////////////////////////
// R5DebugRender

R5DebugRender::R5DebugRender()
{
	Device.seqRender.Add(this, REG_PRIORITY_LOW - 100);
}

R5DebugRender::~R5DebugRender()
{
	Device.seqRender.Remove(this);
}

bool R5DebugRender::EnsurePipeline()
{
	if (m_pipeline_tried)
		return m_pipeline_ready;
	m_pipeline_tried = true;

	//	R4's own dxRenderDeviceRender::OnDeviceCreate pair, verbatim. The
	//	blenders behind these two names (both registered in r5_blenders.cpp)
	//	are what select the mounted editor.vs + simple_color.ps off
	//	$game_shaders$, record the pass state, and attach the standard
	//	constant binders - m_WVP, tfactor, and the hdr10_parameters* set
	//	simple_color.ps reads for its display transform. No part of the debug
	//	pass is authored in this file.
	m_wire.create("editor\\wire");
	m_selection.create("editor\\selection");
	if (!m_wire || !m_selection)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK debug render: editor materials unavailable, IDebugRender/CDUInterface draws will be dropped");
		return false;
	}

	m_geom.create(g_R5DebugDecl, RCache.Vertex.Buffer(), RCache.Index.Buffer());
	m_pipeline_ready = (bool)m_geom;
	if (!m_pipeline_ready)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK debug render: geometry creation failed");
	return m_pipeline_ready;
}

void R5DebugRender::OnDeviceDestroy()
{
	//	The two materials own their VS/PS/state/constant table through the
	//	resource manager; releasing the refs is the whole retirement.
	m_wire.destroy();
	m_selection.destroy();
	//	D3DUtils.cpp's own OnDeviceDestroy/OnDeviceCreate pair: xr_delete's
	//	the font here, Font() below lazily rebuilds it (RenderFactory-backed
	//	pFontRender is a per-device resource same as everything else torn
	//	down in this function).
	xr_delete(m_font);
	//	Dynamic-stream geom too, not just the static meshes below: without
	//	this a full device-recreate cycle leaks one SGeometry dedup entry
	//	per cycle (CResourceManager::~CResourceManager does not free
	//	v_geoms contents; only Reset()'s in-place self-heal covers the
	//	everyday vid_restart).
	m_geom.destroy();
	for (u32 s = 0; s < ShapeCount; ++s)
	{
		m_static[s].geom_solid.destroy();
		m_static[s].geom_wire.destroy();
		_RELEASE(m_static[s].vb_solid);
		_RELEASE(m_static[s].ib_faces);
		_RELEASE(m_static[s].vb_wire);
		_RELEASE(m_static[s].ib_lines);
		m_static[s].ready = false;
	}
	m_static_tried = false;
	for (u32 i = 0; i < dbgShaderCount; ++i)
		m_dbgShaders[i].destroy();
	m_pipeline_tried = false;
	m_pipeline_ready = false;
}

void R5DebugRender::EnsureStaticMeshes()
{
	if (m_static_tried)
		return;
	m_static_tried = true;

	auto build = [](StaticMesh& m, const Fvector* solid_v, u32 solid_vc, const u16* faces, u32 face_idx_c,
	                const Fvector* wire_v, u32 wire_vc, const u16* lines, u32 line_idx_c, LPCSTR name) {
		//	Buffers are stored on the mesh as they are created, so a failure
		//	part-way leaves the earlier ones for OnDeviceDestroy to release
		//	(m.ready stays false and nothing draws from them).
		if (FAILED(dx10BufferUtils::CreateVertexBuffer(&m.vb_solid, solid_v, solid_vc * sizeof(Fvector))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK debug render: %s solid VB failed", name);
			return;
		}
		if (FAILED(dx10BufferUtils::CreateIndexBuffer(&m.ib_faces, faces, face_idx_c * sizeof(u16))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK debug render: %s face IB failed", name);
			return;
		}
		if (FAILED(dx10BufferUtils::CreateVertexBuffer(&m.vb_wire, wire_v, wire_vc * sizeof(Fvector))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK debug render: %s wire VB failed", name);
			return;
		}
		if (FAILED(dx10BufferUtils::CreateIndexBuffer(&m.ib_lines, lines, line_idx_c * sizeof(u16))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK debug render: %s line IB failed", name);
			return;
		}

		m.geom_solid.create(g_R5DebugDecl, m.vb_solid, m.ib_faces);
		m.geom_wire.create(g_R5DebugDecl, m.vb_wire, m.ib_lines);
		m.vcount_solid = solid_vc;
		m.vcount_wire = wire_vc;
		m.face_count = face_idx_c / 3;
		m.line_count = line_idx_c / 2;
		m.ready = (bool)m.geom_solid && (bool)m.geom_wire;
	};

	build(m_static[ShapeBox], du_box_vertices, DU_BOX_NUMVERTEX, du_box_faces, DU_BOX_NUMFACES * 3, du_box_vertices,
	      DU_BOX_NUMVERTEX, du_box_lines, DU_BOX_NUMLINES * 2, "box");
	build(m_static[ShapeCone], du_cone_vertices, DU_CONE_NUMVERTEX, du_cone_faces, DU_CONE_NUMFACES * 3,
	      du_cone_vertices, DU_CONE_NUMVERTEX, du_cone_lines, DU_CONE_NUMLINES * 2, "cone");
	// Sphere alone has a distinct, coarser wire vertex set
	// (du_sphere_verticesl/du_sphere_lines) - D3DUtils.cpp's own
	// m_WireSphere.CreateFromData uses it instead of du_sphere_vertices too.
	build(m_static[ShapeSphere], du_sphere_vertices, DU_SPHERE_NUMVERTEX, du_sphere_faces, DU_SPHERE_NUMFACES * 3,
	      du_sphere_verticesl, DU_SPHERE_NUMVERTEXL, du_sphere_lines, DU_SPHERE_NUMLINES * 2, "sphere");
	build(m_static[ShapeSpherePart], du_sphere_part_vertices, DU_SPHERE_PART_NUMVERTEX, du_sphere_part_faces,
	      DU_SPHERE_PART_NUMFACES * 3, du_sphere_part_vertices, DU_SPHERE_PART_NUMVERTEX, du_sphere_part_lines,
	      DU_SPHERE_PART_NUMLINES * 2, "sphere_part");
	build(m_static[ShapeCylinder], du_cylinder_vertices, DU_CYLINDER_NUMVERTEX, du_cylinder_faces,
	      DU_CYLINDER_NUMFACES * 3, du_cylinder_vertices, DU_CYLINDER_NUMVERTEX, du_cylinder_lines,
	      DU_CYLINDER_NUMLINES * 2, "cylinder");
}

void R5DebugRender::SetColor(u32 color)
{
	RCache.set_c("tfactor", float(color_get_R(color)) / 255.f, float(color_get_G(color)) / 255.f,
	            float(color_get_B(color)) / 255.f, float(color_get_A(color)) / 255.f);
}

void R5DebugRender::SetFillMode(bool wireframe)
{
	//	VK_POLYGON_MODE_LINE needs the optional fillModeNonSolid feature; a
	//	device without it draws the solid fill rather than an invalid pipeline.
	RCache.set_FillMode((wireframe && HWVK.has_fill_mode_non_solid) ? D3DFILL_WIREFRAME : D3DFILL_SOLID);
}

// Bind order is load bearing: SetColor(color) is RCache.set_c("tfactor",...)
// (R_Backend.h), which resolves the name against whatever R_constant_table
// is CURRENTLY bound (`ctable`) and writes straight into that table's CPU
// shadow buffer. RCache.set_Shader is what BINDS the pass's own table as
// `ctable` (its set_Element calls set_Constants, R_Backend_Runtime.h), so
// SetColor before it would resolve "tfactor" against whatever OTHER
// shader's table an earlier, unrelated draw had left bound - or none at
// all. set_Shader first, SetColor second, every time.
void R5DebugRender::DrawImmediateWithShader(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, u32 prim_count,
                                            u32 color, ref_shader& shader)
{
	if (0 == vcount || 0 == prim_count || !EnsurePipeline())
		return;

	u32 vBase = 0;
	Fvector* pv = (Fvector*)RCache.Vertex.Lock(vcount, m_geom.stride(), vBase);
	for (u32 i = 0; i < vcount; ++i)
		pv[i] = verts[i];
	RCache.Vertex.Unlock(vcount, m_geom.stride());

	RCache.set_Shader(shader);
	SetColor(color);
	RCache.set_Geometry(m_geom);
	RCache.Render(pt, vBase, prim_count);
}

void R5DebugRender::DrawImmediate(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, u32 prim_count, u32 color)
{
	DrawImmediateWithShader(pt, verts, vcount, prim_count, color, m_wire);
}

void R5DebugRender::DrawImmediateIndexedWithShader(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount,
                                                   const u16* idx, u32 idx_count, u32 prim_count, u32 color,
                                                   ref_shader& shader)
{
	if (0 == vcount || 0 == prim_count || !EnsurePipeline())
		return;

	u32 vBase = 0;
	Fvector* pv = (Fvector*)RCache.Vertex.Lock(vcount, m_geom.stride(), vBase);
	for (u32 i = 0; i < vcount; ++i)
		pv[i] = verts[i];
	RCache.Vertex.Unlock(vcount, m_geom.stride());

	u32 iBase = 0;
	u16* pi = RCache.Index.Lock(idx_count, iBase);
	for (u32 i = 0; i < idx_count; ++i)
		pi[i] = idx[i];
	RCache.Index.Unlock(idx_count);

	RCache.set_Shader(shader);
	SetColor(color);
	RCache.set_Geometry(m_geom);
	RCache.Render(pt, vBase, 0, vcount, iBase, prim_count);
}

void R5DebugRender::DrawImmediateIndexed(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, const u16* idx,
                                         u32 idx_count, u32 prim_count, u32 color)
{
	DrawImmediateIndexedWithShader(pt, verts, vcount, idx, idx_count, prim_count, color, m_wire);
}

// See this file's header comment: editor.vs always does mul(m_WVP, i.P), so
// a screen-space overlay binds an identity world/view/project for exactly
// this one draw (the caller already supplies NDC, via ProjectToNdc above)
// and restores Device.mView/mProject immediately after - never left bound
// across the call, so no other same-frame draw sees it. `blend` picks the
// material R4 picks for the same draw: "editor\selection" wherever
// D3DUtils.cpp reaches for m_SelectionShader, "editor\wire" otherwise.
void R5DebugRender::DrawScreenSpace(D3DPRIMITIVETYPE pt, const Fvector* ndc, u32 vcount, u32 prim_count, u32 color,
                                    bool blend)
{
	if (0 == vcount || 0 == prim_count || !EnsurePipeline())
		return;
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Fidentity);
	RCache.set_xform_project(Fidentity);
	DrawImmediateWithShader(pt, ndc, vcount, prim_count, color, blend ? m_selection : m_wire);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
}

void R5DebugRender::DrawScreenSpaceIndexed(D3DPRIMITIVETYPE pt, const Fvector* ndc, u32 vcount, const u16* idx,
                                           u32 idx_count, u32 prim_count, u32 color, bool blend)
{
	if (0 == vcount || 0 == prim_count || !EnsurePipeline())
		return;
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Fidentity);
	RCache.set_xform_project(Fidentity);
	DrawImmediateIndexedWithShader(pt, ndc, vcount, idx, idx_count, prim_count, color,
	                               blend ? m_selection : m_wire);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
}

CGameFont& R5DebugRender::Font()
{
	// D3DUtils.cpp's own m_Font = xr_new<CGameFont>("stat_font"); lazy here
	// instead of an OnDeviceCreate hook (this class has none - EnsurePipeline
	// already plays that role for everything else it owns).
	if (!m_font)
		m_font = xr_new<CGameFont>("stat_font");
	return *m_font;
}

void R5DebugRender::DrawStaticMesh(StaticShape shape, bool wire, u32 color)
{
	if (!EnsurePipeline())
		return;
	EnsureStaticMeshes();
	StaticMesh& m = m_static[shape];
	if (!m.ready)
		return;

	//	D3DUtils.cpp's own DrawIdent* rule: a wireframe pass is always
	//	m_WireShader, and a solid pass only drops to the blended
	//	m_SelectionShader when its colour is actually translucent.
	RCache.set_Shader((wire || color_get_A(color) >= 254) ? m_wire : m_selection);
	SetColor(color);
	if (wire)
	{
		RCache.set_Geometry(m.geom_wire);
		RCache.Render(D3DPT_LINELIST, 0, 0, m.vcount_wire, 0, m.line_count);
	}
	else
	{
		RCache.set_Geometry(m.geom_solid);
		RCache.Render(D3DPT_TRIANGLELIST, 0, 0, m.vcount_solid, 0, m.face_count);
	}
}

void R5DebugRender::add_lines(Fvector const* vertices, u32 const& vertex_count, u16 const* pairs,
                              u32 const& pair_count, u32 const& color, bool bHud)
{
	size_t all_verts_count = 0, all_inds_count = 0;
	for (auto& kv : m_world.by_color)
	{
		all_verts_count += kv.second.verts.size();
		all_inds_count += kv.second.indices.size();
	}
	for (auto& kv : m_hud.by_color)
	{
		all_verts_count += kv.second.verts.size();
		all_inds_count += kv.second.indices.size();
	}

	if (((all_verts_count + vertex_count) >= u16(-1)) || ((all_inds_count + 2 * pair_count) >= u16(-1)))
		Render();

	Batch& b = bHud ? m_hud : m_world;
	Lines& lines = b.by_color[color];
	xr_vector<Fvector>& vv = lines.verts;
	xr_vector<u16>& iv = lines.indices;

	const size_t vertices_size = vv.size(), indices_size = iv.size();
	iv.resize(indices_size + 2 * pair_count);
	for (u32 i = 0; i < 2 * pair_count; ++i)
		iv[indices_size + i] = u16(vertices_size) + pairs[i];

	vv.resize(vertices_size + vertex_count);
	for (u32 i = 0; i < vertex_count; ++i)
		vv[vertices_size + i] = vertices[i];
}

void R5DebugRender::FlushBatch(Batch& b)
{
	for (auto& kv : b.by_color)
	{
		const u32 color = kv.first;
		xr_vector<Fvector>& verts = kv.second.verts;
		xr_vector<u16>& idx = kv.second.indices;
		if (verts.empty() || idx.empty())
			continue;
		DrawImmediateIndexed(D3DPT_LINELIST, &verts.front(), u32(verts.size()), &idx.front(), u32(idx.size()),
		                     u32(idx.size() / 2), color);
	}
	b.clear();
}

void R5DebugRender::Render()
{
	// CDrawUtilities::OnRender()'s own body (D3DUtils.cpp) is literally just
	// this call - unconditional, no EnsurePipeline gate, since CGameFont's
	// batching/flush is independent of this class's own materials.
	if (m_font)
		m_font->OnRender();

	if (!EnsurePipeline())
	{
		m_world.clear();
		m_hud.clear();
		return;
	}

	RCache.set_xform_world(Fidentity);

	if (!m_hud.empty())
	{
		// HUD projection swap only - dxDebugRender.cpp's own Render() leaves
		// the view matrix untouched too (HUD lines share the camera view,
		// narrower FOV project only).
		RCache.set_xform_project(Device.mProjectHud);
		::Render->rmNear();
		FlushBatch(m_hud);
		::Render->rmNormal();
		RCache.set_xform_project(Device.mProject);
	}

	if (!m_world.empty())
		FlushBatch(m_world);
}

void R5DebugRender::ZEnable(bool bEnable) { RCache.set_Z(bEnable); }

void R5DebugRender::OnFrameEnd() { RCache.OnFrameEnd(); }

void R5DebugRender::SetShader(const debug_shader& shader)
{
	UIRender->SetShader(*shader);
}

void R5DebugRender::CacheSetXformWorld(const Fmatrix& M) { RCache.set_xform_world(M); }

void R5DebugRender::CacheSetCullMode(CullMode m) { RCache.set_CullMode(CULL_NONE + m); }

void R5DebugRender::SetAmbient(u32)
{
	// Matches R4/dxDebugRender.cpp's own USE_DX10 || USE_DX11 arm exactly:
	// D3DRS_AMBIENT has no DX10+ render-state equivalent.
	VERIFY(!"Not implemented for DX10+/VK");
}

void R5DebugRender::SetDebugShader(dbgShaderHandle shdHandle)
{
	R_ASSERT(shdHandle < dbgShaderCount);
	static const LPCSTR dbgShaderParams[][2] = {
		{"hud\\default", "ui\\ui_pop_up_active_back"},
	};
	if (!m_dbgShaders[shdHandle])
		m_dbgShaders[shdHandle].create(dbgShaderParams[shdHandle][0], dbgShaderParams[shdHandle][1]);
	RCache.set_Shader(m_dbgShaders[shdHandle]);
}

void R5DebugRender::DestroyDebugShader(dbgShaderHandle shdHandle)
{
	R_ASSERT(shdHandle < dbgShaderCount);
	m_dbgShaders[shdHandle].destroy();
}

void R5DebugRender::dbg_DrawTRI(Fmatrix& T, Fvector& p1, Fvector& p2, Fvector& p3, u32 C)
{
	if (!EnsurePipeline())
		return;
	RCache.set_xform_world(T);
	const Fvector verts[3] = {p1, p2, p3};
	DrawImmediate(D3DPT_TRIANGLELIST, verts, 3, 1, C);
}

R5DebugRender g_r5DebugRender;

//////////////////////////////////////////////////////////////////////////
// R5DUInterface

void R5DUInterface::DrawCross(const Fvector& p, float szx1, float szy1, float szz1, float szx2, float szy2,
                              float szz2, u32 clr, BOOL bRot45)
{
	Fvector v[12];
	v[0].set(p.x + szx2, p.y, p.z);
	v[1].set(p.x - szx1, p.y, p.z);
	v[2].set(p.x, p.y + szy2, p.z);
	v[3].set(p.x, p.y - szy1, p.z);
	v[4].set(p.x, p.y, p.z + szz2);
	v[5].set(p.x, p.y, p.z - szz1);
	if (bRot45)
	{
		Fmatrix M;
		M.setHPB(PI_DIV_4, PI_DIV_4, PI_DIV_4);
		for (int i = 0; i < 6; ++i)
		{
			v[6 + i].sub(v[i], p);
			M.transform_dir(v[6 + i]);
			v[6 + i].add(p);
		}
	}
	m_dbg.DrawImmediate(D3DPT_LINELIST, v, bRot45 ? 12u : 6u, bRot45 ? 6u : 3u, clr);
}

void R5DUInterface::DrawFlag(const Fvector& p, float heading, float height, float sz, float sz_fl, u32 clr,
                             BOOL bDrawEntity)
{
	{
		Fvector v[2] = {p, Fvector().set(p.x, p.y + height, p.z)};
		m_dbg.DrawImmediate(D3DPT_LINELIST, v, 2, 1, clr);
	}

	if (bDrawEntity)
	{
		const float rx = _sin(heading), rz = _cos(heading);
		float s = sz * 0.8f;
		Fvector v[6];
		v[0].set(p.x, p.y + height, p.z);
		v[1].set(p.x + rx * s, p.y + height, p.z + rz * s);
		s *= 0.5f;
		v[2].set(p.x, p.y + height * (1.f - sz_fl * .5f), p.z);
		v[3].set(p.x + rx * s * 0.6f, p.y + height * (1.f - sz_fl * .5f), p.z + rz * s * 0.75f);
		v[4].set(p.x, p.y + height * (1.f - sz_fl), p.z);
		v[5].set(p.x + rx * sz, p.y + height * (1.f - sz_fl), p.z + rz * sz);
		m_dbg.DrawImmediate(D3DPT_LINELIST, v, 6, 3, clr);
	}
	else
	{
		Fvector v[6];
		v[0].set(p.x, p.y + height * (1.f - sz_fl), p.z);
		v[1].set(p.x, p.y + height, p.z);
		v[2].set(p.x + _sin(heading) * sz, (v[0].y + v[1].y) / 2, p.z + _cos(heading) * sz);
		v[3] = v[0];
		v[4] = v[2];
		v[5] = v[1];
		m_dbg.DrawImmediate(D3DPT_TRIANGLELIST, v, 6, 2, clr);
	}
}

void R5DUInterface::DrawRomboid(const Fvector& p, float r, u32 c)
{
	static const u16 IL[24] = {0, 2, 2, 5, 0, 5, 3, 5, 3, 0, 4, 3, 4, 0, 4, 2, 1, 2, 1, 5, 1, 3, 1, 4};
	static const u16 IT[24] = {2, 4, 0, 4, 3, 0, 3, 5, 0, 5, 2, 0, 4, 2, 1, 2, 5, 1, 5, 3, 1, 3, 4, 1};

	Fvector v[6] = {
		{p.x, p.y + r, p.z}, {p.x, p.y - r, p.z}, {p.x, p.y, p.z - r},
		{p.x, p.y, p.z + r}, {p.x - r, p.y, p.z}, {p.x + r, p.y, p.z},
	};

	const u32 c1 = D3DCOLOR_RGBA(u32(color_get_R(c) * 0.75f), u32(color_get_G(c) * 0.75f),
	                             u32(color_get_B(c) * 0.75f), color_get_A(c));
	m_dbg.DrawImmediateIndexed(D3DPT_TRIANGLELIST, v, 6, IT, 24, 8, c1);
	m_dbg.DrawImmediateIndexed(D3DPT_LINELIST, v, 6, IL, 24, 12, c);
}

void R5DUInterface::DrawJoint(const Fvector& p, float radius, u32 clr) { DrawLineSphere(p, radius, clr, FALSE); }

void R5DUInterface::DrawSpotLight(const Fvector& p, const Fvector& d, float range, float phi, u32 clr)
{
	Fmatrix T;
	float H, P;
	const float da = PI_MUL_2 / LINE_DIVISION;
	const float b = range * _cos(PI_DIV_2 - phi / 2);
	const float a = range * _sin(PI_DIV_2 - phi / 2);
	d.getHP(H, P);
	T.setHPB(H, P, 0);
	T.translate_over(p);

	Fvector v[LINE_DIVISION * 2 + 2];
	u32 n = 0;
	for (float angle = 0; angle < PI_MUL_2; angle += da)
	{
		Fvector p1 = {b * _cos(angle), b * _sin(angle), a};
		T.transform_tiny(p1);
		v[n++] = p;
		v[n++] = p1;
	}
	Fvector tip;
	tip.mad(p, d, range);
	v[n++] = p;
	v[n++] = tip;
	m_dbg.DrawImmediate(D3DPT_LINELIST, v, n, n / 2, clr);
}

void R5DUInterface::DrawDirectionalLight(const Fvector& p, const Fvector& d, float radius, float range, u32 c)
{
	const float r = radius * 0.71f;
	Fvector R, N, D;
	D.normalize(d);
	N.set(0, 1, 0);
	if (_abs(D.y) > 0.99f)
		N.set(1, 0, 0);
	R.crossproduct(N, D);
	R.normalize();
	N.crossproduct(D, R);
	N.normalize();
	Fmatrix rot;
	rot.set(R, N, D, p);
	const float sz = radius + range;

	Fvector v[6] = {
		{0, 0, r}, {0, 0, sz}, {-r, 0, r}, {-r, 0, sz}, {r, 0, r}, {r, 0, sz},
	};
	for (auto& vv : v)
		rot.transform_tiny(vv);
	m_dbg.DrawImmediate(D3DPT_LINELIST, v, 6, 3, c);

	DrawLineSphere(p, radius, c, TRUE);
}

void R5DUInterface::DrawPointLight(const Fvector& p, float radius, u32 c)
{
	RCache.set_xform_world(Fidentity);
	DrawCross(p, radius, radius, radius, radius, radius, radius, c, TRUE);
}

void R5DUInterface::DrawSound(const Fvector& p, float r, u32 c)
{
	DrawCross(p, r, r, r, r, r, r, c, TRUE);
}

void R5DUInterface::DrawLineSphere(const Fvector& p, float radius, u32 c, BOOL bCross)
{
	const CircleRings& rings = Rings();
	const Fvector* sets[3] = {rings.r1, rings.r2, rings.r3};
	for (const Fvector* ring : sets)
	{
		Fvector v[LINE_DIVISION + 1];
		for (u32 i = 0; i < LINE_DIVISION; ++i)
			v[i].mad(p, ring[i], radius);
		v[LINE_DIVISION] = v[0];
		m_dbg.DrawImmediate(D3DPT_LINESTRIP, v, LINE_DIVISION + 1, LINE_DIVISION, c);
	}
	if (bCross)
		DrawCross(p, radius, radius, radius, radius, radius, radius, c, FALSE);
}

// D3DUtils.cpp's own screen-space marker box: a small axis-aligned square
// outline centred on the projected position, plus an optional caption. R4
// draws the box by filling the FVF::TL "already transformed" vertex format
// with pixel coordinates and submitting it without binding any shader of its
// own, so on DX11 it rides whatever editor material was bound last and gets
// multiplied by m_WVP regardless. DrawScreenSpace reproduces the identical
// final position by CPU-computing NDC and binding an identity view/project
// for the one draw instead (see this file's header comment and ProjectToNdc
// above).
void R5DUInterface::dbgDrawPlacement(const Fvector& p, int sz, u32 clr, LPCSTR caption, u32 clr_font)
{
	Fvector ndc;
	if (!ProjectToNdc(p, ndc))
		return;

	const float s = float(sz);
	const float hx = s / (float(Device.dwWidth) * 0.5f);
	const float hy = s / (float(Device.dwHeight) * 0.5f);
	const Fvector v[5] = {
		{ndc.x - hx, ndc.y - hy, ndc.z}, {ndc.x + hx, ndc.y - hy, ndc.z}, {ndc.x + hx, ndc.y + hy, ndc.z},
		{ndc.x - hx, ndc.y + hy, ndc.z}, {ndc.x - hx, ndc.y - hy, ndc.z},
	};
	m_dbg.DrawScreenSpace(D3DPT_LINESTRIP, v, 5, 4, clr);

	if (caption)
	{
		float px, py;
		NdcToPixel(ndc, px, py);
		m_dbg.Font().SetColor(clr_font);
		m_dbg.Font().Out(px, py + s, "%s", caption);
	}
}

void R5DUInterface::dbgDrawVert(const Fvector& p0, u32 clr, LPCSTR caption)
{
	dbgDrawPlacement(p0, 1, clr, caption);
	DrawCross(p0, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, clr, FALSE);
}

void R5DUInterface::dbgDrawEdge(const Fvector& p0, const Fvector& p1, u32 clr, LPCSTR caption)
{
	dbgDrawPlacement(p0, 1, clr, caption);
	DrawCross(p0, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, clr, FALSE);
	DrawCross(p1, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, clr, FALSE);
	DrawLine(p0, p1, clr);
}

void R5DUInterface::dbgDrawFace(const Fvector& p0, const Fvector& p1, const Fvector& p2, u32 clr, LPCSTR caption)
{
	dbgDrawPlacement(p0, 1, clr, caption);
	DrawCross(p0, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, clr, FALSE);
	DrawCross(p1, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, clr, FALSE);
	DrawCross(p2, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, clr, FALSE);
	DrawLine(p0, p1, clr);
	DrawLine(p1, p2, clr);
	DrawLine(p2, p0, clr);
}

void R5DUInterface::DrawFace(const Fvector& p0, const Fvector& p1, const Fvector& p2, u32 clr_s, u32 clr_w,
                             BOOL bSolid, BOOL bWire)
{
	if (bSolid)
	{
		const Fvector v[3] = {p0, p1, p2};
		m_dbg.DrawImmediate(D3DPT_TRIANGLELIST, v, 3, 1, clr_s);
	}
	if (bWire)
	{
		const Fvector v[4] = {p0, p1, p2, p0};
		m_dbg.DrawImmediate(D3DPT_LINESTRIP, v, 4, 3, clr_w);
	}
}

void R5DUInterface::DrawLine(const Fvector& p0, const Fvector& p1, u32 c)
{
	const Fvector v[2] = {p0, p1};
	m_dbg.DrawImmediate(D3DPT_LINELIST, v, 2, 1, c);
}

void R5DUInterface::DrawLink(const Fvector& p0, const Fvector& p1, float sz, u32 clr)
{
	DrawLine(p1, p0, clr);
	Fvector pp[2], D, R, N = {0, 1, 0};
	D.sub(p1, p0);
	D.normalize();
	R.crossproduct(N, D);
	R.mul(0.5f);
	D.mul(2.0f);
	N.mul(0.5f);
	pp[0].add(R, D);
	pp[0].mul(sz * -0.5f);
	pp[0].add(p1);
	R.invert();
	pp[1].add(R, D);
	pp[1].mul(sz * -0.5f);
	pp[1].add(p1);
	DrawLine(p1, pp[0], clr);
	DrawLine(p1, pp[1], clr);
	pp[0].add(N, D);
	pp[0].mul(sz * -0.5f);
	pp[0].add(p1);
	N.invert();
	pp[1].add(N, D);
	pp[1].mul(sz * -0.5f);
	pp[1].add(p1);
	DrawLine(p1, pp[0], clr);
	DrawLine(p1, pp[1], clr);
}

void R5DUInterface::DrawSelectionBox(const Fvector& C, const Fvector& S, u32* c)
{
	static const u32 boxcolor = D3DCOLOR_RGBA(255, 255, 255, 0);
	const u32 cc = c ? *c : boxcolor;
	const Fvector* templ = SelectionBoxTemplate();
	Fvector v[48];
	for (int i = 0; i < 48; ++i)
	{
		v[i].mul(templ[i], S);
		v[i].add(C);
	}
	m_dbg.DrawImmediate(D3DPT_LINELIST, v, 48, 24, cc);
}

void R5DUInterface::DrawIdentSphere(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w)
{
	if (bWire)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeSphere, true, clr_w);
	if (bSolid)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeSphere, false, clr_s);
}

void R5DUInterface::DrawIdentSpherePart(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w)
{
	if (bWire)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeSpherePart, true, clr_w);
	if (bSolid)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeSpherePart, false, clr_s);
}

void R5DUInterface::DrawIdentCone(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w)
{
	if (bWire)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeCone, true, clr_w);
	if (bSolid)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeCone, false, clr_s);
}

void R5DUInterface::DrawIdentCylinder(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w)
{
	if (bWire)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeCylinder, true, clr_w);
	if (bSolid)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeCylinder, false, clr_s);
}

void R5DUInterface::DrawIdentBox(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w)
{
	if (bWire)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeBox, true, clr_w);
	if (bSolid)
		m_dbg.DrawStaticMesh(R5DebugRender::ShapeBox, false, clr_s);
}

void R5DUInterface::DrawBox(const Fvector& offs, const Fvector& Size, BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w)
{
	if (bWire)
	{
		Fvector v[24];
		const Fvector* templ = IdentBoxWire();
		for (int i = 0; i < 24; ++i)
		{
			v[i].mul(templ[i], Size);
			v[i].mul(2.f);
			v[i].add(offs);
		}
		m_dbg.DrawImmediate(D3DPT_LINELIST, v, 24, 12, clr_w);
	}
	if (bSolid)
	{
		Fvector v[DU_BOX_NUMVERTEX2];
		for (int i = 0; i < DU_BOX_NUMVERTEX2; ++i)
		{
			v[i].mul(du_box_vertices2[i], Size);
			v[i].mul(2.f);
			v[i].add(offs);
		}
		m_dbg.DrawImmediate(D3DPT_TRIANGLELIST, v, DU_BOX_NUMVERTEX2, DU_BOX_NUMFACES, clr_s);
	}
}

void R5DUInterface::DrawOBB(const Fmatrix& parent, const Fobb& box, u32 clr_s, u32 clr_w)
{
	Fmatrix R, S, X;
	box.xform_get(R);
	S.scale(box.m_halfsize.x * 2.f, box.m_halfsize.y * 2.f, box.m_halfsize.z * 2.f);
	X.mul_43(R, S);
	R.mul_43(parent, X);
	RCache.set_xform_world(R);
	DrawIdentBox(TRUE, TRUE, clr_s, clr_w);
}

void R5DUInterface::DrawAABB(const Fmatrix& parent, const Fvector& center, const Fvector& size, u32 clr_s, u32 clr_w,
                             BOOL bSolid, BOOL bWire)
{
	Fmatrix R, S;
	S.scale(size.x * 2.f, size.y * 2.f, size.z * 2.f);
	S.translate_over(center);
	R.mul_43(parent, S);
	RCache.set_xform_world(R);
	DrawIdentBox(bSolid, bWire, clr_s, clr_w);
}

void R5DUInterface::DrawAABB(const Fvector& p0, const Fvector& p1, u32 clr_s, u32 clr_w, BOOL bSolid, BOOL bWire)
{
	Fmatrix R;
	Fvector C = {(p1.x + p0.x) * 0.5f, (p1.y + p0.y) * 0.5f, (p1.z + p0.z) * 0.5f};
	R.scale(_abs(p1.x - p0.x), _abs(p1.y - p0.y), _abs(p1.z - p0.z));
	R.translate_over(C);
	RCache.set_xform_world(R);
	DrawIdentBox(bSolid, bWire, clr_s, clr_w);
}

void R5DUInterface::DrawSphere(const Fmatrix& parent, const Fvector& center, float radius, u32 clr_s, u32 clr_w,
                               BOOL bSolid, BOOL bWire)
{
	Fmatrix B;
	B.scale(radius, radius, radius);
	B.translate_over(center);
	B.mulA_43(parent);
	RCache.set_xform_world(B);
	DrawIdentSphere(bSolid, bWire, clr_s, clr_w);
}

namespace
{
	// DrawCylinder/DrawCone share this frame build (D3DUtils.cpp's own two
	// bodies are identical apart from mR.c).
	void BuildAxisFrame(const Fvector& origin, const Fvector& dir, float height, float radius, const Fmatrix& parent,
	                    Fmatrix& out_xf)
	{
		Fmatrix mScale;
		mScale.scale(2.f * radius, 2.f * radius, height);

		Fvector L_dir, L_up, L_right;
		L_dir.set(dir);
		L_dir.normalize();
		L_up.set(0, 1, 0);
		if (_abs(L_up.dotproduct(L_dir)) > .99f)
			L_up.set(0, 0, 1);
		L_right.crossproduct(L_up, L_dir);
		L_right.normalize();
		L_up.crossproduct(L_dir, L_right);
		L_up.normalize();

		Fmatrix mR;
		mR.i = L_right;
		mR._14 = 0;
		mR.j = L_up;
		mR._24 = 0;
		mR.k = L_dir;
		mR._34 = 0;
		mR.c = origin;
		mR._44 = 1;

		out_xf.mul(mR, mScale);
		out_xf.mulA_43(parent);
	}
} // namespace

void R5DUInterface::DrawCylinder(const Fmatrix& parent, const Fvector& center, const Fvector& dir, float height,
                                 float radius, u32 clr_s, u32 clr_w, BOOL bSolid, BOOL bWire)
{
	Fmatrix xf;
	BuildAxisFrame(center, dir, height, radius, parent, xf);
	RCache.set_xform_world(xf);
	DrawIdentCylinder(bSolid, bWire, clr_s, clr_w);
}

void R5DUInterface::DrawCone(const Fmatrix& parent, const Fvector& apex, const Fvector& dir, float height,
                             float radius, u32 clr_s, u32 clr_w, BOOL bSolid, BOOL bWire)
{
	Fmatrix xf;
	BuildAxisFrame(apex, dir, height, radius, parent, xf);
	RCache.set_xform_world(xf);
	DrawIdentCone(bSolid, bWire, clr_s, clr_w);
}

void R5DUInterface::DrawPlane(const Fvector& p, const Fvector& n, const Fvector2& scale, u32 clr_s, u32 clr_w,
                              BOOL bCull, BOOL bSolid, BOOL bWire)
{
	if (n.square_magnitude() < EPS_S)
		return;
	Fvector L_dir, L_up = n, L_right;
	L_dir.set(0, 0, 1);
	if (_abs(L_up.dotproduct(L_dir)) > .99f)
		L_dir.set(1, 0, 0);
	L_right.crossproduct(L_up, L_dir);
	L_right.normalize();
	L_dir.crossproduct(L_right, L_up);
	L_dir.normalize();

	Fmatrix mR;
	mR.i = L_right;
	mR._14 = 0;
	mR.j = L_up;
	mR._24 = 0;
	mR.k = L_dir;
	mR._34 = 0;
	mR.c = p;
	mR._44 = 1;

	if (bSolid)
	{
		Fvector v[4] = {{-scale.x, 0, -scale.y}, {+scale.x, 0, -scale.y}, {+scale.x, 0, +scale.y},
		               {-scale.x, 0, +scale.y}};
		for (auto& vv : v)
			mR.transform_tiny(vv);
		if (!bCull)
			RCache.set_CullMode(D3DCULL_NONE);
		m_dbg.DrawImmediateIndexed(D3DPT_TRIANGLELIST, v, 4, FanQuadIdx(), 6, 2, clr_s);
		if (!bCull)
			RCache.set_CullMode(D3DCULL_CCW);
	}
	if (bWire)
	{
		Fvector v[5] = {{-scale.x, 0, -scale.y}, {+scale.x, 0, -scale.y}, {+scale.x, 0, +scale.y},
		               {-scale.x, 0, +scale.y}, {-scale.x, 0, -scale.y}};
		for (int i = 0; i < 4; ++i)
			mR.transform_tiny(v[i]);
		v[4] = v[0];
		m_dbg.DrawImmediate(D3DPT_LINESTRIP, v, 5, 4, clr_w);
	}
}

void R5DUInterface::DrawPlane(const Fvector& center, const Fvector2& scale, const Fvector& rotate, u32 clr_s,
                              u32 clr_w, BOOL bCull, BOOL bSolid, BOOL bWire)
{
	Fmatrix M;
	M.setHPB(rotate.y, rotate.x, rotate.z);
	M.translate_over(center);

	if (bSolid)
	{
		Fvector v[4] = {{-scale.x, 0, -scale.y}, {-scale.x, 0, +scale.y}, {+scale.x, 0, +scale.y},
		               {+scale.x, 0, -scale.y}};
		for (auto& vv : v)
			M.transform_tiny(vv);
		if (!bCull)
			RCache.set_CullMode(D3DCULL_NONE);
		m_dbg.DrawImmediateIndexed(D3DPT_TRIANGLELIST, v, 4, FanQuadIdx(), 6, 2, clr_s);
		if (!bCull)
			RCache.set_CullMode(D3DCULL_CCW);
	}
	if (bWire)
	{
		Fvector v[5] = {{-scale.x, 0, -scale.y}, {+scale.x, 0, -scale.y}, {+scale.x, 0, +scale.y},
		               {-scale.x, 0, +scale.y}, {-scale.x, 0, -scale.y}};
		for (int i = 0; i < 4; ++i)
			M.transform_tiny(v[i]);
		v[4] = v[0];
		m_dbg.DrawImmediate(D3DPT_LINESTRIP, v, 5, 4, clr_w);
	}
}

void R5DUInterface::DrawRectangle(const Fvector& o, const Fvector& u, const Fvector& v, u32 clr_s, u32 clr_w,
                                  BOOL bSolid, BOOL bWire)
{
	if (bSolid)
	{
		Fvector t[6];
		t[0] = o;
		t[1].set(o.x + u.x + v.x, o.y + u.y + v.y, o.z + u.z + v.z);
		t[2].set(o.x + v.x, o.y + v.y, o.z + v.z);
		t[3] = o;
		t[4].set(o.x + u.x, o.y + u.y, o.z + u.z);
		t[5] = t[1];
		m_dbg.DrawImmediate(D3DPT_TRIANGLELIST, t, 6, 2, clr_s);
	}
	if (bWire)
	{
		Fvector t[5];
		t[0] = o;
		t[1].set(o.x + u.x, o.y + u.y, o.z + u.z);
		t[2].set(o.x + u.x + v.x, o.y + u.y + v.y, o.z + u.z + v.z);
		t[3].set(o.x + v.x, o.y + v.y, o.z + v.z);
		t[4] = o;
		m_dbg.DrawImmediate(D3DPT_LINESTRIP, t, 5, 4, clr_w);
	}
}

void R5DUInterface::DrawGrid()
{
	// UpdateGrid (D3DUtils.h) - the only producer of the point list this
	// drew - is not part of CDUInterface's abstract surface (DrawUtils.h
	// declares just DrawGrid()), so no caller reaching this through the
	// interface pointer can ever populate content for it. Real no-op, not a
	// silently narrowed feature: the interface gives it nothing to draw.
}

void R5DUInterface::DrawPivot(const Fvector& pos, float sz) { DrawCross(pos, sz, sz, sz, sz, sz, sz, 0xFF7FFF7F); }

// D3DUtils.cpp's own screen-locked orientation compass: origin is world-
// space (T.c + T.k*0.25, for perspective foreshortening of the three
// .015-unit taps only), but the fixed pixel nudge below (dx/dy) then pins
// the whole thing to the bottom-left corner regardless of T's translation -
// only T's rotation (i/j/k) still shows through. R4's per-vertex Gouraud
// gradient (grey origin -> solid axis colour) has no equivalent here (this
// renderer's VS is position-only, no vertex-colour attribute) - each leg is
// one solid-colour draw instead, same three axis colours, same geometry.
void R5DUInterface::DrawAxis(const Fmatrix& T)
{
	Fvector origin;
	origin.mad(T.c, T.k, 0.25f);
	Fvector taps[3] = {origin, origin, origin};
	taps[0].x += 0.015f;
	taps[1].y += 0.015f;
	taps[2].z += 0.015f;

	Fvector ndcOrigin;
	if (!ProjectToNdc(origin, ndcOrigin))
		return;
	float ox, oy;
	NdcToPixel(ndcOrigin, ox, oy);

	const float dx = -float(Device.dwWidth) / 2.2f;
	const float dy = float(Device.dwHeight) / 2.25f;
	ox += dx;
	oy += dy;

	static const u32 s_color[3] = {0xFFFF0000, 0xFF00FF00, 0xFF0000FF};
	static LPCSTR const s_label[3] = {"x", "y", "z"};
	for (int i = 0; i < 3; ++i)
	{
		Fvector tapNdc;
		if (!ProjectToNdc(taps[i], tapNdc))
			continue;
		float tx, ty;
		NdcToPixel(tapNdc, tx, ty);
		tx += dx;
		ty += dy;

		float sx0, sy0, sx1, sy1;
		PixelToNdc(ox, oy, sx0, sy0);
		PixelToNdc(tx, ty, sx1, sy1);
		const Fvector seg[2] = {{sx0, sy0, 0.f}, {sx1, sy1, 0.f}};
		m_dbg.DrawScreenSpace(D3DPT_LINELIST, seg, 2, 1, s_color[i]);

		m_dbg.Font().SetColor(0xFF909090);
		m_dbg.Font().Out(tx, ty, "%s", s_label[i]);
		m_dbg.Font().SetColor(0xFF000000);
		m_dbg.Font().Out(tx - 1, ty - 1, "%s", s_label[i]);
	}
}

// D3DUtils.cpp's own object-space gizmo: unlike DrawAxis above, this one
// stays at the object's actual screen position (no corner nudge) and its
// leg length scales with `w` (the clip-space w this same projection
// already computed) so it stays a constant apparent size regardless of
// distance - R4's own `s = w * sz`.
void R5DUInterface::DrawObjectAxis(const Fmatrix& T, float sz, BOOL sel)
{
	const float w = T.c.x * Device.mFullTransform._14 + T.c.y * Device.mFullTransform._24 +
	                T.c.z * Device.mFullTransform._34 + Device.mFullTransform._44;
	if (w < 0.f)
		return;
	const float s = w * sz;

	Fvector r, n, d;
	r.mad(T.c, T.i, s);
	n.mad(T.c, T.j, s);
	d.mad(T.c, T.k, s);

	Fvector ndcC, ndcR, ndcN, ndcD;
	if (!ProjectToNdc(T.c, ndcC) || !ProjectToNdc(r, ndcR) || !ProjectToNdc(n, ndcN) || !ProjectToNdc(d, ndcD))
		return;

	float cx, cy, rx, ry, nx, ny, ddx, ddy;
	NdcToPixel(ndcC, cx, cy);
	NdcToPixel(ndcR, rx, ry);
	NdcToPixel(ndcN, nx, ny);
	NdcToPixel(ndcD, ddx, ddy);

	const auto drawLeg = [&](float ex, float ey, u32 color) {
		float sx0, sy0, sx1, sy1;
		PixelToNdc(cx, cy, sx0, sy0);
		PixelToNdc(ex, ey, sx1, sy1);
		const Fvector seg[2] = {{sx0, sy0, 0.f}, {sx1, sy1, 0.f}};
		m_dbg.DrawScreenSpace(D3DPT_LINELIST, seg, 2, 1, color);
	};
	drawLeg(ddx, ddy, sel ? 0xFF0000FF : 0xFF000080);
	drawLeg(rx, ry, sel ? 0xFFFF0000 : 0xFF800000);
	drawLeg(nx, ny, sel ? 0xFF00FF00 : 0xFF008000);

	m_dbg.Font().SetColor(sel ? 0xFF000000 : 0xFF909090);
	m_dbg.Font().Out(rx, ry, "x");
	m_dbg.Font().Out(nx, ny, "y");
	m_dbg.Font().Out(ddx, ddy, "z");
	m_dbg.Font().SetColor(sel ? 0xFFFFFFFF : 0xFF000000);
	m_dbg.Font().Out(rx - 1, ry - 1, "x");
	m_dbg.Font().Out(nx - 1, ny - 1, "y");
	m_dbg.Font().Out(ddx - 1, ddy - 1, "z");
}

// D3DUtils.cpp's own editor marquee: a fixed semi-transparent green fill
// (D3DCOLOR_RGBA(127,255,127,64), its own m_SelectionRect global) over the
// pixel rectangle between the two corners, drawn as a fan through its own
// depth-disabled blend shader. Vulkan has no triangle-fan topology (see
// FanQuadIdx's own header comment) - same quad-as-two-triangles
// decomposition DrawPlane already uses, through DrawScreenSpaceIndexed's
// blend state instead of a second draw call.
void R5DUInterface::DrawSelectionRect(const Ivector2& start, const Ivector2& end)
{
	float x0, y0, x1, y1;
	PixelToNdc(float(start.x), float(start.y), x0, y0);
	PixelToNdc(float(end.x), float(end.y), x1, y1);
	const Fvector v[4] = {
		{x0, y0, 0.f}, {x0, y1, 0.f}, {x1, y1, 0.f}, {x1, y0, 0.f},
	};
	m_dbg.DrawScreenSpaceIndexed(D3DPT_TRIANGLELIST, v, 4, FanQuadIdx(), 6, 2, D3DCOLOR_RGBA(127, 255, 127, 64),
	                             true);
}

// D3DUtils.cpp's own OutText: shadow copy at the exact projected pixel,
// main text offset -1,-1 so the shadow peeks out - same order, same offset.
void R5DUInterface::OutText(const Fvector& pos, LPCSTR text, u32 color, u32 shadow_color)
{
	Fvector ndc;
	if (!ProjectToNdc(pos, ndc))
		return;
	float px, py;
	NdcToPixel(ndc, px, py);
	m_dbg.Font().SetColor(shadow_color);
	m_dbg.Font().Out(px, py, "%s", text);
	m_dbg.Font().SetColor(color);
	m_dbg.Font().Out(px - 1, py - 1, "%s", text);
}

R5DUInterface g_r5DUInterface(g_r5DebugRender);
