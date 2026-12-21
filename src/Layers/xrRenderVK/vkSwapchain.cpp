// vkSwapchain.cpp - VK_HW's presentation surface and swapchain: surface-format and present-mode selection,
// WSI result classification, the SUBOPTIMAL rebuild throttle, surface recreation and swapchain create / rebuild /
// destroy. The helpers the frame loop shares are declared in vkHW_internal.h.

#include "stdafx.h"
#include "vkHW.h"
#include "vkHW_internal.h"
#include "vkPipeline.h" // PipelineManagerVK.PurgeModule on module destroy
#include "vkConstantTable.h" // RemapGraphicsSets on the way into vkCreateShaderModule
#include "vkBarrier.h"
#include "vkGpuPhaseTimer.h"
#include "vkGpuProfiler.h"
#include "vkInterfaceFill.h" // VS->PS interface scan at module creation, zero-fill at pipeline build
#include "vkShaderCache.h" // include resolution and atomic writes for the FXC signature cache
#include "vkRenderTarget.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkTexture.h"
#include "vkLog.h"
#include "vkStreamline.h"
#include "vkDraw.h"
#include "vkFeatureBits.h"
#include "vkHash.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/xrRender_console.h" // ps_r4_hdr10_on
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

//	HDR10 surface-format negotiation, R5's counterpart of R4's hdr10 branch. R4 negotiates one HDR pair
//	(DXGI_FORMAT_R10G10B10A2_UNORM + RGB_FULL_G2084_NONE_P2020, checked with CheckColorSpaceSupport) and falls
//	back to its SDR pair. Vulkan has no "is this pair supported" query for a chosen format; the only interface
//	is enumerating every offered (format, colorSpace) pair via vkGetPhysicalDeviceSurfaceFormatsKHR, so the
//	preference is an ordered list:
//
//	1. VK_FORMAT_A2B10G10R10_UNORM_PACK32 + VK_COLOR_SPACE_HDR10_ST2084_EXT: the signal R4 sends (10-bit RGB,
//	PQ transfer; Rec.2020 primaries implied). There is deliberately no scRGB (R16G16B16A16_SFLOAT +
//	EXTENDED_SRGB_LINEAR) second choice: the output shaders emit PQ Rec.2020, which an extended-linear surface
//	would misinterpret.
//	2. VK_FORMAT_B8G8R8A8_UNORM, then VK_FORMAT_R8G8B8A8_UNORM, both + VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: the
//	SDR pick (R4's RGB_FULL_G22_NONE_P709 fallback), used whenever want_hdr is FALSE or the HDR pair is not
//	offered. See r5_select_swapchain_format.
//
//	formats[0] is the last resort if neither SDR pair is offered (the list is never empty once format_count > 0,
//	which CreateSwapchain checks first), but nothing verifies it is 8-bit SDR. r5_format_is_wide flags the class
//	that would break the SDR path's "never present un-tonemapped HDR-shaped values" invariant (any
//	10-bit-or-wider integer or floating-point colour format); CreateSwapchain logs a distinct warning when it fires.
static BOOL r5_format_is_wide(VkFormat format)
{
	switch (format)
	{
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
	case VK_FORMAT_R16G16B16A16_UNORM:
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R32G32B32A32_SFLOAT:
		return TRUE;
	default:
		return FALSE;
	}
}

static VkSurfaceFormatKHR r5_select_swapchain_format(
	const xr_vector<VkSurfaceFormatKHR>& formats, BOOL want_hdr, BOOL* out_is_hdr, BOOL* out_risky_fallback)
{
	*out_is_hdr = FALSE;
	*out_risky_fallback = FALSE;
	if (want_hdr)
	{
		for (const VkSurfaceFormatKHR& f : formats)
			if (VK_FORMAT_A2B10G10R10_UNORM_PACK32 == f.format &&
				VK_COLOR_SPACE_HDR10_ST2084_EXT == f.colorSpace)
			{
				*out_is_hdr = TRUE;
				return f;
			}
	}

	//	SDR fallback ordering, both pairs matching R4 and both paired with SRGB_NONLINEAR, Vulkan's only
	//	guaranteed SDR space, which the ICD hands the DWM as DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, the space R4
	//	selects for SDR. The present path therefore decodes gamma 2.2 in both backends; the sRGB toe near black
	//	never reaches the DWM.
	//	1. VK_FORMAT_B8G8R8A8_UNORM - R4's DXGI_FORMAT_R8G8B8A8_UNORM backbuffer with swapped channel order and
	//	   identical 8-bit UNORM precision. The pick whenever offered.
	//	2. VK_FORMAT_R8G8B8A8_UNORM - R4's literal channel order. Some surfaces/compositors offer only this pair;
	//	   trying it before formats[0] keeps the pick 8-bit SDR UNORM.
	static constexpr VkFormat k_sdr_formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
	for (VkFormat want : k_sdr_formats)
		for (const VkSurfaceFormatKHR& f : formats)
			if (want == f.format && VK_COLOR_SPACE_SRGB_NONLINEAR_KHR == f.colorSpace)
				return f;

	//	3. Neither known-SDR UNORM pair was offered. formats[0] is the last resort, flagged via out_risky_fallback
	//	   when it is 10-bit-or-wider or floating point so CreateSwapchain logs a warning.
	*out_risky_fallback = r5_format_is_wide(formats[0].format);
	return formats[0];
}

