#include "stdafx.h"
#include "r5_pass_util.h"
#include "../xrRenderVK/vkBarrier.h"

const char r5_fullscreen_vs_hlsl[] =
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"VSOut main(uint vid : SV_VertexID)\n"
	"{\n"
	"    VSOut o;\n"
	"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
	"    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"    o.uv = float2(p.x, 1.0 - p.y);\n"
	"    return o;\n"
	"}\n";

void r5_pass_transfer(VkCommandBuffer cmd, const r5_transfer_side& src, const r5_transfer_side& dst, bool use_copy)
{
	constexpr VkPipelineStageFlags2 transfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	const VkImageSubresourceRange range = vk_barrier::ColorRange(0, 1);

	const VkImageMemoryBarrier2 to_transfer[2] = {
		vk_barrier::Image(src.image, range, src.layout_before, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		                  src.stage_before, src.access_before, transfer, VK_ACCESS_2_TRANSFER_READ_BIT),
		vk_barrier::Image(dst.image, range, dst.layout_before, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                  dst.stage_before, dst.access_before, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT)};
	vk_barrier::Record(cmd, to_transfer, 2);

	if (use_copy)
	{
		VkImageCopy region{};
		region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.dstSubresource = region.srcSubresource;
		region.extent = {src.w, src.h, 1};
		vkCmdCopyImage(cmd,
		               src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		               dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		               1, &region);
	}
	else
	{
		VkImageBlit blit{};
		blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		blit.srcOffsets[1] = {int(src.w), int(src.h), 1};
		blit.dstSubresource = blit.srcSubresource;
		blit.dstOffsets[1] = {int(dst.w), int(dst.h), 1};
		vkCmdBlitImage(cmd,
		               src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		               dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		               1, &blit, VK_FILTER_LINEAR);
	}

	// The source was only read, so an execution dependency is all a later write needs.
	const VkImageMemoryBarrier2 after[2] = {
		vk_barrier::Image(src.image, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, src.layout_after, transfer, 0,
		                  src.stage_after, src.access_after),
		vk_barrier::Image(dst.image, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dst.layout_after, transfer,
		                  VK_ACCESS_2_TRANSFER_WRITE_BIT, dst.stage_after, dst.access_after)};
	vk_barrier::Record(cmd, after, 2);
}
