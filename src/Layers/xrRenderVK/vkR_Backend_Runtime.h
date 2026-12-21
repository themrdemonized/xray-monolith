// vkR_Backend_Runtime.h : USE_VK counterpart of dx10R_Backend_Runtime.h.
//
// Out-of-line definitions of CBackend's methods, and nothing else. CBackend itself is declared once in
// shared R_Backend.h and instantiated once as RCache in the shared R_Backend.cpp. Do not re-declare either
// here: the types collide with the real ones once a shared source file is compiled under USE_VK.
//
// Difference from D3D11: every setter here records state and returns. D3D11 can push a shader or vertex
// buffer when it is set; in Vulkan nearly all of that state (shaders, blend, depth, raster, vertex input,
// attachment formats) is immutable inside one VkPipeline, so the only correct moment to act is the draw,
// once the whole set is known. Setters stay cheap and Render() does the work.

#pragma once

#include "vkHW.h"
#include "vkConstantRing.h"
#include "vkDraw.h"
#include "vkState.h"
#include "vkPipeline.h"
#include "vkRenderTarget.h"
#include "../xrRenderVK/vkDebugGate.h"

// Shared xrRender spells the device layer `HW` and uses it as an object (`HW.pDevice`, `HW.Caps`),
// because on the D3D path it is `extern CHW HW`. R5's instance is HWVK (vkHW.h). An INLINE variable
// (C++17) gives one entity program-wide with external linkage, constant-initialised to HWVK's address,
// so unlike a namespace-scope reference in a header it neither multiply-defines nor gets per-TU internal
// linkage, and it is a real symbol (debugger-visible, usable as `&HW`). No R5 translation unit declares
// its own `HW` (xrRender/HW.h is DX-only).
inline VK_HW& HW = HWVK;

IC void CBackend::set_xform(u32 ID, const Fmatrix& M)
{
	stat.xforms++;
	// Same as D3D11: the transform reaches the shader as a constant through
	// R_xforms, not as fixed-function state, so there is nothing to set here.
}

IC void CBackend::set_RT(ID3DRenderTargetView* RT, u32 ID)
{
	if (RT != pRT[ID])
	{
		stat.target_rt++;
		pRT[ID] = RT;
		m_bChangedRTorZB = true;
	}
}

IC void CBackend::set_ZB(ID3DDepthStencilView* ZB)
{
	if (ZB != pZB || m_zb_read)
	{
		stat.target_zb++;
		pZB = ZB;
		m_zb_read = false;
		m_bChangedRTorZB = true;
	}
}

IC void CBackend::set_ZB_Read(ID3DDepthStencilView* ZB)
{
	if (ZB != pZB || !m_zb_read)
	{
		stat.target_zb++;
		pZB = ZB;
		m_zb_read = true;
		m_bChangedRTorZB = true;
	}
}

IC void CBackend::set_RT_Layers(u32 n)
{
	if (n != m_rt_layers)
	{
		m_rt_layers = n;
		m_bChangedRTorZB = true;
	}
}

ICF void CBackend::set_Format(SDeclaration* _decl)
{
	if (decl != _decl)
	{
#ifdef DEBUG
		stat.decl++;
#endif
		decl = _decl;
	}
}

ICF void CBackend::set_PS(ID3DPixelShader* _ps, LPCSTR _n)
{
	//	Raw binds carry no SPS, so they are never a rejected shader; set_PS(ref_ps&) sets the flag again
	//	after this returns.
	ps_compile_failed = false;
	if (ps != _ps)
	{
		stat.ps++;
		ps = _ps;
		//	Unconditional under VK: the names feed release-build diagnostics (see the members in R_Backend.h).
		ps_name = _n;
	}
}

ICF void CBackend::set_GS(ID3DGeometryShader* _gs, LPCSTR _n)
{
	if (gs != _gs)
	{
		gs = _gs;
#ifdef DEBUG
		gs_name = _n;
#endif
	}
}

