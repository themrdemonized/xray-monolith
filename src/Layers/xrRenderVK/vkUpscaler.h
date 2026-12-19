#pragma once
//	What a temporal upscaler needs for one frame, in Vulkan terms, and the adapters that can run one.
//	Vendor SDK types stay inside each adapter's .cpp; nothing here or above it includes a vendor header.

#include "vkHW.h"

struct VK_UpscaleImage
{
	VkImage image = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE; //	samples the whole image; for depth, its depth aspect only
	VkFormat format = VK_FORMAT_UNDEFINED;
	VkExtent2D extent = {}; //	size the image was created at
};

//	Image layouts are the caller's job. An adapter trusts the layouts named here and leaves every image
//	in the layout it found it.
struct VK_UpscaleFrame
{
	VkCommandBuffer cmd = VK_NULL_HANDLE; //	recording, outside any rendering scope

	VK_UpscaleImage color;  //	jittered scene colour. SHADER_READ_ONLY_OPTIMAL
	VK_UpscaleImage depth;  //	scene depth, 0 near to 1 far. SHADER_READ_ONLY_OPTIMAL
	VK_UpscaleImage motion; //	xy = (current - previous) position in UV units, y down, without jitter. SHADER_READ_ONLY_OPTIMAL
	VK_UpscaleImage output; //	created with STORAGE usage. GENERAL

	VkExtent2D render_size = {}; //	the frame inside color, depth and motion (their top-left corner)

	float jitter_x = 0.f; //	this frame's camera jitter in render pixels, x right and y down
	float jitter_y = 0.f;
	float frame_time_ms = 0.f;
	float near_z = 0.f;
	float far_z = 0.f;
	float fov_y = 0.f; //	radians

	bool hdr = false;   //	colour is unclamped FP16
	bool reset = false; //	history cannot be reused: first frame, camera cut
};

//	FidelityFX Super Resolution, loaded at run time from amd_fidelityfx_loader_vk.dll beside the exe.
//	Render thread only.

//	Loads the library on first call. False when it is missing or offers no upscaler for this device.
bool vk_fsr_available();

//	Records the upscale into f.cmd, creating or resizing the context first when the sizes or colour
//	encoding changed. False means f.output holds nothing usable and the caller must fill it.
//	The command buffer's compute pipeline and descriptor bindings are not restored.
bool vk_fsr_dispatch(const VK_UpscaleFrame& f);

//	Destroys the context and keeps the library loaded, waiting for the GPU first. For a target rebuild:
//	the next dispatch creates a context for the new sizes. Not while a command buffer is recording.
void vk_fsr_release_context();

//	Destroys the context and unloads the library, waiting for the GPU first. Safe to call when nothing
//	was loaded. Call it while the device is alive.
void vk_fsr_release();
