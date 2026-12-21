// vkConstantBuffer.cpp : CPU-side constant block shadow.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkConstantBuffer.h"
#include "vkLog.h"
#include "../xrRender/r_constants.h"



void VK_ConstantBufferShadow::Reserve(u32 bytes)
{
    //	The current requirement even when the buffer is already big enough: the descriptor range and the upload
    //	are sized from it.
    m_active = bytes;
    if (bytes <= m_size)
        return;
    m_size = bytes;
    m_data.resize(bytes, 0);
    m_overflow_logged = false;
    //	The bytes a draw reads moved with the allocation, so any earlier upload no longer describes this block.
    m_changed = true;
}

void* VK_ConstantBufferShadow::Access(u32 offset, u32 extent, LPCSTR who)
{
    if (offset + extent > m_size)
    {
        // One line per shadow: a mismatch fires thousands of times a frame.
        if (!m_overflow_logged)
        {
            m_overflow_logged = true;
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK constants: '%s' writes %u..%u, block is %u B - constant dropped",
                    who ? who : "<unnamed>", offset, offset + extent, m_size);
        }
        return nullptr;
    }
    m_changed = true;
    if (offset + extent > m_active)
    {
        //	Within capacity but past what this shader declared: the upload is sized from m_active, so the write
        //	would never reach the GPU. Capacity is a high-water mark, so the reflected layouts of two shaders
        //	sharing the slot disagree.
        if (!m_active_logged)
        {
            m_active_logged = true;
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK constants: '%s' writes %u..%u, bound block is %u B - not uploaded",
                    who ? who : "<unnamed>", offset, offset + extent, m_active);
        }
    }
    return m_data.data() + offset;
}

void VK_ConstantBufferShadow::Write(u32 offset, const void* src, u32 bytes, LPCSTR who)
{
    //	A write of the bytes already there must not dirty the block: binders rewrite most constants every draw
    //	and each dirty block costs a ring upload. Bitwise, so -0 and NaN payloads compare as the GPU reads them.
    //	Only a write inside the bound block can be skipped; one past it goes through Access() so its log fires.
    if (offset + bytes <= m_active && 0 == memcmp(m_data.data() + offset, src, bytes))
        return;
    if (void* it = Access(offset, bytes, who))
        memcpy(it, src, bytes);
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, const Fmatrix& A)
{
    VERIFY(RC_float == C->type);

    u32 rows = 0;
    switch (L.cls)
    {
    case RC_2x4: rows = 2; break;
    case RC_3x4: rows = 3; break;
    case RC_4x4: rows = 4; break;
    default:
        //	Budgeted per level (r5_report_once re-arms on level transition). RenderDebug::Enabled() first because
        //	r5_report_once spends a budget slot.
        if (RenderDebug::Enabled() && r5_report_once("VK constants: run-time class is not a matrix", 8))
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK constants: '%s' has run-time class %u, not a matrix", C->name.c_str(), u32(L.cls));
        return;
    }

    // Transposed on the way in, as D3D11 does: the shader side is row-major (-Zpr), the engine's Fmatrix column-major.
    Fvector4 t[4];
    t[0].set(A._11, A._21, A._31, A._41);
    if (rows > 1) t[1].set(A._12, A._22, A._32, A._42);
    if (rows > 2) t[2].set(A._13, A._23, A._33, A._43);
    if (rows > 3) t[3].set(A._14, A._24, A._34, A._44);
    Write(u32(L.index), t, rows * lineSize, C->name.c_str());
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, const Fvector4& A)
{
    VERIFY(RC_float == C->type);

    u32 count = 4;
    switch (L.cls)
    {
    case RC_1x1: count = 1; break;
    case RC_1x2: count = 2; break;
    case RC_1x3: count = 3; break;
    case RC_1x4: count = 4; break;
    default:
        //	Budgeted per level, not per call. A run-time class that is not a vector (matrix, sampler, ...) is
        //	refused: L.cls is the reflected shader type, and writing four floats into a smaller slot would corrupt the
        //	adjacent members. RC_1x1 is accepted with count = 1: a scalar-declared constant reaching this overload
        //	takes only `.x`, so no neighbour is touched (DX11's release build writes 16 bytes into the 4-byte slot).
        //	The shared `ssfx_wpn_dof_2` binder calls the scalar overload directly.
        if (RenderDebug::Enabled() && r5_report_once("VK constants: run-time class is not a vector", 8))
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK constants: '%s' has run-time class %u, not a vector", C->name.c_str(), u32(L.cls));
        return;
    }

    // Only `count` floats: writing all four would stomp the next member (a float3 packed against a float).
    Write(u32(L.index), &A[0], count * sizeof(float), C->name.c_str());
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, float A)
{
    VERIFY(RC_float == C->type);
    VERIFY(RC_1x1 == L.cls);
    Write(u32(L.index), &A, sizeof(float), C->name.c_str());
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, int A)
{
    VERIFY(RC_int == C->type);
    VERIFY(RC_1x1 == L.cls);
    Write(u32(L.index), &A, sizeof(int), C->name.c_str());
}

