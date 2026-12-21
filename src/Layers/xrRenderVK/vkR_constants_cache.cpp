// vkR_constants_cache.cpp : shadow lookup and per-draw flush.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkHW.h"
#include "../xrRender/r_constants_cache.h"
#include "../xrRender/R_Backend.h"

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

// The one block-index decode in the module.
static u32 r5_cb_index(const R_constant* C, R_constants::BufferType BType)
{
	VERIFY(BType >= 0 && BType < R_constants::BT_COUNT);
	const r5_cb_field& f = g_cb_field[BType];
	return (C->destination & f.mask) >> f.shift;
}

VK_ConstantBufferShadow& R_constants::GetCBuffer(R_constant* C, BufferType BType)
{
	const u32 index = r5_cb_index(C, BType);

	//	Zero-capacity sink: writes with no block to land in are dropped, because
	//	the shadow's Access() refuses any write past capacity.
	static VK_ConstantBufferShadow s_orphan;

	if (index >= CBackend::MaxCBuffers)
	{
		// parse_vk refuses to record a block whose index does not fit the destination
		// field, so the constant was built elsewhere. Never index off the array and
		// never redirect to block 0 ($Globals): the write would corrupt its constants.
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK constants: '%s' names block %u, only %u are addressable",
			    C->name.c_str(), index, u32(CBackend::MaxCBuffers));
		return s_orphan;
	}

	VK_ConstantBufferShadow* shadow = RCache.m_aStageConstants[BType][index];
	if (shadow)
		return *shadow;

	//	set_Constants (vkR_Backend_Runtime.h) reseats every slot the bound table
	//	declares before any set_c() can run, so a null slot means C names a
	//	(stage, block) the bound table never reserved: a constant used after its
	//	table changed, or a reflection/table mismatch. Drop the write (the
	//	orphan's zero capacity) rather than land it in a previously bound table.
	if (RenderDebug::Enabled())
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK constants: '%s' names stage %u block %u, which the bound table never reserved",
		    C->name.c_str(), u32(BType), index);
	return s_orphan;
}