//	rs_v_sync is live-settable but CreateSwapchain is the only site that reads it, so BeginFrame compares this
//	snapshot against the live flag every frame and arms the ordinary swapchain-recreate path on a change (a
//	console toggle takes effect on the next frame, no vid_restart). The achieved VkPresentModeKHR is recorded
//	alongside, since the boolean alone cannot tell a FIFO fallback (no MAILBOX/IMMEDIATE offered) from a genuine
//	vsync-on choice.
bool s_swapchain_vsync_requested_at_create = false;
VkPresentModeKHR s_swapchain_present_mode_at_create = VK_PRESENT_MODE_FIFO_KHR;

const char* r5_present_mode_name(VkPresentModeKHR m)
{
	switch (m)
	{
	case VK_PRESENT_MODE_IMMEDIATE_KHR: return "IMMEDIATE";
	case VK_PRESENT_MODE_MAILBOX_KHR: return "MAILBOX";
	case VK_PRESENT_MODE_FIFO_KHR: return "FIFO";
	case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "FIFO_RELAXED";
	default: return "other";
	}
}

//	VK_SUBOPTIMAL_KHR (acquire or present): the swapchain still presents but no longer matches the surface
//	exactly (a DPI/size change racing the OUT_OF_DATE that usually follows). It is rebuilt, but a driver that
//	keeps reporting SUBOPTIMAL for a swapchain it just built (a surface whose currentExtent/transform can never
//	be matched) must not turn into one full device-idle recreate per frame. So: at most one suboptimal-driven
//	rebuild per backoff window (1 s, doubling to 16 s), and none after k_suboptimal_max_consecutive rebuilds in
//	a row without a clean present between. A clean present (SUCCESS, no suboptimal at acquire) resets both.
//	Single-threaded: only VK_FrameLoop::BeginFrame/EndFrame touch this state, both on the render thread.
static constexpr u32 k_suboptimal_max_consecutive = 4;
bool s_acquire_suboptimal = false;
static u32 s_suboptimal_consecutive = 0;
static ULONGLONG s_suboptimal_next_ms = 0;
static ULONGLONG s_suboptimal_backoff_ms = 1000;

bool r5_suboptimal_rebuild_due(const char* where)
{
	if (s_suboptimal_consecutive >= k_suboptimal_max_consecutive)
	{
		if (k_suboptimal_max_consecutive == s_suboptimal_consecutive)
		{
			++s_suboptimal_consecutive; // log the give-up exactly once per streak
			RendererLog(ELogCategory::Presentation, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: swapchain keeps reporting SUBOPTIMAL_KHR (%s) right after %u rebuilds - "
				"suboptimal-driven rebuilds suppressed until a clean present; OUT_OF_DATE still rebuilds",
				where, k_suboptimal_max_consecutive);
		}
		return false;
	}
	const ULONGLONG now = GetTickCount64();
	if (now < s_suboptimal_next_ms)
		return false;
	s_suboptimal_next_ms = now + s_suboptimal_backoff_ms;
	s_suboptimal_backoff_ms = (s_suboptimal_backoff_ms < 16000) ? s_suboptimal_backoff_ms * 2 : 16000;
	++s_suboptimal_consecutive;
	RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: SUBOPTIMAL_KHR at %s, swapchain rebuild pending (%u/%u)",
		where, s_suboptimal_consecutive, k_suboptimal_max_consecutive);
	return true;
}

void r5_suboptimal_clean_present()
{
	s_suboptimal_consecutive = 0;
	s_suboptimal_next_ms = 0;
	s_suboptimal_backoff_ms = 1000;
}

//	Device bring-up/teardown: the throttle's streak, window and doubled backoff belong to the swapchain that is
//	going away, and statics outlive the device. Without this a vid_restart or device re-create starts already
//	suppressed (or with a stale 16 s window) and never rebuilds on SUBOPTIMAL again.
void r5_swapchain_backoff_reset()
{
	r5_suboptimal_clean_present();
	s_acquire_suboptimal = false;
}

