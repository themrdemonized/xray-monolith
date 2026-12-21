// vkFormatTraits.h : depth/stencil facts about a VkFormat, in one place for xrRenderVK and
// xrRenderPC_R5.

#pragma once

// vkHW.h defines this before its own <vulkan/vulkan.h>; defining it here as well keeps the result
// the same whichever header a translation unit reaches first.
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

inline bool vk_format_has_stencil(VkFormat f)
{
	return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
		f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}

inline bool vk_format_has_depth(VkFormat f)
{
	return f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_X8_D24_UNORM_PACK32 ||
		f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
		f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}

// The aspects an image of this format carries; every non-depth/stencil format is colour.
inline VkImageAspectFlags vk_format_aspect(VkFormat f)
{
	VkImageAspectFlags aspect = 0;
	if (vk_format_has_depth(f))
		aspect |= VK_IMAGE_ASPECT_DEPTH_BIT;
	if (vk_format_has_stencil(f))
		aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
	return aspect ? aspect : VK_IMAGE_ASPECT_COLOR_BIT;
}