ICF void CBackend::set_HS(ID3D11HullShader* _hs, LPCSTR _n)
{
	if (hs != _hs)
	{
		hs = _hs;
#ifdef DEBUG
		hs_name = _n;
#endif
	}
}

ICF void CBackend::set_DS(ID3D11DomainShader* _ds, LPCSTR _n)
{
	if (ds != _ds)
	{
		ds = _ds;
#ifdef DEBUG
		ds_name = _n;
#endif
	}
}

ICF void CBackend::set_CS(ID3D11ComputeShader* _cs, LPCSTR _n)
{
	if (cs != _cs)
	{
		cs = _cs;
#ifdef DEBUG
		cs_name = _n;
#endif
	}
}

ICF bool CBackend::is_TessEnabled()
{
	// Tessellation is an OPTIONAL Vulkan feature (tessellationShader): a bound hs/ds on a device without it
	// can never be a patch draw, so report "tessellation off" there (vkCreateDevice enables the feature
	// only when HWVK.has_tessellation, VUID-VkGraphicsPipelineCreateInfo-pStages-00705).
	return HWVK.has_tessellation && (ds != 0 || hs != 0);
}

ICF void CBackend::set_VS(ID3DVertexShader* _vs, LPCSTR _n)
{
	if (vs != _vs)
	{
		stat.vs++;
		vs = _vs;
		//	Unconditional under VK: the names feed release-build diagnostics (see the members in R_Backend.h).
		vs_name = _n;
	}
}

ICF void CBackend::set_VS(ref_vs& _vs)
{
	m_pVSSignature = &_vs->signature;
	set_VS(_vs->vs, _vs->cName.c_str());
}

ICF void CBackend::set_VS(SVS* _vs)
{
	m_pVSSignature = &_vs->signature;
	set_VS(_vs->vs, _vs->cName.c_str());
}

ICF void CBackend::set_Vertices(ID3DVertexBuffer* _vb, u32 _vb_stride)
{
	if ((vb != _vb) || (vb_stride != _vb_stride))
	{
#ifdef DEBUG
		stat.vb++;
#endif
		vb = _vb;
		vb_stride = _vb_stride;
		// Bound at draw: the stride belongs to the pipeline's vertex input state, which is not known yet.
	}
}

ICF void CBackend::set_Indices(ID3DIndexBuffer* _ib)
{
	if (ib != _ib)
	{
#ifdef DEBUG
		stat.ib++;
#endif
		ib = _ib;
	}
}

IC D3D_PRIMITIVE_TOPOLOGY TranslateTopology(D3DPRIMITIVETYPE T)
{
	static D3D_PRIMITIVE_TOPOLOGY translateTable[] =
	{
		D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, //	None
		D3D_PRIMITIVE_TOPOLOGY_POINTLIST, //	D3DPT_POINTLIST = 1,
		D3D_PRIMITIVE_TOPOLOGY_LINELIST, //	D3DPT_LINELIST = 2,
		D3D_PRIMITIVE_TOPOLOGY_LINESTRIP, //	D3DPT_LINESTRIP = 3,
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, //	D3DPT_TRIANGLELIST = 4,
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, //	D3DPT_TRIANGLESTRIP = 5,
		D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, //	D3DPT_TRIANGLEFAN = 6,
	};

	VERIFY(T < sizeof(translateTable) / sizeof(translateTable[0]));
	VERIFY(T >= 0);

	D3D_PRIMITIVE_TOPOLOGY result = translateTable[T];
	VERIFY(result != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);
	return result;
}

