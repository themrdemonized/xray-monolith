// r5_debug_render.h : real Vulkan-backed IDebugRender + CDUInterface for R5.
//
// Reference implementations: shared xrRender/dxDebugRender.{h,cpp} (IDebugRender: line/triangle accumulation, per-color flush)
// and xrRender/D3DUtils.{h,cpp} (CDUInterface: the debug primitive library). Neither is reusable as-is: both route every draw
// through RCache.dbg_Draw/dbg_DrawTRI/dbg_DIP/dbg_DP (R_Backend_DBG.cpp), which is NOT in the R5 project (its D3D11 arm reaches
// for HW.pBaseRT/RImplementation); those symbols are declared in R_Backend.h but never DEFINED for R5, so calling them would
// fail to link. This file re-derives the same semantics against machinery that IS live on R5: RCache.Vertex/RCache.Index
// (xrRenderVK/vkDStreams.cpp's shared dynamic streams, VK_DynBuffer-backed - r5_stubs.cpp's CImGuiRenderR5 and dxUIRender draw
// per-frame geometry through them), R4's two debug materials ("editor\wire" and "editor\selection" - dxRenderDeviceRender.cpp's
// m_WireShader/m_SelectionShader) bound through RCache.set_Shader, and the standard constant binders those materials carry
// (Blender_Recorder_StandartBinding.cpp): m_WVP for the transform, tfactor for the per-draw colour, and the hdr10_parameters* set
// simple_color.ps needs for the UI display transform.
//
// CDUInterface's five "Ident" primitives (box/cone/sphere/sphere_part/cylinder, solid + wireframe) reuse the ACTUAL
// D3DUtils.cpp mesh data - xrRender/du_box.h, du_cone.h, du_sphere.h, du_sphere_part.h, du_cylinder.h - registered into
// xrRender_R5.vcxproj alongside this file; they are pure POD vertex/index tables with no D3D dependency (R4's
// r4_rendertarget_accum_point_geom.cpp already feeds du_sphere_vertices into dx10BufferUtils::CreateVertexBuffer as production
// geometry).
// dbgDrawPlacement/DrawAxis/DrawObjectAxis/DrawSelectionRect/OutText are ported too (SetColor/DrawScreenSpace below). R4
// (D3DUtils.cpp) fills those through a SEPARATE FVF::TL "already transformed" vertex format (vs_TL) but binds the SAME two
// editor materials to draw it, so on DX11 the WVP multiply is never actually bypassed. DrawScreenSpace reproduces the
// identical final NDC by CPU-projecting through Device.mFullTransform (what R4's _x2real/_y2real pixel math is derived from)
// and binding an identity view/project for that one draw. Caption text rides CGameFont directly (m_Font's D3DUtils.cpp
// precedent) via a private "stat_font" instance owned below; the glyph draw rides IFontRender, which the R5 factory satisfies
// with the shared dxFontRender (r5_stubs.cpp's factory table); SetColor/Out/OnRender here queue and flush correctly
// regardless.
#pragma once

#include "../../Include/xrRender/DebugRender.h"
#include "../../Include/xrRender/DrawUtils.h"
#include "../xrRender/SH_Atomic.h" // ref_geom, ref_shader

class CGameFont;

// ---------------------------------------------------------------------------
// IDebugRender - line/triangle accumulation, on-render flush, scene-mode and
// wireframe controls. dxDebugRender.cpp's own semantics (~180 lines),
// re-derived directly against RCache's dynamic streams.
// ---------------------------------------------------------------------------
class R5DebugRender : public IDebugRender, public pureRender
{
public:
	R5DebugRender();
	virtual ~R5DebugRender();

