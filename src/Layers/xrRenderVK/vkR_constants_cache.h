// vkR_constants_cache.h : USE_VK counterpart of dx10r_constants_cache.h.
//
// Same public surface as the D3D11 R_constants (set / seta / flush /
// access_direct), so every RCache.set_c() call site in shared xrRender is
// unchanged. The target is a CPU shadow (VK_ConstantBufferShadow) instead of a
// mapped ID3D11Buffer; CBackend::Render uploads the dirty shadows once per draw
// into a VK_ConstantRing slice and pushes one descriptor set.
//
// The shadow is owned by the R_constant_table that reflected it
// (R_constant_table::vk_block_record, r_constants.h), as D3D11's
// m_CBTable/ref_cbuffer does. CBackend holds only an active pointer per
// (stage, index), reseated by set_Constants (vkR_Backend_Runtime.h) onto the
// bound table's own block, so two tables that both use pixel block 2 keep
// separate bytes. GetCBuffer dereferences that pointer; a wrong reseat would
// surface there as a write landing in another table.
//
// All six stages are handled unconditionally: D3D11 gates hull/domain/compute
// behind USE_DX11, but Vulkan 1.3 always has them and R_constant carries loads
// for all six under USE_VK (r_constants.h).

#ifndef vkR_constants_cacheH
#define vkR_constants_cacheH
#pragma once

#include "vkConstantBuffer.h"

class ECORE_API R_constants
{
public:
	enum BufferType
	{
		BT_PixelBuffer,
		BT_VertexBuffer,
		BT_GeometryBuffer,
		BT_HullBuffer,
		BT_DomainBuffer,
		BT_Compute,
		BT_COUNT
	};

	template <typename T>
	ICF void set(R_constant* C, const T& A)
	{
		if (C->destination & RC_dest_pixel) { set(C, C->ps, A, BT_PixelBuffer); }
		if (C->destination & RC_dest_vertex) { set(C, C->vs, A, BT_VertexBuffer); }
		if (C->destination & RC_dest_geometry) { set(C, C->gs, A, BT_GeometryBuffer); }
		if (C->destination & RC_dest_hull) { set(C, C->hs, A, BT_HullBuffer); }
		if (C->destination & RC_dest_domain) { set(C, C->ds, A, BT_DomainBuffer); }
		if (C->destination & RC_dest_compute) { set(C, C->cs, A, BT_Compute); }
	}

	template <typename T>
	ICF void seta(R_constant* C, u32 e, const T& A)
	{
		if (C->destination & RC_dest_pixel) { seta(C, C->ps, e, A, BT_PixelBuffer); }
		if (C->destination & RC_dest_vertex) { seta(C, C->vs, e, A, BT_VertexBuffer); }
		if (C->destination & RC_dest_geometry) { seta(C, C->gs, e, A, BT_GeometryBuffer); }
		if (C->destination & RC_dest_hull) { seta(C, C->hs, e, A, BT_HullBuffer); }
		if (C->destination & RC_dest_domain) { seta(C, C->ds, e, A, BT_DomainBuffer); }
		if (C->destination & RC_dest_compute) { seta(C, C->cs, e, A, BT_Compute); }
	}

	ICF void set(R_constant* C, float x, float y, float z, float w)
	{
		Fvector4 data;
		data.set(x, y, z, w);
		set(C, data);
	}

	ICF void seta(R_constant* C, u32 e, float x, float y, float z, float w)
	{
		Fvector4 data;
		data.set(x, y, z, w);
		seta(C, e, data);
	}

	//	Raw bytes over each active stage's declared size (Shader Bus lanes):
	//	min(bytes, load.size) of `data`, the tail zeroed. Same six-stage fan-out
	//	as set(); see VK_ConstantBufferShadow::set_bytes for the dirty rule.
	ICF void set_bytes(R_constant* C, const void* data, u32 bytes)
	{
		if (C->destination & RC_dest_pixel) { GetCBuffer(C, BT_PixelBuffer).set_bytes(C, C->ps, data, bytes); }
		if (C->destination & RC_dest_vertex) { GetCBuffer(C, BT_VertexBuffer).set_bytes(C, C->vs, data, bytes); }
		if (C->destination & RC_dest_geometry) { GetCBuffer(C, BT_GeometryBuffer).set_bytes(C, C->gs, data, bytes); }
		if (C->destination & RC_dest_hull) { GetCBuffer(C, BT_HullBuffer).set_bytes(C, C->hs, data, bytes); }
		if (C->destination & RC_dest_domain) { GetCBuffer(C, BT_DomainBuffer).set_bytes(C, C->ds, data, bytes); }
		if (C->destination & RC_dest_compute) { GetCBuffer(C, BT_Compute).set_bytes(C, C->cs, data, bytes); }
	}