IC u32 GetIndexCount(D3DPRIMITIVETYPE T, u32 iPrimitiveCount)
{
	switch (T)
	{
	case D3DPT_POINTLIST: return iPrimitiveCount;
	case D3DPT_LINELIST: return iPrimitiveCount * 2;
	case D3DPT_LINESTRIP: return iPrimitiveCount + 1;
	case D3DPT_TRIANGLELIST: return iPrimitiveCount * 3;
	case D3DPT_TRIANGLESTRIP: return iPrimitiveCount + 2;
	default: NODEFAULT;
#ifdef DEBUG
		return 0;
#endif
	}
}

IC void CBackend::ApplyPrimitieTopology(D3D_PRIMITIVE_TOPOLOGY Topology)
{
	// Recorded, not applied: topology is part of the pipeline, selected at draw.
	m_PrimitiveTopology = Topology;
}

ICF void CBackend::set_RT_present()
{
	if (!FrameLoopVK.m_frame_valid)
		return;

	//	Drop the target binding first so a later set_RT still sees a change, then let ApplyRTandZB close the
	//	scope: that transitions the targets just written to shader-read, which the composite pass is about
	//	to sample.
	for (u32 i = 0; i < 4; ++i)
		set_RT(nullptr, i);
	set_ZB(nullptr);
	ApplyRTandZB();

	VK_FrameLoop::Frame& f = FrameLoopVK.current();
	//	No clear of its own: whatever already drew this frame stays. The frame's one clear is DEFERRED by
	//	BeginFrame (lazy open) until the first scope open on the frame target; SetFrameTarget resolves that
	//	pending clear against any armed DiscardNextOpen latch, and otherwise reopens LOAD.
	//	ActiveColorView() rather than a direct swapchain read: on a presentation-suppressed (SVP) frame it
	//	is the offscreen final-frame target, and the return to the frame's base target must land on the
	//	image the frame is recording into.
	const VkImageView frame_view = FrameLoopVK.ActiveColorView();
	RenderScopeVK.SetFrameTarget(f.cmd, frame_view, RenderTargetsVK.ExtentOf(frame_view), 0.f, 0.f, 0.f, FALSE);
}

//	The public door onto the draw-driven switch below, for a phase that must not depend on issuing a draw.
//	ApplyRTandZB no-ops when nothing changed and no clear is armed, so this costs nothing after a phase
//	that rebound what was already there; with a clear armed it reopens the scope so the clear lands on the
//	set just bound.
ICF void CBackend::set_RT_apply()
{
	ApplyRTandZB();
}

ICF void CBackend::invalidate_RT()
{
	m_bChangedRTorZB = true;
}

ICF void CBackend::ApplyRTandZB()
{
	//	An armed clear is a load op that only a scope open can carry, and set_RT/set_ZB leave the dirty flag
	//	alone when a phase rebinds the handle that is already bound. Without this a clear armed for that set
	//	would be skipped here and land on whatever opens next; R4 clears the named target at the call. Only
	//	with something bound: with nothing bound the frame-target scope (set_RT_present) is live, and Set()
	//	on a null set closes it without consuming the latch, which would then do so again on every draw.
	const bool clear_pending = RenderScopeVK.HasArmedClear() &&
		(pRT[0] || pRT[1] || pRT[2] || pRT[3] || pZB);
	if (!m_bChangedRTorZB && !clear_pending)
		return;
	m_bChangedRTorZB = false;

	if (!FrameLoopVK.m_frame_valid)
		return;

	// With dynamic rendering the attachment set *is* the rendering scope, so a target change is a scope
	// restart, and the only legal place to move the outgoing targets to shader-read and the incoming ones
	// to attachment layout. VK_RenderScope::Set does both, and no-ops when the set is unchanged and no
	// clear is armed (passes usually rebind what is already there).
	VkImageView views[4] =
	{
		(VkImageView)pRT[0], (VkImageView)pRT[1], (VkImageView)pRT[2], (VkImageView)pRT[3]
	};

	//	Extent follows the first bound target, never a hardcoded swapchain size: a shadow map would
	//	otherwise render into the top-left corner of a swapchain-sized area, and a target smaller than the
	//	swapchain would put renderArea outside the image. Colour first, falling back to depth for a pass
	//	that binds none.
	VkImageView extent_src = VK_NULL_HANDLE;
	for (int i = 0; i < 4 && VK_NULL_HANDLE == extent_src; ++i)
		extent_src = views[i];
	if (VK_NULL_HANDLE == extent_src)
		extent_src = (VkImageView)pZB; // depth-only pass binds no colour

	VkExtent2D e = RenderTargetsVK.ExtentOf(extent_src);
	//	renderArea must fit EVERY attachment, not just the first colour (VUID-VkRenderingInfo-pNext-06079
	//	family). The live mismatch is the no-bloom fallback under borderless render-scale: swapchain colour
	//	at monitor size, rt_Depth at the vid_mode. Clamping to the smaller keeps the draw legal.
	if (pZB && extent_src != (VkImageView)pZB)
	{
		const VkExtent2D ze = RenderTargetsVK.ExtentOf((VkImageView)pZB);
		if (ze.width && ze.height)
		{
			e.width = _min(e.width, ze.width);
			e.height = _min(e.height, ze.height);
		}
	}
	const u32 w = e.width;
	const u32 h = e.height;

	//	The staged layer count travels with the target set, so the scope's same-set early-out sees a
	//	layer-only change and restarts.
	RenderScopeVK.Set(FrameLoopVK.current().cmd, views, (VkImageView)pZB, w, h, m_rt_layers,
	                  m_zb_read ? VK_DepthUse::Read : VK_DepthUse::Write);
}

