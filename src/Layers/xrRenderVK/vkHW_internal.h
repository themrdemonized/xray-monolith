// vkHW_internal.h: swapchain state and helpers that the translation units VK_HW and
// VK_FrameLoop are split across share. They are defined in vkSwapchain.cpp; the frame
// loop (vkFrameLoop.cpp) and device bring-up (vkDeviceInit.cpp) use them. Not part of
// VK_HW's interface (that is vkHW.h): include it only from those files.

#pragma once

#include "vkHW.h"

//	CreateSwapchain's record of what it negotiated. BeginFrame compares the vsync
//	snapshot against the live flag every frame and arms the ordinary swapchain-recreate
//	path on a change; the achieved present mode is kept beside it because the boolean
//	alone cannot tell a FIFO fallback from a genuine vsync-on choice.
extern bool s_swapchain_vsync_requested_at_create;
extern VkPresentModeKHR s_swapchain_present_mode_at_create;

const char* r5_present_mode_name(VkPresentModeKHR m);

//	VK_SUBOPTIMAL_KHR rebuild throttle. Single-threaded: only VK_FrameLoop::BeginFrame/
//	EndFrame touch this state, both on the render thread. s_acquire_suboptimal is the
//	acquire-time flag EndFrame reads back.
extern bool s_acquire_suboptimal;
bool r5_suboptimal_rebuild_due(const char* where);
void r5_suboptimal_clean_present();

//	A new device starts without its predecessor's suboptimal streak, window and backoff.
void r5_swapchain_backoff_reset();

//	Shared VkResult classification for the WSI call sites. r5_wsi_classify arms
//	surface_recreate_pending on VK_ERROR_SURFACE_LOST_KHR and terminates through
//	r5_wsi_fatal on device-lost / out-of-memory; it returns TRUE when `res` was one of
//	those (already logged, the caller propagates FALSE) and FALSE when the caller still
//	owns `res`. r5_wsi_fatal does not return.
bool r5_wsi_classify(LPCSTR call, VkResult res);
void r5_wsi_fatal(LPCSTR call, VkResult res);
