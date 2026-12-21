// vkIndirectRing.cpp : see vkIndirectRing.h.

#include "stdafx.h"
#include "vkIndirectRing.h"
#include "vkLog.h"
#include "vkDebugGate.h"

VK_IndirectRing IndirectRingVK;

BOOL VK_IndirectRing::Create(VkDeviceSize per_frame_bytes)
{
	if (!HWVK.has_multi_draw_indirect)
		return TRUE;

	slice_size = per_frame_bytes;

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = slice_size * R5_FRAMES_IN_FLIGHT;
	bci.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

	// Same memory policy as VK_ConstantRing::Create: AUTO + sequential host
	// write lands on coherent BAR memory on every desktop GPU; coherence is
	// read back rather than assumed.
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	// Dedicated so VMA honours the priority (it ignores it for pooled blocks);
	// read by the GPU every frame, so 1.0 like the main render targets rather
	// than the default 0 that is demoted first under VRAM pressure.
	if (HWVK.ext_memory_priority)
	{
		aci.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
		aci.priority = 1.0f;
	}

	VmaAllocationInfo ai;
	if (vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &allocation, &ai) != VK_SUCCESS)
	{
		RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK_IndirectRing: vmaCreateBuffer failed - multi-draw-indirect groups fall back to direct draws");
		buffer = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
		mapped = nullptr;
		return FALSE;
	}
	mapped = (u8*)ai.pMappedData;
	HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(buffer)), "indirect ring");

	VkMemoryPropertyFlags props = 0;
	vmaGetAllocationMemoryProperties(HWVK.vma_allocator, allocation, &props);
	coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? TRUE : FALSE;
	if (!coherent)
		RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK_IndirectRing: heap is not HOST_COHERENT - flushing explicitly before every submit");

	cursor = 0;
	slice_base = 0;
	RendererLog(ELogCategory::Descriptor, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK_IndirectRing: %llu KB per frame, coherent %d", slice_size / 1024, coherent);
	return TRUE;
}

void VK_IndirectRing::Destroy()
{
	if (buffer)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, buffer, allocation);
		buffer = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
	}
	mapped = nullptr;
	cursor = 0;
	slice_base = 0;
	dropped = 0;
	grow_failed = false;
}

void VK_IndirectRing::Grow()
{
	const VkDeviceSize ceiling = grow_ceiling();
	if (!buffer || grow_failed || slice_size >= ceiling)
		return;

	// At least double, and large enough for what last frame asked for.
	const VkDeviceSize need = VkDeviceSize(frame_peak) * cmd_size;
	VkDeviceSize want = slice_size * 2;
	while (want < need && want < ceiling)
		want *= 2;
	if (want > ceiling)
		want = ceiling;

	// Command buffers already recorded name the old buffer, so it is retired
	// against the frame timeline instead of freed here.
	VkBuffer old_buffer = buffer;
	VmaAllocation old_alloc = allocation;
	u8* old_mapped = mapped;
	const VkDeviceSize old_slice = slice_size;
	const BOOL old_coherent = coherent;

	buffer = VK_NULL_HANDLE;
	allocation = VK_NULL_HANDLE;
	mapped = nullptr;

	if (!Create(want))
	{
		buffer = old_buffer;
		allocation = old_alloc;
		mapped = old_mapped;
		slice_size = old_slice;
		coherent = old_coherent;
		grow_failed = true;
		RendererLog(ELogCategory::Memory, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
		    "VK_IndirectRing: grow to %llu KB failed - keeping %llu KB, further growth disabled for this device",
		    want / 1024, old_slice / 1024);
		return;
	}

	HWVK.RegisterStaticBuffer(old_buffer, old_alloc);
	HWVK.DestroyStaticBuffer(old_buffer);
	++grows;
	RendererLog(ELogCategory::Descriptor, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK_IndirectRing: grew %llu KB -> %llu KB per frame (last frame needed %u cmds, %u fell back to direct draws)",
	    old_slice / 1024, slice_size / 1024, frame_peak, dropped);
}

void VK_IndirectRing::OnFrameBegin(u32 frame_index)
{
	// Last frame's demand, taken before the reset: the commands that fit plus
	// the ones the direct-draw fallback had to take.
	frame_peak = CmdsThisFrame() + dropped;
	if (frame_peak > frame_peak_max)
	{
		frame_peak_max = frame_peak;
		frame_peak_max_frame = Device.dwFrame;
	}
	if (frame_peak > interval_peak)
		interval_peak = frame_peak;

	if (RenderDebug::Enabled() && mapped && RenderDebug::Throttled(report_ms, 10000))
	{
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK_IndirectRing: peak %u cmds last 10 s (run max %u at frame %u), last frame %u cmds (%u fell back to direct draws), slice %llu KB = %llu cmds, grows %u",
		    interval_peak, frame_peak_max, frame_peak_max_frame, frame_peak, dropped, slice_size / 1024, slice_size / cmd_size, grows);
		interval_peak = 0;
	}

	if (dropped)
		Grow();
	dropped = 0;

	cursor = 0;
	slice_base = slice_size * (frame_index % R5_FRAMES_IN_FLIGHT);
}

void VK_IndirectRing::Flush() const
{
	if (!(coherent || !allocation || 0 == cursor))
		vmaFlushAllocation(HWVK.vma_allocator, allocation, slice_base, cursor);
}