//	No recovery exists for a lost device or out-of-memory: recreating the swapchain or surface fixes neither,
//	and nothing here can rebuild a VkDevice. Terminates through the engine's fatal-exit primitive rather than
//	returning a failure the caller would retry forever.
void r5_wsi_fatal(LPCSTR call, VkResult res)
{
	//	Immediate mode first, so the records below are written on this thread and not left in the async queue of a
	//	process about to terminate (do_exit's own FlushLog is only a request).
	xrLogger::SetImmediateMode(true);
	//	A lost device is a GPU hang/TDR/driver reset, not a window-system fault; naming it so keeps a reader off
	//	the wrong component.
	const bool device_lost = VK_ERROR_DEVICE_LOST == res;
	RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"VK: %s reported %d%s - no recovery path for this result, terminating", call, int(res),
		device_lost ? " (VK_ERROR_DEVICE_LOST: Vulkan GPU device lost / TDR)" : "");
	//	The process is still healthy, so the driver may be asked: completed timeline value, NV checkpoint
	//	readback, then the validation census.
	r5_log_gpu_state(call, true);
	if (device_lost)
		HWVK.ReportDeviceFault();
	HWVK.ReportBreadcrumbs(true);
	r5_report_validation(TRUE);
	xrLogger::FlushLog();
	if (device_lost)
		Debug.do_exit(make_string("Vulkan GPU device lost / TDR (%s, VkResult %d).\n"
			"The graphics driver reset or the GPU hung; no recovery is possible.\n"
			"Check your log file for additional information.", call, int(res)));
	Debug.do_exit(make_string("Vulkan WSI failure with no recovery path (%s, VkResult %d).\n"
		"Check your log file for additional information.", call, int(res)));
}

//	Shared VkResult classification for this file's WSI call sites. Arms surface_recreate_pending on
//	VK_ERROR_SURFACE_LOST_KHR; terminates via r5_wsi_fatal on device-lost/out-of-memory. Returns TRUE when `res`
//	was one of those (already logged; the caller propagates FALSE); FALSE means the caller still owns `res`
//	(success, VK_INCOMPLETE, or an unclassified error).
bool r5_wsi_classify(LPCSTR call, VkResult res)
{
	if (VK_ERROR_SURFACE_LOST_KHR == res)
	{
		HWVK.surface_lost.fetch_add(1, std::memory_order_relaxed);
		HWVK.surface_recreate_pending = TRUE;
		RendererLog(ELogCategory::Presentation, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: %s reported VK_ERROR_SURFACE_LOST_KHR, surface+swapchain recreate pending", call);
		return true;
	}
	if (VK_ERROR_DEVICE_LOST == res || VK_ERROR_OUT_OF_HOST_MEMORY == res || VK_ERROR_OUT_OF_DEVICE_MEMORY == res)
	{
		if (VK_ERROR_DEVICE_LOST == res)
			HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
		r5_wsi_fatal(call, res); // does not return
		return true; // unreachable safety net
	}
	return false;
}

//	WSI surface-loss recovery (see the declaration in vkHW.h). Only the surface and swapchain are believed
//	lost; instance, physical device and logical device are untouched.
BOOL VK_HW::RecreateSurface(HWND hwnd)
{
	//	A swapchain outliving its surface is invalid Vulkan usage, so it is dropped first: the teardown
	//	CreateSwapchain's resize path performs on its old swapchain, unconditional here since the surface is gone.
	DestroySwapchain();
	if (VK_NULL_HANDLE != surface)
	{
		WsiVK.DestroySurfaceKHR(instance, surface, nullptr);
		surface = VK_NULL_HANDLE;
	}

	//	The surface bring-up CreateDevice performs at startup, repeated mid-session. Built into a local handle
	//	first: a failed vkCreateWin32SurfaceKHR does not guarantee its output parameter is left untouched, so
	//	`surface` is assigned only from a call that succeeded.
	VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
	sci.hinstance = GetModuleHandle(nullptr);
	sci.hwnd = hwnd;
	VkSurfaceKHR recreated = VK_NULL_HANDLE;
	const VkResult create_res = WsiVK.CreateWin32SurfaceKHR(instance, &sci, nullptr, &recreated);
	if (VK_SUCCESS != create_res)
	{
		if (r5_wsi_classify("vkCreateWin32SurfaceKHR (surface recovery)", create_res))
			return FALSE;
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkCreateWin32SurfaceKHR failed recreating a lost surface (%d)", create_res);
		return FALSE;
	}

	//	The present-capable queue family was validated against the original surface at startup
	//	(SelectQueueFamilies). A fresh VkSurfaceKHR on the same HWND/adapter is expected to present on that family,
	//	but re-checking avoids passing CreateSwapchain only to fail invisibly at the first vkQueuePresentKHR. The
	//	query's VkResult is checked before `present_supported` is trusted: a failed query leaves it undefined.
	VkBool32 present_supported = VK_FALSE;
	const VkResult support_res = vkGetPhysicalDeviceSurfaceSupportKHR(
		physical_device, queue_family_graphics, recreated, &present_supported);
	if (VK_SUCCESS != support_res)
	{
		WsiVK.DestroySurfaceKHR(instance, recreated, nullptr);
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceSupportKHR (surface recovery)", support_res))
			return FALSE;
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: present-support query on the recreated surface failed (%d)", support_res);
		return FALSE;
	}
	if (!present_supported)
	{
		WsiVK.DestroySurfaceKHR(instance, recreated, nullptr);
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: recreated surface no longer supports presentation on the selected queue family");
		return FALSE;
	}
	surface = recreated;
	return TRUE;
}

//	windowed(0)/borderless(1)/fullscreen(2), owned by xrEngine. Declared rather than included since xrEngine
//	links into the same binary as this renderer layer.
extern u32 g_screenmode;

//	g_screenmode as CreateSwapchain last saw it. RebuildSwapchainSameShape refuses the in-place path when it
//	differs: a window-mode change alters present-mode eligibility and the surface/window pairing, which is the
//	full bracket's business.
static u32 s_swapchain_screenmode_at_create = 0;

//	The first composite-alpha mode the surface offers, in preference order: OPAQUE first, the others only matter
//	to an alpha-blended window. 0 when the surface offers none (VUID-01280 requires one of them).
static VkCompositeAlphaFlagBitsKHR r5_pick_composite_alpha(VkCompositeAlphaFlagsKHR supported)
{
	static const VkCompositeAlphaFlagBitsKHR order[] = {
		VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
		VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
		VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
		VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
	};
	for (VkCompositeAlphaFlagBitsKHR mode : order)
		if (supported & mode)
			return mode;
	return VkCompositeAlphaFlagBitsKHR(0);
}

//	Swapchain image usage: COLOR_ATTACHMENT for the frame, TRANSFER_DST for the clear/blit paths, and
//	TRANSFER_SRC because CRender::RenderToTarget captures the finished backbuffer into a $user$ target (the 3D
//	PDA screen), R4's CopyResource-from-GetBuffer(0): a transfer read of this image.
static constexpr VkImageUsageFlags k_swapchain_image_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

//	Why a surface cannot back the swapchain this renderer needs. Shared by CreateSwapchain and
//	SwapchainRequestSupported so both refuse the same set.
enum class R5SwapchainRefusal { None, Usage, CompositeAlpha };

static R5SwapchainRefusal r5_swapchain_refusal(const VkSurfaceCapabilitiesKHR& caps)
{
	if (k_swapchain_image_usage & ~caps.supportedUsageFlags)
		return R5SwapchainRefusal::Usage;
	if (0 == r5_pick_composite_alpha(caps.supportedCompositeAlpha))
		return R5SwapchainRefusal::CompositeAlpha;
	return R5SwapchainRefusal::None;
}

static void r5_log_swapchain_refusal(R5SwapchainRefusal why, const VkSurfaceCapabilitiesKHR& caps)
{
	if (R5SwapchainRefusal::Usage == why)
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: surface image usage 0x%X lacks swapchain usage 0x%X - swapchain not created",
			u32(caps.supportedUsageFlags), u32(k_swapchain_image_usage));
	else if (R5SwapchainRefusal::CompositeAlpha == why)
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: surface offers no composite alpha mode - swapchain not created");
}

