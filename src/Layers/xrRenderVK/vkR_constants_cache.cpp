// vkR_constants_cache.cpp : shadow lookup and per-draw flush.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkHW.h"
#include "../xrRender/r_constants_cache.h"
#include "../xrRender/R_Backend.h"
#include "vkConstantRing.h"

// Which slice of C->destination holds the block index, per stage. Mirrors
// dx10r_constants_cache.cpp; the shifts themselves are the ones parse_vk
// encoded with (vkConstantTable.cpp, r5_dest_to_cb_shift).
struct r5_cb_field
{
	u32 mask;
	u32 shift;
};

static const r5_cb_field g_cb_field[R_constants::BT_COUNT] =
{
	{RC_dest_pixel_cb_index_mask, RC_dest_pixel_cb_index_shift},
	{RC_dest_vertex_cb_index_mask, RC_dest_vertex_cb_index_shift},
	{RC_dest_geometry_cb_index_mask, RC_dest_geometry_cb_index_shift},
	{RC_dest_hull_cb_index_mask, RC_dest_hull_cb_index_shift},
	{RC_dest_domain_cb_index_mask, RC_dest_domain_cb_index_shift},
	{static_cast<u32>(RC_dest_compute_cb_index_mask), RC_dest_compute_cb_index_shift},
};

// The one block-index decode in the module. Shared by the write path below
// and by vk_probe_constant, so a diagnostic can never end up reading a
// different block than set() wrote to - which would make every reading it
// prints unfalsifiable.
static u32 r5_cb_index(const R_constant* C, R_constants::BufferType BType)
{
	VERIFY(BType >= 0 && BType < R_constants::BT_COUNT);
	const r5_cb_field& f = g_cb_field[BType];
	return (C->destination & f.mask) >> f.shift;
}

VK_ConstantBufferShadow& R_constants::GetCBuffer(R_constant* C, BufferType BType)
{
	const u32 index = r5_cb_index(C, BType);

	//	Zero-capacity sink for writes that have no block to land in: Access()
	//	below refuses any write past capacity, so they are dropped.
	static VK_ConstantBufferShadow s_orphan;

	if (index >= CBackend::MaxCBuffers)
	{
		// parse_vk already refuses to record a block whose index does not fit
		// the destination field, so reaching here means the constant was built
		// somewhere else. Never index off the array, and never redirect to
		// block 0: that is $Globals, and the write would corrupt its constants.
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK constants: '%s' names block %u, only %u are addressable",
			    C->name.c_str(), index, u32(CBackend::MaxCBuffers));
		return s_orphan;
	}

	VK_ConstantBufferShadow* shadow = RCache.m_aStageConstants[BType][index];
	if (shadow)
		return *shadow;

	//	set_Constants (vkR_Backend_Runtime.h) reseats every slot the CURRENTLY
	//	bound table declares before any handler or set_c() call can run, so
	//	this is reachable only when C names a (stage, block) the bound table
	//	never reserved - a constant read through after its table changed, or
	//	a reflection/table mismatch. Zero-capacity fallback: Access() below
	//	already refuses any write past capacity and logs once, so the write
	//	is dropped safely instead of landing in whatever table WAS bound.
	if (RenderDebug::Enabled())
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK constants: '%s' names stage %u block %u, which the bound table never reserved",
		    C->name.c_str(), u32(BType), index);
	return s_orphan;
}

namespace
{
// Which destination bit says the stage is written at all, and which
// R_constant_load carries its offset/class. Both indexed by the same
// BufferType the shadow array is, so a stage added to one has to be added to
// the other or the probe reports "not written to this stage" rather than
// silently reading the wrong load.
u32 r5_probe_dest_bit(R_constants::BufferType BType)
{
	switch (BType)
	{
	case R_constants::BT_PixelBuffer: return RC_dest_pixel;
	case R_constants::BT_VertexBuffer: return RC_dest_vertex;
	case R_constants::BT_GeometryBuffer: return RC_dest_geometry;
	case R_constants::BT_HullBuffer: return RC_dest_hull;
	case R_constants::BT_DomainBuffer: return RC_dest_domain;
	case R_constants::BT_Compute: return RC_dest_compute;
	default: return 0;
	}
}

const R_constant_load* r5_probe_load(const R_constant* C, R_constants::BufferType BType)
{
	switch (BType)
	{
	case R_constants::BT_PixelBuffer: return &C->ps;
	case R_constants::BT_VertexBuffer: return &C->vs;
	case R_constants::BT_GeometryBuffer: return &C->gs;
	case R_constants::BT_HullBuffer: return &C->hs;
	case R_constants::BT_DomainBuffer: return &C->ds;
	case R_constants::BT_Compute: return &C->cs;
	default: return nullptr;
	}
}

// Bytes the reflected run-time class actually covers, mirroring
// VK_ConstantBufferShadow::set's own class switch for the scalar/vector
// classes, plus the matrix classes (2/3/4 float4 rows, as the shadow stores
// them - see VK_ConstantProbe: only the first row is copied out, the whole
// extent is hashed). A class the write path itself rejects reads as zero
// rather than as a plausible 16: inventing a width would report the next
// member of the block as a mismatched component of this one.
u32 r5_probe_bytes(u16 cls)
{
	switch (cls)
	{
	case RC_1x1: return u32(sizeof(float));
	case RC_1x2: return u32(2 * sizeof(float));
	case RC_1x3: return u32(3 * sizeof(float));
	case RC_1x4: return u32(4 * sizeof(float));
	case RC_2x4: return u32(2 * sizeof(Fvector4));
	case RC_3x4: return u32(3 * sizeof(Fvector4));
	case RC_4x4: return u32(4 * sizeof(Fvector4));
	default: return 0;
	}
}

// FNV-1a over `n` bytes.
u32 r5_probe_hash(const u8* p, u32 n)
{
	u32 h = 2166136261u;
	for (u32 i = 0; i < n; ++i)
		h = (h ^ p[i]) * 16777619u;
	return h;
}
} // namespace