IC void CBackend::set_Geometry(SGeometry* _geom)
{
	set_Format(&*_geom->dcl);
	set_Vertices(_geom->vb, _geom->vb_stride);
	set_Indices(_geom->ib);
}

IC void CBackend::set_Scissor(Irect* R) { set_Scissor(R, "?"); }

IC void CBackend::set_Scissor(Irect* R, LPCSTR who)
{
	m_scissor_who = who;
	if (R)
	{
		m_scissor_enabled = true;
		m_scissor = *R;
	}
	else
		m_scissor_enabled = false;
}

IC void CBackend::set_Stencil(u32 _enable, u32 _func, u32 _ref, u32 _mask, u32 _writemask, u32 _fail, u32 _pass,
                              u32 _zfail)
{
	// Straight into CBackend's own fields, which the draw path pushes as dynamic stencil state. D3D11 routes
	// the same call through dx10StateManager::SetStencil; this mirrors its one non-obvious behaviour: with
	// the test disabled only the enable is updated, so the ops and masks of the last enabled state survive.
	stencil_enable = _enable;
	if (!stencil_enable)
		return;

	stencil_func = _func;
	stencil_ref = _ref;
	stencil_mask = _mask;
	stencil_writemask = _writemask;
	stencil_fail = _fail;
	stencil_pass = _pass;
	stencil_zfail = _zfail;
}

IC void CBackend::set_Z(u32 _enable) { z_enable = _enable; }
IC void CBackend::set_ZFunc(u32 _func) { z_func = _func; }
IC void CBackend::set_AlphaRef(u32 _value) { alpha_ref = _value; }
IC void CBackend::set_ColorWriteEnable(u32 _mask)
{
	colorwrite_mask = _mask;
	//	Explicit override: set_States seeds the mask from the state and clears this, so the pipeline
	//	builder applies the override to every attachment only while this flag is set.
	colorwrite_override = 1;
}
ICF void CBackend::set_FillMode(u32 _mode) { fill_mode = _mode; }
ICF void CBackend::set_CullMode(u32 _mode) { cull_mode = _mode; }

