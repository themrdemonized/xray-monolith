#include "stdafx.h"
#pragma hdrstop

#pragma warning(push)
#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(pop)

#include "../../xrCDB/frustum.h"

#if defined(USE_VK)
//	_BitScanForward64, for set_Textures' stale-slot walks.
#include <intrin.h>
#endif

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/StateManager/dx10StateManager.h"
#include "../xrRenderDX10/StateManager/dx10ShaderResourceStateCache.h"
#endif	USE_DX10
#if defined(USE_VK)
//	The engine resource-index encoding set_Textures routes storage-image binds
//	by; the VK layer owns it because reflection is what produces those indices.
#include "../xrRenderVK/vkConstantTable.h"
#endif

void CBackend::OnFrameEnd()
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
#if defined(USE_VK)
		//	No immediate context to clear. Everything D3D11 unbinds here lives
		//	in a pipeline or a descriptor push, both of which are rebuilt from
		//	CBackend's own fields on the next draw; dropping those fields is
		//	exactly what Invalidate does.
		Invalidate();
#elif defined(USE_DX10) || defined(USE_DX11)
		HW.pContext->ClearState();
		Invalidate();
#else	//	USE_DX10

		for (u32 stage = 0; stage < HW.Caps.raster.dwStages; stage++)
			CHK_DX(HW.pDevice->SetTexture(0,0));
		CHK_DX(HW.pDevice->SetStreamSource (0,0,0,0));
		CHK_DX(HW.pDevice->SetIndices (0));
		CHK_DX(HW.pDevice->SetVertexShader (0));
		CHK_DX(HW.pDevice->SetPixelShader (0));
		Invalidate();
#endif	//	USE_DX10
	}
	//#endif
}

void CBackend::OnFrameBegin()
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		PGO(Msg("PGO:*****frame[%d]*****",RDEVICE.dwFrame));
#if defined(USE_VK)
		//	Base RT and ZB are bound by the render-target layer when it begins
		//	a pass, not here: the swapchain image for this frame is not known
		//	until acquire, which happens after this call.
		Invalidate();
#elif defined(USE_DX10) || defined(USE_DX11)
		Invalidate();
		//	DX9 sets base rt nd base zb by default
		RImplementation.rmNormal();
		set_RT(HW.pBaseRT);
		set_ZB(HW.pBaseZB);
#endif	//	USE_DX10
		Memory.mem_fill(&stat, 0, sizeof(stat));
#if defined(USE_VK)
		//	Flush plus the grow check: a mid-frame wrap last frame corrupted
		//	that frame's earliest geometry, and this is the only safe point to
		//	swap the backing store (recorded command buffers name the old one).
		Vertex.vk_frame_begin();
		Index.vk_frame_begin();
#else
		Vertex.Flush();
		Index.Flush();
#endif
		set_Stencil(FALSE);
	}
	//#endif
}

#if defined(USE_DX10) || defined(USE_DX11)
void CBackend::unbind_texture(CTexture* t)
{
	for (u32 i = 0; i < mtMaxPixelShaderTextures; ++i)
		if (textures_ps[i] == t)
		{
			textures_ps[i] = nullptr;
			SRVSManager.SetPSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxVertexShaderTextures; ++i)
		if (textures_vs[i] == t)
		{
			textures_vs[i] = nullptr;
			SRVSManager.SetVSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxGeometryShaderTextures; ++i)
		if (textures_gs[i] == t)
		{
			textures_gs[i] = nullptr;
			SRVSManager.SetGSResource(i, nullptr);
		}
#ifdef USE_DX11
	for (u32 i = 0; i < mtMaxHullShaderTextures; ++i)
		if (textures_hs[i] == t)
		{
			textures_hs[i] = nullptr;
			SRVSManager.SetHSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxDomainShaderTextures; ++i)
		if (textures_ds[i] == t)
		{
			textures_ds[i] = nullptr;
			SRVSManager.SetDSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxComputeShaderTextures; ++i)
		if (textures_cs[i] == t)
		{
			textures_cs[i] = nullptr;
			SRVSManager.SetCSResource(i, nullptr);
		}
#endif

	// the next set_Textures must rebind even an equal list
	T = nullptr;
	SRVSManager.Apply();
}
#endif