//	The extent a swapchain created now would get: the surface's own current extent, or the request clamped to
//	the surface's limits when the surface leaves the size to the swapchain (currentExtent -1). {0,0} is a window
//	with no pixels.
static VkExtent2D r5_surface_swapchain_extent(const VkSurfaceCapabilitiesKHR& caps, u32 width, u32 height)
{
	VkExtent2D extent = caps.currentExtent;
	if (extent.width == u32(-1))
	{
		extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
		extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
	}
	return extent;
}

BOOL VK_HW::SwapchainRequestSupported(BOOL log_reason) const
{
	//	A lost surface's handle is dead and a failed query is transient: neither says anything about support, so
	//	the verdict is left to the full rebuild, which recreates the surface and classifies WSI errors.
	if (VK_NULL_HANDLE == surface || surface_recreate_pending)
		return TRUE;
	VkSurfaceCapabilitiesKHR caps;
	if (VK_SUCCESS != vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps))
		return TRUE;
	const R5SwapchainRefusal why = r5_swapchain_refusal(caps);
	if (R5SwapchainRefusal::None == why)
		return TRUE;
	if (log_reason)
		r5_log_swapchain_refusal(why, caps);
	return FALSE;
}

BOOL VK_HW::CreateSwapchain(u32 width, u32 height, BOOL relatch_hdr10_request)
{
	//	Async present: the old swapchain is retired below, and a present on it must not still be running.
	FrameLoopVK.WaitAsyncPresentIdle();
	VkSurfaceCapabilitiesKHR caps;
	const VkResult caps_res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps);
	if (VK_SUCCESS != caps_res)
	{
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", caps_res))
			return FALSE;
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed (%d)", caps_res);
		return FALSE;
	}

	// The swapchain size is whatever the surface reports, not what the caller asked for: a minimized window
	// reports currentExtent {0,0} while psCurrentVidMode is still a full resolution, so guarding on the requested
	// size lets vkCreateSwapchainKHR fail anyway.
	const VkExtent2D extent = r5_surface_swapchain_extent(caps, width, height);
	if (extent.width == 0 || extent.height == 0)
	{
		// window minimized or not yet shown; caller defers and retries
		return FALSE;
	}

	u32 format_count = 0;
	VkResult fmt_res = vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &format_count, nullptr);
	if (VK_SUCCESS != fmt_res && VK_INCOMPLETE != fmt_res)
	{
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceFormatsKHR (count)", fmt_res))
			return FALSE;
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkGetPhysicalDeviceSurfaceFormatsKHR (count) failed (%d)", fmt_res);
		return FALSE;
	}
	if (0 == format_count)
	{
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: surface reports no formats");
		return FALSE;
	}
	xr_vector<VkSurfaceFormatKHR> formats(format_count);
	fmt_res = vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &format_count, formats.data());
	//	VK_INCOMPLETE means the surface offered fewer formats than the count queried above (legal: the set can
	//	shrink between the calls) and is not a loss condition. The call rewrites format_count to the number written,
	//	so `formats` is resized to match; r5_select_swapchain_format must never iterate a stale tail entry.
	if (VK_SUCCESS != fmt_res && VK_INCOMPLETE != fmt_res)
	{
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceFormatsKHR (data)", fmt_res))
			return FALSE;
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkGetPhysicalDeviceSurfaceFormatsKHR (data) failed (%d)", fmt_res);
		return FALSE;
	}
	formats.resize(format_count);
	if (formats.empty())
	{
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: surface reports no formats after VK_INCOMPLETE shrink");
		return FALSE;
	}

	//	Report every offered pair once per (re)creation (init/resize only, never per frame): the answer to "does
	//	this driver offer anything beyond SRGB_NONLINEAR" (e.g. PASS_THROUGH via VK_EXT_swapchain_colorspace).
	for (u32 i = 0; i < format_count; ++i)
		RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: surface format %u: format %d, color space %d", i, formats[i].format, formats[i].colorSpace);

	//	The HDR10 request is ps_r4_hdr10_on, re-read only on a full rebuild (relatch_hdr10_request): that path also
	//	recreates the render targets that read the same cvar, so swapchain and targets agree. The in-place rebuild
	//	keeps the targets, so it keeps the request.
	if (relatch_hdr10_request)
		hdr10_requested = !!ps_r4_hdr10_on && !hdr10_suppressed;
	const BOOL want_hdr = hdr10_requested && ext_swapchain_colorspace;
	BOOL is_hdr = FALSE, risky_fallback = FALSE;
	VkSurfaceFormatKHR chosen = r5_select_swapchain_format(formats, want_hdr, &is_hdr, &risky_fallback);
	RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK: HDR10 negotiation: %s (requested %d, colorspace ext %d) -> format %d, color space %d",
	    is_hdr ? "HDR10 selected" : (want_hdr ? "unsupported, SDR fallback" : "disabled, SDR"),
	    hdr10_requested, ext_swapchain_colorspace, chosen.format, chosen.colorSpace);
	//	Neither known-SDR UNORM pair (B8G8R8A8/R8G8B8A8 + SRGB_NONLINEAR) was offered, so the pick is an
	//	unverified formats[0] that is 10-bit-or-wider or floating point: the one shape that could present
	//	un-tonemapped values as SDR. Not expected on a desktop driver; if it fires, report the GPU/driver.
	if (risky_fallback)
		RendererLog(ELogCategory::Presentation, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: swapchain format %d has no known-SDR match on this surface - "
		    "falling through to an unverified wide/float format, present may be wrong",
		    chosen.format);

	u32 image_count = caps.minImageCount + 1;
	if (caps.maxImageCount && image_count > caps.maxImageCount)
		image_count = caps.maxImageCount;

	VkSwapchainKHR old = swapchain;

	VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
	ci.surface = surface;
	ci.minImageCount = image_count;
	ci.imageFormat = chosen.format;
	ci.imageColorSpace = chosen.colorSpace;
	ci.imageExtent = extent;
	ci.imageArrayLayers = 1;
	ci.imageUsage = k_swapchain_image_usage;
	//	A usage the surface does not support fails vkCreateSwapchainKHR (VUID-VkSwapchainCreateInfoKHR-imageUsage-01274),
	//	and so does a missing composite alpha mode, in both cases only after the old chain has been retired. Refused
	//	here instead, before anything is retired; SwapchainRequestSupported lets a caller ask before its teardown.
	const R5SwapchainRefusal refusal = r5_swapchain_refusal(caps);
	if (R5SwapchainRefusal::None != refusal)
	{
		r5_log_swapchain_refusal(refusal, caps);
		return FALSE;
	}
	ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ci.preTransform = caps.currentTransform;
	ci.compositeAlpha = r5_pick_composite_alpha(caps.supportedCompositeAlpha);
	//	Honour rs_v_sync as the D3D path does (it picks IMMEDIATE when the flag is clear). FIFO is the only mode
	//	guaranteed to exist, so it is the fallback, but it caps the frame rate at the refresh interval regardless of
	//	the console, so a frame-rate measurement on FIFO measures the cap.
	ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	if (!psDeviceFlags.test(rsVSync))
	{
		u32 mode_count = 0;
		VkResult mode_res = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &mode_count, nullptr);
		if (VK_SUCCESS != mode_res && VK_INCOMPLETE != mode_res)
		{
			if (r5_wsi_classify("vkGetPhysicalDeviceSurfacePresentModesKHR (count)", mode_res))
				return FALSE;
			RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: vkGetPhysicalDeviceSurfacePresentModesKHR (count) failed (%d)", mode_res);
			return FALSE;
		}
		xr_vector<VkPresentModeKHR> modes(mode_count);
		mode_res = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &mode_count, modes.data());
		if (VK_SUCCESS != mode_res && VK_INCOMPLETE != mode_res)
		{
			if (r5_wsi_classify("vkGetPhysicalDeviceSurfacePresentModesKHR (data)", mode_res))
				return FALSE;
			RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: vkGetPhysicalDeviceSurfacePresentModesKHR (data) failed (%d)", mode_res);
			return FALSE;
		}
		//	VK_INCOMPLETE rewrites mode_count to the number written, as in the format enumeration above; resized so
		//	the finds below never look past the real data.
		modes.resize(mode_count);

		//	Vsync off means IMMEDIATE only when the surface offers it and the DXGI factory reports
		//	DXGI_FEATURE_PRESENT_ALLOW_TEARING (r5_query_present_allow_tearing in vkDeviceInit.cpp, which explains why a
		//	DXGI factory is consulted from a Vulkan renderer), in every window mode: R4's own gate. IMMEDIATE being
		//	offered only means the ICD can present without waiting for vblank; this swapchain is a window the compositor
		//	may still compose, and fullscreen here is a display-mode switch on that window, not an exclusive flip chain
		//	that tears natively.
		const bool tearing_eligible =
			(modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR)) &&
			supports_present_allow_tearing;
		if (tearing_eligible)
			ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
		else if (modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR))
			//	IMMEDIATE (tearing) must never be selected outside the eligible branch above, not even as a last
			//	resort: an exclusive-fullscreen session, or a vsync-off session without factory-proven tearing support,
			//	would tear where R4 never would. MAILBOX unavailable falls through to the FIFO default.
			ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
		if (VK_PRESENT_MODE_FIFO_KHR == ci.presentMode)
			RendererLog(ELogCategory::Presentation, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: vsync off requested but resolved to FIFO (present_allow_tearing %s, "
				"immediate offered %s, mailbox offered %s)",
				supports_present_allow_tearing ? "yes" : "no",
				(modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR)) ? "yes" : "no",
				(modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR)) ? "yes" : "no");
	}
	RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK: present mode %s (%u) (vsync %s, screenmode %u)", r5_present_mode_name(ci.presentMode), u32(ci.presentMode),
	    psDeviceFlags.test(rsVSync) ? "on" : "off", g_screenmode);
	ci.clipped = VK_TRUE;
	ci.oldSwapchain = old;

	VkResult res = WsiVK.CreateSwapchainKHR(device, &ci, nullptr, &swapchain);
	//	The old swapchain (if any) is retired by this call whatever it returned, so the negotiated flag, which
	//	describes the old one, stops being true here and not only on failure: an in-place rebuild
	//	(RebuildSwapchainSameShape) enters with it TRUE, and a later zero-image or image-view failure would leave
	//	hdr10_active() answering for a half-built chain. Nothing in CreateSwapchain or RebuildSwapchainSameShape
	//	reads the old value; the latch on success is at the end.
	hdr10_negotiated = FALSE;
	if (VK_NULL_HANDLE != old)
	{
		for (VkImageView v : swapchain_views)
			vkDestroyImageView(device, v, nullptr);
		swapchain_views.clear();
		WsiVK.DestroySwapchainKHR(device, old, nullptr);
	}
	//	One reclaim-and-retry on device-memory exhaustion before it becomes fatal. Every caller reaches here with
	//	workers stopped and the frame loop torn down or idle, so no demotion can run (those are worker-built and
	//	published by the render tick); what can be freed is VRAM held by retired textures/targets/buffers whose
	//	release the idle wait just made legal, the same three force-collects the full reset bracket runs. The failed
	//	call already retired `old` (destroyed above), so the retry names no old swapchain.
	if (VK_ERROR_OUT_OF_DEVICE_MEMORY == res)
	{
		swapchain = VK_NULL_HANDLE;
		ci.oldSwapchain = VK_NULL_HANDLE;
		RendererLog(ELogCategory::Presentation, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: vkCreateSwapchainKHR ran out of device memory - reclaiming retired resources and retrying once");
		const VkResult idle_res = WaitIdle("swapchain OOM retry");
		if (VK_SUCCESS != idle_res)
		{
			//	A lost device is not a memory shortage: report it as lost, not as OOM.
			if (VK_ERROR_DEVICE_LOST == idle_res)
				res = idle_res;
		}
		else
		{
			CollectStaticBuffers(TRUE);
			TexturesVK.CollectGarbage(TRUE);
			RenderTargetsVK.CollectGarbage(TRUE);
			res = WsiVK.CreateSwapchainKHR(device, &ci, nullptr, &swapchain);
			RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK: swapchain retry after reclaim %s (%d)", VK_SUCCESS == res ? "succeeded" : "failed", int(res));
		}
	}
	if (VK_SUCCESS != res)
	{
		if (!r5_wsi_classify("vkCreateSwapchainKHR", res))
			RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: vkCreateSwapchainKHR failed (%d)", res);
		swapchain = VK_NULL_HANDLE;
		// The old swapchain is gone, so its images are dead handles; leaving them would let VK_FrameLoop::Create size
		// render_done from a stale count and BeginFrame acquire on VK_NULL_HANDLE.
		swapchain_images.clear();
		swapchain_views.clear();
		swapchain_extent = VkExtent2D{0, 0};
		return FALSE;
	}
	swapchain_format = chosen.format;
	swapchain_color_space = chosen.colorSpace;
	swapchain_extent = extent;
	//	Snapshot only once creation succeeded: a failed vkCreateSwapchainKHR leaves no live swapchain to compare
	//	against.
	s_swapchain_vsync_requested_at_create = !!psDeviceFlags.test(rsVSync);
	s_swapchain_present_mode_at_create = ci.presentMode;
	s_swapchain_screenmode_at_create = g_screenmode;

	//	A failure after vkCreateSwapchainKHR leaves a chain that is neither the old one nor a usable new one: drop
	//	all of it, so the caller sees no swapchain and an extent no in-place rebuild can match. hdr10_negotiated is
	//	already FALSE here.
	auto discard_chain = [this]() {
		DestroySwapchain();
		swapchain_extent = VkExtent2D{0, 0};
		return FALSE;
	};

	//	Complete enumeration required, unlike the surface-format query above: VK_INCOMPLETE here means the
	//	swapchain owns more images than this array holds, and a short swapchain_images/swapchain_views pair is not
	//	a harmless subset the way a shrunk format list is: vkAcquireNextImageKHR (VK_FrameLoop::BeginFrame) can
	//	return any index up to the real image count. Requery until VK_SUCCESS; no surface-recreate classification
	//	(the call takes no VkSurfaceKHR and cannot return VK_ERROR_SURFACE_LOST_KHR), so a failure goes straight to
	//	the terminal path.
	u32 count = 0;
	VkResult img_res;
	do
	{
		img_res = WsiVK.GetSwapchainImagesKHR(device, swapchain, &count, nullptr);
		if (VK_SUCCESS != img_res)
			break;
		swapchain_images.resize(count);
		img_res = WsiVK.GetSwapchainImagesKHR(device, swapchain, &count, swapchain_images.data());
	} while (VK_INCOMPLETE == img_res);
	if (VK_SUCCESS != img_res)
	{
		r5_wsi_fatal("vkGetSwapchainImagesKHR", img_res); // does not return
		return FALSE; // unreachable safety net
	}
	if (0 == count)
	{
		RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: swapchain reports zero images");
		return discard_chain();
	}
	swapchain_images.resize(count);

	swapchain_views.resize(count);
	for (u32 i = 0; i < count; ++i)
	{
		VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		vci.image = swapchain_images[i];
		vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		vci.format = swapchain_format;
		vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		VkImageView view = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateImageView(device, &vci, nullptr, &view))
		{
			RendererLog(ELogCategory::Presentation, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: swapchain image view %u creation failed", i);
			return discard_chain();
		}
		swapchain_views[i] = view;
		if (LabelsActive())
		{
			string64 sc_name;
			xr_sprintf(sc_name, sizeof(sc_name), "swapchain image %u", i);
			SetObjectName(VK_OBJECT_TYPE_IMAGE, u64(uintptr_t(swapchain_images[i])), sc_name);
			SetObjectName(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(swapchain_views[i])), sc_name);
		}
	}
	//	Latched only once the swapchain, its images and every view exist; it was cleared right after
	//	vkCreateSwapchainKHR, so every failure return above leaves it FALSE and hdr10_active() never answers for a
	//	half-built chain.
	hdr10_negotiated = is_hdr;

	RendererLog(ELogCategory::Presentation, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK: swapchain %ux%u, %u images, format %d, color space %d",
	    extent.width, extent.height, count, swapchain_format, chosen.colorSpace);