void VK_ConstantBufferShadow::seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A)
{
    VERIFY(RC_float == C->type);

    u32 rows = 0;
    switch (L.cls)
    {
    case RC_2x4: rows = 2; break;
    case RC_3x4: rows = 3; break;
    case RC_4x4: rows = 4; break;
    default:
        if (RenderDebug::Enabled())
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK constants: '%s' has run-time class %u, not a matrix array", C->name.c_str(), u32(L.cls));
        return;
    }

    const u32 base = u32(L.index) + rows * lineSize * e;
    Fvector4 t[4];
    t[0].set(A._11, A._21, A._31, A._41);
    if (rows > 1) t[1].set(A._12, A._22, A._32, A._42);
    if (rows > 2) t[2].set(A._13, A._23, A._33, A._43);
    if (rows > 3) t[3].set(A._14, A._24, A._34, A._44);
    Write(base, t, rows * lineSize, C->name.c_str());
}

void VK_ConstantBufferShadow::seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A)
{
    VERIFY(RC_float == C->type);
    VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

    // Array elements are one full float4 apart whatever the element's width, as in dx10ConstantBuffer_impl.h.
    const u32 base = u32(L.index) + lineSize * e;
    Write(base, &A, lineSize, C->name.c_str());
}

void VK_ConstantBufferShadow::set_bytes(R_constant* C, R_constant_load& L, const void* data, u32 bytes)
{
    const u32 size = L.size;
    if (!size)
        return;

    const u32 offset = u32(L.index);
    const u32 copied = (bytes < size) ? bytes : size;

    //	Value compare first: the bus rewrites every lane for every draw and a write that changes nothing must
    //	not re-upload the block. An out-of-block offset falls through so Access() logs it once and drops the write.
    if (offset + size <= m_size && offset + size <= m_active)
    {
        const u8* cur = m_data.data() + offset;
        bool same = !copied || memcmp(cur, data, copied) == 0;
        for (u32 i = copied; same && i < size; ++i)
            same = (cur[i] == 0);
        if (same)
            return;
    }

    u8* it = (u8*)Access(offset, size, C->name.c_str());
    if (!it)
        return;
    if (copied)
        CopyMemory(it, data, copied);
    if (size > copied)
        ZeroMemory(it + copied, size - copied);
}

void VK_ConstantBufferShadow::seta_rows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count)
{
    VERIFY(RC_float == C->type);
    VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

    // Same arithmetic as seta(Fvector4): element `e` starts at L.index + 16*e.
    const u32 base = u32(L.index) + lineSize * e;
    //	Per-row overflow parity: the per-row path calls Access(base + 16*i, 16) per row and drops a row when
    //	base + 16*(i+1) > m_size, so exactly the first max_rows rows land; rows are dropped from the tail only.
    const u32 max_rows = (m_size > base) ? (m_size - base) / lineSize : 0;
    const u32 n = (row_count < max_rows) ? row_count : max_rows;
    if (n < row_count)
    {
        //	Row `n` is the first the per-row path would drop. Running it through Access() fires the once-per-shadow
        //	overflow log as the per-row path does; it returns null, so nothing is written or marked changed.
        Access(base + lineSize * n, lineSize, C->name.c_str());
    }
    if (!n)
        return;

    Write(base, rows, lineSize * n, C->name.c_str());
}

void* VK_ConstantBufferShadow::AccessDirect(R_constant_load& L, u32 DataSize)
{
    return Access(u32(L.index), DataSize, "AccessDirect");
}