#ifdef USE_DX11
void CBackend::clear_cs_resources()
{
	for (u32 i = 0; i < mtMaxComputeShaderTextures; ++i)
	{
		textures_cs[i] = nullptr;
		SRVSManager.SetCSResource(i, nullptr);
	}
	T = nullptr;
	SRVSManager.Apply();
}
#endif

#if defined(USE_VK)
void r5_blend_constants_reset(); // vkDraw.h
#endif

void CBackend::Invalidate()
{
	pRT[0] = NULL;
	pRT[1] = NULL;
	pRT[2] = NULL;
	pRT[3] = NULL;
	pZB = NULL;

	decl = NULL;
	vb = NULL;
	ib = NULL;
	vb_stride = 0;

	state = NULL;
	ps = NULL;
#if defined(USE_VK)
	ps_compile_failed = false;
	//	A target change left pending across the invalidate would make the next draw
	//	apply a null target set and close the frame scope.
	m_bChangedRTorZB = false;
	//	A blend factor a mask redraw set must not outlive the state it was set under (vkDraw.h)
	r5_blend_constants_reset();
#endif
	vs = NULL;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	gs = NULL;
#endif
	
#if defined(USE_DX11) || defined(USE_VK)
	hs = 0;
	ds = 0;
	cs = 0;
#endif
	ctable = NULL;

	T = NULL;
	M = NULL;
	C = NULL;

	stencil_enable = u32(-1);
	stencil_func = u32(-1);
	stencil_ref = u32(-1);
	stencil_mask = u32(-1);
	stencil_writemask = u32(-1);
	stencil_fail = u32(-1);
	stencil_pass = u32(-1);
	stencil_zfail = u32(-1);
	fill_mode = u32(-1);
	cull_mode = u32(-1);
	z_enable = u32(-1);
	z_func = u32(-1);
	alpha_ref = u32(-1);
	colorwrite_mask = u32(-1);
#if defined(USE_VK)
	colorwrite_override = 0;
	//	Same reset as pRT/pZB above: a layered phase that raised this must not
	//	leak the raised count into the next frame's first scope.
	m_rt_layers = 1;
	m_zb_read = false;
	//	A viewport override belongs to the walk that set it; a device reset or level load must not inherit one.
	reset_ViewportRectOverride();
#endif

	//	Since constant buffers are unmapped (for DirecX 10)
	//	transform setting handlers should be unmapped too.
	xforms.unmap();

#if defined(USE_VK)
	//	The bus obj_ lanes name constants of the table dropped above, and the
	//	drawn object belongs to a frame that is over: a particle effect drawn
	//	before the next apply() must not read it back through object().
	//	unmap() first so apply(nullptr) only clears the drawn pointer.
	bus_object.unmap();
	bus_object.apply(nullptr);
#endif

#if defined(USE_DX10) || defined(USE_DX11)
	m_pInputLayout = NULL;
	m_PrimitiveTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_bChangedRTorZB = false;
	m_pInputSignature = NULL;
	for (int i = 0; i < MaxCBuffers; ++i)
	{
		m_aPixelConstants[i] = 0;
		m_aVertexConstants[i] = 0;
		m_aGeometryConstants[i] = 0;
#ifdef USE_DX11
		m_aHullConstants[i] = 0;
		m_aDomainConstants[i] = 0;
		m_aComputeConstants[i] = 0;
#endif
	}
	StateManager.Reset();
	//	Redundant call. Just no note that we need to unmap const
	//	if we create dedicated class.
	StateManager.UnmapConstants();
	SSManager.ResetDeviceState();
	SRVSManager.ResetDeviceState();

	for (u32 gs_it = 0; gs_it < mtMaxGeometryShaderTextures;) textures_gs[gs_it++] = 0;
#ifdef USE_DX11
	for (u32 hs_it = 0; hs_it < mtMaxHullShaderTextures;) textures_hs[hs_it++] = 0;
	for (u32 ds_it = 0; ds_it < mtMaxDomainShaderTextures;) textures_ds[ds_it++] = 0;
	for (u32 cs_it = 0; cs_it < mtMaxComputeShaderTextures;) textures_cs[cs_it++] = 0;
	textures_cs_used = 0;
#endif
#endif	//	USE_DX10
#if defined(USE_VK)
	//	Every active shadow pointer names a block owned by whatever table was
	//	bound when it was set (r_constants.h). ctable is already dropped above;
	//	drop these too so a stray RCache.set_c() before the next set_Constants
	//	cannot write through a pointer into a table this frame boundary left.
	for (u32 bt = 0; bt < R_constants::BT_COUNT; ++bt)
		for (u32 i = 0; i < MaxCBuffers; ++i)
			m_aStageConstants[bt][i] = nullptr;

	for (u32 gs_it = 0; gs_it < mtMaxGeometryShaderTextures;) textures_gs[gs_it++] = 0;
	for (u32 hs_it = 0; hs_it < mtMaxHullShaderTextures;) textures_hs[hs_it++] = 0;
	for (u32 ds_it = 0; ds_it < mtMaxDomainShaderTextures;) textures_ds[ds_it++] = 0;
	for (u32 cs_it = 0; cs_it < mtMaxComputeShaderTextures;) textures_cs[cs_it++] = 0;
	textures_cs_used = 0;
	occupied_gs.reset();
	occupied_hs.reset();
	occupied_ds.reset();
	occupied_cs.reset();
	for (u32 uav_stage = 0; uav_stage < mtMaxUAVStages; ++uav_stage)
	{
		for (u32 uav_slot = 0; uav_slot < mtMaxComputeShaderTextures;) textures_uav[uav_stage][uav_slot++] = 0;
		occupied_uav[uav_stage].reset();
	}
#endif

	for (u32 ps_it = 0; ps_it < mtMaxPixelShaderTextures;) textures_ps[ps_it++] = 0;
	textures_ps_used = 0;
	for (u32 vs_it = 0; vs_it < mtMaxVertexShaderTextures;) textures_vs[vs_it++] = 0;
#if defined(USE_VK)
	//	The masks and the arrays are one state: a mask that outlived its array
	//	would make set_Textures skip a live slot's clear, or clear a slot it
	//	never populated.
	occupied_ps.reset();
	occupied_vs.reset();
#endif
#ifdef _EDITOR
	for (u32 m_it =0; m_it< 8;)		matrices	[m_it++]	= 0;
#endif
}