//	Everything set_Constants needs from a table, resolved once: which shadow goes in which (stage, index)
//	slot, which slots are declared, and which constants carry a handler. A table is complete before it is
//	first bound (merge, copy and binder attachment all precede it), so this runs on the first switch to it
//	and again only if vk_switch_plan_current() says the table changed underneath.
inline void r5_build_switch_plan(R_constant_table& C)
{
	static_assert(R_constant_table::vk_switch_plan::k_stages == R_constants::BT_COUNT,
		"vk_switch_plan carries one declared mask per stage");
	//	One bit per declared slot; MaxCBuffers fits a u16 per stage.
	static_assert(CBackend::MaxCBuffers <= 16, "declared_mask holds one u16 per stage");

	R_constant_table::vk_switch_plan& plan = C.vk_plan;
	plan.seats.clear();
	plan.handlers.clear();
	for (u16& m : plan.declared_mask)
		m = 0;

	plan.seats.reserve(C.m_VKBlocks.size());
	for (R_constant_table::vk_block_record& b : C.m_VKBlocks)
	{
		const u32 index = b.key & CB_BufferIndexMask;
		if (index >= CBackend::MaxCBuffers)
			continue;

		R_constants::BufferType bt;
		switch (b.key & CB_BufferTypeMask)
		{
		case CB_BufferPixelShader: bt = R_constants::BT_PixelBuffer; break;
		case CB_BufferVertexShader: bt = R_constants::BT_VertexBuffer; break;
		case CB_BufferGeometryShader: bt = R_constants::BT_GeometryBuffer; break;
		case CB_BufferHullShader: bt = R_constants::BT_HullBuffer; break;
		case CB_BufferDomainShader: bt = R_constants::BT_DomainBuffer; break;
		case CB_BufferComputeShader: bt = R_constants::BT_Compute; break;
		default: continue;
		}
		plan.seats.push_back({&b.shadow, u32(bt), index});
		plan.declared_mask[bt] |= u16(1u << index);
	}

	for (ref_constant& rc : C.table)
	{
		R_constant* Cs = &*rc;
		if (Cs && Cs->handler)
			plan.handlers.push_back(Cs);
	}

	plan.uid = C.vk_uid.value;
	plan.blocks_data = C.m_VKBlocks.data();
	plan.blocks_size = C.m_VKBlocks.size();
	plan.table_size = C.table.size();
	plan.built = true;
#if XR_PROFILER_ENABLED
	++g_r5_constant_switch_counters.plan_builds;
#endif
}

IC void CBackend::set_Constants(R_constant_table* C)
{
	// caching
	if (ctable == C) return;
	PROF_EVENT("R5::SetConstants");
	R_constant_table* prev = ctable;
	ctable = C;
	xforms.unmap();
	hemi.unmap();
	//	The shader bus's obj_ lanes belong to the outgoing table: the constants they point at carry that
	//	table's block offsets (dx10R_Backend_Runtime.h).
	bus_object.unmap();
	tree.unmap();
	lod_constant = nullptr;

	// Reseat every (stage, index) slot the new table declares onto ITS OWN persistent shadow, then null
	// whatever the outgoing table left behind that C does not redeclare. This runs only on a table switch
	// (the early return above skips it for draws that keep the same shader), so it is pointer bookkeeping,
	// not per-draw cost. The seat list and declared masks come from the table's plan
	// (r5_build_switch_plan); m_VKSeatedMask names the slots the outgoing table seated, so only those can
	// need nulling.
	const R_constant_table::vk_switch_plan* plan = nullptr;
	if (C)
	{
		if (!C->vk_switch_plan_current())
			r5_build_switch_plan(*C);
		plan = &C->vk_plan;
#ifdef DEBUG
		{
			// A handler attached after the plan was built must have gone through vk_invalidate_plan()
			size_t with_handler = 0;
			for (ref_constant& rc : C->table)
			{
				R_constant* Cs = &*rc;
				if (Cs && Cs->handler)
					++with_handler;
			}
			VERIFY(with_handler == plan->handlers.size());
		}
#endif

		for (const R_constant_table::vk_switch_plan::seat& s : plan->seats)
		{
			//	-dxdebug isolation invariant: two DIFFERENT tables sharing a physical (stage, index) slot
			//	must never hand this draw the OTHER table's bytes. Table-owned shadows make that
			//	structurally true (the pointer below always lands on C's own shadow); this only confirms
			//	it, firing on a non-similar transition (sizes disagree), budget-throttled.
			if (RenderDebug::Enabled())
			{
				VK_ConstantBufferShadow* outgoing = m_aStageConstants[s.stage][s.index];
				if (outgoing && outgoing != s.shadow && outgoing->Size() != s.shadow->Size())
				{
					if (r5_report_once("VK constants: table switch crossed non-similar same-slot blocks", 16))
						RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
							"VK constants: stage %u block %u swapped table %p -> %p (%u -> %u B) - isolated, no bytes carried over",
						    s.stage, s.index, (void*)prev, (void*)C, outgoing->Size(), s.shadow->Size());
				}
			}

			m_aStageConstants[s.stage][s.index] = s.shadow;
		}
	}
	for (u32 bt = 0; bt < R_constants::BT_COUNT; ++bt)
	{
		const u16 declared = plan ? plan->declared_mask[bt] : u16(0);
		u16 stale = u16(m_VKSeatedMask[bt] & ~declared);
		for (u32 i = 0; stale; ++i, stale >>= 1)
			if (stale & 1u)
				m_aStageConstants[bt][i] = nullptr;
		m_VKSeatedMask[bt] = declared;
	}

