// vkConstantRing.cpp : see vkConstantRing.h.

#include "stdafx.h"
#include "vkConstantRing.h"
#include "vkSkinBones.h"
#include "vkRenderTarget.h"
#include "vkLog.h"
#include "../xrRenderVK/vkDebugGate.h"

VK_ConstantRing ConstantRingVK;


BOOL VK_ConstantRing::Create(VkDeviceSize per_frame_bytes)
{
	//	A slice is bound as a uniform block or, for a StructuredBuffer, as a storage buffer.
	const VkPhysicalDeviceLimits& limits = HWVK.physical_device_props.limits;
	alignment = _max(limits.minUniformBufferOffsetAlignment, limits.minStorageBufferOffsetAlignment);
	if (alignment < 16)
		alignment = 16;
	slice_size = (per_frame_bytes + alignment - 1) & ~(alignment - 1);

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = slice_size * R5_FRAMES_IN_FLIGHT;
	bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

	// VMA_MEMORY_USAGE_CPU_TO_GPU is deprecated and only guarantees
	// HOST_VISIBLE (vk_mem_alloc.h, impl :4236). Without HOST_COHERENT
	// the GPU reads stale constants and validation says nothing. AUTO +
	// HOST_ACCESS_SEQUENTIAL_WRITE is the documented replacement and lands on
	// coherent BAR memory on every desktop GPU.
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VmaAllocationInfo ai;
	if (vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &allocation, &ai) != VK_SUCCESS)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK_ConstantRing: vmaCreateBuffer failed");
		buffer = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
		return FALSE;
	}
	mapped = (u8*)ai.pMappedData;
	HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(buffer)), "constant ring");

	VkMemoryPropertyFlags props = 0;
	vmaGetAllocationMemoryProperties(HWVK.vma_allocator, allocation, &props);
	coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? TRUE : FALSE;
	if (!coherent)
	{
		// Flushed once per frame from VK_FrameLoop::EndFrame, right before
		// submit - see Flush() below.
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK_ConstantRing: heap is not HOST_COHERENT - flushing explicitly before every submit");
	}

	cursor = 0;
	slice_base = 0;
	overflows = 0;
	VkLog(ELogCategory::Descriptor, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK_ConstantRing: %llu KB per frame, alignment %llu, coherent %d",
	    slice_size / 1024, alignment, coherent);
	return TRUE;
}

void VK_ConstantRing::Destroy()
{
	vk_skin_reset();
	if (buffer)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, buffer, allocation);
		buffer = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
		mapped = nullptr;
	}
	//	Normally already null - OnFrameBegin retires the spill buffer every
	//	frame (see its comment). Direct destroy, not retire, matches the
	//	primary above: Destroy() only runs at full teardown, with the device
	//	already idle.
	if (spill_buffer)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, spill_buffer, spill_allocation);
		spill_buffer = VK_NULL_HANDLE;
		spill_allocation = VK_NULL_HANDLE;
		spill_mapped = nullptr;
	}
}