void CBackend::set_ClipPlanes(u32 _enable, Fplane* _planes /*=NULL */, u32 count/* =0*/)
{
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	//	TODO: DX10: Implement in the corresponding vertex shaders
	//	Use this to set up location, were shader setup code will get data
	//VERIFY(!"CBackend::set_ClipPlanes not implemented!");
	return;
#else	//	USE_DX10
	if (0 == HW.Caps.geometry.dwClipPlanes) return;
	if (!_enable)
	{
		CHK_DX(HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE,FALSE));
		return;
	}

	// Enable and setup planes
	VERIFY(_planes && count);
	if (count > HW.Caps.geometry.dwClipPlanes) count = HW.Caps.geometry.dwClipPlanes;

	D3DXMATRIX worldToClipMatrixIT;
	D3DXMatrixInverse(&worldToClipMatrixIT,NULL, (D3DXMATRIX*)&RDEVICE.mFullTransform);
	D3DXMatrixTranspose(&worldToClipMatrixIT, &worldToClipMatrixIT);
	for (u32 it = 0; it < count; it++)
	{
		Fplane& P = _planes[it];
		D3DXPLANE planeWorld(-P.n.x, -P.n.y, -P.n.z, -P.d), planeClip;
		D3DXPlaneNormalize(&planeWorld, &planeWorld);
		D3DXPlaneTransform(&planeClip, &planeWorld, &worldToClipMatrixIT);
		CHK_DX(HW.pDevice->SetClipPlane(it,planeClip));
	}

	// Enable them
	u32 e_mask = (1 << count) - 1;
	CHK_DX(HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE,e_mask));
#endif	//	USE_DX10
}

