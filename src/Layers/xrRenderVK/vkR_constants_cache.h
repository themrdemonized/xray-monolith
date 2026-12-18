// vkR_constants_cache.h : USE_VK counterpart of dx10r_constants_cache.h.
//
// Same public surface as the D3D11 R_constants - set / seta / flush /
// access_direct - so every RCache.set_c() call site in shared xrRender is
// unchanged. The difference is underneath: the target is a CPU shadow
// (VK_ConstantBufferShadow) rather than a mapped ID3D11Buffer, and the upload
// happens once per draw when CBackend::Render copies the dirty shadows into a
// VK_ConstantRing slice and pushes one descriptor set.
//
// The shadow itself is owned by the R_constant_table that reflected it
// (R_constant_table::vk_block_record, r_constants.h) - the same table-owns-
// storage shape D3D11's m_CBTable/ref_cbuffer has. CBackend only ever holds
// an ACTIVE POINTER per (stage, index), reseated by set_Constants
// (vkR_Backend_Runtime.h) onto the currently bound table's own block. Two
// tables that both use, say, pixel block 2 each keep their own bytes; this
// module's GetCBuffer below is what dereferences the active pointer, so it
// is the one place a wrong reseat would surface as a write landing in
// someone else's table.
//
// The six-stage fan-out is unconditional here. D3D11 gates hull/domain/compute
// behind USE_DX11; Vulkan 1.3 always has all six, and R_constant carries loads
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

	//	Bulk float4-array write (CBackend::set_ca_rows): row_count consecutive
	//	elements starting at element `e`, one shadow access per active stage.
	//	Byte-identical to calling seta(C, e + i, rows[i]) per row, including the
	//	drop of rows past the reflected block - see
	//	VK_ConstantBufferShadow::seta_rows.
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

	// Picks the shadow by (stage, block index): decodes the slot, then
	// dereferences CBackend's active pointer for it - which set_Constants
	// last reseated onto the CURRENTLY bound table's own vk_block_record -
	// so a shader with $Globals plus dynamic_transforms writes each to its
	// own shadow, and never to another table's.
	VK_ConstantBufferShadow& GetCBuffer(R_constant* C, BufferType BType);
};

//	---------------------------------------------------------------------
//	Read-only diagnostic surface.
//
//	One reflected constant's bytes exist in two places at draw time: the CPU
//	shadow set() above wrote them into, and the dynamic-ring slice
//	CBackend::Render copied that shadow into and pointed the draw's descriptor
//	at. When a shader reads the wrong value, those two are the only candidates
//	on this side of the GPU, and they are indistinguishable from the outside.
//
//	The pair has to be read through ONE (stage, block index) decode - the same
//	one GetCBuffer writes through - or a probe that re-derived the block for
//	each half could compare two different blocks and report the disagreement
//	as corruption. That decode is private to this module, which is why the
//	probe lives here rather than in the renderer code that asks for it.
struct VK_ConstantProbe
{
	//	FALSE means nothing below carries information: the constant is not
	//	written to this stage at all, its run-time class is not a scalar, vector
	//	or matrix one (the value fields hold a single float4's worth of lanes; a
	//	matrix reports its first stored row there and its whole extent in the
	//	hashes), or its block/offset lands outside the shadow. Deliberately NOT
	//	the clamp GetCBuffer applies - reporting block 0's bytes as this
	//	constant's would invent evidence rather than admit the lookup failed.
	bool     found = false;
	u32      block = 0;			//	block index within the stage
	u32      offset = 0;		//	byte offset of the constant inside the block
	u32      bytes = 0;			//	bytes its reflected class covers, 4..64

	//	CPU shadow half: what set() last wrote, as the shadow holds it now.
	//	`changed` is the upload gate - TRUE means the next draw re-uploads.
	u32      shadow_capacity = 0;
	u32      shadow_active = 0;
	bool     shadow_changed = false;
	Fvector4 shadow_value{};
	u32      shadow_hash = 0;	//	FNV-1a of all `bytes` of the shadow's copy

	//	Dynamic-ring half: the slice this shadow was last uploaded into, and
	//	the same constant read back out of it. `where` names which of the
	//	ring's buffers the offset belongs to - never the VkBuffer handle, which
	//	is a per-run address and means nothing in a log:
	//		"never"			never uploaded (no offset to interpret)
	//		"primary"		the per-frame slice buffer
	//		"spill"			the frame's emergency spill buffer
	//		"retired"		neither - a buffer a Grow()/spill rotation replaced,
	//						whose mapping must not be read
	//		"unmapped"		the right buffer, but no host mapping
	//		"out-of-range"	the cached offset/size does not cover this constant
	//						or leaves the mapping - itself the finding
	//	ring_value is filled only when `ring_read` is TRUE.
	LPCSTR   where = "never";
	u32      ring_offset = 0;
	u32      ring_size = 0;
	u32      ring_frame = u32(-1);
	bool     ring_read = false;
	Fvector4 ring_value{};
	u32      ring_hash = 0;		//	FNV-1a of all `bytes` read back from the ring; valid with ring_read
};

//	Fills `out` for C's writes into `stage`, overwriting every field. Pure
//	read: touches no dirty flag, allocates nothing, and never advances the ring
//	cursor, so bracketing a draw with two calls cannot change what that draw
//	uploads or binds. The ring half reads back HOST_ACCESS_SEQUENTIAL_WRITE
//	(write-combined) memory, which is orders of magnitude slower to read than
//	to write - for a throttled diagnostic, never a per-draw path. `read_ring`
//	FALSE skips that read: everything else (the shadow half, ring_offset/_size/
//	_frame, `where`) is still filled and ring_read stays FALSE.
void vk_probe_constant(const R_constant* C, R_constants::BufferType stage, VK_ConstantProbe& out, bool read_ring = true);

#endif	//	vkR_constants_cacheH