	// IDebugRender
	virtual void Render();
	virtual void add_lines(Fvector const* vertices, u32 const& vertex_count, u16 const* pairs,
	                       u32 const& pair_count, u32 const& color, bool bHud = false);
	// dxDebugRender.cpp's own body is DX9-only (HW.Caps.SceneMode does not
	// exist on the DX10/DX11/VK path either - matches the shared reference
	// 1:1, not a shortcut of it).
	virtual void NextSceneMode() {}
	virtual void ZEnable(bool bEnable);
	virtual void OnFrameEnd();
	virtual void SetShader(const debug_shader& shader);
	virtual void CacheSetXformWorld(const Fmatrix& M);
	virtual void CacheSetCullMode(CullMode m);
	// Matches R4/dxDebugRender.cpp's own USE_DX10/DX11 arm: D3DRS_AMBIENT has
	// no DX10+ render-state equivalent there either.
	virtual void SetAmbient(u32 colour);
	virtual void SetDebugShader(dbgShaderHandle shdHandle);
	virtual void DestroyDebugShader(dbgShaderHandle shdHandle);
	virtual void dbg_DrawTRI(Fmatrix& T, Fvector& p1, Fvector& p2, Fvector& p3, u32 C);

	// pureRender: Device.seqRender flush hook. Same priority dxDebugRender.
	// cpp's own RDebugRender wrapper registers at (REG_PRIORITY_LOW-100) -
	// after the scene, before UI.
	virtual void OnRender() { Render(); }

	// -------------------------------------------------------------------
	// Concrete-type surface below: NOT part of IDebugRender, reachable only
	// through this class directly (R5DUInterface in this file, and r5_stubs.cpp's
	// DUImplR5 hookup).
	// -------------------------------------------------------------------

	// set_FillMode equivalent: toggles the CBackend
	// polygon-mode override (VK_PipelineKey::fill_mode, vkPipeline.h) that
	// every triangle-topology draw issued after this call picks up, until
	// changed again. A no-op for the LINE-topology draws every other method
	// here issues - VkPipelineRasterizationStateCreateInfo::polygonMode never
	// affects VK_PRIMITIVE_TOPOLOGY_LINE_* rasterization, core spec.
	void SetFillMode(bool wireframe);

	// Immediate (non-accumulated) primitive submission: world-space
	// positions already resolved by the caller, one uniform colour applied
	// to the whole draw - editor.vs reads the colour from its "tfactor"
	// uniform and never touches its COLOR0 vertex input. add_lines'
	// flush and dbg_DrawTRI both fold into this pair; R5DUInterface's
	// primitives ride it directly for everything but the five static
	// "Ident" meshes below.
	void DrawImmediate(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, u32 prim_count, u32 color);
	void DrawImmediateIndexed(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, const u16* idx,
	                          u32 idx_count, u32 prim_count, u32 color);

	enum StaticShape
	{
		ShapeBox = 0,
		ShapeCone,
		ShapeSphere,
		ShapeSpherePart,
		ShapeCylinder,
		ShapeCount
	};
	// Draws one of the five pre-baked unit meshes (du_box.h/du_sphere.h/...
	// data, D3DUtils.cpp OnDeviceCreate's own precedent) with whatever world
	// transform is currently set on RCache (CacheSetXformWorld / direct
	// RCache.set_xform_world) and a uniform colour.
	void DrawStaticMesh(StaticShape shape, bool wire, u32 color);

	// Screen-space overlay primitives: caller supplies NDC (-1..1, y-up,
	// same convention Device.mFullTransform.transform() already produces
	// for every other draw's camera projection - see ProjectToNdc, the
	// free helper in r5_debug_render.cpp's anonymous namespace) positions
	// directly, bypassing the camera transform for exactly one draw
	// (identity world/view/project bound around it, then restored to
	// Device.mView/mProject). This is the VK-side replacement for R4's
	// separate FVF::TL "already transformed" vertex format (D3DUtils.cpp's
	// own vs_TL), which editor.vs multiplies by m_WVP anyway on DX11: one
	// vertex format, projected on the CPU. dbgDrawPlacement/DrawAxis/
	// DrawObjectAxis/DrawSelectionRect (R5DUInterface) ride these.
	void DrawScreenSpace(D3DPRIMITIVETYPE pt, const Fvector* ndc, u32 vcount, u32 prim_count, u32 color,
	                     bool blend = false);
	void DrawScreenSpaceIndexed(D3DPRIMITIVETYPE pt, const Fvector* ndc, u32 vcount, const u16* idx, u32 idx_count,
	                            u32 prim_count, u32 color, bool blend = false);