#ifndef DEDICATED_SREVER
void CBackend::set_ClipPlanes(u32 _enable, Fmatrix* _xform /*=NULL */, u32 fmask/* =0xff */)
{
#if defined(USE_VK)
	//	See the Fplane overload above: no fixed-function clip planes.
	return;
#else
	if (0 == HW.Caps.geometry.dwClipPlanes) return;
	if (!_enable)
	{
#if defined(USE_DX10) || defined(USE_DX11)
		//	TODO: DX10: Implement in the corresponding vertex shaders
		//	Use this to set up location, were shader setup code will get data
		//VERIFY(!"CBackend::set_ClipPlanes not implemented!");
#else	//	USE_DX10
		CHK_DX(HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE,FALSE));
#endif	//	USE_DX10
		return;
	}
	VERIFY(_xform && fmask);
	CFrustum F;
	F.CreateFromMatrix(*_xform, fmask);
	set_ClipPlanes(_enable, F.planes, F.p_count);
#endif	//	USE_VK
}

void CBackend::set_Textures(STextureList* _T)
{
	if (T == _T) return;
	T = _T;

#if defined(USE_VK)
	//	VK: occupancy-bitmask stale-slot tracking (SlotOccupancy, R_Backend.h).
	//	See SlotOccupancy's comment in R_Backend.h for why VK needs this and DX
	//	below deliberately does not: the draw-time unbound-slot diagnostic depends on a slot's
	//	true state, including the holes below the incoming list's highest
	//	slot that a high-water mark cannot see.

	//	Walks the set bits of one occupancy mask, lowest slot first, and hands
	//	each to `drop`. The stale masks below hold only the slots the outgoing
	//	list left occupied that the incoming one never names, so a walk visits
	//	exactly those - never the width of a stage window.
	auto for_each_occupied = [](const SlotOccupancy& stale, auto&& drop)
	{
		for (u32 w = 0; w < SlotOccupancy::words; ++w)
		{
			u64 bits = stale.bits[w];
			while (bits)
			{
				unsigned long slot_in_word;
				_BitScanForward64(&slot_in_word, bits);
				bits &= bits - 1;
				drop((w << 6) + u32(slot_in_word));
			}
		}
	};

	//	Every slot the OUTGOING list left occupied. Each arm below clears the
	//	bit for a slot this list names, so what survives the walk is exactly the
	//	set of bindings the incoming list does not account for - including the
	//	holes below its highest slot, which a high-water mark could not see.
	//	A draw may only sample what its own list bound.
	SlotOccupancy stale_ps = occupied_ps;
	SlotOccupancy stale_vs = occupied_vs;
	SlotOccupancy stale_gs = occupied_gs;
	SlotOccupancy stale_hs = occupied_hs;
	SlotOccupancy stale_ds = occupied_ds;
	SlotOccupancy stale_cs = occupied_cs;
	//	One mask per UAV stage window: the sampled arrays need only one each
	//	because each is a single window, while textures_uav is six.
	SlotOccupancy stale_uav[mtMaxUAVStages];
	for (u32 uav_init = 0; uav_init < mtMaxUAVStages; ++uav_init)
		stale_uav[uav_init] = occupied_uav[uav_init];

	STextureList::iterator _it = _T->begin();
	STextureList::iterator _end = _T->end();

	for (; _it != _end; _it++)
	{
		std::pair<u32, ref_texture>& loader = *_it;
		u32 load_id = loader.first;
		CTexture* load_surf = &*loader.second;
		if (load_id < CTexture::rstVertex)
		{
			//	Set up pixel shader resources
			VERIFY(load_id<mtMaxPixelShaderTextures);
			// ordinary pixel surface
			stale_ps.clear(load_id);
			if (textures_ps[load_id] != load_surf)
			{
				textures_ps[load_id] = load_surf;
				occupied_ps.set(load_id, load_surf != nullptr);
#ifdef DEBUG
				stat.textures			++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else if (load_id < CTexture::rstGeometry)
		{
			//	Set up vertex shader resources
			VERIFY(load_id < CTexture::rstVertex+mtMaxVertexShaderTextures);

			// vertex only //d-map or vertex	
			u32 load_id_remapped = load_id - CTexture::rstVertex;
			stale_vs.clear(load_id_remapped);
			if (textures_vs[load_id_remapped] != load_surf)
			{
				textures_vs[load_id_remapped] = load_surf;
				occupied_vs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else if (load_id < CTexture::rstHull)
		{
			//	Set up geometry shader resources
			VERIFY(load_id < CTexture::rstGeometry+mtMaxGeometryShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstGeometry;
			stale_gs.clear(load_id_remapped);
			if (textures_gs[load_id_remapped] != load_surf)
			{
				textures_gs[load_id_remapped] = load_surf;
				occupied_gs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else if (load_id < CTexture::rstDomain)
		{
			//	Set up hull shader resources
			VERIFY(load_id < CTexture::rstHull+mtMaxHullShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstHull;
			stale_hs.clear(load_id_remapped);
			if (textures_hs[load_id_remapped] != load_surf)
			{
				textures_hs[load_id_remapped] = load_surf;
				occupied_hs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else if (load_id < CTexture::rstCompute)
		{
			//	Set up domain shader resources
			VERIFY(load_id < CTexture::rstDomain+mtMaxDomainShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstDomain;
			stale_ds.clear(load_id_remapped);
			if (textures_ds[load_id_remapped] != load_surf)
			{
				textures_ds[load_id_remapped] = load_surf;
				occupied_ds.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else if (load_id < CTexture::rstInvalid)
		{
			//	Set up compute shader resources
			VERIFY(load_id < CTexture::rstCompute+mtMaxComputeShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstCompute;
			stale_cs.clear(load_id_remapped);
			if (textures_cs[load_id_remapped] != load_surf)
			{
				textures_cs[load_id_remapped] = load_surf;
				occupied_cs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		//	Storage-image window. Indices at or above CTexture::rstInvalid
		//	name a u# resource: same stage-local slot numbering as the
		//	sampled arms above, but a class of its own, so a u0 recorded
		//	here never disturbs the t0 the arms above recorded.
		else if (load_id < R5_RST_INDEX_LIMIT)
		{
			//	Dropped rather than clamped when it decomposes to no real
			//	(stage, slot): a reflected index always does, so a failure
			//	here is a hand-built list, and binding it somewhere else
			//	would be worse than not binding it.
			R5_VK_StageOrdinal uav_stage;
			u32 uav_slot;
			if (!r5_vk_resource_index_decompose(load_id, uav_stage, uav_slot))
				continue;

			stale_uav[uav_stage].clear(uav_slot);
			if (textures_uav[uav_stage][uav_slot] != load_surf)
			{
				textures_uav[uav_stage][uav_slot] = load_surf;
				occupied_uav[uav_stage].set(uav_slot, load_surf != nullptr);
#ifdef DEBUG
				stat.textures++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:uav%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else
			VERIFY("Invalid enum");
	}

	// clear the stages this list dropped (PS)
	for_each_occupied(stale_ps, [this](u32 slot)
	{
		textures_ps[slot] = 0;
		occupied_ps.clear(slot);
		//	Clearing the member is the whole job: the descriptor set is pushed
		//	from these arrays at draw time, so a slot dropped here is simply
		//	absent from the next push. There is no persistent binding to undo.
	});
	// clear the stages this list dropped (VS)
	for_each_occupied(stale_vs, [this](u32 slot)
	{
		textures_vs[slot] = 0;
		occupied_vs.clear(slot);
		//	See the pixel-stage walk above.
	});
	// clear the stages this list dropped (GS)
	for_each_occupied(stale_gs, [this](u32 slot)
	{
		textures_gs[slot] = 0;
		occupied_gs.clear(slot);
		//	See the pixel-stage walk above.
	});
	for_each_occupied(stale_hs, [this](u32 slot)
	{
		textures_hs[slot] = 0;
		occupied_hs.clear(slot);
		//	See the pixel-stage walk above.
	});
	for_each_occupied(stale_ds, [this](u32 slot)
	{
		textures_ds[slot] = 0;
		occupied_ds.clear(slot);
		//	See the pixel-stage walk above.
	});
	for_each_occupied(stale_cs, [this](u32 slot)
	{
		textures_cs[slot] = 0;
		occupied_cs.clear(slot);
		//	See the pixel-stage walk above.
	});
	//	Same contract as the sampled walks above: clearing the member is the
	//	whole job, since every storage-image descriptor is pushed from this
	//	array at dispatch time.
	for (u32 uav_stage = 0; uav_stage < mtMaxUAVStages; ++uav_stage)
		for_each_occupied(stale_uav[uav_stage], [this, uav_stage](u32 slot)
		{
			textures_uav[uav_stage][slot] = 0;
			occupied_uav[uav_stage].clear(slot);
		});

#else
	//	If resources weren't set at all we should clear from resource #0.
	int _last_ps = -1;
	int _last_vs = -1;
#if defined(USE_DX10) || defined(USE_DX11)
	int _last_gs = -1;
#	ifdef USE_DX11
	int _last_hs = -1;
	int _last_ds = -1;
	int _last_cs = -1;
#	endif
#endif	//	USE_DX10
	STextureList::iterator _it = _T->begin();
	STextureList::iterator _end = _T->end();

	for (; _it != _end; _it++)
	{
		std::pair<u32, ref_texture>& loader = *_it;
		u32 load_id = loader.first;
		CTexture* load_surf = &*loader.second;
		//		if (load_id < 256)		{
		if (load_id < CTexture::rstVertex)
		{
			//	Set up pixel shader resources
			VERIFY(load_id<mtMaxPixelShaderTextures);
			// ordinary pixel surface
			if ((int)load_id > _last_ps) _last_ps = load_id;
			if (textures_ps[load_id] != load_surf)
			{
				textures_ps[load_id] = load_surf;
#ifdef DEBUG
				stat.textures			++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					//					load_surf->Apply	(load_id);
				}
			}
		}
		else
#if	defined(USE_DX10) || defined(USE_DX11)
			if (load_id < CTexture::rstGeometry)
#endif	//	UDE_DX10
		{
			//	Set up pixel shader resources
			VERIFY(load_id < CTexture::rstVertex+mtMaxVertexShaderTextures);

			// vertex only //d-map or vertex	
			u32 load_id_remapped = load_id - CTexture::rstVertex;
			if ((int)load_id_remapped > _last_vs) _last_vs = load_id_remapped;
			if (textures_vs[load_id_remapped] != load_surf)
			{
				textures_vs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					//					load_surf->Apply	(load_id);
				}
			}
		}
#if	defined(USE_DX10) || defined(USE_DX11)
			else if (load_id < CTexture::rstHull)
			{
				//	Set up pixel shader resources
				VERIFY(load_id < CTexture::rstGeometry+mtMaxGeometryShaderTextures);

				// vertex only //d-map or vertex	
				u32 load_id_remapped = load_id - CTexture::rstGeometry;
				if ((int)load_id_remapped > _last_gs) _last_gs = load_id_remapped;
				if (textures_gs[load_id_remapped] != load_surf)
				{
					textures_gs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
					if (load_surf)
					{
						PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
						load_surf->bind(load_id);
						//					load_surf->Apply	(load_id);
					}
				}
			}
#ifdef USE_DX11
			else if (load_id < CTexture::rstDomain)
			{
				//	Set up pixel shader resources
				VERIFY(load_id < CTexture::rstHull+mtMaxHullShaderTextures);

				// vertex only //d-map or vertex	
				u32 load_id_remapped = load_id - CTexture::rstHull;
				if ((int)load_id_remapped > _last_hs) _last_hs = load_id_remapped;
				if (textures_hs[load_id_remapped] != load_surf)
				{
					textures_hs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
					if (load_surf)
					{
						PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
						load_surf->bind(load_id);
						//					load_surf->Apply	(load_id);
					}
				}
			}
			else if (load_id < CTexture::rstCompute)
			{
				//	Set up pixel shader resources
				VERIFY(load_id < CTexture::rstDomain+mtMaxDomainShaderTextures);

				// vertex only //d-map or vertex	
				u32 load_id_remapped = load_id - CTexture::rstDomain;
				if ((int)load_id_remapped > _last_ds) _last_ds = load_id_remapped;
				if (textures_ds[load_id_remapped] != load_surf)
				{
					textures_ds[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
					if (load_surf)
					{
						PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
						load_surf->bind(load_id);
						//					load_surf->Apply	(load_id);
					}
				}
			}
			else if (load_id < CTexture::rstInvalid)
			{
				//	Set up pixel shader resources
				VERIFY(load_id < CTexture::rstCompute+mtMaxComputeShaderTextures);

				// vertex only //d-map or vertex	
				u32 load_id_remapped = load_id - CTexture::rstCompute;
				if ((int)load_id_remapped > _last_cs) _last_cs = load_id_remapped;
				if (textures_cs[load_id_remapped] != load_surf)
				{
					textures_cs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
					if (load_surf)
					{
						PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
						load_surf->bind(load_id);
						//					load_surf->Apply	(load_id);
					}
				}
			}
#endif
			else
				VERIFY("Invalid enum");
#endif	//	UDE_DX10
	}


	// clear remaining stages (PS)
	const u32 ps_used = u32(_last_ps + 1);
	for (++_last_ps; _last_ps < int(textures_ps_used); _last_ps++)
	{
		if (!textures_ps[_last_ps])
			continue;

		textures_ps[_last_ps] = 0;
#if defined(USE_DX10) || defined(USE_DX11)
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		//HW.pDevice->PSSetShaderResources(_last_ps, 1, &pRes);
		SRVSManager.SetPSResource(_last_ps, pRes);
#else	//	USE_DX10
		CHK_DX(HW.pDevice->SetTexture(_last_ps,NULL));
#endif	//	USE_DX10
	}
	textures_ps_used = ps_used;
	// clear remaining stages (VS)
	for (++_last_vs; _last_vs < mtMaxVertexShaderTextures; _last_vs++)
	{
		if (!textures_vs[_last_vs])
			continue;

		textures_vs[_last_vs] = 0;
#if defined(USE_DX10) || defined(USE_DX11)
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		//HW.pDevice->VSSetShaderResources(_last_vs, 1, &pRes);
		SRVSManager.SetVSResource(_last_vs, pRes);
#else	//	USE_DX10
		CHK_DX(HW.pDevice->SetTexture(_last_vs+CTexture::rstVertex,NULL));
#endif	//	USE_DX10
	}

#if defined(USE_DX10) || defined(USE_DX11)
	// clear remaining stages (VS)
	for (++_last_gs; _last_gs < mtMaxGeometryShaderTextures; _last_gs++)
	{
		if (!textures_gs[_last_gs])
			continue;

		textures_gs[_last_gs] = 0;

		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		//HW.pDevice->GSSetShaderResources(_last_gs, 1, &pRes);
		SRVSManager.SetGSResource(_last_gs, pRes);
	}
#ifdef USE_DX11
	for (++_last_hs; _last_hs < mtMaxHullShaderTextures; _last_hs++)
	{
		if (!textures_hs[_last_hs])
			continue;

		textures_hs[_last_hs] = 0;

		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetHSResource(_last_hs, pRes);
	}
	for (++_last_ds; _last_ds < mtMaxDomainShaderTextures; _last_ds++)
	{
		if (!textures_ds[_last_ds])
			continue;

		textures_ds[_last_ds] = 0;

		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetDSResource(_last_ds, pRes);
	}
	const u32 cs_used = u32(_last_cs + 1);
	for (++_last_cs; _last_cs < int(textures_cs_used); _last_cs++)
	{
		if (!textures_cs[_last_cs])
			continue;

		textures_cs[_last_cs] = 0;

		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetCSResource(_last_cs, pRes);
	}
	textures_cs_used = cs_used;
#endif
#endif	//	USE_DX10
#endif	//	USE_VK
}
#else

void	CBackend::set_ClipPlanes	(u32 _enable, Fmatrix*	_xform  /*=NULL */, u32 fmask/* =0xff */) {}
void CBackend::set_Textures			(STextureList* _T) {}

#endif
