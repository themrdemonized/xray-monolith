#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/R_Backend.h"
#include "../xrRender/dxRenderDeviceRender.h"

R_constants::R_constants(CBackend& cmd_list_in)
    : cmd_list(cmd_list_in)
{
}

dx10ConstantBuffer& R_constants::GetCBuffer(R_constant* C, BufferType BType)
{
    if (BType == BT_PixelBuffer)
    {
        //	Decode index
        int iBufferIndex = (C->destination & RC_dest_pixel_cb_index_mask) >> RC_dest_pixel_cb_index_shift;

        VERIFY(iBufferIndex < CBackend::MaxCBuffers);
        VERIFY(cmd_list.m_aPixelConstants[iBufferIndex]);
        return *cmd_list.m_aPixelConstants[iBufferIndex];
    }
    else if (BType == BT_VertexBuffer)
    {
        //	Decode index
        int iBufferIndex = (C->destination & RC_dest_vertex_cb_index_mask) >> RC_dest_vertex_cb_index_shift;

        VERIFY(iBufferIndex < CBackend::MaxCBuffers);
        VERIFY(cmd_list.m_aVertexConstants[iBufferIndex]);
        return *cmd_list.m_aVertexConstants[iBufferIndex];
    }
    else if (BType == BT_GeometryBuffer)
    {
        //	Decode index
        int iBufferIndex = (C->destination & RC_dest_geometry_cb_index_mask) >> RC_dest_geometry_cb_index_shift;

        VERIFY(iBufferIndex < CBackend::MaxCBuffers);
        VERIFY(cmd_list.m_aGeometryConstants[iBufferIndex]);
        return *cmd_list.m_aGeometryConstants[iBufferIndex];
    }
#ifdef USE_DX11
    else if (BType == BT_HullBuffer)
    {
        //	Decode index
        int iBufferIndex = (C->destination & RC_dest_hull_cb_index_mask) >> RC_dest_hull_cb_index_shift;

        VERIFY(iBufferIndex < CBackend::MaxCBuffers);
        VERIFY(cmd_list.m_aHullConstants[iBufferIndex]);
        return *cmd_list.m_aHullConstants[iBufferIndex];
    }
    else if (BType == BT_DomainBuffer)
    {
        //	Decode index
        int iBufferIndex = (C->destination & RC_dest_domain_cb_index_mask) >> RC_dest_domain_cb_index_shift;

        VERIFY(iBufferIndex < CBackend::MaxCBuffers);
        VERIFY(cmd_list.m_aDomainConstants[iBufferIndex]);
        return *cmd_list.m_aDomainConstants[iBufferIndex];
    }
    else if (BType == BT_Compute)
    {
        //	Decode index
        int iBufferIndex = (C->destination & RC_dest_compute_cb_index_mask) >> RC_dest_compute_cb_index_shift;

        VERIFY(iBufferIndex < CBackend::MaxCBuffers);
        VERIFY(cmd_list.m_aComputeConstants[iBufferIndex]);
        return *cmd_list.m_aComputeConstants[iBufferIndex];
    }
#endif

    FATAL("Unreachable code");
    //Just hack to avoid warning;
    dx10ConstantBuffer* ptr = 0;
    return *ptr;
}

//	One line per shader because the same block is refused on every draw
void R_constants::log_refused(R_constant* C, R_constant_load& L, u32 DataSize, BufferType BType)
{
    const void* shader = cmd_list.gs;
    if (BType == BT_PixelBuffer)
        shader = cmd_list.ps;
    else if (BType == BT_VertexBuffer)
        shader = cmd_list.vs;
#ifdef USE_DX11
    else if (BType == BT_HullBuffer)
        shader = cmd_list.hs;
    else if (BType == BT_DomainBuffer)
        shader = cmd_list.ds;
    else if (BType == BT_Compute)
        shader = cmd_list.cs;
#endif

    static xrCriticalSection log_guard;
    static xr_unordered_flat_set<const void*> logged;
    {
        xrCriticalSectionGuard guard(log_guard);
        if (!logged.insert(shader).second)
            return;
    }
    Msg("! Shader [%s] declares %u bytes for constant [%s], a block of %u bytes is not written",
        DEV->FindShaderName(shader).c_str(), u32(L.size), C->name.c_str(), DataSize);
}

void R_constants::flush_cache()
{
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