	// Lazily-created "stat_font" instance, D3DUtils.cpp's own m_Font
	// precedent (xr_new<CGameFont>("stat_font")). Flushed once a frame from
	// Render() below (CDrawUtilities::OnRender's own m_Font->OnRender()
	// call, folded into this class's existing pureRender hook instead of a
	// second one on R5DUInterface, which the shared CDUInterface base does
	// not register as pureRender at all).
	CGameFont& Font();

private:
	// One colour's accumulated line geometry. verts and indices live in one
	// record so a colour can never have one without the other (the engine is
	// built without C++ exceptions, so no .at() on a parallel map).
	struct Lines
	{
		xr_vector<Fvector> verts;
		xr_vector<u16> indices;
	};
	struct Batch
	{
		xr_unordered_map<u32, Lines> by_color;
		void clear() { by_color.clear(); }
		bool empty() const { return by_color.empty(); }
	};
	Batch m_world, m_hud;

	bool EnsurePipeline();
	void FlushBatch(Batch& b);
	void SetColor(u32 color);
	void EnsureStaticMeshes();
	// Shared body behind DrawImmediate/DrawScreenSpace: which of R4's two
	// debug materials the draw binds is the only thing those two callers
	// disagree about.
	void DrawImmediateWithShader(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, u32 prim_count, u32 color,
	                             ref_shader& shader);
	void DrawImmediateIndexedWithShader(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, const u16* idx,
	                                    u32 idx_count, u32 prim_count, u32 color, ref_shader& shader);

	bool m_pipeline_tried = false, m_pipeline_ready = false;
	//	R4's own pair (dxRenderDeviceRender.cpp): "editor\wire" carries every
	//	opaque line/triangle draw, "editor\selection" everywhere R4 reaches
	//	for m_SelectionShader instead - the alpha-blended Ident solids and the
	//	editor marquee. Both mount the same editor.vs + simple_color.ps; the
	//	pass state and the blend mode are the whole difference between them,
	//	and the blenders own both.
	ref_shader m_wire, m_selection;
	CGameFont* m_font = nullptr; // lazily created in Font(), see the header above
	ref_geom m_geom; // dynamic-stream geometry (position-only), RCache.Vertex/Index-backed

	//	Device-destroy teardown: releases the two materials, the font, the
	//	geometry refs and every readiness latch so a vid_restart's next
	//	EnsurePipeline() rebuilds cleanly instead of handing stale handles to
	//	a fresh device - the same rule every *_shutdown in
	//	r5_rendertarget.cpp enforces.

public:
	void OnDeviceDestroy();
private:

	struct StaticMesh
	{
		ref_geom geom_solid, geom_wire;
		//	SGeometry holds these as raw pointers and never releases them, so
		//	the mesh owns the creation references (OnDeviceDestroy releases).
		ID3DVertexBuffer* vb_solid = nullptr;
		ID3DIndexBuffer* ib_faces = nullptr;
		ID3DVertexBuffer* vb_wire = nullptr;
		ID3DIndexBuffer* ib_lines = nullptr;
		u32 vcount_solid = 0, vcount_wire = 0;
		u32 face_count = 0, line_count = 0;
		bool ready = false;
	};
	bool m_static_tried = false;
	StaticMesh m_static[ShapeCount];

	// dbgShaderWindow only (dxDebugRender.cpp's own dbgShaderCount == 1),
	// live "hud\\default" material path - already proven on R5 by
	// CImGuiRenderR5/dxUIRender (r5_stubs.cpp).
	ref_shader m_dbgShaders[dbgShaderCount];
};

extern R5DebugRender g_r5DebugRender;