void VK_ConstantRing::OnFrameBegin(u32 frame_index)
{
	//	Last frame's spill demand, taken before the reset. A frame that did not
	//	spill reads 0 here, so one burst never keeps sizing later spills large:
	//	the demand follows the previous frame only, it is not a high-water mark.
	const VkDeviceSize last_spill_bytes = spill_used;
	spill_demand = last_spill_bytes;
	spill_used = 0;

	// PERF-03a: capture the true high-water BEFORE cursor resets below - the
	// heartbeat's u32(cursor / 1024) samples whatever cursor happens to be at
	// print time, which is not the frame's actual peak use.
	frame_peak = cursor;
	if (frame_peak > frame_peak_max)
	{
		frame_peak_max = frame_peak;
		frame_peak_max_frame = Device.dwFrame;
	}

	// report before clearing: nothing else reads the counters, so zeroing
	// them silently would hide every genuinely lost or recovered allocation
	if (overflows)
	{
		//	The spill allocation itself failed (real out-of-memory), which
		//	growing the primary slice would not directly fix either - but
		//	try anyway in case it was transient memory pressure rather than
		//	a hard ceiling. The per-occurrence loud line already printed
		//	from inside Alloc() itself when it happened.
		VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_ConstantRing: %u draws genuinely lost last frame (slice %llu KB; spill allocation failed)",
		    overflows, slice_size / 1024);
		Grow();
	}
	else if (spills)
	{
		//	Nothing lost - Alloc()'s emergency spill buffer covered every
		//	one of these - but the PRIMARY slice was too small this frame.
		//	Grow it for next frame so the spill (a slower, separately
		//	allocated buffer, paid for with its own vmaCreateBuffer every
		//	frame it is needed) is needed less often. Same self-sizing
		//	policy the old overflow-only path used before spilling existed.
		VkLog(ELogCategory::Memory, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
		    "VK_ConstantRing: %u allocations spilled last frame (slice %llu KB too small), %llu KB spilled",
		    spills, slice_size / 1024, last_spill_bytes / 1024);
		Grow();
	}

	//	The spill buffer is NOT frame-in-flight sliced (see its field
	//	comment in vkConstantRing.h) - retire whatever this frame made, so
	//	the next frame that needs one starts from a fresh buffer instead of
	//	one the GPU could still be reading from this frame's draws.
	if (spill_buffer)
	{
		HWVK.RegisterStaticBuffer(spill_buffer, spill_allocation);
		HWVK.DestroyStaticBuffer(spill_buffer);
		spill_buffer = VK_NULL_HANDLE;
		spill_allocation = VK_NULL_HANDLE;
		spill_mapped = nullptr;
		spill_size = 0;
	}
	spill_cursor = 0;

	slice_base = slice_size * (frame_index % R5_FRAMES_IN_FLIGHT);
	cursor = 0;
	overflows = 0;
	spills = 0;
}

void VK_ConstantRing::Grow()
{
	//	Host-visible memory, times every frame in flight, so this cannot grow
	//	without bound. A level that still drops at the ceiling wants fewer
	//	constants per draw, not more buffer.
	const VkDeviceSize ceiling = grow_ceiling();
	if (slice_size >= ceiling)
		return;

	VkDeviceSize want = slice_size * 2;
	if (want > ceiling)
		want = ceiling;

	//	Command buffers already recorded name the old buffer, so it cannot be
	//	freed here. Handing it to the static-buffer registry retires it against
	//	the frame timeline, which frees it once the last frame using it is done.
	VkBuffer old_buffer = buffer;
	VmaAllocation old_alloc = allocation;
	u8* old_mapped = mapped;
	const VkDeviceSize old_slice = slice_size;

	buffer = VK_NULL_HANDLE;
	allocation = VK_NULL_HANDLE;
	mapped = nullptr;

	if (!Create(want))
	{
		//	Keep drawing with what already works: a slice that drops some draws
		//	beats a frame with no constant storage at all.
		buffer = old_buffer;
		allocation = old_alloc;
		mapped = old_mapped;
		slice_size = old_slice;
		VkLog(ELogCategory::Memory, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
		    "VK_ConstantRing: grow to %llu KB failed - keeping %llu KB",
		    want / 1024, old_slice / 1024);
		return;
	}

	HWVK.RegisterStaticBuffer(old_buffer, old_alloc);
	HWVK.DestroyStaticBuffer(old_buffer);
	++grows;
	VkLog(ELogCategory::Descriptor, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK_ConstantRing: grew %llu KB -> %llu KB per frame", old_slice / 1024,
	    slice_size / 1024);
}

