// Embedded-pass helpers shared by r5_rendertarget*.cpp and r5_output_grade.cpp.
// Each compiles its own shader object from this source and keeps its own
// state; only the identical text and the transfer helper live here.

#pragma once

// HLSL for the SV_VertexID fullscreen triangle: no vertex buffer bound, one
// float4 position and one float2 uv out. Every embedded fullscreen pass
// compiles this same source.
extern const char r5_fullscreen_vs_hlsl[];

// One image's role in r5_pass_transfer: the layout, stage and access it is in
// when the transfer starts and the ones it has to be handed back in. Mip 0 of
// a single-layer colour image.
struct r5_transfer_side
{
	VkImage image;
	u32 w, h;
	VkImageLayout layout_before, layout_after;
	VkPipelineStageFlags2 stage_before, stage_after;
	VkAccessFlags2 access_before, access_after;
};

// Barrier, copy or blit, barrier (vk_barrier::Record; synchronization2 is required
// at device creation, so there is no v1 path). The caller MUST close its rendering
// scope first: layout transitions cannot happen inside an open scope. `use_copy`
// selects vkCmdCopyImage and is only valid when both images have identical format
// and extent (a raw texel copy is wrong across a channel-order change); otherwise
// a linear-filtered blit converts.
//
// When the destination's contents are preserved through the transition (a capture),
// `stage_before`/`access_before` are the producer of what the image currently holds:
// the transfer's write must still order after it even though the layout transition
// discards the data.
void r5_pass_transfer(VkCommandBuffer cmd, const r5_transfer_side& src, const r5_transfer_side& dst, bool use_copy);
