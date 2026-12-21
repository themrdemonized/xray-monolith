#pragma once
//	NVIDIA Streamline on Vulkan: DLSS Super Resolution, Reflex, and the PC Latency markers.
//	Streamline's own types stay inside vkStreamline.cpp.
//
//	Streamline is started only when sl.interposer.dll sits beside the exe and the system has an NVIDIA
//	GPU. Everywhere else each function below returns at once, reports "not available", and no Streamline
//	code runs. R4 starts Streamline on every vendor; R5 does not, so this path cannot disturb the others.
//
//	Streamline is used in its manual-hooking mode: R5 keeps the native Vulkan loader, adds the
//	extensions and features Streamline asks for to its own instance and device, and routes the swapchain
//	and present calls through WsiVK.
//
//	Order during device creation and teardown (render thread):
//	  vk_sl_startup()               before the VkInstance is created
//	  vk_sl_wanted_instance_extensions()
//	  vk_sl_adapter_chosen()        once the physical device is selected
//	  vk_sl_wanted_device_extensions(), vk_sl_wanted_features()
//	  vk_sl_device_created()        after vkCreateDevice and vkGetDeviceQueue
//	  vk_sl_shutdown()              before the VkDevice is destroyed

#include <string>

#include "vkHW.h"

struct VK_UpscaleFrame;

//	Directory of the exe with a trailing separator, for loading the vendor DLLs that sit beside it (Streamline,
//	FidelityFX). Empty when the path cannot be resolved or has no directory part. Handles paths longer than
//	MAX_PATH. Shared by both adapters so there is one copy of the lookup.
std::wstring vk_exe_directory();

//	The surface, swapchain, present and wait-idle calls the renderer makes. The surface calls are always the
//	native Vulkan functions. The others are native until Streamline is active, then its proxies, which must see
//	every swapchain and present call. Call these, never the vk* names directly.
struct VK_WsiCalls
{
	PFN_vkCreateWin32SurfaceKHR CreateWin32SurfaceKHR;
	PFN_vkDestroySurfaceKHR DestroySurfaceKHR;
	PFN_vkCreateSwapchainKHR CreateSwapchainKHR;
	PFN_vkDestroySwapchainKHR DestroySwapchainKHR;
	PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR;
	PFN_vkAcquireNextImageKHR AcquireNextImageKHR;
	PFN_vkQueuePresentKHR QueuePresentKHR;
	PFN_vkDeviceWaitIdle DeviceWaitIdle;
};
extern VK_WsiCalls WsiVK;

//	True when Streamline was started for this run. False costs one DLL probe and one GPU enumeration.
bool vk_sl_startup();
bool vk_sl_active();

//	Extension names Streamline asks for. The caller adds the ones the loader or device advertises and
//	skips names it already has. Empty when Streamline is not active. The device list never holds the timeline
//	semaphore or buffer device address extensions: the core 1.2 features in vk_sl_wanted_features cover them,
//	and VK_EXT_buffer_device_address next to the core feature is invalid.
const xr_vector<xr_string>& vk_sl_wanted_instance_extensions();
const xr_vector<xr_string>& vk_sl_wanted_device_extensions();

//	Sets the Vulkan 1.2 and 1.3 feature bits Streamline asks for in the caller's structs. The caller
//	clears any bit the device does not support before creating the device.
void vk_sl_wanted_features(VkPhysicalDeviceVulkan12Features& f12, VkPhysicalDeviceVulkan13Features& f13);

//	Asks Streamline which features this adapter supports. The wanted device lists are valid after it.
void vk_sl_adapter_chosen(VkPhysicalDevice physical_device);

//	What the instance and device were created with. Streamline works out from it which of its features
//	can run: its base layer, DLSS and Reflex each have their own needs, and one that lacks them does not
//	take the others down. Without the base layer's needs Streamline is not given the device at all.
struct VK_SlDeviceFacts
{
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	u32 graphics_queue_family = 0;
	u32 graphics_queue_index = 0;
	const xr_vector<const char*>* instance_extensions = nullptr; //	names passed to vkCreateInstance
	const xr_vector<const char*>* device_extensions = nullptr;   //	names passed to vkCreateDevice
	const VkPhysicalDeviceVulkan12Features* features12 = nullptr; //	as enabled, not as wanted
	const VkPhysicalDeviceVulkan13Features* features13 = nullptr;
};
void vk_sl_device_created(const VK_SlDeviceFacts& facts);

//	Restores the native calls in WsiVK and shuts Streamline down. Safe to call when it never started.
void vk_sl_shutdown();

//	DLSS Super Resolution.
//	The values are the ssfx_upscaler_resolution token ids, so the console's number converts by a cast.
enum class VK_DlssQuality : u32
{
	NativeAA = 0,
	Quality = 2,
	Balanced = 3,
	Performance = 4,
	UltraPerformance = 5,
};
struct VK_DlssOptions
{
	VK_DlssQuality quality = VK_DlssQuality::NativeAA;
	u32 preset = 0; //	ssfx_dlss_preset id, which is Streamline's preset number
	VkExtent2D output_size = {};
	bool hdr = false;
};
bool vk_dlss_available();
bool vk_dlss_set_options(const VK_DlssOptions& options);
//	Same contract as vk_fsr_dispatch (vkUpscaler.h).
bool vk_dlss_dispatch(const VK_UpscaleFrame& f);
//	Frees what DLSS holds for the viewport, so the next dispatch starts from new options and no history.
//	Call with the GPU idle and no command buffer recording. Safe when DLSS holds nothing.
void vk_dlss_release_resources();

//	Reflex. The values are the ssfx_reflex token ids.
enum class VK_ReflexMode : u32
{
	Off = 0,
	On = 1,
	Boost = 2,
};
bool vk_reflex_available();
bool vk_reflex_set_mode(VK_ReflexMode mode);

//	Latency markers, called from the threads the engine marks them on (xrEngine/device.cpp does the same
//	for R4). All are no-ops unless Streamline is active.
void vk_sl_frame_begin();                    //	once per engine frame: takes the frame token the calls below use
void vk_sl_sleep();                          //	Reflex's sleep, before the simulation starts
void vk_sl_marker(u32 pcl_marker);           //	numeric value of Streamline's PCLMarker, the type the engine already passes
bool vk_sl_is_ping_message(u32 window_message); //	the window message that asks for a latency ping