BOOL VK_ConstantRing::EnsureSpill(VkDeviceSize need)
{
	if (spill_buffer && spill_cursor + need <= spill_size)
		return TRUE;

	//	Size for headroom, not exactly `need`: once the primary slice is
	//	short in a frame, more than one draw tends to miss it, so a burst of
	//	overflow allocations should not create one buffer per draw. A large
	//	request is the case that matters most: the draw that consumes it
	//	allocates its own uniform block from this same buffer, and an exact
	//	fit would make that allocation retire the buffer the request lives in.
	//	Doubling the previous spill size mirrors Grow()'s policy for the primary.
	//	The first buffer of a frame has no previous size to double, so it starts
	//	from what the last frame spilled: a frame that spills several MB then
	//	gets one buffer instead of a doubling chain of seven.
	constexpr VkDeviceSize headroom = 64ull * 1024;
	VkDeviceSize want = spill_buffer ? spill_size * 2 : spill_demand + headroom;
	if (want < need + headroom)
		want = need + headroom;
	want = (want + alignment - 1) & ~(alignment - 1);

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = want;
	bci.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VkBuffer new_buffer = VK_NULL_HANDLE;
	VmaAllocation new_allocation = VK_NULL_HANDLE;
	VmaAllocationInfo ai;
	if (vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &new_buffer, &new_allocation, &ai) != VK_SUCCESS)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK_ConstantRing: spill vmaCreateBuffer failed (%llu B requested)", want);
		return FALSE;
	}

	//	Retire, not free: draws already recorded earlier THIS frame may name
	//	the old spill buffer at their own captured offsets (Alloc() gives
	//	every caller its own out_buffer, so those stay valid independent of
	//	this swap). CollectStaticBuffers frees it once the frame that could
	//	have used it has completed - the same mechanism Grow() uses for the
	//	primary buffer.
	if (spill_buffer)
	{
		//	Flush first: Flush() only covers the CURRENT spill buffer, and draws
		//	recorded earlier this frame still read the one being retired. On
		//	non-coherent memory its CPU writes would otherwise never become
		//	visible to the device. No-op on coherent memory.
		if (spill_cursor)
			vmaFlushAllocation(HWVK.vma_allocator, spill_allocation, 0, spill_cursor);
		HWVK.RegisterStaticBuffer(spill_buffer, spill_allocation);
		HWVK.DestroyStaticBuffer(spill_buffer);
	}

	spill_buffer = new_buffer;
	spill_allocation = new_allocation;
	HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(spill_buffer)), "constant ring spill");
	spill_mapped = (u8*)ai.pMappedData;
	spill_size = want;
	//	spill_cursor tracks position within `spill_buffer`, which just
	//	became a brand-new, entirely unused buffer, so it restarts at 0.
	spill_cursor = 0;
	VkLog(ELogCategory::Descriptor, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK_ConstantRing: spill buffer -> %llu KB", spill_size / 1024);
	return TRUE;
}

void* VK_ConstantRing::Alloc(VkDeviceSize bytes, u32& out_offset, VkBuffer& out_buffer)
{
	const VkDeviceSize aligned = (bytes + alignment - 1) & ~(alignment - 1);
	if (cursor + aligned <= slice_size)
	{
		out_buffer = buffer;
		out_offset = u32(slice_base + cursor);
		void* p = mapped + slice_base + cursor;
		cursor += aligned;
		return p;
	}

	//	Primary slice exhausted this frame. R4/D3D11 has no path where a
	//	draw's constants simply do not exist for lack of buffer space, so
	//	spill into a second, explicitly frame-lifetime-safe buffer rather
	//	than dropping the draw - see the spill_buffer field comment in
	//	vkConstantRing.h for why this is a SEPARATE buffer rather than a
	//	mid-frame grow of the primary (a mid-frame swap of `buffer`/`mapped`
	//	would silently invalidate every offset a shadow already cached
	//	against the old identity earlier this same frame). OnFrameBegin
	//	grows the PRIMARY slice for next frame whenever `spills` is nonzero,
	//	so a level that spills every frame converges toward not needing to.
	if (!EnsureSpill(aligned))
	{
		//	The spill itself could not be allocated (out of device memory).
		//	No further recovery exists - the draw really is lost.
		//	Un-throttled (not r5_report_gap, which caps total prints)
		//	because a genuinely dropped draw must never go quiet: if this
		//	recurs every frame, the log says so every frame, not once and
		//	never again.
		++overflows;
		++overflows_total;
		VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_ConstantRing: draw lost - %llu B requested, primary slice %llu KB full and the spill allocation failed",
		    (unsigned long long)bytes, slice_size / 1024);
		return nullptr;
	}

	out_buffer = spill_buffer;
	out_offset = u32(spill_cursor);
	void* p = spill_mapped + spill_cursor;
	spill_cursor += aligned;
	spill_used += aligned;
	++spills;
	++spills_total;
	return p;
}

void VK_ConstantRing::Flush() const
{
	if (!(coherent || !allocation || 0 == cursor))
		vmaFlushAllocation(HWVK.vma_allocator, allocation, slice_base, cursor);
	//	The spill buffer's memory type is a separate VMA decision from the
	//	primary's - flush it explicitly whenever it was used this frame
	//	rather than trusting the primary's `coherent` flag. vmaFlushAllocation
	//	on genuinely coherent memory is a documented no-op, so this costs
	//	nothing on the common desktop-GPU case where it was not needed.
	if (spill_allocation && spill_cursor)
		vmaFlushAllocation(HWVK.vma_allocator, spill_allocation, 0, spill_cursor);
}