void vk_probe_constant(const R_constant* C, R_constants::BufferType stage, VK_ConstantProbe& out, bool read_ring)
{
	out = VK_ConstantProbe();
	if (!C || 0 == (C->destination & r5_probe_dest_bit(stage)))
		return;

	const R_constant_load* L = r5_probe_load(C, stage);
	if (!L)
		return;
	const u32 bytes = r5_probe_bytes(L->cls);
	if (!bytes)
		return;

	const u32 index = r5_cb_index(C, stage);
	if (index >= CBackend::MaxCBuffers)
		return;

	const VK_ConstantBufferShadow* shadow = RCache.m_aStageConstants[stage][index];
	if (!shadow)
		return; // not reserved by the currently bound table - `found` stays false
	const VK_ConstantBufferShadow& S = *shadow;
	const u32 offset = u32(L->index);
	if (offset + bytes > S.Size())
		return;

	out.found = true;
	out.block = index;
	out.offset = offset;
	out.bytes = bytes;
	out.shadow_capacity = S.Size();
	out.shadow_active = S.ActiveSize();
	out.shadow_changed = S.Changed();
	//	shadow_value/ring_value hold one float4: a matrix reports its first row there
	//	and the hash of its whole extent.
	const u32 copy_bytes = bytes < u32(sizeof(Fvector4)) ? bytes : u32(sizeof(Fvector4));
	CopyMemory(&out.shadow_value[0], (const u8*)S.Data() + offset, copy_bytes);
	out.shadow_hash = r5_probe_hash((const u8*)S.Data() + offset, bytes);

	out.ring_offset = S.RingOffset();
	out.ring_size = S.RingSize();
	out.ring_frame = S.RingFrame();

	const VkBuffer rb = S.RingBuffer();
	if (VK_NULL_HANDLE == rb)
		return; // "never": no upload has happened, so there is no offset to interpret

	// An offset is only meaningful together with the buffer it came from, so
	// resolve the host mapping from the SAME pair the next draw's descriptor
	// would bind rather than assuming the primary.
	const u8* base = nullptr;
	VkDeviceSize span = 0;
	if (rb == ConstantRingVK.buffer)
	{
		out.where = "primary";
		base = ConstantRingVK.mapped;
		span = ConstantRingVK.slice_size * R5_FRAMES_IN_FLIGHT;
	}
	else if (rb == ConstantRingVK.spill_buffer)
	{
		out.where = "spill";
		base = ConstantRingVK.spill_mapped;
		span = ConstantRingVK.spill_size;
	}
	else
	{
		// A buffer a Grow() or a spill rotation has already replaced. It stays
		// alive for the command buffers recorded against it, but this side has
		// no mapping for it any more - naming the case IS the answer; reading
		// a pointer we no longer own would be worse than saying nothing.
		out.where = "retired";
		return;
	}
	if (!base)
	{
		out.where = "unmapped";
		return;
	}

	// Both bounds matter. The constant must sit inside the range this upload
	// actually WROTE - past ring_size is another draw's bytes - and that range
	// must sit inside the mapping. Either violation means the cached offset
	// does not describe this constant, which is itself the finding; reading
	// anyway would report unrelated bytes as evidence.
	if (offset + bytes > out.ring_size ||
	    VkDeviceSize(out.ring_offset) + out.ring_size > span)
	{
		out.where = "out-of-range";
		return;
	}

	if (!read_ring)
		return; // the caller wants the offset and where it points, not a read of write-combined memory
	CopyMemory(&out.ring_value[0], base + out.ring_offset + offset, copy_bytes);
	out.ring_hash = r5_probe_hash(base + out.ring_offset + offset, bytes);
	out.ring_read = true;
}
