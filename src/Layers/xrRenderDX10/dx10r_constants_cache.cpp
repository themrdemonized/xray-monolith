#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/R_Backend.h"

R_constants::R_constants(CBackend& cmd_list_in)
	: cmd_list(cmd_list_in)
{
}

dx10ConstantBuffer& R_constants::GetCBuffer(R_constant* C, BufferType BType)
{
	PROF_EVENT("R_constants::GetCBuffer");
	if (BType == BT_PixelBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_pixel_cb_index_mask) >> RC_dest_pixel_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(cmd_list.m_aPixelConstants[iBufferIndex]);
		return *cmd_list.m_aPixelConstants[iBufferIndex];
	}
	else if (BType == BT_VertexBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_vertex_cb_index_mask) >> RC_dest_vertex_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(cmd_list.m_aVertexConstants[iBufferIndex]);
		return *cmd_list.m_aVertexConstants[iBufferIndex];
	}
	else if (BType == BT_GeometryBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_geometry_cb_index_mask) >> RC_dest_geometry_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(cmd_list.m_aGeometryConstants[iBufferIndex]);
		return *cmd_list.m_aGeometryConstants[iBufferIndex];
	}
#ifdef USE_DX11
	else if (BType == BT_HullBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_hull_cb_index_mask) >> RC_dest_hull_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(cmd_list.m_aHullConstants[iBufferIndex]);
		return *cmd_list.m_aHullConstants[iBufferIndex];
	}
	else if (BType == BT_DomainBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_domain_cb_index_mask) >> RC_dest_domain_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(cmd_list.m_aDomainConstants[iBufferIndex]);
		return *cmd_list.m_aDomainConstants[iBufferIndex];
	}
	else if (BType == BT_Compute)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_compute_cb_index_mask) >> RC_dest_compute_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(cmd_list.m_aComputeConstants[iBufferIndex]);
		return *cmd_list.m_aComputeConstants[iBufferIndex];
	}
#endif

	FATAL("Unreachable code");
	//Just hack to avoid warning;
	dx10ConstantBuffer* ptr = 0;
	return *ptr;
}

void R_constants::flush_cache()
{
	PROF_EVENT("R_constants::flush_cache");
	for (int i = 0; i < CBackend::MaxCBuffers; ++i)
	{
		if (cmd_list.m_aVertexConstants[i])
			cmd_list.m_aVertexConstants[i]->Flush(cmd_list.context_id);

		if (cmd_list.m_aPixelConstants[i])
			cmd_list.m_aPixelConstants[i]->Flush(cmd_list.context_id);

		if (cmd_list.m_aGeometryConstants[i])
			cmd_list.m_aGeometryConstants[i]->Flush(cmd_list.context_id);

#ifdef USE_DX11
		if (cmd_list.m_aHullConstants[i])
			cmd_list.m_aHullConstants[i]->Flush(cmd_list.context_id);

		if (cmd_list.m_aDomainConstants[i])
			cmd_list.m_aDomainConstants[i]->Flush(cmd_list.context_id);

		if (cmd_list.m_aComputeConstants[i])
			cmd_list.m_aComputeConstants[i]->Flush(cmd_list.context_id);
#endif
	}
}
