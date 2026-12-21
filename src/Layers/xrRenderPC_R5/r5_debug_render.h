// r5_debug_render.h : Vulkan-backed IDebugRender + CDUInterface for R5.
//
// References: xrRender/dxDebugRender.{h,cpp} (IDebugRender: line/triangle accumulation, per-colour flush)
// and xrRender/D3DUtils.{h,cpp} (CDUInterface: the debug primitive library). Neither is reusable as is:
// both draw through RCache.dbg_Draw/dbg_DrawTRI/dbg_DIP/dbg_DP (R_Backend_DBG.cpp), whose D3D11 arm uses
// HW.pBaseRT/RImplementation, symbols declared in R_Backend.h but never defined for R5. This file
// re-derives the same semantics on RCache.Vertex/RCache.Index (the VK_DynBuffer-backed dynamic streams
// that CImGuiRenderR5 and dxUIRender also draw through), R4's two debug materials ("editor\wire" and
// "editor\selection", dxRenderDeviceRender's m_WireShader/m_SelectionShader) bound through
// RCache.set_Shader, and the standard constant binders those materials carry
// (Blender_Recorder_StandartBinding.cpp): m_WVP for the transform, tfactor for the per-draw colour, and
// the hdr10_parameters* set simple_color.ps needs for the display transform.
//
// CDUInterface's five "Ident" primitives (box, cone, sphere, sphere_part, cylinder; solid and wireframe)
// use the D3DUtils.cpp mesh data (xrRender/du_box.h, du_cone.h, du_sphere.h, du_sphere_part.h,
// du_cylinder.h): plain vertex/index tables with no D3D dependency.
//
// dbgDrawPlacement, DrawAxis, DrawObjectAxis, DrawSelectionRect and OutText go through DrawScreenSpace.
// R4 (D3DUtils.cpp) fills those through a separate FVF::TL "already transformed" format (vs_TL) but binds
// the same two editor materials, so on DX11 the WVP multiply is never bypassed. DrawScreenSpace
// reproduces the same final NDC by projecting on the CPU through Device.mFullTransform and binding an
// identity view/project for that one draw. Caption text uses CGameFont directly (a private "stat_font"
// instance, as D3DUtils.cpp's m_Font); the glyph draw goes through IFontRender, which the R5 factory
// satisfies with the shared dxFontRender (factory table in r5_engine_interface.cpp).
#pragma once

#include "../../Include/xrRender/DebugRender.h"
#include "../../Include/xrRender/DrawUtils.h"
#include "../xrRender/SH_Atomic.h" // ref_geom, ref_shader

class CGameFont;

// ---------------------------------------------------------------------------
// IDebugRender: line/triangle accumulation, on-render flush, scene-mode and wireframe controls, with
// dxDebugRender.cpp's semantics on RCache's dynamic streams.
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
	// dxDebugRender.cpp's body is DX9-only (HW.Caps.SceneMode does not exist on DX10/DX11/VK either).
	virtual void NextSceneMode() {}
	virtual void ZEnable(bool bEnable);
	virtual void OnFrameEnd();
	virtual void SetShader(const debug_shader& shader);
	virtual void CacheSetXformWorld(const Fmatrix& M);
	virtual void CacheSetCullMode(CullMode m);
	// As R4/dxDebugRender.cpp's USE_DX10/DX11 arm: D3DRS_AMBIENT has no DX10+ render-state equivalent.
	virtual void SetAmbient(u32 colour);
	virtual void SetDebugShader(dbgShaderHandle shdHandle);
	virtual void DestroyDebugShader(dbgShaderHandle shdHandle);
	virtual void dbg_DrawTRI(Fmatrix& T, Fvector& p1, Fvector& p2, Fvector& p3, u32 C);

	// pureRender: Device.seqRender flush hook, registered at (REG_PRIORITY_LOW-100) like dxDebugRender.cpp's
	// RDebugRender wrapper: after the scene, before UI.
	virtual void OnRender() { Render(); }

	// -------------------------------------------------------------------
	// Concrete-type surface below: not part of IDebugRender; reached through this class directly
	// (R5DUInterface, and DUImplR5 in r5_engine_interface.cpp).
	// -------------------------------------------------------------------

	// set_FillMode equivalent: toggles the CBackend polygon-mode override (VK_PipelineKey::fill_mode,
	// vkPipeline.h) for every triangle-topology draw after this call, until changed again. No effect on the
	// LINE-topology draws the other methods issue: polygonMode never affects VK_PRIMITIVE_TOPOLOGY_LINE_*
	// rasterization.
	void SetFillMode(bool wireframe);

	// Immediate (non-accumulated) primitive submission: world-space positions, one uniform colour for the
	// whole draw (editor.vs reads the colour from its "tfactor" uniform, never from its COLOR0 input).
	// add_lines' flush and dbg_DrawTRI fold into this pair; R5DUInterface's primitives use it for everything
	// but the five static "Ident" meshes.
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
	// Draws one of the five pre-baked unit meshes (du_*.h data) with the world transform currently set on
	// RCache (CacheSetXformWorld / RCache.set_xform_world) and a uniform colour.
	void DrawStaticMesh(StaticShape shape, bool wire, u32 color);

	// Screen-space overlay primitives: the caller supplies NDC positions (-1..1, y-up, the convention
	// Device.mFullTransform.transform() produces; see ProjectToNdc in r5_debug_render.cpp). The draw binds
	// identity world/view/project and restores Device.mView/mProject afterwards. This replaces R4's separate
	// FVF::TL "already transformed" vertex format (which editor.vs multiplies by m_WVP anyway on DX11): one
	// vertex format, projected on the CPU. R5DUInterface's dbgDrawPlacement, DrawAxis, DrawObjectAxis and
	// DrawSelectionRect use these.
	void DrawScreenSpace(D3DPRIMITIVETYPE pt, const Fvector* ndc, u32 vcount, u32 prim_count, u32 color,
	                     bool blend = false);
	void DrawScreenSpaceIndexed(D3DPRIMITIVETYPE pt, const Fvector* ndc, u32 vcount, const u16* idx, u32 idx_count,
	                            u32 prim_count, u32 color, bool blend = false);

	// Lazily created "stat_font" instance (D3DUtils.cpp's m_Font). Flushed once a frame from Render(), which
	// is already a pureRender hook; the shared CDUInterface base registers none.
	CGameFont& Font();