#if XR_PROFILER_ENABLED
	++g_r5_constant_switch_counters.switches;
#endif
	if (0 == C) return;

	// Constant handlers (fog, sun direction, ...) compute their value on bind rather than being set by
	// name. Same walk D3D11 runs at the end of its set_Constants, over the constants that have one, in order.
	for (R_constant* Cs : plan->handlers)
		if (Cs->handler)
			Cs->handler->setup(Cs);
#if XR_PROFILER_ENABLED
	g_r5_constant_switch_counters.handlers_run += u32(plan->handlers.size());
	g_r5_constant_switch_counters.entries_skipped += u32(C->table.size() - plan->handlers.size());
#endif
}

//	Descriptor sets are pushed from the textures_* / textures_uav arrays at draw and dispatch time, so
//	dropping a slot (array entry and occupancy bit) is the whole unbind. `T = nullptr` makes the next
//	set_Textures rebind an equal list, which it would otherwise skip.
IC void CBackend::unbind_texture(CTexture* t)
{
	if (!t)
		return;

	const auto drop = [t](auto& slots, auto& occupancy)
	{
		for (u32 slot = 0; slot < u32(std::size(slots)); ++slot)
			if (slots[slot] == t)
			{
				slots[slot] = nullptr;
				occupancy.clear(slot);
			}
	};

	drop(textures_ps, occupied_ps);
	drop(textures_vs, occupied_vs);
	drop(textures_gs, occupied_gs);
	drop(textures_hs, occupied_hs);
	drop(textures_ds, occupied_ds);
	drop(textures_cs, occupied_cs);
	for (u32 stage = 0; stage < mtMaxUAVStages; ++stage)
		drop(textures_uav[stage], occupied_uav[stage]);
	T = nullptr;
}

IC void CBackend::clear_cs_resources()
{
	for (u32 slot = 0; slot < mtMaxComputeShaderTextures; ++slot)
	{
		textures_cs[slot] = nullptr;
		textures_uav[R5_SS_COMPUTE][slot] = nullptr;
	}
	occupied_cs.reset();
	occupied_uav[R5_SS_COMPUTE].reset();
	textures_cs_used = 0;
	T = nullptr;
}

