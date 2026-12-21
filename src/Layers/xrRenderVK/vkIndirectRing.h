// vkIndirectRing.h : per-frame ring of VkDrawIndexedIndirectCommand records.
//
// The shadow multi-draw-indirect path writes one command per logical draw of an
// (SPass*, SGeometry*) group into this ring and issues the group with a single
// vkCmdDrawIndexedIndirect. The buffer is split into R5_FRAMES_IN_FLIGHT slices like
// VK_ConstantRing; OnFrameBegin runs after BeginFrame returned, i.e. after the timeline
// wait on this slot's previous submit, so rewriting the slice is safe.
//
// No barrier is recorded: every host write lands before the frame's single
// vkQueueSubmit2, and submission makes host writes visible to the whole submission
// (non-coherent memory additionally needs Flush()).
//
// The ring is an optimisation only: Alloc() returning nullptr means "issue the draws
// with the direct vkCmdDrawIndexed loop", never "drop the draws". A frame that hit that
// fallback makes OnFrameBegin double the slice (up to grow_ceiling) for the frames
// after it, as VK_ConstantRing::Grow does. The slice identity changes only between
// frames, so no offset handed out earlier in a frame outlives its buffer.
//
// The ring is created only when HWVK.has_multi_draw_indirect; otherwise `buffer` stays
// null and Alloc() always returns nullptr.

#pragma once

#include "vkHW.h"

class VK_IndirectRing
{
public:
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation allocation = VK_NULL_HANDLE;
	u8* mapped = nullptr;

	VkDeviceSize slice_size = 0; // bytes per frame in flight
	VkDeviceSize cursor = 0;     // write offset inside the current slice
	VkDeviceSize slice_base = 0; // start of the current frame's slice
	BOOL coherent = FALSE;       // heap is HOST_COHERENT: no explicit flush needed

	static constexpr VkDeviceSize cmd_size = sizeof(VkDrawIndexedIndirectCommand);   // 20: multiple of 4
	static constexpr VkDeviceSize default_slice_size = 256 * 1024;

	// Growth cap per frame slice (the buffer is host-visible and times
	// R5_FRAMES_IN_FLIGHT). 8 MiB is ~419k commands, far beyond any frame's
	// draw count; a frame that still falls back at the ceiling uses the direct-draw loop.
	static constexpr VkDeviceSize grow_ceiling() { return 8ull * 1024 * 1024; }

	// Commands that did not fit this frame (summed over failed Alloc calls),
	// and the demand of the previous frame, both in commands. Demand is
	// cursor + dropped, so it is the slice size that would have held the frame.
	u32 dropped = 0;
	u32 frame_peak = 0;
	u32 frame_peak_max = 0;
	u32 frame_peak_max_frame = 0;
	u32 interval_peak = 0; // max frame_peak since the last -vkdebug report
	u32 grows = 0;
	u32 report_ms = 0;

	// Set when a grow attempt's allocation fails, so frames that keep dropping
	// commands do not retry (and log) a host-visible allocation every frame.
	// Cleared by Destroy(), so a recreated device gets a fresh attempt.
	bool grow_failed = false;

	// Creates the buffer when HWVK.has_multi_draw_indirect; no-op returning
	// TRUE when the feature is absent. Returns FALSE only when the
	// allocation failed (the ring then stays null, Alloc returns nullptr).
	BOOL Create(VkDeviceSize per_frame_bytes = default_slice_size);
	void Destroy();

	// Doubles the per-frame slice (up to grow_ceiling) so it covers last
	// frame's demand. Called only from OnFrameBegin.
	void Grow();

	// call once per frame after VK_FrameLoop::BeginFrame
	void OnFrameBegin(u32 frame_index);

	// Reserves `count` consecutive commands, all-or-nothing. Returns the
	// write pointer and sets `offset` to the byte offset into `buffer` for
	// vkCmdDrawIndexedIndirect (a multiple of 20, hence of 4). nullptr when
	// the ring does not exist or the slice cannot hold `count` more commands.
	VkDrawIndexedIndirectCommand* Alloc(u32 count, VkDeviceSize& offset)
	{
		const VkDeviceSize bytes = cmd_size * count;
		if (!mapped)
			return nullptr;
		if (cursor + bytes > slice_size)
		{
			dropped += count;
			return nullptr;
		}
		offset = slice_base + cursor;
		cursor += bytes;
		return reinterpret_cast<VkDrawIndexedIndirectCommand*>(mapped + offset);
	}

	// Commands written so far this frame.
	u32 CmdsThisFrame() const { return u32(cursor / cmd_size); }

	// One flush for the slice range this frame wrote, called from
	// VK_FrameLoop::EndFrame before vkEndCommandBuffer. No-op when coherent.
	void Flush() const;
};

extern VK_IndirectRing IndirectRingVK;
