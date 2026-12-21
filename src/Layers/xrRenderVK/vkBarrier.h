// vkBarrier.h : the one synchronization2 barrier builder and the one place a pipeline barrier is
// recorded, for xrRenderVK and xrRenderPC_R5.
//
// Record() is what feeds the Tracy barrier counter (vkGpuProfiler::NoteBarrier), so a barrier that
// does not go through it is invisible to the profiler. Nothing outside this header calls
// vkCmdPipelineBarrier2 except through Record().
//
// The builders fill exactly the fields they are given and leave the queue family indices at
// VK_QUEUE_FAMILY_IGNORED: no site here transfers queue ownership.

#pragma once

#include "vkGpuProfiler.h"

namespace vk_barrier
{
inline VkImageSubresourceRange Range(VkImageAspectFlags aspect, u32 base_mip, u32 mips, u32 base_layer = 0,
                                     u32 layers = 1)
{
	return {aspect, base_mip, mips, base_layer, layers};
}

inline VkImageSubresourceRange ColorRange(u32 base_mip, u32 mips, u32 base_layer = 0, u32 layers = 1)
{
	return {VK_IMAGE_ASPECT_COLOR_BIT, base_mip, mips, base_layer, layers};
}

inline VkImageMemoryBarrier2 Image(VkImage image, const VkImageSubresourceRange& range, VkImageLayout from,
                                   VkImageLayout to, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                   VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = range;
	return b;
}

inline VkBufferMemoryBarrier2 WholeBuffer(VkBuffer buffer, VkPipelineStageFlags2 src_stage,
                                          VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage,
                                          VkAccessFlags2 dst_access)
{
	VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.buffer = buffer;
	b.offset = 0;
	b.size = VK_WHOLE_SIZE;
	return b;
}

inline void Record(VkCommandBuffer cmd, const VkDependencyInfo& dep)
{
	vkCmdPipelineBarrier2(cmd, &dep);
	vkGpuProfiler::NoteBarrier();
}

inline void Record(VkCommandBuffer cmd, const VkImageMemoryBarrier2* images, u32 count)
{
	VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	dep.imageMemoryBarrierCount = count;
	dep.pImageMemoryBarriers = images;
	Record(cmd, dep);
}

inline void Record(VkCommandBuffer cmd, const VkImageMemoryBarrier2& image)
{
	Record(cmd, &image, 1);
}

inline void Record(VkCommandBuffer cmd, const VkBufferMemoryBarrier2& buffer)
{
	VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	dep.bufferMemoryBarrierCount = 1;
	dep.pBufferMemoryBarriers = &buffer;
	Record(cmd, dep);
}

inline void Record(VkCommandBuffer cmd, const VkMemoryBarrier2& memory)
{
	VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	dep.memoryBarrierCount = 1;
	dep.pMemoryBarriers = &memory;
	Record(cmd, dep);
}
} // namespace vk_barrier