// ---------------------------------------------------------------------------
// CDUInterface - the debug primitive library (D3DUtils.cpp), re-derived onto
// R5DebugRender's line/triangle/static-mesh primitives instead of D3DUtils'
// own SPrimitiveBuffer/RCache.dbg_* path.
// ---------------------------------------------------------------------------
class R5DUInterface : public CDUInterface
{
public:
	explicit R5DUInterface(R5DebugRender& dbg) : m_dbg(dbg) {}

	virtual void __stdcall DrawCross(const Fvector& p, float szx1, float szy1, float szz1, float szx2, float szy2,
	                                 float szz2, u32 clr, BOOL bRot45 = false);
	virtual void __stdcall DrawCross(const Fvector& p, float sz, u32 clr, BOOL bRot45 = false)
	{
		DrawCross(p, sz, sz, sz, sz, sz, sz, clr, bRot45);
	}
	virtual void __stdcall DrawFlag(const Fvector& p, float heading, float height, float sz, float sz_fl, u32 clr,
	                                BOOL bDrawEntity);
	virtual void __stdcall DrawRomboid(const Fvector& p, float radius, u32 clr);
	virtual void __stdcall DrawJoint(const Fvector& p, float radius, u32 clr);

	virtual void __stdcall DrawSpotLight(const Fvector& p, const Fvector& d, float range, float phi, u32 clr);
	virtual void __stdcall DrawDirectionalLight(const Fvector& p, const Fvector& d, float radius, float range,
	                                            u32 clr);
	virtual void __stdcall DrawPointLight(const Fvector& p, float radius, u32 clr);

	virtual void __stdcall DrawSound(const Fvector& p, float radius, u32 clr);
	virtual void __stdcall DrawLineSphere(const Fvector& p, float radius, u32 clr, BOOL bCross);

	// dbgDraw*: real cross/line geometry markers, matching the reference's
	// own DrawCross/DrawLine calls. dbgDrawPlacement's screen-space marker
	// box and caption are ported too (R5DebugRender::DrawScreenSpace +
	// Font(), this file's header comment).
	virtual void __stdcall dbgDrawPlacement(const Fvector&, int, u32, LPCSTR = 0, u32 = 0xffffffff);
	virtual void __stdcall dbgDrawVert(const Fvector& p0, u32 clr, LPCSTR caption = 0);
	virtual void __stdcall dbgDrawEdge(const Fvector& p0, const Fvector& p1, u32 clr, LPCSTR caption = 0);
	virtual void __stdcall dbgDrawFace(const Fvector& p0, const Fvector& p1, const Fvector& p2, u32 clr,
	                                   LPCSTR caption = 0);

