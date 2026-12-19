// vkConstantRing.h : per-frame constant ring for $Globals-class data.
//
// Design: Every draw's uniform constants ($Globals) are appended to this ring
// and bound as a plain VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER push-descriptor write
// carrying the draw's own buffer, offset and range (no dynamic offsets). The
// buffer is split into
// R5_FRAMES_IN_FLIGHT slices. Before BeginFrame returns, the timeline
// semaphore has already waited out the slot's previous user, so slice reuse
// is safe.

#pragma once

#include "vkHW.h"

class VK_ConstantRing
{
public:
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation allocation = VK_NULL_HANDLE;
	u8* mapped = nullptr;

	VkDeviceSize slice_size = 0;   // bytes per frame in flight
	VkDeviceSize alignment = 0;    // larger of the uniform and storage buffer offset alignments (up to 256)
	VkDeviceSize cursor = 0;       // write offset inside the current slice
	VkDeviceSize slice_base = 0;   // start of the current frame's slice
	//	A draw genuinely LOST this frame: the primary slice was full AND the
	//	emergency spill in Alloc() also could not make room (allocation
	//	failure - out of device memory, not merely "no room left"). No
	//	R4/D3D11 equivalent ever drops a draw's constants, so this is the
	//	true failure floor - see `spills` for the recovered case, counted
	//	separately.
	u32 overflows = 0;
	//	A draw whose Alloc() found the primary slice full but recovered via
	//	the spill buffer below - nothing lost, but the primary slice started
	//	this frame too small. Counted separately from `overflows` so the
	//	frame-begin report - and the next-frame Grow() it triggers, sizing
	//	the PRIMARY slice up so future frames need the spill less - can say
	//	which happened.
	u32 spills = 0;
	BOOL coherent = FALSE;         // heap is HOST_COHERENT: no explicit flush needed

	//	Emergency overflow storage for allocations that do not fit the
	//	primary slice this frame. A SEPARATE buffer, never a bigger primary
	//	slice: the primary's buffer/mapped/slice_size identity is only ever
	//	changed BETWEEN frames (Grow(), called solely from OnFrameBegin,
	//	after the timeline semaphore has waited out every user of the old
	//	slot) - every shadow that already cached an offset into
	//	`buffer`/`mapped` earlier this same frame
	//	(VK_ConstantBufferShadow::RingBuffer) depends on that
	//	identity staying put for the rest of the frame. Swapping the primary
	//	mid-frame instead of spilling would silently rebind a later,
	//	unrelated draw's already-cached offset against the NEW buffer -
	//	wrong bytes, not a dropped draw, with nothing to catch it.
	//	Unlike the primary, this is NOT split into R5_FRAMES_IN_FLIGHT
	//	slices - it exists only to survive to the end of the frame that
	//	created it, never to be read back on a later frame - so it cannot be
	//	reused across a frame boundary the way the primary's per-slot
	//	rotation does: nothing waits out the GPU between OnFrameBegin calls
	//	the way BeginFrame's timeline wait does for the primary's slices.
	//	OnFrameBegin therefore retires whatever spill buffer this frame made
	//	(HWVK::DestroyStaticBuffer, same frame-timeline mechanism Grow()
	//	uses for the old primary buffer - stays valid for every command
	//	buffer already recorded against it until the GPU finishes this
	//	frame) and clears the handle to null, so next frame's first
	//	EnsureSpill call - if any - always creates a fresh buffer. Spilling
	//	is the rare/emergency path this whole mechanism exists for, so
	//	paying vkCreateBuffer/vmaAllocateMemory again on the next frame that
	//	needs it is the right trade against the alternative of reasoning
	//	about cross-frame reuse without the primary's wait.
	VkBuffer spill_buffer = VK_NULL_HANDLE;
	VmaAllocation spill_allocation = VK_NULL_HANDLE;
	u8* spill_mapped = nullptr;
	VkDeviceSize spill_size = 0;
	VkDeviceSize spill_cursor = 0;
	//	Aligned bytes spilled this frame across every spill buffer, and the same
	//	figure from the previous frame. spill_demand sizes the first spill buffer
	//	of a frame; spill_cursor cannot, because it restarts with each buffer.
	VkDeviceSize spill_used = 0;
	VkDeviceSize spill_demand = 0;