IC void CBackend::Render(D3DPRIMITIVETYPE T, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC)
{
	D3D_PRIMITIVE_TOPOLOGY Topology = TranslateTopology(T);
	u32 iIndexCount = GetIndexCount(T, PC);

	stat.calls++;
	stat.verts += countV;
	stat.polys += PC;

	ApplyPrimitieTopology(Topology);
	ApplyRTandZB();

	// Nothing to push here. On D3D11 this is where each dirty ID3D11Buffer is mapped and re-uploaded; R5 has
	// no per-slot GPU buffer: the dirty shadows are copied into a VK_ConstantRing slice inside
	// CBackend::Render, which also pushes the descriptor naming that slice. Splitting the upload from the
	// push would let a draw bind a slice written by the next draw's constants.
	vk_submit_draw(iIndexCount, startI, baseV, TRUE);
}

IC void CBackend::RenderInstancedIndexed(D3DPRIMITIVETYPE T, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC, u32 instanceCount, u32 startInstanceLocation)
{
	//	Counted per call, as the D3D11 backend counts it.
	stat.calls++;
	stat.verts += countV;
	stat.polys += PC;

	ApplyPrimitieTopology(TranslateTopology(T));
	ApplyRTandZB();

	vk_submit_draw_instanced(GetIndexCount(T, PC), startI, baseV, instanceCount, startInstanceLocation);
}

IC void CBackend::RenderGroupVK(const VkDrawArgs* a, u32 n)
{
	if (!a || !n)
		return;

	for (u32 i = 0; i < n; ++i)
	{
		stat.calls++;
		stat.verts += a[i].countV;
		stat.polys += a[i].PC;
	}

	ApplyPrimitieTopology(TranslateTopology(D3DPT_TRIANGLELIST));
	ApplyRTandZB();
	vk_submit_draw_group(a, n);
}

IC void CBackend::Render(D3DPRIMITIVETYPE T, u32 startV, u32 PC)
{
	//	Core Vulkan has no triangle-fan topology; drop unported fan calls.
	if (T == D3DPT_TRIANGLEFAN)
		return;

	D3D_PRIMITIVE_TOPOLOGY Topology = TranslateTopology(T);
	u32 iVertexCount = GetIndexCount(T, PC);

	stat.calls++;
	stat.verts += 3 * PC;
	stat.polys += PC;

	ApplyPrimitieTopology(Topology);
	ApplyRTandZB();
	vk_submit_draw(iVertexCount, startV, 0, FALSE);
}

IC void CBackend::Compute(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
	stat.calls++;
	//	Private members handed over explicitly: vk_submit_dispatch is a free function in xrRenderVK
	//	(R_Backend.h is shared code and grants it no friendship), and this member function already has
	//	access. R5_SS_COMPUTE (vkState.h) rather than R5_VK_STAGE_COMPUTE: the two are asserted equal in
	//	vkPipeline.cpp, and naming the one already declared here keeps spirv-reflect out of every
	//	translation unit that includes the backend runtime.

	vk_submit_dispatch((VkShaderModule)cs, ctable, textures_cs,
	                   textures_uav[R5_SS_COMPUTE], (const vkState*)state,
	                   m_aStageConstants[R_constants::BT_Compute],
	                   ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
}

IC void CBackend::ComputeIndirect(VkBuffer args, VkDeviceSize offset)
{
	stat.calls++;
	//	Same hand-over as Compute() above.
	vk_submit_dispatch_indirect((VkShaderModule)cs, ctable, textures_cs,
	                            textures_uav[R5_SS_COMPUTE], (const vkState*)state,
	                            m_aStageConstants[R_constants::BT_Compute],
	                            args, offset);
}

IC void CBackend::get_ConstantDirect(shared_str& n, u32 DataSize, void** pVData, void** pGData, void** pPData)
{
	R_constant* C = get_c(n);

	if (C)
		constants.access_direct(C, DataSize, pVData, pGData, pPData);
	else
	{
		if (pVData) *pVData = 0;
		if (pGData) *pGData = 0;
		if (pPData) *pPData = 0;
	}
}