	virtual void __stdcall DrawFace(const Fvector& p0, const Fvector& p1, const Fvector& p2, u32 clr_s, u32 clr_w,
	                                BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawLine(const Fvector& p0, const Fvector& p1, u32 clr);
	virtual void __stdcall DrawLink(const Fvector& p0, const Fvector& p1, float sz, u32 clr);
	virtual void __stdcall DrawFaceNormal(const Fvector& p0, const Fvector& p1, const Fvector& p2, float size,
	                                      u32 clr)
	{
		Fvector N, C, P;
		N.mknormal(p0, p1, p2);
		C.set(p0);
		C.add(p1);
		C.add(p2);
		C.div(3);
		P.mad(C, N, size);
		DrawLine(C, P, clr);
	}
	virtual void __stdcall DrawFaceNormal(const Fvector* p, float size, u32 clr)
	{
		DrawFaceNormal(p[0], p[1], p[2], size, clr);
	}
	virtual void __stdcall DrawFaceNormal(const Fvector& C, const Fvector& N, float size, u32 clr)
	{
		Fvector P;
		P.mad(C, N, size);
		DrawLine(C, P, clr);
	}

	virtual void __stdcall DrawSelectionBox(const Fvector& center, const Fvector& size, u32* c = 0);
	virtual void __stdcall DrawSelectionBoxB(const Fbox& box, u32* c = 0)
	{
		Fvector S, C;
		box.getsize(S);
		box.getcenter(C);
		DrawSelectionBox(C, S, c);
	}

	virtual void __stdcall DrawIdentSphere(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w);
	virtual void __stdcall DrawIdentSpherePart(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w);
	virtual void __stdcall DrawIdentCone(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w);
	virtual void __stdcall DrawIdentCylinder(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w);
	virtual void __stdcall DrawIdentBox(BOOL bSolid, BOOL bWire, u32 clr_s, u32 clr_w);

	virtual void __stdcall DrawBox(const Fvector& offs, const Fvector& Size, BOOL bSolid, BOOL bWire, u32 clr_s,
	                               u32 clr_w);
	virtual void __stdcall DrawAABB(const Fvector& p0, const Fvector& p1, u32 clr_s, u32 clr_w, BOOL bSolid,
	                                BOOL bWire);
	virtual void __stdcall DrawAABB(const Fmatrix& parent, const Fvector& center, const Fvector& size, u32 clr_s,
	                                u32 clr_w, BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawOBB(const Fmatrix& parent, const Fobb& box, u32 clr_s, u32 clr_w);
	virtual void __stdcall DrawSphere(const Fmatrix& parent, const Fvector& center, float radius, u32 clr_s,
	                                  u32 clr_w, BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawSphere(const Fmatrix& parent, const Fsphere& S, u32 clr_s, u32 clr_w, BOOL bSolid,
	                                  BOOL bWire)
	{
		DrawSphere(parent, S.P, S.R, clr_s, clr_w, bSolid, bWire);
	}

	virtual void __stdcall DrawCylinder(const Fmatrix& parent, const Fvector& center, const Fvector& dir,
	                                    float height, float radius, u32 clr_s, u32 clr_w, BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawCone(const Fmatrix& parent, const Fvector& apex, const Fvector& dir, float height,
	                                float radius, u32 clr_s, u32 clr_w, BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawPlane(const Fvector& center, const Fvector2& scale, const Fvector& rotate, u32 clr_s,
	                                 u32 clr_w, BOOL bCull, BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawPlane(const Fvector& p, const Fvector& n, const Fvector2& scale, u32 clr_s, u32 clr_w,
	                                 BOOL bCull, BOOL bSolid, BOOL bWire);
	virtual void __stdcall DrawRectangle(const Fvector& o, const Fvector& u, const Fvector& v, u32 clr_s, u32 clr_w,
	                                     BOOL bSolid, BOOL bWire);

	virtual void __stdcall DrawGrid();
	virtual void __stdcall DrawPivot(const Fvector& pos, float sz = 5.f);

	// DrawAxis/DrawObjectAxis/DrawSelectionRect/OutText are ported (this
	// file's header comment: R5DebugRender::DrawScreenSpace + Font()).
	// DrawIndexedPrimitive stays a real no-op below: D3DUtils.cpp's OWN
	// body is ALREADY empty in the reference, so leaving it empty here is
	// genuine 1:1 parity, not a shortcut.
	virtual void __stdcall DrawAxis(const Fmatrix& T);
	virtual void __stdcall DrawObjectAxis(const Fmatrix& T, float sz, BOOL sel);
	virtual void __stdcall DrawSelectionRect(const Ivector2& start, const Ivector2& end);
	virtual void __stdcall DrawIndexedPrimitive(int, u32, const Fvector&, const Fvector*, const u32&, const u32*,
	                                            const u32&, const u32&, float = 1.0f)
	{
	}
	virtual void __stdcall OutText(const Fvector& pos, LPCSTR text, u32 color = 0xFF000000,
	                               u32 shadow_color = 0xFF909090);

	// Process-lifetime resources (this file's shader/state/static-mesh
	// members), same precedent as r5_rendertarget.cpp's g_comp_vs/g_comp_
	// state/g_comp_table: "Placement-new and never destroyed... one object
	// for the life of the process." Nothing here is reset-aware either.
	virtual void OnDeviceDestroy() {}

private:
	R5DebugRender& m_dbg;
};

extern R5DUInterface g_r5DUInterface;
