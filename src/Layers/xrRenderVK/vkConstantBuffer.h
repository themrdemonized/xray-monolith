// vkConstantBuffer.h : CPU-side shadow of one reflected constant block.
//
// Counterpart of dx10ConstantBuffer without the GPU object: D3D11 keeps an ID3D11Buffer per slot and maps it at
// flush; R5 keeps a byte array plus a dirty flag and copies the bytes into a VK_ConstantRing slice at draw time.
//
// Write semantics are byte-identical to dx10ConstantBuffer_impl.h: the same row-major matrix expansion, the
// same treatment of R_constant_load::index as a byte offset (not a register index), the same partial write for
// float2/float3. A divergence lands constants in the wrong slot with no validation error to point at it.

#pragma once

// This header embeds VkBuffer by value and is reachable from r_constants.h, which a shared xrRender
// translation unit can include standalone before <vulkan/vulkan.h> is pulled in with the Win32 surface; it
// includes the device layer itself instead of relying on inclusion order.
#include "vkHW.h"

struct R_constant;
struct R_constant_load;

class VK_ConstantBufferShadow
{
public:
        // Reflected block size, set when a shader binds. A write past it is a reflection bug and is dropped,
        // never grown into.
    void            Reserve(u32 bytes);
    u32             Size() const { return m_size; }
    const void*     Data() const { return m_data.data(); }

        // Set by a write that changed a byte or by a reallocation; a write of the value already held leaves it alone.
    bool            Changed() const { return m_changed; }
    void            MarkClean() { m_changed = false; }

        // What the bound shader's block needs, as opposed to the capacity (a high-water mark across every shader
        // that used this stage slot). Uploading the capacity would make a small shader pay for the largest one.
    u32             ActiveSize() const { return m_active; }

        // Where this block last landed in the constant ring, and the engine frame of that upload. The ring restarts
        // every frame, so an offset from an earlier frame names storage handed to someone else and must not be reused.
    u32             RingOffset() const { return m_ring_offset; }
    u32             RingFrame() const { return m_ring_frame; }
        // The VkBuffer RingOffset() is relative to: VK_ConstantRing::buffer, or its spill buffer when the primary
        // slice was full (VK_ConstantRing::Alloc's out_buffer). An offset is meaningful only with the buffer it came
        // from; binding it against another buffer reads unrelated bytes.
    VkBuffer        RingBuffer() const { return m_ring_buffer; }
    void            MarkUploaded(VkBuffer buffer, u32 offset, u32 frame, u32 size)
    {
        m_ring_buffer = buffer;
        m_ring_offset = offset;
        m_ring_frame = frame;
        m_ring_size = size;
        m_changed = false;
    }
        // Bytes the cached offset covers. A later binding can ask for a larger block without growing capacity;
        // reusing the offset would then advertise a range whose tail is other draws' constants.
    u32             RingSize() const { return m_ring_size; }

    void set(R_constant* C, R_constant_load& L, const Fmatrix& A);
    void set(R_constant* C, R_constant_load& L, const Fvector4& A);
    void set(R_constant* C, R_constant_load& L, float A);
    void set(R_constant* C, R_constant_load& L, int A);
    void seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A);
    void seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A);

        // Raw bytes over the declared size (Shader Bus lanes): min(bytes, L.size) of `data`, then zeros up to
        // L.size. A write that leaves the shadow unchanged does not raise the dirty flag, because the bus rewrites
        // every lane per draw (dx10ConstantBuffer::set_bytes always marks its block dirty). A constant that
        // reflected with size 0 writes nothing.
    void set_bytes(R_constant* C, R_constant_load& L, const void* data, u32 bytes);

        // Writes row_count consecutive float4 elements from element `e`, byte-identical to row_count calls of
        // seta(C, L, e + i, rows[i]): the same first row offset (L.index + 16*e), rows dropped one at a time once
        // they would leave the block (the shared overflow log fires once), and a single Access() for the rows that fit.
    void seta_rows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count);

    void* AccessDirect(R_constant_load& L, u32 DataSize);

private:
        // Returns null when the write would leave the block, after logging once. dx10ConstantBuffer VERIFYs, a
        // no-op in release; a shader mod whose reflection disagrees with the engine must not corrupt the heap.
    void* Access(u32 offset, u32 extent, LPCSTR who);

        // Stores `bytes` at `offset`; raises the dirty flag only when they differ from the shadow's bytes inside the
        // bound block.
    void Write(u32 offset, const void* src, u32 bytes, LPCSTR who);

    xr_vector<u8>   m_data;
    u32             m_size = 0;
    bool            m_changed = false;
    // Bytes covered by the cached offset; see RingSize.
    u32             m_ring_size = 0;
    bool            m_active_logged = false;
        // Ring reuse bookkeeping; see MarkUploaded/RingBuffer. u32(-1) is "never uploaded", which no engine frame
        // number matches. Only the VkBuffer handle is kept (the upload path never reads its data back), for the
        // next draw's descriptor bind.
    VkBuffer        m_ring_buffer = VK_NULL_HANDLE;
    u32             m_ring_offset = 0;
    u32             m_ring_frame = u32(-1);
    // Current binding's requirement; see ActiveSize.
    u32             m_active = 0;
    bool            m_overflow_logged = false;

    static const u32 lineSize = sizeof(Fvector4);
};