	//	Bulk float4-array write (CBackend::set_ca_rows): `row_count` elements
	//	from element `e`, one shadow access per active stage. Byte-identical to
	//	seta(C, e + i, rows[i]) per row, including dropping rows past the
	//	reflected block (VK_ConstantBufferShadow::seta_rows).
	ICF void seta_rows(R_constant* C, u32 e, const Fvector4* rows, u32 row_count)
	{
		if (C->destination & RC_dest_pixel) { GetCBuffer(C, BT_PixelBuffer).seta_rows(C, C->ps, e, rows, row_count); }
		if (C->destination & RC_dest_vertex) { GetCBuffer(C, BT_VertexBuffer).seta_rows(C, C->vs, e, rows, row_count); }
		if (C->destination & RC_dest_geometry) { GetCBuffer(C, BT_GeometryBuffer).seta_rows(C, C->gs, e, rows, row_count); }
		if (C->destination & RC_dest_hull) { GetCBuffer(C, BT_HullBuffer).seta_rows(C, C->hs, e, rows, row_count); }
		if (C->destination & RC_dest_domain) { GetCBuffer(C, BT_DomainBuffer).seta_rows(C, C->ds, e, rows, row_count); }
		if (C->destination & RC_dest_compute) { GetCBuffer(C, BT_Compute).seta_rows(C, C->cs, e, rows, row_count); }
	}

	ICF void access_direct(R_constant* C, u32 DataSize, void** ppVData, void** ppGData, void** ppPData)
	{
		if (ppPData)
		{
			if (C->destination & RC_dest_pixel) { access_direct(C, C->ps, ppPData, DataSize, BT_PixelBuffer); }
			else *ppPData = 0;
		}
		if (ppVData)
		{
			if (C->destination & RC_dest_vertex) { access_direct(C, C->vs, ppVData, DataSize, BT_VertexBuffer); }
			else *ppVData = 0;
		}
		if (ppGData)
		{
			if (C->destination & RC_dest_geometry) { access_direct(C, C->gs, ppGData, DataSize, BT_GeometryBuffer); }
			else *ppGData = 0;
		}
	}

private:
	void set(R_constant* C, R_constant_load& L, const Fmatrix& A, BufferType BType)
	{
		GetCBuffer(C, BType).set(C, L, A);
	}

	void set(R_constant* C, R_constant_load& L, const Fvector4& A, BufferType BType)
	{
		GetCBuffer(C, BType).set(C, L, A);
	}

	void set(R_constant* C, R_constant_load& L, float A, BufferType BType)
	{
		GetCBuffer(C, BType).set(C, L, A);
	}

	void set(R_constant* C, R_constant_load& L, int A, BufferType BType)
	{
		GetCBuffer(C, BType).set(C, L, A);
	}

	void seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A, BufferType BType)
	{
		GetCBuffer(C, BType).seta(C, L, e, A);
	}

	void seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A, BufferType BType)
	{
		GetCBuffer(C, BType).seta(C, L, e, A);
	}

	void access_direct(R_constant* C, R_constant_load& L, void** ppData, u32 DataSize, BufferType BType)
	{
		*ppData = GetCBuffer(C, BType).AccessDirect(L, DataSize);
	}

	// Picks the shadow by (stage, block index) through CBackend's active pointer,
	// which set_Constants last reseated onto the bound table's own
	// vk_block_record, so a shader with $Globals plus dynamic_transforms writes each
	// to its own shadow and never to another table's.
	VK_ConstantBufferShadow& GetCBuffer(R_constant* C, BufferType BType);
};

#endif	//	vkR_constants_cacheH