	// Never-reset run totals for the overflow/spill counters above, which do
	// reset every frame in OnFrameBegin, so a once-a-second heartbeat
	// sampling them can miss one that happened and cleared between two
	// samples.
	u32 overflows_total = 0;
	u32 spills_total = 0;

	// True high-water, not a heartbeat point sample of `cursor`.
	// frame_peak is last frame's cursor, captured in OnFrameBegin BEFORE the
	// reset - the only moment the slice's actual fill level is visible.
	// frame_peak_max is the same value, never reset, with the Device.dwFrame
	// it happened on, so a report can say "worst frame was N frames ago",
	// not just "worst since boot".
	VkDeviceSize frame_peak = 0;
	VkDeviceSize frame_peak_max = 0;
	u32 frame_peak_max_frame = 0;

	// Never-reset count of successful Grow() calls this run - distinguishes
	// "the ring grew once at boot and settled" from "the ring is still
	// growing every few frames", which frame_peak_max alone cannot.
	u32 grows = 0;

	//	One authority for the growth cap, shared by Grow and the frame-begin
	//	report so "at ceiling" and "stop growing" can never disagree.
	static constexpr VkDeviceSize grow_ceiling() { return 64ull * 1024 * 1024; }

	BOOL Create(VkDeviceSize per_frame_bytes);
	void Destroy();

	// Doubles the per-frame slice after a frame that dropped allocations, up to
	// a ceiling. A fixed size cannot be chosen up front: what a frame needs
	// scales with how many draws the level issues, and guessing it wrong drops
	// whichever draws come last - which is the UI, so the symptom reads as a
	// broken renderer rather than an exhausted buffer.
	void Grow();

	// call once per frame after VK_FrameLoop::BeginFrame
	void OnFrameBegin(u32 frame_index);

	// Appends `bytes` and returns the write pointer; out_offset is the
	// dynamic-UBO offset for vkCmdBindDescriptorSets, and out_buffer is
	// which buffer that offset is relative to - `buffer` normally, or the
	// spill buffer when the primary slice was full. Callers that cache the
	// pair across draws (VK_ConstantBufferShadow::MarkUploaded/RingBuffer)
	// MUST store out_buffer alongside out_offset and bind that stored
	// buffer on reuse, never assume `buffer`: the spill buffer is a
	// distinct VkBuffer, and its identity can rotate within a frame if
	// EnsureSpill grows it again. Returns nullptr only when the spill
	// itself fails to allocate (out of device memory) - counted in
	// `overflows`, and the caller MUST skip the draw; there is no further
	// recovery.
	// A block that lands in the spill buffer is flushed when a later Alloc
	// retires that buffer, or by Flush(), whichever comes first. A caller
	// that allocates a large block therefore has to finish writing it before
	// it issues any draw or other Alloc: bytes written after the retirement
	// are never flushed on a non-coherent heap.
	void* Alloc(VkDeviceSize bytes, u32& out_offset, VkBuffer& out_buffer);

	// One flush for the whole slice this frame wrote ([slice_base, cursor)),
	// called once from VK_FrameLoop::EndFrame right before submit - cheaper
	// than a per-Alloc flush and still ahead of the GPU read, since a flush
	// is a CPU-side cache op with no ordering need against command-buffer
	// recording. No-op when coherent (the desktop-GPU common case). Also
	// flushes the spill buffer's used range, when one was created this
	// frame - the primary's coherence does not say anything about the
	// spill's memory type.
	void Flush() const;

private:
	// Makes sure the spill buffer has at least `need` bytes free from
	// spill_cursor, creating it on first use or growing it (retiring the
	// old one against the frame timeline, exactly like Grow() does for the
	// primary) when what is already there is not enough. Returns FALSE only
	// on a real allocation failure.
	BOOL EnsureSpill(VkDeviceSize need);
};

extern VK_ConstantRing ConstantRingVK;