#if XR_PROFILER_ENABLED
	{
		char text[96];
		xr_sprintf(text, "VK: swapchain %ux%u, %u images", extent.width, extent.height, u32(count));
		PROF_MSG_C(text, 0x00FFFF);
	}
#endif

	//	Capability decisions, not raw support: what this session actually ended up using on this device. The
	//	leading run is the four decisions the DX11 renderer also makes; R5's own choices follow behind a named tail.
	//	vram_mb is the largest DEVICE_LOCAL heap, the quantity DXGI reports as DedicatedVideoMemory. Resolved
	//	inline: memory properties are fixed for the device's life and this runs once per swapchain build.
	VkPhysicalDeviceMemoryProperties mem_props{};
	vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
	VkDeviceSize vram = 0;
	for (u32 h = 0; h < mem_props.memoryHeapCount; ++h)
		if ((mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
			mem_props.memoryHeaps[h].size > vram)
			vram = mem_props.memoryHeaps[h].size;

	RendererLog(ELogCategory::Control, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK caps: vram_mb %u | hdr requested %s granted %s | vsync %s | tearing %s"
	    " | vk swapchain_format %d color_space %d present_mode %u images %u",
	    u32(vram >> 20),
	    want_hdr ? "yes" : "no",
	    is_hdr ? "yes" : "no",
	    psDeviceFlags.test(rsVSync) ? "on" : "off",
	    //	IMMEDIATE presents without waiting for vblank, the question R4's DXGI_PRESENT_ALLOW_TEARING answers. MAILBOX
	    //	is uncapped but never tears, so it reports as unavailable.
	    (VK_PRESENT_MODE_IMMEDIATE_KHR == ci.presentMode) ? "allowed" : "unavailable",
	    swapchain_format, chosen.colorSpace, u32(ci.presentMode), count);
	return TRUE;
}

