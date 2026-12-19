// Embedded-pass helpers shared by r5_rendertarget*.cpp and r5_output_grade.cpp.
// Each compiles its own shader object from this source and keeps its own
// state; only the identical text and the one-line barrier wrapper live here.

#pragma once

// HLSL for the SV_VertexID fullscreen triangle: no vertex buffer bound, one
// float4 position and one float2 uv out. Every embedded fullscreen pass
// compiles this same source.
extern const char r5_fullscreen_vs_hlsl[];

// Synchronization2 image barrier, the same shape vkRenderTarget.cpp uses. The
// device is created with the feature required, not probed (vkHW.cpp:VK_HW::
// CreateDevice refuses a device without it), so there is no v1 fallback path.
void r5_pass_barrier(VkCommandBuffer cmd, const VkImageMemoryBarrier2* b, u32 count);