private:
	// One colour's accumulated line geometry. verts and indices share a record so a colour cannot have one
	// without the other (the engine builds without C++ exceptions, so no .at() on parallel maps).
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
	// Shared body behind DrawImmediate/DrawScreenSpace; the only difference is which of R4's two debug
	// materials the draw binds.
	void DrawImmediateWithShader(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, u32 prim_count, u32 color,
	                             ref_shader& shader);
	void DrawImmediateIndexedWithShader(D3DPRIMITIVETYPE pt, const Fvector* verts, u32 vcount, const u16* idx,
	                                    u32 idx_count, u32 prim_count, u32 color, ref_shader& shader);

	bool m_pipeline_tried = false, m_pipeline_ready = false;
	//	R4's pair (dxRenderDeviceRender.cpp): "editor\wire" carries every opaque line/triangle draw;
	//	"editor\selection" is used wherever R4 uses m_SelectionShader: the alpha-blended Ident solids and the
	//	editor marquee. Both mount the same editor.vs + simple_color.ps; they differ in pass state and blend
	//	mode, and the blenders own both.
	ref_shader m_wire, m_selection;
	CGameFont* m_font = nullptr;  // lazily created in Font()
	ref_geom m_geom; // dynamic-stream geometry (position-only), RCache.Vertex/Index-backed

	//	Device-destroy teardown: releases the two materials, the font, the geometry refs and every readiness
	//	latch, so the next EnsurePipeline() after a vid_restart rebuilds instead of handing stale handles to a
	//	new device.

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

	// dbgShaderWindow only (dxDebugRender.cpp's dbgShaderCount == 1): the "hud\\default" material path, as
	// CImGuiRenderR5/dxUIRender use it (r5_engine_interface.cpp).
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

	// dbgDraw*: cross/line markers matching the reference's DrawCross/DrawLine calls. dbgDrawPlacement's
	// marker box and caption use R5DebugRender::DrawScreenSpace and Font().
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

	// DrawIndexedPrimitive is empty: D3DUtils.cpp's body is empty too.
	virtual void __stdcall DrawAxis(const Fmatrix& T);
	virtual void __stdcall DrawObjectAxis(const Fmatrix& T, float sz, BOOL sel);
	virtual void __stdcall DrawSelectionRect(const Ivector2& start, const Ivector2& end);
	virtual void __stdcall DrawIndexedPrimitive(int, u32, const Fvector&, const Fvector*, const u32&, const u32*,
	                                            const u32&, const u32&, float = 1.0f)
	{
	}
	virtual void __stdcall OutText(const Fvector& pos, LPCSTR text, u32 color = 0xFF000000,
	                               u32 shadow_color = 0xFF909090);

	// R5DUInterface owns no device resources: R5DebugRender::OnDeviceDestroy (called from the device
	// teardown in r5_device_render.cpp) releases everything its primitives use.
	virtual void OnDeviceDestroy() {}

private:
	R5DebugRender& m_dbg;
};

extern R5DUInterface g_r5DUInterface;