//	Swapchain-only rebuild (rs_v_sync toggle, VK_SUBOPTIMAL_KHR with the same extent): replaces just the
//	VkSwapchainKHR and its image views via the oldSwapchain handoff CreateSwapchain always does, and reports
//	whether the new swapchain has the same extent, image format, colour space and image count as the old one
//	(image usage is a CreateSwapchain constant). TRUE means everything built on the old shape (render targets,
//	pipelines keyed on the attachment format, the output-grade/screenshot scratch targets, the timeline) is still
//	valid. FALSE means the caller must run the full reset bracket, which recreates the swapchain again from
//	whatever state this left: not attempted (no live swapchain, surface recovery pending, window mode changed,
//	the surface's extent already differs so a new swapchain would be discarded at once), CreateSwapchain failed,
//	or the format, colour space or image count differs.
//	CreateSwapchain destroys the old swapchain and its views immediately, so the caller must already have drained
//	every queue user and waited device idle with no frame open, the state
//	CRenderDeviceRenderR5::RecreateSwapchainBracket holds after its own idle wait.
BOOL VK_HW::RebuildSwapchainSameShape(u32 width, u32 height)
{
	if (VK_NULL_HANDLE == swapchain || swapchain_images.empty() || surface_recreate_pending ||
	    g_screenmode != s_swapchain_screenmode_at_create)
		return FALSE;
	const VkExtent2D old_extent = swapchain_extent;
	//	The extent is the one thing known before creating anything: when the surface already asks for another size,
	//	the full bracket replaces this swapchain anyway, so building one here would only be destroyed again.
	VkSurfaceCapabilitiesKHR caps;
	if (VK_SUCCESS == vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps))
	{
		const VkExtent2D next = r5_surface_swapchain_extent(caps, width, height);
		if (next.width != old_extent.width || next.height != old_extent.height)
			return FALSE;
	}
	const VkFormat old_format = swapchain_format;
	const VkColorSpaceKHR old_color_space = swapchain_color_space;
	const size_t old_count = swapchain_images.size();
	if (!CreateSwapchain(width, height, FALSE))
		return FALSE;
	return old_extent.width == swapchain_extent.width && old_extent.height == swapchain_extent.height &&
		old_format == swapchain_format && old_color_space == swapchain_color_space &&
		old_count == swapchain_images.size();
}

void VK_HW::DestroySwapchain()
{
	FrameLoopVK.WaitAsyncPresentIdle(); // async present: no present may run on the swapchain destroyed here
	for (VkImageView v : swapchain_views)
		vkDestroyImageView(device, v, nullptr);
	swapchain_views.clear();
	swapchain_images.clear();
	hdr10_negotiated = FALSE;
	if (VK_NULL_HANDLE != swapchain)
	{
		WsiVK.DestroySwapchainKHR(device, swapchain, nullptr);
		swapchain = VK_NULL_HANDLE;
	}
}
