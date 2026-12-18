// vkDStreams.h : VMA-backed storage behind _VertexStream / _IndexStream.
//
// vkDStreams.cpp keeps the ring logic (position, discard id, flush vs append)
// on top of this buffer; the DX renderers' copy is xrRender/R_DStreams.cpp,
// which R5 does not compile. The backends differ in how "discard" is made safe:
//
//   D3D11 asks the driver: MAP_WRITE_DISCARD hands back fresh storage and the
//   driver keeps the old contents alive for as long as queued draws need them.
//   Vulkan has no such call: a persistently mapped VkBuffer rewritten from
//   offset 0 while last frame's draws still read it is a live data race with
//   no validation error.
//
// So the allocation is R5_FRAMES_IN_FLIGHT slices of the requested size and a
// frame only writes its own slice, which the frame loop has already waited on.
// Offsets handed back by Lock stay slice-relative; the byte base of the current
// slice comes from FrameBase() and belongs in the vertex/index buffer bind, not
// in the offsets.
//
// The slices protect against OTHER frames only. A wrap WITHIN a frame (the
// engine discards mid-frame routinely; D3D renames the pages for free) would
// overwrite this frame's own earliest geometry before the GPU has read it,
// silently dropping e.g. the sky dome layer (the frame's first lock). GrowNow
// (below) prevents that: the Lock call that would have wrapped grows the slice
// right there, copies forward only the bytes THIS frame has already written,
// and swaps the buffer in place. The OTHER frames-in-flight slices belong to
// command buffers already recorded against the OLD buffer, which stays alive
// (retired, not freed, the same handoff VK_ConstantRing uses) for as long as
// those need it. The shared stream's mPosition resets only on a genuine new
// frame. Draws recorded before the grow keep naming the OLD VkBuffer (baked
// into their vkCmdBindVertexBuffers call); draws recorded after it read the
// CURRENT handle through the embedded wrapper (Buffer()/Handle(), vkDraw.cpp's
// bind path), so no cache needs invalidating.

#pragma once

#include "vkHW.h"

class VK_DynBuffer
{
public:
	// index = TRUE picks INDEX_BUFFER usage, otherwise VERTEX_BUFFER.
	// slice_size is the per-frame capacity and the allocation is that times
	// `frames`. Pass frames = 1 for content written once and never rewritten
	// (the quad index buffer): there is nothing to race with, so per-frame
	// slices would only waste memory. FALSE on failure, after logging.
	BOOL Create(u32 slice_size, BOOL index, LPCSTR debug_name, u32 frames = R5_FRAMES_IN_FLIGHT);
	void Destroy();

	//	The shared streams store this in their ID3D*Buffer* member, so it has to
	//	be the wrapper rather than the handle. It is embedded, not heap: the
	//	allocation belongs to this object and Destroy frees it. The handle
	//	INSIDE it changes across a grow; draws read it at record time, and the
	//	retired buffer stays alive on the frame timeline for the binds already
	//	recorded against it.
	R5_Buffer* Buffer() { return m_buffer.handle ? &m_buffer : nullptr; }
	VkBuffer Handle() const { return (VkBuffer)m_buffer.handle; }
	u32 SliceSize() const { return m_slice_size; }

	// Byte offset of the slice the current frame writes into.
	u32 FrameBase() const;

	// Writable pointer to `offset` within the current frame's slice: the
	// mapped (write-combined) memory itself. Write through it sequentially
	// and never read it back; on a heap that is not host-coherent the
	// written range must then be published with Flush() (the stream Unlock
	// does).
	void* MappedAt(u32 offset) const;

	// Publishes [offset, offset+size) of the slice to the GPU: when the heap
	// is not host-coherent, vmaFlushAllocation over [FrameBase()+offset,
	// +size) so it does not serve the GPU a stale or torn slice.
	// Host-coherent memory needs no explicit flush - the GPU sees a mapped
	// write at submit. m_coherent is probed once at Create/grow time
	// (Allocate).
	void Flush(u32 offset, u32 size) const;

	//	Grows the slice to hold at least `required_end_bytes`, copying
	//	forward `used_prefix_bytes` from the current frame's old slice into
	//	the NEW slice (a read of write-combined memory, acceptable because a
	//	grow is rare) so nothing this frame already wrote is lost - see the
	//	file comment above.
	//	Called from the Lock call that discovers it
	//	needs more room than is left in the slice, never deferred: each
	//	vkCmdBindVertexBuffers/vkCmdBindIndexBuffer call reads Buffer()/
	//	Handle() fresh AT ITS OWN record time, so a bind recorded before this
	//	call bakes in the OLD handle (immutable from then on, like any
	//	Vulkan command) and a bind recorded after it bakes in the NEW one -
	//	there is no single cached handle anywhere that this call would have
	//	to chase down and fix up. FALSE on allocation failure, after
	//	logging; the caller MUST treat that as fatal rather than hand back a
	//	pointer into a slice too small for the request.
	BOOL GrowNow(u32 used_prefix_bytes, u32 required_end_bytes);

	// True high-water for the shared streams, same idea as
	// VK_ConstantRing::frame_peak. R_DStreams.h's vk_frame_begin() calls this
	// with mPosition as its FIRST statement, before mPosition resets to 0
	// for the new frame - that is the only moment mPosition still reads
	// "how full did last frame's slice get" instead of "nothing written
	// yet this frame".

	// frame_peak_max is never reset, with the Device.dwFrame it happened on.
	// `position` is the stream's own unit (_VertexStream's mPosition is bytes,
	// _IndexStream's is an index count); every peak below is in bytes. The
	// shared dynamic index stream also prints the periodic "VK dyn streams"
	// line from here, after the vertex stream's call of the same frame, when
	// -vkdebug is on.
	// Out-of-line (unlike VK_ConstantRing's inline sibling): this header is
	// pulled in by R_DStreams.h across every renderer generation's TUs, most
	// of which never include Device.h, so the Device.dwFrame read belongs in
	// the .cpp, not here.
	void NoteFrameHighWater(u32 position);
	// Folds a frame's fill level into the peaks without the periodic line:
	// teardown uses it for the frame that never reached another frame begin.
	void FoldPeak(u32 position);
	u32 FramePeak() const { return frame_peak; }
	u32 FramePeakMax() const { return frame_peak_max; }
	u32 FramePeakMaxFrame() const { return frame_peak_max_frame; }
	// Largest single-frame fill since the last ResetWindowPeak(), in bytes.
	u32 WindowPeak() const { return window_peak; }
	void ResetWindowPeak() { window_peak = 0; }

	// Never-reset count of successful grows this run - VK_ConstantRing::grows'
	// counterpart for the mid-frame-wrap growth path above.
	u32 Grows() const { return grows; }

private:
	//	Allocation only: fills the members for a fresh buffer of slice_size *
	//	m_frames, touching nothing else. Create and GrowNow share it.
	BOOL Allocate(u32 slice_size);

	R5_Buffer       m_buffer{nullptr, 0, 1, false};
	VmaAllocation   m_alloc = VK_NULL_HANDLE;
	void*           m_mapped = nullptr;
	u32             m_slice_size = 0;
	u32             m_frames = 1;
	BOOL            m_index = FALSE;
	BOOL            m_coherent = TRUE;
	shared_str      m_name;

	u32             frame_peak = 0;
	u32             frame_peak_max = 0;
	u32             frame_peak_max_frame = 0;
	u32             window_peak = 0;
	u32             grows = 0;
};
