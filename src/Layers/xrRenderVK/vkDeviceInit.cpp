// vkDeviceInit.cpp - VK_HW bring-up and teardown: the Vulkan loader check, validation callback,
// instance creation, physical-device and queue-family selection, CreateDevice (feature/extension
// negotiation, logical device, VMA allocator, upload pool, occlusion pool, fallback buffer) and
// DestroyDevice. The rest of VK_HW is in vkHW.cpp; the swapchain, shader-module and frame-loop code are
// in vkSwapchain.cpp, vkShaderModules.cpp and vkFrameLoop.cpp.
//
// Baseline is Vulkan 1.3 with dynamic rendering, synchronization2, timeline semaphores and push
// descriptors required, not probed: the rest of the layer has no fallback for any of them, so
// SelectPhysicalDevice rejects a device that lacks one instead of failing later and further away.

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
#include "../../xrEngine/renderdoc_integration.h" // renderdoc_initialize / renderdoc_api_live
//	DXGI_FEATURE_PRESENT_ALLOW_TEARING's type declarations only: the factory is created through a
//	dynamically loaded dxgi.dll, so this include adds no dxgi.lib link dependency.
#include <dxgi1_5.h>
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

static const char* r5_device_extensions[] =
{
	VK_KHR_SWAPCHAIN_EXTENSION_NAME,
	VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
};

//	Mutually exclusive census bucket of one validation callback invocation. The five buckets plus
//	device_lost (counted at the vkQueueSubmit2/vkQueuePresentKHR VkResult checks, not from a validation
//	message) make up the validation summary. Classification is by message-id prefix and text and must be
//	revisited if the layer's id naming changes. id/msg are copies, never the raw
//	VkDebugUtilsMessengerCallbackDataEXT pointers, which are valid only during the callback.
using R5ValidationKind = RenderDebug::ValidationCensus::Kind;

static R5ValidationKind r5_classify_validation(bool is_error, LPCSTR id, LPCSTR msg)
{
	const bool is_vuid_error = is_error && id && 0 == strncmp(id, "VUID-", 5);

	if (is_vuid_error && msg && (strstr(msg, "vkCreateGraphicsPipelines") || strstr(msg, "vkCreateComputePipelines")))
		return R5ValidationKind::Pipeline;
	if (is_vuid_error && msg && (strstr(msg, "vkCmdPushDescriptorSet") || strstr(msg, "Descriptor") || strstr(msg, "imageLayout")))
		return R5ValidationKind::Descriptor;
	if (is_vuid_error)
		return R5ValidationKind::Vuid;
	if ((id && 0 == strncmp(id, "SYNC-", 5)) || (msg && strstr(msg, "hazard detected")))
		return R5ValidationKind::Sync;
	return R5ValidationKind::Other;
}

//	Log category adjudication for a classified kind. VUID errors that name a specific subsystem get that
//	subsystem's category; everything else stays Validation, except a sync hazard, which is the one
//	WARNING-severity kind promoted to MainAndDedicated below, so it reports as Synchronization to say why
//	it was promoted.
static ELogCategory r5_validation_category(R5ValidationKind kind)
{
	switch (kind)
	{
	case R5ValidationKind::Pipeline:   return ELogCategory::Pipeline;
	case R5ValidationKind::Descriptor: return ELogCategory::Descriptor;
	case R5ValidationKind::Sync:       return ELogCategory::Synchronization;
	default:                           return ELogCategory::Validation;
	}
}

//	The creation-context window declared in vkHW.h. Per-thread: module compilation runs on loader threads
//	while the render thread builds pipelines, and the validation callback runs on the thread that made the
//	offending call, so the thread that opened the window reads it back. `what` is stored as a pointer and
//	must be a string literal (same contract as r5_note_hard_failure's argument): it is read from a
//	different stack frame. The counter is process-wide and interlocked so two threads creating at once
//	cannot mint the same number, which would join two unrelated objects in the log.
static thread_local u32 s_creation_context = 0;
static thread_local LPCSTR s_creation_what = nullptr;
static std::atomic<u32> s_creation_context_next{0};

u32 r5_creation_context_open(LPCSTR what)
{
	s_creation_context = s_creation_context_next.fetch_add(1, std::memory_order_relaxed) + 1;
	s_creation_what = what;
	return s_creation_context;
}

void r5_creation_context_close()
{
	s_creation_context = 0;
	s_creation_what = nullptr;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL r5_debug_callback(
	VkDebugUtilsMessageSeverityFlagBitsEXT severity,
	VkDebugUtilsMessageTypeFlagsEXT /*type*/,
	const VkDebugUtilsMessengerCallbackDataEXT* data,
	void* /*user*/)
{
	if (severity < VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT || !data)
		return VK_FALSE;

	//	1. Copy every callback-owned pointer first: VkDebugUtilsMessengerCallbackDataEXT and everything it
	//	points at is valid only for the duration of this call, and the loader may invoke it from any thread.
	char id_copy[96] = {};
	if (data->pMessageIdName)
		strncpy_s(id_copy, data->pMessageIdName, sizeof(id_copy) - 1);
	const xr_string msg_copy = data->pMessage ? data->pMessage : "";
	//	The reporting scope comes from the layer's own context, never from renderer state (stale for a
	//	creation-time message, meaningless outside a begun render scope). pCmdBufLabels is ordered
	//	oldest-first, so the last entry is the innermost open vkCmdBeginDebugUtilsLabelEXT region, the pass
	//	recording when the offending command was recorded; it is populated only when the layer can tie an
	//	object to a labelled command buffer, so an absent list is normal. No label with a creation window
	//	open (module and pipeline creation record nothing into a command buffer) means the message belongs
	//	to that create call, and the context number joins the row to the "VK module:"/"VK pipeline:"
	//	identity record with the same number. Neither available reads "n/a", so an unattributed row is not
	//	mistaken for an attributed row with an empty scope.
	char scope_copy[48] = {};
	if (data->cmdBufLabelCount && data->pCmdBufLabels &&
	    data->pCmdBufLabels[data->cmdBufLabelCount - 1].pLabelName)
		strncpy_s(scope_copy, data->pCmdBufLabels[data->cmdBufLabelCount - 1].pLabelName,
			sizeof(scope_copy) - 1);
	else if (s_creation_context)
		xr_sprintf(scope_copy, "create#%u %s", s_creation_context,
			s_creation_what ? s_creation_what : "?");
	else
		strncpy_s(scope_copy, "n/a", sizeof(scope_copy) - 1);
	const bool is_error = severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;

	//	2. Classify and count in the shared census, which carries true totals with duplicate_message_limit
	//	defeated, so only the first few copies of each (id, scope) print: an unthrottled warning class
	//	otherwise pays a RendererLog() per draw and writes a multi-hundred-megabyte log. Counting continues;
	//	only the printing stops. The census has its own spin lock and never logs, so no lock is held while
	//	step 4 logs.
	const R5ValidationKind kind = r5_classify_validation(is_error, id_copy[0] ? id_copy : nullptr,
		msg_copy.empty() ? nullptr : msg_copy.c_str());
	const u32 seen = RenderDebug::Census().Note(kind, id_copy, scope_copy, msg_copy.c_str());
	if (seen > RenderDebug::ValidationCensus::kCopyCap)
		return VK_FALSE; // still counted above, just not printed again

#if XR_PROFILER_ENABLED
	//	Only the copies the log prints, so a class that repeats every draw cannot flood Tracy's message log.
	if (xrProfiler::IsConnected())
	{
		char text[1024];
		_snprintf_s(text, sizeof(text), _TRUNCATE, "VK [%s] %s", scope_copy, msg_copy.c_str());
		PROF_MSG_C(text, is_error ? 0xFF4444 : 0xFFAA00);
	}
#endif

	//	3. ERROR is always MainAndDedicated. WARNING/performance defaults to DedicatedOnly unless it is a
	//	known synchronization hazard: a missed barrier can silently lose or corrupt a frame's contents
	//	with an otherwise clean validation log, so it is promoted too. No VUID-tagged bucket
	//	(Pipeline/Descriptor/Vuid) occurs at WARNING severity: r5_classify_validation requires is_error for
	//	all three. The warning arm also routes on VkLogSinkEnabled(), not the validation flag: a
	//	validation-only run has diagnostic records off and RendererLog drops a DedicatedOnly record then,
	//	so the high-volume warning classes would vanish from the only run that produces them. Errors and
	//	sync hazards stay MainAndDedicated unconditionally.
	const ERendererLogVisibility vis =
		(is_error || R5ValidationKind::Sync == kind) ? ERendererLogVisibility::MainAndDedicated
		: VkLogSinkEnabled()                         ? ERendererLogVisibility::DedicatedOnly
		                                             : ERendererLogVisibility::MainAndDedicated;
	const ELogSeverity log_sev = is_error ? ELogSeverity::Error : ELogSeverity::Warning;
	const ELogCategory cat = r5_validation_category(kind);

	//	4. Call RendererLog last. The scope rides on every printed line, not only the census: the few
	//	copies a class is allowed are the only ones a reader sees in full, and a message body does not name
	//	the pass that produced it.
	if (RenderDebug::ValidationCensus::kCopyCap == seen)
		RendererLog(cat, log_sev, vis,
			"VK: further '%s' reports in [%s] suppressed from the log, census keeps counting",
			id_copy[0] ? id_copy : "?", scope_copy);
	else
		RendererLog(cat, log_sev, vis, "VK: [%s] %s", scope_copy, msg_copy.c_str());
	return VK_FALSE;
}

void r5_report_validation(BOOL full_census)
{
	//	device_lost/surface_lost are bumped from the render thread's submit/present VkResult checks, not
	//	from the validation callback, so they are read here and only printed by the census.
	RenderDebug::Census().Report(full_census != FALSE, false,
		HWVK.device_lost.load(std::memory_order_relaxed), HWVK.surface_lost.load(std::memory_order_relaxed));
}

void r5_note_hard_failure(LPCSTR what)
{
#if XR_PROFILER_ENABLED
	//	A failure that repeats per draw would flood Tracy's message log: the first few are enough.
	const u32 prior_failures = HWVK.hard_failures.fetch_add(1, std::memory_order_relaxed);
	if (what && prior_failures < 8)
		PROF_MSG_C(what, 0xFF4444);
#else
	HWVK.hard_failures.fetch_add(1, std::memory_order_relaxed);
#endif
	LPCSTR expected = nullptr; // first failure wins; losers of the race keep the winner's text
	HWVK.hard_failure_first.compare_exchange_strong(expected, what, std::memory_order_release, std::memory_order_relaxed);
}

//	vulkan-1.dll is delay-loaded by the executable (xrEngine.vcxproj), so a machine without a Vulkan
//	loader would raise an unhandled delay-load exception at the first vk* call instead of reaching any
//	message. Probed with the plain search order the delay-load helper uses; the module handle is never
//	released, so the helper's own LoadLibrary resolves to the same mapped module. The loader must also be
//	1.3 or newer: the first 1.3 core export a 1.1/1.2 loader lacks (vkQueueSubmit2, vkCmdBeginRendering)
//	would raise the same exception. A loader older than 1.1 does not export vkEnumerateInstanceVersion,
//	which reads as 1.0. The verdict is latched: the first caller (VK_HW::test_hw) logs, later ones read it.
static bool r5_vulkan_loader_available()
{
	static const bool available = []() {
		if (const HMODULE loader = LoadLibraryA("vulkan-1.dll"))
		{
			u32 loader_version = VK_API_VERSION_1_0;
			if (const auto enumerate_version = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
			        GetProcAddress(loader, "vkEnumerateInstanceVersion")))
				enumerate_version(&loader_version);
			if (loader_version >= VK_API_VERSION_1_3)
				return true;
			RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: the Vulkan loader (vulkan-1.dll) is version %u.%u.%u, R5 needs 1.3 or newer - update the GPU "
				"driver (or the Vulkan Runtime), or start a DirectX build of the game.",
				VK_VERSION_MAJOR(loader_version), VK_VERSION_MINOR(loader_version), VK_VERSION_PATCH(loader_version));
			return false;
		}
		const DWORD err = GetLastError();
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vulkan-1.dll could not be loaded (Win32 error %lu). The Vulkan loader ships with the "
			"graphics driver - install or update the GPU driver (or the Vulkan Runtime), or start a "
			"DirectX build of the game.", err);
		return false;
	}();
	return available;
}

//	Appends the names in `wanted` that `offered` lists and `extensions` does not hold yet. Returns the
//	wanted names that are not offered, separated by spaces; empty when every one is enabled.
static xr_string r5_append_wanted_extensions(xr_vector<const char*>& extensions, const xr_vector<xr_string>& wanted,
	const xr_vector<VkExtensionProperties>& offered)
{
	xr_string missing;
	for (const xr_string& name : wanted)
	{
		const char* wanted_name = name.c_str();
		const auto same_name = [wanted_name](const char* enabled) { return 0 == strcmp(enabled, wanted_name); };
		if (std::any_of(extensions.begin(), extensions.end(), same_name))
			continue;
		const auto offers_name = [wanted_name](const VkExtensionProperties& e) {
			return 0 == strcmp(e.extensionName, wanted_name);
		};
		if (std::any_of(offered.begin(), offered.end(), offers_name))
			extensions.push_back(wanted_name);
		else
		{
			if (!missing.empty())
				missing += ' ';
			missing += name;
		}
	}
	return missing;
}

BOOL VK_HW::CreateInstance(BOOL enable_validation)
{
	//	Earliest point in the renderer's life, ahead of every consumer: nothing logs a census before a
	//	Vulkan instance exists.
	if (!r5_vulkan_loader_available())
		return FALSE;

	//	Streamline has to be running before the instance it will be handed is created. The probe instance
	//	in test_hw stays outside it.
	vk_sl_startup();

	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "S.T.A.L.K.E.R. Anomaly";
	app.pEngineName = "X-Ray R5";
	//	Ask for Vulkan 1.4 only when the loader reports it (an older loader rejects a newer apiVersion on
	//	some drivers). The device must still report 1.4 itself for 1.4 core to be available; instance 1.4
	//	with device 1.3 is legal and leaves 1.3 behaviour.
	u32 loader_version = VK_API_VERSION_1_0;
	if (auto enumerate_version = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"))
		enumerate_version(&loader_version);
	app.apiVersion = loader_version >= VK_API_VERSION_1_4 ? VK_API_VERSION_1_4 : VK_API_VERSION_1_3;
	instance_api_version = app.apiVersion;

	xr_vector<const char*> extensions;
	extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
	extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);

	//	VK_EXT_swapchain_colorspace: without it enabled, the spec limits
	//	vkGetPhysicalDeviceSurfaceFormatsKHR to VK_COLOR_SPACE_SRGB_NONLINEAR_KHR alone, so it is the
	//	prerequisite for CreateSwapchain's HDR10 negotiation to see anything beyond the SDR pair. Pushed
	//	only when the loader has it, like the validation layer check below. The negotiation runs only when
	//	ps_r4_hdr10_on is set; otherwise the push only adds format/color-space pairs to the
	//	"* VK: surface format" census. The same list answers whether the loader offers VK_EXT_debug_utils
	//	(implemented by the loader itself, so a nullptr-layer query sees it).
	bool inst_has_debug_utils = false;
	xr_vector<VkExtensionProperties> inst_ext;
	{
		u32 inst_ext_count = 0;
		vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, nullptr);
		inst_ext.resize(inst_ext_count);
		vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, inst_ext.data());
		for (const VkExtensionProperties& e : inst_ext)
		{
			if (0 == xr_strcmp(e.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME))
			{
				extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
				ext_swapchain_colorspace = TRUE;
			}
			else if (0 == xr_strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
				inst_has_debug_utils = true;
		}
	}

	xr_vector<const char*> layers;
	if (enable_validation)
	{
		// request the layer only if the loader has it, else vkCreateInstance fails on machines without
		// the SDK
		u32 count = 0;
		vkEnumerateInstanceLayerProperties(&count, nullptr);
		xr_vector<VkLayerProperties> available(count);
		vkEnumerateInstanceLayerProperties(&count, available.data());
		for (const VkLayerProperties& p : available)
		{
			if (0 == xr_strcmp(p.layerName, "VK_LAYER_KHRONOS_validation"))
			{
				layers.push_back("VK_LAYER_KHRONOS_validation");
				break;
			}
		}
		if (layers.empty())
			RendererLog(ELogCategory::Validation, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: validation requested but VK_LAYER_KHRONOS_validation not present");
	}

	//	VK_EXT_debug_utils: pass labels and object names for RenderDoc/Nsight and the validation layer's own
	//	messages. Wanted whenever markers are (RenderDebug::MarkersEnabled(): -dxdebug, -vkdebug,
	//	-gpu_markers, a debugger, renderdoc.dll), not only under validation, or when the validation layer is
	//	active (the messenger needs it). Requested once however many hold, and only when something offers
	//	it: checked against the loader first, then the validation layer, which on some installs is the only
	//	provider.
	const bool want_debug_utils = RenderDebug::MarkersEnabled() || !layers.empty();
	bool enable_debug_utils = false;
	if (want_debug_utils)
	{
		bool offered = inst_has_debug_utils;
		if (!offered && !layers.empty())
		{
			u32 layer_ext_count = 0;
			vkEnumerateInstanceExtensionProperties("VK_LAYER_KHRONOS_validation", &layer_ext_count, nullptr);
			xr_vector<VkExtensionProperties> layer_ext(layer_ext_count);
			vkEnumerateInstanceExtensionProperties("VK_LAYER_KHRONOS_validation", &layer_ext_count, layer_ext.data());
			for (const VkExtensionProperties& e : layer_ext)
			{
				if (0 == xr_strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME))
				{
					offered = true;
					break;
				}
			}
		}
		if (offered)
		{
			extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
			enable_debug_utils = true;
		}
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: VK_EXT_debug_utils not offered by the loader%s - pass labels and object names are off",
				layers.empty() ? "" : " or the validation layer, validation messages lose their scope");
	}

	//	Synchronization validation, on top of the core layer. Core validation catches only API misuse (an
	//	illegal call); a missing barrier is a gap between two legal calls and shows up as a target that
	//	silently loses contents or reads a stale value with a clean validation log. Chained rather than
	//	replacing pNext, and linked only when the layer is present, so a machine without the SDK still
	//	creates its instance normally.
	VkValidationFeatureEnableEXT vf_enable[] = {
	    VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT,
	};
	VkValidationFeaturesEXT vf{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
	vf.enabledValidationFeatureCount = u32(std::size(vf_enable));
	vf.pEnabledValidationFeatures = vf_enable;

	//	VK_EXT_layer_settings: the only in-code way to drive VK_LAYER_KHRONOS_validation's
	//	duplicate_message_limit (default 10) to 0, so the layer keeps calling r5_debug_callback for a VUID
	//	after its 10th occurrence; otherwise the per-VUID census would undercount. Queried against the
	//	validation layer by name, not pLayerName=nullptr: a nullptr query returns only
	//	implementation/implicit-layer extensions, and on stock loader+SDK installs VK_EXT_layer_settings is
	//	advertised as the validation layer's own extension, so a nullptr query never sees it and the limit
	//	stays 10.
	BOOL have_layer_settings = FALSE;
	if (!layers.empty())
	{
		u32 ext_count = 0;
		vkEnumerateInstanceExtensionProperties("VK_LAYER_KHRONOS_validation", &ext_count, nullptr);
		xr_vector<VkExtensionProperties> available_ext(ext_count);
		vkEnumerateInstanceExtensionProperties("VK_LAYER_KHRONOS_validation", &ext_count, available_ext.data());
		for (const VkExtensionProperties& e : available_ext)
		{
			if (0 == xr_strcmp(e.extensionName, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME))
			{
				have_layer_settings = TRUE;
				break;
			}
		}
	}
	const u32 duplicate_message_limit = 0;
	VkLayerSettingEXT layer_setting{};
	VkLayerSettingsCreateInfoEXT layer_settings_ci{VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT};
	if (have_layer_settings)
	{
		extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
		layer_setting.pLayerName = "VK_LAYER_KHRONOS_validation";
		layer_setting.pSettingName = "duplicate_message_limit";
		layer_setting.type = VK_LAYER_SETTING_TYPE_UINT32_EXT;
		layer_setting.valueCount = 1;
		layer_setting.pValues = &duplicate_message_limit;
		layer_settings_ci.settingCount = 1;
		layer_settings_ci.pSettings = &layer_setting;
	}

	//	Added last so a name an earlier block already requested is not listed twice. Streamline works out
	//	from the names that end up enabled which of its features can run.
	const xr_string sl_missing_instance_extensions =
		r5_append_wanted_extensions(extensions, vk_sl_wanted_instance_extensions(), inst_ext);
	if (!sl_missing_instance_extensions.empty())
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: Streamline asked for instance extensions the loader does not offer (%s)",
			sl_missing_instance_extensions.c_str());

	VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	ci.pApplicationInfo = &app;
	ci.enabledExtensionCount = u32(extensions.size());
	ci.ppEnabledExtensionNames = extensions.data();
	ci.enabledLayerCount = u32(layers.size());
	ci.ppEnabledLayerNames = layers.data();
	if (!layers.empty())
		ci.pNext = &vf;
	if (have_layer_settings)
	{
		layer_settings_ci.pNext = ci.pNext;
		ci.pNext = &layer_settings_ci;
	}

	//	RenderDoc captures Vulkan through its implicit layer, which the loader attaches at instance
	//	creation when this variable is set. A renderdoc.dll that renderdoc_initialize() already loaded from
	//	the game's bin directory does not attach that layer, so the variable is set unless the user did.
	const bool want_renderdoc = Core.ParamsData.test(ECoreParams::renderdoc);
	if (want_renderdoc && 0 == GetEnvironmentVariableA("ENABLE_VULKAN_RENDERDOC_CAPTURE", nullptr, 0))
		SetEnvironmentVariableA("ENABLE_VULKAN_RENDERDOC_CAPTURE", "1");

	VkResult res = vkCreateInstance(&ci, nullptr, &instance);
	if (VK_SUCCESS != res && app.apiVersion > VK_API_VERSION_1_3)
	{
		//	Fallback to 1.3 for a loader/driver stack that refuses a 1.4 instance.
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: vkCreateInstance with apiVersion 1.4 failed (%d) - retrying with 1.3", res);
		instance = VK_NULL_HANDLE;
		app.apiVersion = VK_API_VERSION_1_3;
		instance_api_version = VK_API_VERSION_1_3;
		res = vkCreateInstance(&ci, nullptr, &instance);
	}
	if (VK_SUCCESS != res)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkCreateInstance failed (%d)", res);
		vk_sl_shutdown();
		return FALSE;
	}
	instance_extensions_enabled.assign(extensions.begin(), extensions.end());

	//	The layer may have injected renderdoc.dll while the instance was created.
	renderdoc_initialize();
	if (want_renderdoc && !renderdoc_api_live())
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: -renderdoc given but RenderDoc is not attached to this instance. Vulkan capture needs the game "
			"launched through the RenderDoc UI, or RenderDoc's implicit Vulkan layer (VK_LAYER_RENDERDOC_Capture) "
			"registered on this machine");

	ext_debug_utils = enable_debug_utils;
	if (ext_debug_utils)
		InitDebugUtils();
	//	Fatal paths (asserts, the unhandled-exception filter) dump the validation census and the GPU/frame
	//	state through this; removed in DestroyDevice.
	r5_crash_handler_install();

	if (!layers.empty() && ext_debug_utils)
	{
		auto create = (PFN_vkCreateDebugUtilsMessengerEXT)
			vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT");
		if (create)
		{
			VkDebugUtilsMessengerCreateInfoEXT dbg{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
			dbg.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
				VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
			dbg.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
				VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
			dbg.pfnUserCallback = r5_debug_callback;
			create(instance, &dbg, nullptr, &debug_messenger);
		}
	}

	return TRUE;
}

namespace
{
	u32 r5_vk_largest_device_local_heap(VkPhysicalDevice physical_device, u64* out_size = nullptr);
}

// TRUE when the device carries every feature R5 requires; otherwise *out_reason (when non-null) names
// the first requirement this candidate failed, so a per-candidate rejection can be logged instead of
// only the aggregate list.
static BOOL r5_device_suitable(VkPhysicalDevice pd, LPCSTR* out_reason = nullptr)
{
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(pd, &props);
	if (props.apiVersion < VK_API_VERSION_1_3)
	{
		if (out_reason) *out_reason = "Vulkan 1.3";
		return FALSE;
	}

	VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	f12.pNext = &f13;
	VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	f2.pNext = &f12;
	vkGetPhysicalDeviceFeatures2(pd, &f2);
	if (!f13.dynamicRendering)
	{
		if (out_reason) *out_reason = "dynamicRendering";
		return FALSE;
	}
	if (!f13.synchronization2)
	{
		if (out_reason) *out_reason = "synchronization2";
		return FALSE;
	}
	if (!f12.timelineSemaphore)
	{
		if (out_reason) *out_reason = "timelineSemaphore";
		return FALSE;
	}
	//	scalarBlockLayout is required: DXC's -fvk-use-dx-layout compiles every corpus shader against this
	//	layout, with no mismatched-layout fallback.
	if (!f12.scalarBlockLayout)
	{
		if (out_reason) *out_reason = "scalarBlockLayout";
		return FALSE;
	}

	//	geometryShader: the fluid simulation's base grid pass binds a real geometry-shader module with no
	//	CPU-side substitute (r5_fluid_sim.cpp fluid_load_gs/RCache.set_GS), so a device without it cannot
	//	run that pass: a selection requirement, not degrade-and-warn.
	if (!f2.features.geometryShader)
	{
		if (out_reason) *out_reason = "geometryShader";
		return FALSE;
	}
	//	samplerAnisotropy: VK_SamplerCache::GetOrCreate enables anisotropic sampling whenever the console
	//	aniso setting is above 1x, with no feature check of its own. VUID-VkSamplerCreateInfo-
	//	anisotropyEnable-01070 makes that a validation error on a device without the feature, so it is a
	//	selection requirement too.
	if (!f2.features.samplerAnisotropy)
	{
		if (out_reason) *out_reason = "samplerAnisotropy";
		return FALSE;
	}

	u32 count = 0;
	vkEnumerateDeviceExtensionProperties(pd, nullptr, &count, nullptr);
	xr_vector<VkExtensionProperties> available(count);
	vkEnumerateDeviceExtensionProperties(pd, nullptr, &count, available.data());
	for (const char* required : r5_device_extensions)
	{
		bool found = false;
		for (const VkExtensionProperties& e : available)
			if (0 == xr_strcmp(e.extensionName, required))
			{
				found = true;
				break;
			}
		if (!found)
		{
			if (out_reason) *out_reason = required;
			return FALSE;
		}
	}
	return TRUE;
}

//	First graphics+compute queue family of `pd` that can present to `surface`; u32(-1) when there is
//	none. The graphics family also carries every compute dispatch (HDAO-ultra, fluid, SSFX), all recorded
//	into the graphics command buffer and submitted on queue_graphics, so COMPUTE_BIT is required, not just
//	graphics + present. `families` receives the family table for the caller's own use.
static u32 r5_find_graphics_present_family(VkPhysicalDevice pd, VkSurfaceKHR surface,
	xr_vector<VkQueueFamilyProperties>& families)
{
	u32 count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, nullptr);
	families.resize(count);
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &count, families.data());
	for (u32 i = 0; i < count; ++i)
	{
		const VkQueueFlags flags = families[i].queueFlags;
		if (!((flags & VK_QUEUE_GRAPHICS_BIT) && (flags & VK_QUEUE_COMPUTE_BIT)))
			continue;
		if (VK_NULL_HANDLE == surface)
			return i; // pre-window probe: the family itself is all that can be asked
		VkBool32 present = VK_FALSE;
		if (VK_SUCCESS == vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &present) && present)
			return i;
	}
	return u32(-1);
}

//	-vkdevice <index|substring>: pick the GPU explicitly on a multi-GPU rig. A number selects by
//	vkEnumeratePhysicalDevices order (the "VK: device [n]" lines the selection logs); anything else is a
//	case-insensitive substring of the device name, optionally double-quoted when it holds spaces (the
//	command line is lower-cased at startup). -vkdevice=<value> and --vkdevice are accepted too
//	(xrParams::GetFlagValue).
struct R5DeviceOverride
{
	bool active = false;
	bool by_index = false;
	u32 index = 0;
	char text[128] = {};
};

static R5DeviceOverride r5_parse_vkdevice_override()
{
	R5DeviceOverride o;
	if (!xrParams::GetFlagValue("vkdevice", o.text, sizeof(o.text)))
		return o;
	o.active = true;
	o.by_index = true;
	for (const char* c = o.text; *c; ++c)
		if (*c < '0' || *c > '9')
		{
			o.by_index = false;
			break;
		}
	if (o.by_index)
		o.index = u32(atoi(o.text));
	return o;
}

static bool r5_override_matches(const R5DeviceOverride& o, u32 index, const char* device_name)
{
	if (!o.active)
		return false;
	if (o.by_index)
		return o.index == index;
	string256 name;
	xr_strcpy(name, device_name);
	xr_strlwr(name);
	string128 want;
	xr_strcpy(want, o.text);
	xr_strlwr(want);
	return nullptr != strstr(name, want);
}

//	Automatic ranking: a real display GPU beats a slower one, and a CPU implementation ranks below
//	everything (it only gets here when forced).
static int r5_device_type_score(VkPhysicalDeviceType t)
{
	switch (t)
	{
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return 3;
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 2;
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return 1;
	case VK_PHYSICAL_DEVICE_TYPE_OTHER: return 0;
	default: return -1;
	}
}

static const char* r5_device_type_name(VkPhysicalDeviceType t)
{
	switch (t)
	{
	case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: return "discrete";
	case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated";
	case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: return "virtual";
	case VK_PHYSICAL_DEVICE_TYPE_CPU: return "cpu";
	default: return "other";
	}
}

//	One candidate's verdict: TRUE when R5 can run on it, otherwise `why` receives the reason. A CPU
//	implementation is refused unless `allow_cpu` (an explicit -vkdevice pick). `surface` may be null (the
//	pre-window probe), in which case presentation support is not asked.
static bool r5_candidate_usable(VkPhysicalDevice pd, bool allow_cpu, VkSurfaceKHR surface, char* why, size_t why_size)
{
	VkPhysicalDeviceProperties props;
	vkGetPhysicalDeviceProperties(pd, &props);
	if (VK_PHYSICAL_DEVICE_TYPE_CPU == props.deviceType && !allow_cpu)
	{
		xr_sprintf(why, why_size, "software (CPU) renderer - pick it explicitly with -vkdevice to use it");
		return false;
	}
	LPCSTR reason = nullptr;
	if (!r5_device_suitable(pd, &reason))
	{
		if (props.apiVersion < VK_API_VERSION_1_3)
			xr_sprintf(why, why_size, "requires Vulkan 1.3+, driver reports %u.%u.%u",
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));
		else if (reason && 0 == xr_strcmp(reason, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME))
			xr_sprintf(why, why_size,
				"missing %s - update your GPU driver (current drivers provide it; some older Radeon drivers do not)",
				reason);
		else
			xr_sprintf(why, why_size, "missing %s", reason ? reason : "unknown requirement");
		return false;
	}
	{
		xr_vector<VkQueueFamilyProperties> families;
		if (u32(-1) == r5_find_graphics_present_family(pd, surface, families))
		{
			if (VK_NULL_HANDLE != surface)
				xr_sprintf(why, why_size,
					"no graphics+compute queue family can present to the game window (headless or compute-only GPU)");
			else
				xr_sprintf(why, why_size, "no queue family with both graphics and compute (compute-only GPU)");
			return false;
		}
	}
	return true;
}

BOOL VK_HW::SelectPhysicalDevice()
{
	u32 count = 0;
	vkEnumeratePhysicalDevices(instance, &count, nullptr);
	if (0 == count)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: no Vulkan devices present");
		return FALSE;
	}
	xr_vector<VkPhysicalDevice> devices(count);
	vkEnumeratePhysicalDevices(instance, &count, devices.data());

	const R5DeviceOverride override_request = r5_parse_vkdevice_override();
	if (override_request.active)
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			"VK: -vkdevice override requested: %s \"%s\"",
			override_request.by_index ? "index" : "name containing", override_request.text);

	//	Every candidate is logged once, with the same index -vkdevice takes, so a multi-GPU user can see
	//	what was offered and why a device lost.
	VkPhysicalDevice best = VK_NULL_HANDLE, forced = VK_NULL_HANDLE;
	int best_score = -2;
	u64 best_vram = 0;
	for (u32 i = 0; i < count; ++i)
	{
		const VkPhysicalDevice pd = devices[i];
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(pd, &props);
		const bool is_forced_pick = r5_override_matches(override_request, i, props.deviceName);

		string256 why{};
		const bool usable = r5_candidate_usable(pd, is_forced_pick, surface, why, sizeof(why));
		if (usable)
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK: device [%u] [vendor:%04X] %s (%s, Vulkan %u.%u.%u) usable",
				i, props.vendorID, props.deviceName, r5_device_type_name(props.deviceType),
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK: device [%u] [vendor:%04X] %s (%s, Vulkan %u.%u.%u) rejected - %s",
				i, props.vendorID, props.deviceName, r5_device_type_name(props.deviceType),
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), why);
		if (!usable)
			continue;

		if (is_forced_pick && VK_NULL_HANDLE == forced)
			forced = pd;
		//	Type first; between two devices of the same type the larger DEVICE_LOCAL heap wins, and
		//	enumeration order breaks a full tie.
		const int score = r5_device_type_score(props.deviceType);
		u64 vram = 0;
		r5_vk_largest_device_local_heap(pd, &vram);
		if (score > best_score || (score == best_score && vram > best_vram))
		{
			best = pd;
			best_score = score;
			best_vram = vram;
		}
	}
	if (override_request.active)
	{
		if (VK_NULL_HANDLE != forced)
			best = forced;
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: -vkdevice \"%s\" matched no usable device - falling back to automatic selection",
				override_request.text);
	}
	if (VK_NULL_HANDLE == best)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: no device meets R5 requirements (see the per-device lines above; needs Vulkan 1.3, "
			"dynamic rendering, sync2, timeline semaphores, scalarBlockLayout, push descriptors, "
			"geometryShader, samplerAnisotropy, and a graphics+compute queue that can present to the window)");
		return FALSE;
	}

	physical_device = best;
	vkGetPhysicalDeviceProperties(physical_device, &physical_device_props);
	device_api_version = _min(instance_api_version, physical_device_props.apiVersion);

	//	The driver's own name/info strings and the raw packed driverVersion: VK_VERSION_* decoding is right
	//	only for vendors that follow the Vulkan packing (NVIDIA and Intel pack it their own way), so the hex
	//	value is logged undecoded next to what the driver says about itself. Device API 1.3 was required by
	//	r5_device_suitable, so the 1.2 properties exist. Queried first: the device-context record below
	//	prints driver_desc.
	VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
	VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
	p2.pNext = &p12;
	vkGetPhysicalDeviceProperties2(physical_device, &p2);
	xr_sprintf(driver_desc, sizeof(driver_desc), "%s %s (raw 0x%08X)", p12.driverName, p12.driverInfo,
	    physical_device_props.driverVersion);
	// The diagnostic records are gated by RenderDebug::Enabled() (-dxdebug or -vkdebug; see vkLog.h), with
	// no runtime console toggle. Write the context record once, after physical_device_props is available
	// and before the first device line.
	if (RenderDebug::Enabled())
	{
		// Latched: device selection can run again after a device reset.
		static bool s_context_logged = false;
		if (!s_context_logged)
		{
			s_context_logged = true;
			VkLogWriteDeviceContext();
		}
	}
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK: GPU [vendor:%04X] %s, driver \"%s\" \"%s\" (driverID %d, raw version 0x%08X), device API %u.%u.%u",
	    physical_device_props.vendorID, physical_device_props.deviceName,
	    p12.driverName, p12.driverInfo, int(p12.driverID), physical_device_props.driverVersion,
	    VK_VERSION_MAJOR(physical_device_props.apiVersion),
	    VK_VERSION_MINOR(physical_device_props.apiVersion),
	    VK_VERSION_PATCH(physical_device_props.apiVersion));
	return TRUE;
}

BOOL VK_HW::SelectQueueFamilies()
{
	xr_vector<VkQueueFamilyProperties> families;
	queue_family_graphics = r5_find_graphics_present_family(physical_device, surface, families);

	if (u32(-1) == queue_family_graphics)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: no graphics+compute+present queue family");
		return FALSE;
	}
	{
		const VkQueueFamilyProperties& g = families[queue_family_graphics];
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: queue family - graphics %u flags 0x%X (graphics=%d compute=%d transfer=%d, %u queues, timestampValidBits %u)",
			queue_family_graphics, u32(g.queueFlags),
			(g.queueFlags & VK_QUEUE_GRAPHICS_BIT) ? 1 : 0, (g.queueFlags & VK_QUEUE_COMPUTE_BIT) ? 1 : 0,
			(g.queueFlags & VK_QUEUE_TRANSFER_BIT) ? 1 : 0, g.queueCount, g.timestampValidBits);
	}
	return TRUE;
}

//	Vulkan has no equivalent of R4's DXGI_FEATURE_PRESENT_ALLOW_TEARING factory query and no IDXGIFactory
//	of its own, so a throwaway one is created to ask this one question, then released. The answer gates
//	VK_PRESENT_MODE_IMMEDIATE_KHR in CreateSwapchain exactly as it gates tearing in R4: a driver that
//	offers IMMEDIATE says only that it can skip vblank, and without the factory's word R4 would not tear
//	on that machine, so neither may R5. dxgi.dll is already mapped into any Windows process that owns a
//	window, so the load costs a factory create, once per device. Loaded dynamically (System32 only, not
//	the DLL search path) so this Vulkan-only translation unit needs no dxgi.lib link.
static BOOL r5_query_present_allow_tearing()
{
	HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!dxgi)
		return FALSE;

	typedef HRESULT(WINAPI * PFN_CreateDXGIFactory1)(REFIID riid, void** ppFactory);
	PFN_CreateDXGIFactory1 create_factory1 =
		(PFN_CreateDXGIFactory1)GetProcAddress(dxgi, "CreateDXGIFactory1");
	if (!create_factory1)
	{
		FreeLibrary(dxgi);
		return FALSE;
	}

	BOOL supported = FALSE;
	IDXGIFactory1* factory1 = nullptr;
	if (SUCCEEDED(create_factory1(__uuidof(IDXGIFactory1), (void**)&factory1)) && factory1)
	{
		IDXGIFactory5* factory5 = nullptr;
		if (SUCCEEDED(factory1->QueryInterface(__uuidof(IDXGIFactory5), (void**)&factory5)) && factory5)
		{
			BOOL supports_vrr = FALSE;
			if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
			                                             &supports_vrr, sizeof(supports_vrr))))
				supported = supports_vrr;
			factory5->Release();
		}
		factory1->Release();
	}
	FreeLibrary(dxgi);
	return supported;
}

namespace
{
	// The VRAM heap is the largest DEVICE_LOCAL one. Memory properties are fixed for the life of the
	// device; VK_HW resolves this once per device into device_local_heap_index/device_local_heap_size.
	u32 r5_vk_largest_device_local_heap(VkPhysicalDevice physical_device, u64* out_size)
	{
		u32 heap = u32(-1);
		u64 heap_size = 0;
		{
			VkPhysicalDeviceMemoryProperties props{};
			vkGetPhysicalDeviceMemoryProperties(physical_device, &props);
			for (u32 h = 0; h < props.memoryHeapCount; ++h)
			{
				if ((props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
				    props.memoryHeaps[h].size > heap_size)
				{
					heap_size = props.memoryHeaps[h].size;
					heap = h;
				}
			}
			// No DEVICE_LOCAL heap (e.g. some software/CPU-only drivers): fall back to the largest heap of
			// any kind so callers get an in-range index instead of u32(-1).
			if (u32(-1) == heap)
			{
				for (u32 h = 0; h < props.memoryHeapCount; ++h)
				{
					if (props.memoryHeaps[h].size > heap_size)
					{
						heap_size = props.memoryHeaps[h].size;
						heap = h;
					}
				}
			}
		}
		if (out_size)
			*out_size = heap_size;
		return heap;
	}
}

struct VK_HW::DeviceCreateState
{
	DeviceCreateState() = default;
	// The feature chain links members to each other (f2 -> f12 -> f13 -> f11 and the extension
	// structs prepended to f2), so the state is neither copied nor moved.
	DeviceCreateState(const DeviceCreateState&) = delete;
	DeviceCreateState& operator=(const DeviceCreateState&) = delete;

	// Queue, core-feature request chain and the support probe it is filled from.
	const float priority = 1.f;
	VkDeviceQueueCreateInfo queues[1]{};
	u32 queue_count = 0;
	VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
	VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	VkPhysicalDeviceFeatures supported{};
	VkPhysicalDeviceVulkan13Features supported_13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	VkPhysicalDeviceVulkan12Features supported_12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceVulkan11Features supported_11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};

	// Device extensions to enable, and the extensions the device advertises.
	xr_vector<const char*> extensions;
	xr_vector<VkExtensionProperties> available;
	BOOL have_budget = FALSE;

	bool advertised(const char* name) const
	{
		for (const VkExtensionProperties& e : available)
			if (0 == strcmp(e.extensionName, name))
				return true;
		return false;
	}

	//	Residency accelerator features (full member comment in vkHW.h). Declared in the shared state, not
	//	in the step that fills them: both structs must stay alive and addressable through the
	//	vkCreateDevice call in CreateDeviceLogical.
	VkPhysicalDeviceMemoryPriorityFeaturesEXT mem_priority_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
	VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT};
	BOOL want_memory_priority = FALSE;
	BOOL want_pageable = FALSE;
	//	Optional extension features (enabled structs; the matching supported_* query structs live in the
	//	probe steps). Declared here so they outlive those steps, like the structs above.
	VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
	VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT var_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_ROBUSTNESS_FEATURES_EXT};
	VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
	VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
	VkPhysicalDeviceShaderFloat8FeaturesEXT float8_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
	VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
	//	Device-fault and maintenance5 enable structs: same lifetime rule; chained onto f2 and read by
	//	vkCreateDevice.
	VkPhysicalDeviceFaultFeaturesEXT fault_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
	VkPhysicalDeviceMaintenance5FeaturesKHR m5_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
	VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
	VkPhysicalDeviceRobustness2FeaturesKHR rb2_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR};
	BOOL upscaler_coop_matrix = FALSE;
	BOOL upscaler_float8 = FALSE;
	BOOL upscaler_derivatives = FALSE;
};

BOOL VK_HW::CreateDevice(HWND hwnd, u32 width, u32 height)
{
	//	Streamline was started by CreateInstance. A failure anywhere below leaves it shut down, whichever
	//	exit is taken; vk_sl_shutdown is safe to repeat.
	struct SlShutdownOnFailure
	{
		bool created = false;
		~SlShutdownOnFailure()
		{
			if (!created)
				vk_sl_shutdown();
		}
	} sl_guard;

	r5_swapchain_backoff_reset();
	DeviceCreateState s;
	if (!CreateDeviceSelectAdapter(hwnd))
		return FALSE;
	CreateDeviceCoreFeatures(s);
	CreateDeviceOptionalFeatureBits(s);
	CreateDeviceBaseExtensions(s);
	CreateDeviceOptionalExtensions(s);
	CreateDeviceFinalExtensions(s);
	if (!CreateDeviceLogical(s))
		return FALSE;
	CreateDeviceReportFeatures(s);
	if (!CreateDevicePushDescriptors())
		return FALSE;
	if (!CreateDeviceDepthStencilFormat())
		return FALSE;
	if (!CreateDeviceAllocator(s))
		return FALSE;
	if (!CreateDevicePoolsAndDefaults())
		return FALSE;

	//	The Tracy GPU context needs the device, the queue and the query-reset/calibration facts above, and
	//	its tier 2/3 creation runs one-shot submits on the queue, which nothing else is using yet. It does
	//	not touch the swapchain, so it goes ahead of it. A no-op without the profiler.
	vkGpuProfiler::Init();

	const BOOL swapchain_created = CreateSwapchain(width, height);
	sl_guard.created = FALSE != swapchain_created;
	return swapchain_created;
}

BOOL VK_HW::CreateDeviceSelectAdapter(HWND hwnd)
{
	VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
	sci.hinstance = GetModuleHandle(nullptr);
	sci.hwnd = hwnd;
	if (VK_SUCCESS != WsiVK.CreateWin32SurfaceKHR(instance, &sci, nullptr, &surface))
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkCreateWin32SurfaceKHR failed");
		return FALSE;
	}

	if (!SelectPhysicalDevice())
		return FALSE;
	vk_sl_adapter_chosen(physical_device);
	if (!SelectQueueFamilies())
		return FALSE;

	//	Cached once per device bring-up rather than re-probed on every swapchain (re)creation: the
	//	OS/driver factory answer does not change within one device's lifetime.
	supports_present_allow_tearing = r5_query_present_allow_tearing();
	return TRUE;
}

void VK_HW::CreateDeviceCoreFeatures(DeviceCreateState& s)
{
	//	One queue on the graphics+compute+present family: every upload, copy and compute dispatch is
	//	recorded for and submitted on it (see upload_pool in vkHW.h). There is no dedicated transfer queue.
	s.queues[s.queue_count] = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	s.queues[s.queue_count].queueFamilyIndex = queue_family_graphics;
	s.queues[s.queue_count].queueCount = 1;
	s.queues[s.queue_count].pQueuePriorities = &s.priority;
	++s.queue_count;

	s.f13.dynamicRendering = VK_TRUE;
	s.f13.synchronization2 = VK_TRUE;
	//	Every r3 shader with a `clip()` or `discard` (the whole alpha-tested half of the world corpus)
	//	compiles to OpDemoteToHelperInvocation, and vkCreateShaderModule rejects the module if the feature
	//	is off. Vulkan 1.3 requires it, so there is nothing to probe.
	s.f13.shaderDemoteToHelperInvocation = VK_TRUE;
	s.f12.pNext = &s.f13;
	s.f12.timelineSemaphore = VK_TRUE;
	//	Required by r5_device_suitable above (DXC's -fvk-use-dx-layout compilation needs it, no
	//	fallback), so unconditional like timelineSemaphore: a device reaching CreateDevice already
	//	reported it.
	s.f12.scalarBlockLayout = VK_TRUE;
	//	f11 is the tail of the core-feature chain (f2 -> f12 -> f13 -> f11); the extension feature structs
	//	below are prepended to f2.pNext, so they sit in front of f12. It carries only the FidelityFX
	//	upscaler's optional bits, each copied from the support probe further down.
	s.f13.pNext = &s.f11;
	s.f2.pNext = &s.f12;
	//	Core features the shader corpus uses. A SPIR-V module declaring the Tessellation capability against
	//	a device created without the feature is a validation error at vkCreateShaderModule time, long
	//	before any pipeline exercises the stage. tessellationShader is queried, not assumed: enabling a
	//	VkPhysicalDeviceFeatures member the device does not report fails vkCreateDevice outright, which
	//	would turn a card that boots R4 into one that cannot boot R5. It degrades gracefully (the pipeline
	//	layer skips patch topology and the tess.hs/tess.ds blenders render flat, as R4 does below FL11), so
	//	it is not in r5_device_suitable; geometryShader and samplerAnisotropy have no fallback and are
	//	selection requirements there.
	vkGetPhysicalDeviceFeatures(physical_device, &s.supported);
	has_tessellation = s.supported.tessellationShader ? TRUE : FALSE;
	s.f2.features.tessellationShader = has_tessellation;   // SSS tess.hs / tess.ds
	if (!has_tessellation)
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: tessellationShader not supported - tess.hs/tess.ds blenders render flat (device has no tessellation)");

	//	rt_ssao (D3DFMT_R16F -> VK_FORMAT_R16_SFLOAT) wants VK_IMAGE_USAGE_STORAGE_BIT for the HDAO-ultra
	//	compute kernel. R16_SFLOAT storage-image support is not in Vulkan's core-mandatory set (only
	//	R8G8B8A8_*, R32_*, R32G32_* and R32G32B32A32_*), so it needs this feature. The feature bit is the
	//	spec-level guarantee; the format query below answers for this one format and mirrors the
	//	depth-stencil format probe later in this function.
	has_storage_ext_formats = s.supported.shaderStorageImageExtendedFormats ? TRUE : FALSE;
	s.f2.features.shaderStorageImageExtendedFormats = has_storage_ext_formats;
	if (has_storage_ext_formats)
	{
		VkFormatProperties ssao_fmt{};
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16_SFLOAT, &ssao_fmt);
		if (!(ssao_fmt.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
			has_storage_ext_formats = FALSE;
	}
	if (!has_storage_ext_formats)
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: shaderStorageImageExtendedFormats not supported - HDAO-ultra cannot run, falls back to the pixel-shader HDAO path");

	//	Texel-buffer features the shader bus buffer lanes need (has_bus_texel_* in vkHW.h). Format-property
	//	queries only; no device feature is involved. A missing feature leaves the flag FALSE and the bus
	//	refuses its buffer lanes / compute buffer passes cleanly.
	{
		VkFormatProperties f4{}, u4{}, u1{};
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R32G32B32A32_SFLOAT, &f4);
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R32G32B32A32_UINT, &u4);
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R32_UINT, &u1);
		has_bus_texel_srv = ((f4.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT) &&
			(u4.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT)) ? TRUE : FALSE;
		has_bus_texel_uav = ((f4.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) &&
			(u4.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) &&
			(u1.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT)) ? TRUE : FALSE;
		has_bus_texel_atomic = (u1.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_ATOMIC_BIT) ? TRUE : FALSE;
		if (!has_bus_texel_srv || !has_bus_texel_uav || !has_bus_texel_atomic)
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: texel buffer features incomplete (uniform %s, storage %s, R32_UINT atomic %s) - shader bus "
				"buffer lanes and compute buffer passes are refused",
				has_bus_texel_srv ? "yes" : "no", has_bus_texel_uav ? "yes" : "no",
				has_bus_texel_atomic ? "yes" : "no");
	}

	//	D3DDECLTYPE_UDEC3 / DEC3N elements are fetched as A2B10G10R10 UINT and SNORM, which must be
	//	vertex-buffer capable (VUID-00623); when off, those elements fail as unmapped instead of creating
	//	an invalid pipeline. The SINT format (the signedness coercion) is probed separately so its absence
	//	does not disable those two types.
	{
		VkFormatProperties uf{}, sf{}, nf{};
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_A2B10G10R10_UINT_PACK32, &uf);
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_A2B10G10R10_SINT_PACK32, &sf);
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_A2B10G10R10_SNORM_PACK32, &nf);
		const bool fetch_ok = (uf.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) &&
			(nf.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT);
		const bool fetch_sint_ok = (sf.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) != 0;
		has_vertex_fetch_a2b10g10r10 = fetch_ok ? TRUE : FALSE;
		has_vertex_fetch_a2b10g10r10_sint = fetch_sint_ok ? TRUE : FALSE;
		if (!fetch_ok)
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: A2B10G10R10 UINT/SNORM vertex fetch unsupported - UDEC3/DEC3N declarations are refused");
		if (!fetch_sint_ok)
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: A2B10G10R10 SINT vertex fetch unsupported - signed-coerced 10-bit declarations are refused");
	}

	//	Unknown-format storage images. The shader compiler asks DXC for an Unknown OpTypeImage format on
	//	every storage image the source leaves unannotated, so a mounted RWTexture2D<float> with no
	//	[[vk::image_format]] needs these two features rather than a guess at the view's format. Probed and
	//	enabled like the two above (enabling an unreported feature fails vkCreateDevice). The halves are
	//	independent: an HLSL RWTexture load is an OpImageRead (ReadWithoutFormat) and a store an
	//	OpImageWrite (WriteWithoutFormat), and the module declares only what it uses, so a write-only
	//	kernel such as HDAO runs on a device reporting write alone.
	has_storage_image_read_without_format = s.supported.shaderStorageImageReadWithoutFormat ? TRUE : FALSE;
	has_storage_image_write_without_format = s.supported.shaderStorageImageWriteWithoutFormat ? TRUE : FALSE;
	s.f2.features.shaderStorageImageReadWithoutFormat = has_storage_image_read_without_format;
	s.f2.features.shaderStorageImageWriteWithoutFormat = has_storage_image_write_without_format;
	if (!has_storage_image_read_without_format || !has_storage_image_write_without_format)
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: unformatted storage images partly unavailable (read %s, write %s) - any compute kernel declaring "
			"the matching StorageImage*WithoutFormat capability is refused rather than bound with a guessed format",
			has_storage_image_read_without_format ? "yes" : "no",
			has_storage_image_write_without_format ? "yes" : "no");

	//	Optional shader features a mounted modpack shader may declare as SPIR-V capabilities (Float64,
	//	Int64, MinLod, CullDistance). Enabled exactly when the device reports them, never required: the
	//	engine's own shaders use none, and VK_ConstantTable refuses a module declaring one the device did
	//	not enable.
	has_shader_float64 = s.supported.shaderFloat64 ? TRUE : FALSE;
	has_shader_int64 = s.supported.shaderInt64 ? TRUE : FALSE;
	has_shader_resource_min_lod = s.supported.shaderResourceMinLod ? TRUE : FALSE;
	has_shader_cull_distance = s.supported.shaderCullDistance ? TRUE : FALSE;
	s.f2.features.shaderFloat64 = has_shader_float64;
	s.f2.features.shaderInt64 = has_shader_int64;
	s.f2.features.shaderResourceMinLod = has_shader_resource_min_lod;
	s.f2.features.shaderCullDistance = has_shader_cull_distance;
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			"VK: optional shader features enabled - shaderFloat64 %s, shaderInt64 %s, shaderResourceMinLod %s, "
			"shaderCullDistance %s, storageImageReadWithoutFormat %s, storageImageWriteWithoutFormat %s",
			has_shader_float64 ? "yes" : "no", has_shader_int64 ? "yes" : "no",
			has_shader_resource_min_lod ? "yes" : "no", has_shader_cull_distance ? "yes" : "no",
			has_storage_image_read_without_format ? "yes" : "no",
			has_storage_image_write_without_format ? "yes" : "no");
#if XR_PROFILER_ENABLED
		char text[160];
		xr_sprintf(text, "VK: shader features f64 %d i64 %d minlod %d cull %d rwof %d/%d", has_shader_float64,
			has_shader_int64, has_shader_resource_min_lod, has_shader_cull_distance,
			has_storage_image_read_without_format, has_storage_image_write_without_format);
		PROF_MSG_C(text, 0x00FFFF);
#endif
	}

	//	geometryShader and samplerAnisotropy are required by r5_device_suitable, so these are TRUE here by
	//	construction; they are queried and enabled the same way so a change to that gate can never start
	//	requesting an unreported feature.
	has_geometry_shader = s.supported.geometryShader ? TRUE : FALSE;
	s.f2.features.geometryShader = has_geometry_shader;   // r3 .gs stages, fluid-sim base grid

	has_sampler_anisotropy = s.supported.samplerAnisotropy ? TRUE : FALSE;
	s.f2.features.samplerAnisotropy = has_sampler_anisotropy;   // D3DTEXF_ANISOTROPIC samplers

	//	shaderClipDistance: enabled whenever the adapter reports it. The mounted accum_volumetric.vs
	//	declares SV_ClipDistance0/1 and fills all six components from dot(hpos, FrustumClipPlane[i]) with
	//	no branch, the pass has no variant that omits them, and the module comes from mounted text this
	//	backend does not edit. An adapter that does not report the feature runs that module invalid, so
	//	the queried value is logged unconditionally below. Not a selection requirement: rejecting a device
	//	on an unmeasured feature bit would trade a possible invalid module for a certain failure to start.
	s.f2.features.shaderClipDistance = s.supported.shaderClipDistance ? VK_TRUE : VK_FALSE;   // accum_volumetric.vs SV_ClipDistance0/1
	has_shader_clip_distance = s.supported.shaderClipDistance ? TRUE : FALSE;
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		"VK: shaderClipDistance %s - accum_volumetric.vs writes SV_ClipDistance0/1 unconditionally",
		s.supported.shaderClipDistance ? "reported, enabled" : "NOT reported (clip-distance writes invalid)");

	//	maintenance4: enabled whenever the adapter reports it, for the same reason as shaderClipDistance:
	//	the interface it legalises is authored in mounted text this backend does not edit. The winning
	//	sky2 pair declares TEXCOORD0 as float4 leaving the vertex stage (xyz cube direction plus a tonemap
	//	scale in w) and float3 entering the pixel stage, which reads only xyz. Without maintenance4 an
	//	output wider than its matching input is invalid; with it the extra component is discarded, which
	//	is what the pixel stage already does. Not a selection requirement: the interface simply stays
	//	reported. f13 above is the request struct; dynamicRendering and its neighbours are unconditional
	//	because r5_device_suitable required them, but maintenance4 is not required and needs its own
	//	support read. supported_12 rides the same probe for samplerMirrorClampToEdge.
	s.supported_12.pNext = &s.supported_13;
	//	supported_11 rides the same probe for the FidelityFX feature set (below).
	s.supported_13.pNext = &s.supported_11;
	VkPhysicalDeviceFeatures2 probe_13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	probe_13.pNext = &s.supported_12;
	vkGetPhysicalDeviceFeatures2(physical_device, &probe_13);
	s.f13.maintenance4 = s.supported_13.maintenance4;   // sky2 v2p TEXCOORD0 float4 -> float3
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		"VK: maintenance4 %s - sky2 v2p TEXCOORD0 is float4 out, float3 in",
		s.supported_13.maintenance4 ? "reported, enabled" : "NOT reported (wider-output interface stays invalid)");

	//	fillModeNonSolid degrades like tessellationShader above. Live callers of a non-solid fill mode
	//	exist (R5DebugRender::SetFillMode, the uber_deffer wireframe passes -> VK_PipelineKey::fill_mode ->
	//	r5_polygon_mode in vkPipeline.cpp), so a device without the feature must see them clamped to FILL
	//	by the pipeline layer (has_fill_mode_non_solid, vkHW.h): VUID-VkPipelineRasterizationStateCreateInfo-
	//	polygonMode-01507.
	has_fill_mode_non_solid = s.supported.fillModeNonSolid ? TRUE : FALSE;
	s.f2.features.fillModeNonSolid = has_fill_mode_non_solid;   // rs_wireframe

	//	independentBlend: per-attachment write masks, so a colour attachment the pixel shader never writes
	//	can be masked off (VK_PipelineManager::Build). Optional: without it every attachment keeps the
	//	one canonical entry.
	has_independent_blend = s.supported.independentBlend ? TRUE : FALSE;
	s.f2.features.independentBlend = has_independent_blend;

	//	sampleRateShading: the pixel shaders that declare SV_SampleIndex compile to SPIR-V with the
	//	SampleRateShading capability, which the device may run only with this feature enabled. Requested
	//	only when reported. At 1x rendering no pipeline sets sampleShadingEnable, so enabling it is a no-op
	//	for every draw.
	const BOOL sample_rate_shading = s.supported.sampleRateShading ? TRUE : FALSE;
	s.f2.features.sampleRateShading = sample_rate_shading;
	has_sample_rate_shading = sample_rate_shading;
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: sampleRateShading %s", sample_rate_shading ? "reported, enabled"
		: "NOT reported (SV_SampleIndex shaders cannot be created)");

	//	imageCubeArray gates the CUBE_ARRAY views a DDS cube array needs (vkTexture.cpp); without it such a
	//	DDS is refused with a log line.
	has_image_cube_array = s.supported.imageCubeArray ? TRUE : FALSE;
	s.f2.features.imageCubeArray = has_image_cube_array;   // sky cubes (plain VK_IMAGE_VIEW_TYPE_CUBE only)

	//	Features the DX-derived shader/texture corpus can need, each enabled only when the device reports
	//	it (enabling an unreported feature fails vkCreateDevice outright).
	//	- textureCompressionBC: the BC1-BC7 DDS texture formats.
	//	- samplerMirrorClampToEdge: D3D's D3DTADDRESS_MIRRORONCE.
	//	- shaderImageGatherExtended: Gather with non-constant/offset operands (HLSL
	//	  GatherRed(sampler, uv, offset)) compiles to ImageGatherExtended.
	//	- depthClamp: enabled when reported, but no pipeline sets depthClampEnable. D3D11 R4 never clears
	//	  DepthClipEnable (dx10StateUtils.cpp, dx10StateCache.cpp, tss_def.cpp), so R5 shadow casters stay
	//	  depth-clipped like DX11; turning clamp on would diverge.
	//	- fragmentStoresAndAtomics: pixel-shader UAV writes.
	//	- robustImageAccess (Vulkan 1.3 core): out-of-bounds image access is well defined rather than UB;
	//	  near-free, unlike robustBufferAccess.
	//	robustBufferAccess stays off by default (bounds checks on every buffer access on some vendors) and
	//	is enabled only by -vkrobust, to track down an out-of-bounds buffer access.
	s.f2.features.textureCompressionBC = s.supported.textureCompressionBC;
	s.f2.features.shaderImageGatherExtended = s.supported.shaderImageGatherExtended;
	has_shader_image_gather_extended = s.supported.shaderImageGatherExtended ? TRUE : FALSE;
	s.f2.features.depthClamp = s.supported.depthClamp;
	has_multi_draw_indirect = s.supported.multiDrawIndirect ? TRUE : FALSE;
	s.f2.features.multiDrawIndirect = s.supported.multiDrawIndirect;   // shadow groups: one vkCmdDrawIndexedIndirect per (pass, geometry)
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: multiDrawIndirect %d maxDrawIndirectCount %u", has_multi_draw_indirect,
		physical_device_props.limits.maxDrawIndirectCount);
	s.f2.features.fragmentStoresAndAtomics = s.supported.fragmentStoresAndAtomics;
	//	occlusionQueryPrecise: OccqBegin sets VK_QUERY_CONTROL_PRECISE_BIT on light occlusion queries when
	//	the device reports it.
	has_occlusion_query_precise = s.supported.occlusionQueryPrecise ? TRUE : FALSE;
	s.f2.features.occlusionQueryPrecise = s.supported.occlusionQueryPrecise;
	s.f12.samplerMirrorClampToEdge = s.supported_12.samplerMirrorClampToEdge;
	//	hostQueryReset: the per-frame vkCmdResetQueryPool of the occlusion pool becomes a host
	//	vkResetQueryPool. The -vkdebug timestamp pool always resets on the command buffer.
	has_host_query_reset = s.supported_12.hostQueryReset ? TRUE : FALSE;
	s.f12.hostQueryReset = s.supported_12.hostQueryReset;
	has_mirror_clamp_to_edge = s.supported_12.samplerMirrorClampToEdge ? TRUE : FALSE;
	if (!has_mirror_clamp_to_edge)
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: samplerMirrorClampToEdge not supported - MIRRORONCE samplers fall back to CLAMP_TO_EDGE");
	s.f13.robustImageAccess = s.supported_13.robustImageAccess;
}

void VK_HW::CreateDeviceOptionalFeatureBits(DeviceCreateState& s)
{
	//	Features the FidelityFX upscaler's compute kernels and backend declare (16/8-bit and subgroup
	//	shader capabilities, the memory model, descriptor arrays, and depth-only barriers on a combined
	//	depth/stencil image, which VUID-VkImageMemoryBarrier-image-03320 allows only with
	//	separateDepthStencilLayouts). Each is copied from what the device reports, so an unreported bit
	//	stays off and device creation is not refused for it. Nothing else in this backend reads them.
	s.f2.features.shaderInt16 = s.supported.shaderInt16;
	s.f11.storageBuffer16BitAccess = s.supported_11.storageBuffer16BitAccess;
	s.f11.uniformAndStorageBuffer16BitAccess = s.supported_11.uniformAndStorageBuffer16BitAccess;
	s.f12.separateDepthStencilLayouts = s.supported_12.separateDepthStencilLayouts;
	s.f12.shaderFloat16 = s.supported_12.shaderFloat16;
	s.f12.shaderInt8 = s.supported_12.shaderInt8;
	s.f12.storageBuffer8BitAccess = s.supported_12.storageBuffer8BitAccess;
	s.f12.uniformAndStorageBuffer8BitAccess = s.supported_12.uniformAndStorageBuffer8BitAccess;
	s.f12.shaderSubgroupExtendedTypes = s.supported_12.shaderSubgroupExtendedTypes;
	s.f12.vulkanMemoryModel = s.supported_12.vulkanMemoryModel;
	s.f12.vulkanMemoryModelDeviceScope = s.supported_12.vulkanMemoryModel ? s.supported_12.vulkanMemoryModelDeviceScope : VK_FALSE;
	s.f12.bufferDeviceAddress = s.supported_12.bufferDeviceAddress;
	s.f12.descriptorBindingPartiallyBound = s.supported_12.descriptorBindingPartiallyBound;
	s.f12.shaderStorageBufferArrayNonUniformIndexing = s.supported_12.shaderStorageBufferArrayNonUniformIndexing;
	s.f13.subgroupSizeControl = s.supported_13.subgroupSizeControl;
	s.f13.computeFullSubgroups = s.supported_13.subgroupSizeControl ? s.supported_13.computeFullSubgroups : VK_FALSE;
	s.f13.shaderIntegerDotProduct = s.supported_13.shaderIntegerDotProduct;

	//	Streamline's own feature bits, each enabled only where the device reports it, so a bit the device
	//	lacks never fails vkCreateDevice. Streamline reads the structs as enabled and decides per feature.
	//	Nothing is requested while Streamline is not active.
	VkPhysicalDeviceVulkan12Features sl_wanted_12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceVulkan13Features sl_wanted_13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	vk_sl_wanted_features(sl_wanted_12, sl_wanted_13);
	const u32 sl_unsupported_features = vk_feature_bits::EnableSupported(s.f12, sl_wanted_12, s.supported_12) +
		vk_feature_bits::EnableSupported(s.f13, sl_wanted_13, s.supported_13);
	if (0 != sl_unsupported_features)
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: Streamline asked for %u Vulkan 1.2/1.3 feature bit(s) the GPU does not support",
			sl_unsupported_features);

	const BOOL want_robust_buffer = RenderDebug::RobustRequested() ? TRUE : FALSE;
	s.f2.features.robustBufferAccess = (want_robust_buffer && s.supported.robustBufferAccess) ? VK_TRUE : VK_FALSE;
	if (want_robust_buffer && !s.supported.robustBufferAccess)
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: -vkrobust requested but robustBufferAccess is not supported by this device");

	//	One aggregate line: geometryShader/samplerAnisotropy firing here would mean r5_device_suitable and
	//	this query have drifted apart, and fillModeNonSolid/imageCubeArray firing is routine on hardware
	//	missing either. DedicatedOnly because this is a one-shot device-capability record, not an
	//	operator-facing failure.
	if (!has_geometry_shader || !has_sampler_anisotropy || !has_fill_mode_non_solid || !has_image_cube_array ||
	    !has_independent_blend)
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
			"VK: optional features - geometryShader %s, samplerAnisotropy %s, fillModeNonSolid %s, "
			"imageCubeArray %s, independentBlend %s",
			has_geometry_shader ? "yes" : "no",
			has_sampler_anisotropy ? "yes" : "no",
			has_fill_mode_non_solid ? "yes" : "no",
			has_image_cube_array ? "yes" : "no",
			has_independent_blend ? "yes" : "no");
}

void VK_HW::CreateDeviceBaseExtensions(DeviceCreateState& s)
{
	//	Optional decoration-only extensions. DXC's -fspv-reflect (the name-based binding contract) marks
	//	modules with SPV_GOOGLE_hlsl_functionality1 and SPV_GOOGLE_user_type; the matching device
	//	extensions declare those decorations legal and cost nothing at runtime. Enabled when advertised;
	//	without them the modules still work, validation just flags every vkCreateShaderModule.
	static const char* optional_exts[] =
	{
		"VK_GOOGLE_hlsl_functionality1",
		"VK_GOOGLE_user_type",
	};
	s.extensions.assign(r5_device_extensions, r5_device_extensions + std::size(r5_device_extensions));
	//	The write mask (in the blend signature) and fill_mode stay baked into VK_PipelineKey (static in
	//	core Vulkan 1.3): VK_EXT_extended_dynamic_state3 is not enabled.

	has_primitive_shading_rate = FALSE;
	has_custom_border_color = FALSE;
	has_custom_border_color_without_format = FALSE;
	max_custom_border_color_samplers = 0;
	has_vertex_attribute_robustness = FALSE;
	ext_device_fault = FALSE;
	ext_device_fault_vendor_binary = FALSE;
	has_maintenance5 = FALSE;
	gpl_supported = FALSE;
	gpl_fast_link = FALSE;
	gpl_indep_interp = FALSE;
	has_gpl = FALSE;
	has_null_descriptor = false;
	has_robust_image_access2 = false;

	u32 count = 0;
	vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr);
	s.available.resize(count);
	vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, s.available.data());
	ext_google_hlsl_functionality1 = FALSE;
	ext_google_user_type = FALSE;
	for (const char* opt : optional_exts)
	{
		if (s.advertised(opt))
		{
			s.extensions.push_back(opt);
			if (0 == strcmp(opt, "VK_GOOGLE_hlsl_functionality1"))
				ext_google_hlsl_functionality1 = TRUE;
			else if (0 == strcmp(opt, "VK_GOOGLE_user_type"))
				ext_google_user_type = TRUE;
		}
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				"VK: %s not available - SPV_GOOGLE_* words are stripped from the module copy handed to the driver", opt);
	}

	//	VK_EXT_memory_budget. Without it VMA answers vmaGetHeapBudgets from its own bookkeeping: budget =
	//	heapSize * 0.8, usage = the bytes VMA itself has blocked. That knows nothing of the driver's real
	//	commit or of other processes holding VRAM, so it reads "over budget" while allocations still
	//	succeed and then fails with no warning. The texture pressure policy is only as honest as these
	//	numbers, so it wants the driver's.
	if (s.advertised(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME))
	{
		s.extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
		s.have_budget = TRUE;
	}
	else
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: VK_EXT_memory_budget not available - heap pressure falls back to VMA's heapSize heuristic");

	//	VK_EXT_memory_priority / VK_EXT_pageable_device_local_memory. Both extension names must be
	//	advertised before their feature structs may be chained into vkGetPhysicalDeviceFeatures2 (an
	//	unrecognised sType is undefined by spec), so an unadvertised extension's struct is never linked
	//	into the query below. Pageable device-local memory depends on memory priority (see vkHW.h): its
	//	extension is requested, and its feature enabled, only when memory priority's extension and
	//	feature are also TRUE.
	const bool have_memory_priority_ext = s.advertised(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
	const bool have_pageable_ext = s.advertised(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
	if (have_memory_priority_ext || have_pageable_ext)
	{
		VkPhysicalDeviceFeatures2 fq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
		if (have_memory_priority_ext && have_pageable_ext)
		{
			s.mem_priority_feat.pNext = &s.pageable_feat;
			fq.pNext = &s.mem_priority_feat;
		}
		else if (have_memory_priority_ext)
			fq.pNext = &s.mem_priority_feat;
		else
			fq.pNext = &s.pageable_feat;
		vkGetPhysicalDeviceFeatures2(physical_device, &fq);

		if (have_memory_priority_ext && s.mem_priority_feat.memoryPriority)
		{
			s.extensions.push_back(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
			s.mem_priority_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.mem_priority_feat;
			s.want_memory_priority = TRUE;
		}
		if (s.want_memory_priority && have_pageable_ext && s.pageable_feat.pageableDeviceLocalMemory)
		{
			s.extensions.push_back(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
			s.pageable_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.pageable_feat;
			s.want_pageable = TRUE;
		}
	}
	if (!s.want_memory_priority)
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: VK_EXT_memory_priority not available - residency accelerator path stays off, portable streamer unaffected");
	else if (!s.want_pageable)
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: VK_EXT_pageable_device_local_memory not available - memory priority alone still usable, portable streamer unaffected");
}

void VK_HW::CreateDeviceOptionalExtensions(DeviceCreateState& s)
{
	//	Optional extensions. Each is requested only when its extension is advertised and the matching
	//	feature reads TRUE in a query whose structs are chained only for advertised extensions (an unknown
	//	sType in vkGetPhysicalDeviceFeatures2 is undefined). Both depend only on Vulkan 1.3 core, which
	//	r5_device_suitable already required.
	{
		VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
		const bool adv_cbc = s.advertised(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
		VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT var_q{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_ROBUSTNESS_FEATURES_EXT};
		const bool adv_var = s.advertised(VK_EXT_VERTEX_ATTRIBUTE_ROBUSTNESS_EXTENSION_NAME);
		VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate_q{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
		const bool adv_rate = s.advertised(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
		if (adv_cbc || adv_var || adv_rate)
		{
			VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			void** tail = &q2.pNext;
			if (adv_cbc) { *tail = &cbc_q; tail = &cbc_q.pNext; }
			if (adv_var) { *tail = &var_q; tail = &var_q.pNext; }
			if (adv_rate) { *tail = &rate_q; tail = &rate_q.pNext; }
			vkGetPhysicalDeviceFeatures2(physical_device, &q2);
		}
		if (adv_cbc && cbc_q.customBorderColors)
		{
			s.cbc_feat.customBorderColors = VK_TRUE;
			s.cbc_feat.customBorderColorWithoutFormat = cbc_q.customBorderColorWithoutFormat;
			s.cbc_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.cbc_feat;
			s.extensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
			has_custom_border_color = TRUE;
			has_custom_border_color_without_format = cbc_q.customBorderColorWithoutFormat ? TRUE : FALSE;
		}
		//	Robust vertex attribute access: with it the layout builder leaves an unfed VS input undescribed
		//	(it reads (0,0,0,1)); without it the builder adds a stream-0 placeholder (vkVertexLayout.cpp).
		if (adv_var && var_q.vertexAttributeRobustness)
		{
			s.var_feat.vertexAttributeRobustness = VK_TRUE;
			s.var_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.var_feat;
			s.extensions.push_back(VK_EXT_VERTEX_ATTRIBUTE_ROBUSTNESS_EXTENSION_NAME);
			has_vertex_attribute_robustness = TRUE;
		}
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: VK_EXT_vertex_attribute_robustness %s",
			has_vertex_attribute_robustness ? "reported, enabled" : "not enabled (unfed inputs use a stream-0 placeholder)");
		//	A shading rate per primitive, written by the vertex shader. The primitive feature builds on the
		//	pipeline one, so it is both or neither.
		if (adv_rate && rate_q.pipelineFragmentShadingRate && rate_q.primitiveFragmentShadingRate)
		{
			s.rate_feat.pipelineFragmentShadingRate = VK_TRUE;
			s.rate_feat.primitiveFragmentShadingRate = VK_TRUE;
			s.rate_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.rate_feat;
			s.extensions.push_back(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
			has_primitive_shading_rate = TRUE;
		}
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: VK_KHR_fragment_shading_rate %s",
			has_primitive_shading_rate ? "reported, enabled (shaders see R5_SHADING_RATE)"
			                           : "not enabled (a shader that writes SV_ShadingRate is refused)");
	}

	//	VK_EXT_device_fault and maintenance5, same advertise-then-query pattern. Device fault costs
	//	nothing until a device loss, when it names the faulting addresses (ReportDeviceFault). Its vendor
	//	binary is never fetched, so deviceFaultVendorBinary is not enabled; the reported value is only
	//	logged. maintenance5 is core in Vulkan 1.4, where the feature struct is legal to query without the
	//	extension; on a 1.3 device it needs VK_KHR_maintenance5 advertised. VkPhysicalDeviceVulkan14Features
	//	is never chained next to it (R5 does not use it, and chaining both is a VUID).
	{
		VkPhysicalDeviceFaultFeaturesEXT fault_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT};
		const bool adv_fault = s.advertised(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
		VkPhysicalDeviceMaintenance5FeaturesKHR m5_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
		const bool m5_core = device_api_version >= VK_API_VERSION_1_4;
		const bool adv_m5 = m5_core || s.advertised(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
		if (adv_fault || adv_m5)
		{
			VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			void** tail = &q2.pNext;
			if (adv_fault) { *tail = &fault_q; tail = &fault_q.pNext; }
			if (adv_m5) { *tail = &m5_q; tail = &m5_q.pNext; }
			vkGetPhysicalDeviceFeatures2(physical_device, &q2);
		}
		if (adv_fault && fault_q.deviceFault)
		{
			s.fault_feat.deviceFault = VK_TRUE;
			s.fault_feat.deviceFaultVendorBinary = VK_FALSE;
			s.fault_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.fault_feat;
			s.extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
			ext_device_fault = TRUE;
			ext_device_fault_vendor_binary = fault_q.deviceFaultVendorBinary ? TRUE : FALSE;
		}
		if (adv_m5 && m5_q.maintenance5)
		{
			s.m5_feat.maintenance5 = VK_TRUE;
			s.m5_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.m5_feat;
			if (!m5_core)
				s.extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
			has_maintenance5 = TRUE;
		}
	}

	//	VK_EXT_graphics_pipeline_library: the capability is always queried and logged; the extension (and
	//	VK_KHR_pipeline_library, which a library pipeline needs) is enabled only under -vkgpl, and only on a device where linking
	//	is cheap (fastLinking) and a pair of stages from different HLSL structs may differ in interpolation decoration
	//	(independentInterpolationDecoration; the corpus pairs such stages, VK_HW::CreatePatchedFragment). Any other case stays
	//	monolithic, as without the flag. pipelineCreationCacheControl is not enabled: nothing here uses it.
	{
		const bool adv_gpl = s.advertised(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
		const bool adv_lib = s.advertised(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
		VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl_q{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
		VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gpl_props{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
		if (adv_gpl)
		{
			VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			q2.pNext = &gpl_q;
			vkGetPhysicalDeviceFeatures2(physical_device, &q2);
			VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
			p2.pNext = &gpl_props;
			vkGetPhysicalDeviceProperties2(physical_device, &p2);
		}
		gpl_supported = (adv_gpl && gpl_q.graphicsPipelineLibrary) ? TRUE : FALSE;
		gpl_fast_link = (gpl_supported && gpl_props.graphicsPipelineLibraryFastLinking) ? TRUE : FALSE;
		gpl_indep_interp =
		    (gpl_supported && gpl_props.graphicsPipelineLibraryIndependentInterpolationDecoration) ? TRUE : FALSE;
		const bool wanted = xrParams::HasFlag("vkgpl");
		const char* state = "not enabled (-vkgpl absent)";
		if (wanted)
		{
			if (gpl_supported && gpl_fast_link && gpl_indep_interp && adv_lib)
			{
				s.gpl_feat.graphicsPipelineLibrary = VK_TRUE;
				s.gpl_feat.pNext = s.f2.pNext;
				s.f2.pNext = &s.gpl_feat;
				s.extensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
				s.extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
				has_gpl = TRUE;
				state = "enabled (-vkgpl)";
			}
			else
				state = "-vkgpl refused: the device lacks the feature, fast linking, independent interpolation decoration "
				        "or VK_KHR_pipeline_library; pipelines stay monolithic";
		}
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			"VK GPL: advertised %d (pipeline_library %d), feature %d, fastLinking %d, "
			"independentInterpolationDecoration %d, pipelineCreationCacheControl %d; %s",
			int(adv_gpl), int(adv_lib), int(gpl_q.graphicsPipelineLibrary), int(gpl_fast_link),
			int(gpl_indep_interp), int(s.supported_13.pipelineCreationCacheControl), state);
	}

	//	VK_KHR_robustness2, or its EXT predecessor (one struct, one sType; only the extension name
	//	differs). robustImageAccess2 makes an out-of-bounds image load return zero in every component, as
	//	D3D11 does, where robustImageAccess alone allows (0,0,0,1) or any value inside the image.
	//	nullDescriptor lets a descriptor be VK_NULL_HANDLE and read as zero, like an unbound D3D11 view.
	//	robustBufferAccess2 stays off: it requires robustBufferAccess, which only -vkrobust turns on.
	//	robustImageAccess2 requires robustImageAccess (copied above), so it is asked for only when that is
	//	on. Each feature is enabled only where reported; neither being reported leaves the extension out.
	{
		const char* rb2_name = s.advertised(VK_KHR_ROBUSTNESS_2_EXTENSION_NAME) ? VK_KHR_ROBUSTNESS_2_EXTENSION_NAME
		    : s.advertised(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME)                  ? VK_EXT_ROBUSTNESS_2_EXTENSION_NAME
		                                                                      : nullptr;
		if (rb2_name)
		{
			VkPhysicalDeviceRobustness2FeaturesKHR rb2_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_KHR};
			VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			q2.pNext = &rb2_q;
			vkGetPhysicalDeviceFeatures2(physical_device, &q2);
			const bool image2 = rb2_q.robustImageAccess2 && s.f13.robustImageAccess;
			const bool null_desc = rb2_q.nullDescriptor;
			if (image2 || null_desc)
			{
				s.rb2_feat.robustImageAccess2 = image2 ? VK_TRUE : VK_FALSE;
				s.rb2_feat.nullDescriptor = null_desc ? VK_TRUE : VK_FALSE;
				s.rb2_feat.pNext = s.f2.pNext;
				s.f2.pNext = &s.rb2_feat;
				s.extensions.push_back(rb2_name);
				has_robust_image_access2 = image2;
				has_null_descriptor = null_desc;
			}
		}
	}

	//	FidelityFX upscaler extensions, same advertise-then-query pattern: a feature struct is chained into
	//	the query only for an advertised extension, and the extension is requested only when its feature
	//	reads TRUE. float8 needs the shaderFloat16 bit copied above; its cooperative matrix half is only
	//	requested together with the cooperative matrix extension. The FSR 4 compute shaders declare
	//	ComputeDerivativeGroup*KHR (VUID-VkShaderModuleCreateInfo-pCode-08740/08742).
	{
		VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
		const bool adv_coop = s.advertised(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
		VkPhysicalDeviceShaderFloat8FeaturesEXT float8_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
		const bool adv_f8 = s.advertised(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
		VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_q{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
		const bool adv_csd = s.advertised(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
		if (adv_coop || adv_f8 || adv_csd)
		{
			VkPhysicalDeviceFeatures2 q2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			void** tail = &q2.pNext;
			if (adv_coop) { *tail = &coop_q; tail = &coop_q.pNext; }
			if (adv_f8) { *tail = &float8_q; tail = &float8_q.pNext; }
			if (adv_csd) { *tail = &csd_q; tail = &csd_q.pNext; }
			vkGetPhysicalDeviceFeatures2(physical_device, &q2);
		}
		if (adv_coop && coop_q.cooperativeMatrix)
		{
			s.coop_feat.cooperativeMatrix = VK_TRUE;
			s.coop_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.coop_feat;
			s.extensions.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
			s.upscaler_coop_matrix = TRUE;
		}
		if (adv_csd && (csd_q.computeDerivativeGroupQuads || csd_q.computeDerivativeGroupLinear))
		{
			s.csd_feat.computeDerivativeGroupQuads = csd_q.computeDerivativeGroupQuads;
			s.csd_feat.computeDerivativeGroupLinear = csd_q.computeDerivativeGroupLinear;
			s.csd_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.csd_feat;
			s.extensions.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
			s.upscaler_derivatives = TRUE;
		}
		if (adv_f8 && float8_q.shaderFloat8 && s.f12.shaderFloat16)
		{
			s.float8_feat.shaderFloat8 = VK_TRUE;
			s.float8_feat.shaderFloat8CooperativeMatrix =
				(s.upscaler_coop_matrix && float8_q.shaderFloat8CooperativeMatrix) ? VK_TRUE : VK_FALSE;
			s.float8_feat.pNext = s.f2.pNext;
			s.f2.pNext = &s.float8_feat;
			s.extensions.push_back(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
			s.upscaler_float8 = TRUE;
		}
	}
}

void VK_HW::CreateDeviceFinalExtensions(DeviceCreateState& s)
{
	//	GPU crash breadcrumbs: strictly opt-in (-gpu_breadcrumbs), never implied by -dxdebug or validation.
	//	NV checkpoints first (no buffer, no feature struct), AMD buffer markers second; neither advertised
	//	leaves the mode Off and says so. Neither extension needs a feature bit.
	breadcrumb_mode = EGpuBreadcrumbs::Off;
	if (RenderDebug::BreadcrumbsRequested())
	{
		if (s.advertised(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME))
		{
			s.extensions.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
			breadcrumb_mode = EGpuBreadcrumbs::NvCheckpoint;
		}
		else if (s.advertised(VK_AMD_BUFFER_MARKER_EXTENSION_NAME))
		{
			s.extensions.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
			breadcrumb_mode = EGpuBreadcrumbs::AmdMarker;
		}
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: -gpu_breadcrumbs requested but neither VK_NV_device_diagnostic_checkpoints nor "
				"VK_AMD_buffer_marker is advertised; the core vkCmdFillBuffer fallback is not implemented "
				"(it needs a scope-ending barrier that would distort timing) - breadcrumbs off");
	}

#if XR_PROFILER_ENABLED
	//	Calibrated timestamps keep the Tracy GPU timeline aligned with the CPU clock (vkGpuProfiler.cpp).
	//	Only a profiled build asks for one, so an ordinary run enables nothing extra. The EXT form is
	//	preferred; the KHR form (the same entry points) is the fallback. Neither needs a feature bit.
	ext_calibrated_timestamps = false;
	ext_calibrated_timestamps_khr = false;
	if (s.advertised(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
	{
		s.extensions.push_back(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
		ext_calibrated_timestamps = true;
	}
	else if (s.advertised(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
	{
		s.extensions.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
		ext_calibrated_timestamps_khr = true;
	}
#endif

	//	Added last so a name an earlier request already holds (VK_KHR_push_descriptor) is not listed twice.
	//	`extensions` keeps pointers into Streamline's list, which outlives vkCreateDevice. That list never
	//	names an extension a core 1.2 feature replaces (the EXT and KHR forms of buffer device address,
	//	which VUID-VkDeviceCreateInfo-pNext-04748 forbids beside the core feature), so nothing is filtered.
	const xr_string sl_missing_device_extensions =
		r5_append_wanted_extensions(s.extensions, vk_sl_wanted_device_extensions(), s.available);
	if (!sl_missing_device_extensions.empty())
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: Streamline asked for device extensions the GPU does not advertise (%s)",
			sl_missing_device_extensions.c_str());
}

BOOL VK_HW::CreateDeviceLogical(DeviceCreateState& s)
{
	VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	ci.pNext = &s.f2;
	ci.queueCreateInfoCount = s.queue_count;
	ci.pQueueCreateInfos = s.queues;
	ci.enabledExtensionCount = u32(s.extensions.size());
	ci.ppEnabledExtensionNames = s.extensions.data();

	VkResult res = vkCreateDevice(physical_device, &ci, nullptr, &device);
	if (VK_SUCCESS != res)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkCreateDevice failed (%d)", res);
		return FALSE;
	}

	vkGetDeviceQueue(device, queue_family_graphics, 0, &queue_graphics);
	//	Calibrated timestamps: EXT and KHR share their signatures, so one pointer type serves both. The
	//	physical-device query is an instance-level entry point, the timestamp read a device-level one.
	pfnGetPhysicalDeviceCalibrateableTimeDomains = nullptr;
	pfnGetCalibratedTimestamps = nullptr;
	if (ext_calibrated_timestamps || ext_calibrated_timestamps_khr)
	{
		const bool ext = ext_calibrated_timestamps;
		pfnGetPhysicalDeviceCalibrateableTimeDomains = (PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)
			vkGetInstanceProcAddr(instance, ext ? "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT"
			                                    : "vkGetPhysicalDeviceCalibrateableTimeDomainsKHR");
		pfnGetCalibratedTimestamps = (PFN_vkGetCalibratedTimestampsEXT)
			vkGetDeviceProcAddr(device, ext ? "vkGetCalibratedTimestampsEXT" : "vkGetCalibratedTimestampsKHR");
		if (!pfnGetPhysicalDeviceCalibrateableTimeDomains || !pfnGetCalibratedTimestamps)
		{
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				"VK: calibrated timestamps %s enabled but an entry point did not resolve - GPU timeline stays uncalibrated",
				ext ? "(EXT)" : "(KHR)");
			pfnGetPhysicalDeviceCalibrateableTimeDomains = nullptr;
			pfnGetCalibratedTimestamps = nullptr;
			ext_calibrated_timestamps = false;
			ext_calibrated_timestamps_khr = false;
		}
	}
	{
		xr_vector<const char*> sl_instance_names;
		sl_instance_names.reserve(instance_extensions_enabled.size());
		for (const xr_string& name : instance_extensions_enabled)
			sl_instance_names.push_back(name.c_str());
		VK_SlDeviceFacts facts;
		facts.instance = instance;
		facts.physical_device = physical_device;
		facts.device = device;
		facts.graphics_queue_family = queue_family_graphics;
		facts.graphics_queue_index = 0;
		facts.instance_extensions = &sl_instance_names;
		facts.device_extensions = &s.extensions;
		facts.features12 = &s.f12;
		facts.features13 = &s.f13;
		vk_sl_device_created(facts);
	}
	return TRUE;
}

void VK_HW::CreateDeviceReportFeatures(DeviceCreateState& s)
{
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK: device created, graphics family %u", queue_family_graphics);

	//	Enabled feature set, one line, so a validation report naming a missing feature (VUID ...01079
	//	family) can be checked against what was asked for.
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		"VK: enabled features - robustBufferAccess %d (-vkrobust), robustImageAccess %d, textureCompressionBC %d, "
		"samplerMirrorClampToEdge %d, shaderImageGatherExtended %d, depthClamp %d, fragmentStoresAndAtomics %d, "
		"tessellationShader %d, geometryShader %d, samplerAnisotropy %d, fillModeNonSolid %d, imageCubeArray %d, "
		"shaderClipDistance %d, maintenance4 %d, occlusionQueryPrecise %d, robustImageAccess2 %d, nullDescriptor %d",
		int(s.f2.features.robustBufferAccess), int(s.f13.robustImageAccess), int(s.f2.features.textureCompressionBC),
		int(s.f12.samplerMirrorClampToEdge), int(s.f2.features.shaderImageGatherExtended), int(s.f2.features.depthClamp),
		int(s.f2.features.fragmentStoresAndAtomics), int(s.f2.features.tessellationShader), int(s.f2.features.geometryShader),
		int(s.f2.features.samplerAnisotropy), int(s.f2.features.fillModeNonSolid), int(s.f2.features.imageCubeArray),
		int(s.f2.features.shaderClipDistance), int(s.f13.maintenance4), int(s.f2.features.occlusionQueryPrecise),
		int(s.rb2_feat.robustImageAccess2), int(s.rb2_feat.nullDescriptor));

	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: upscaler feature set - shaderInt16 %d, 16bit storage %d/%d, 8bit storage %d/%d, shaderFloat16 %d, "
		"shaderInt8 %d, separateDepthStencilLayouts %d, subgroupExtendedTypes %d, memoryModel %d/%d, "
		"bufferDeviceAddress %d, partiallyBound %d, ssboArrayNonUniform %d, subgroupSizeControl %d, "
		"computeFullSubgroups %d, integerDotProduct %d, cooperativeMatrix %d, shaderFloat8 %d (coopmat %d), "
		"computeShaderDerivatives %d",
		int(s.f2.features.shaderInt16), int(s.f11.storageBuffer16BitAccess), int(s.f11.uniformAndStorageBuffer16BitAccess),
		int(s.f12.storageBuffer8BitAccess), int(s.f12.uniformAndStorageBuffer8BitAccess), int(s.f12.shaderFloat16),
		int(s.f12.shaderInt8), int(s.f12.separateDepthStencilLayouts), int(s.f12.shaderSubgroupExtendedTypes),
		int(s.f12.vulkanMemoryModel), int(s.f12.vulkanMemoryModelDeviceScope), int(s.f12.bufferDeviceAddress),
		int(s.f12.descriptorBindingPartiallyBound), int(s.f12.shaderStorageBufferArrayNonUniformIndexing),
		int(s.f13.subgroupSizeControl), int(s.f13.computeFullSubgroups), int(s.f13.shaderIntegerDotProduct),
		int(s.upscaler_coop_matrix), int(s.upscaler_float8), int(s.float8_feat.shaderFloat8CooperativeMatrix),
		int(s.upscaler_derivatives));

	ext_memory_priority = s.want_memory_priority;
	ext_pageable_device_local_memory = s.want_pageable;

	if (has_custom_border_color)
	{
		VkPhysicalDeviceCustomBorderColorPropertiesEXT cbc_props{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
		VkPhysicalDeviceProperties2 cbc_p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		cbc_p2.pNext = &cbc_props;
		vkGetPhysicalDeviceProperties2(physical_device, &cbc_p2);
		max_custom_border_color_samplers = cbc_props.maxCustomBorderColorSamplers;
	}
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		"VK: API instance %u.%u device %u.%u; hostQueryReset %d; "
		"custom_border_color %d (without_format %d, max samplers %u); "
		"deviceFault %d (vendor binary %d); maintenance5 %d",
		VK_VERSION_MAJOR(instance_api_version), VK_VERSION_MINOR(instance_api_version),
		VK_VERSION_MAJOR(device_api_version), VK_VERSION_MINOR(device_api_version),
		int(has_host_query_reset), int(has_custom_border_color),
		int(has_custom_border_color_without_format), max_custom_border_color_samplers,
		int(ext_device_fault), int(ext_device_fault_vendor_binary), int(has_maintenance5));

	//	vkSetDeviceMemoryPriorityEXT is deliberately not loaded: nothing sets a per-allocation priority at
	//	runtime. The extension/feature stay enabled so the driver may page device-local memory.
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: memoryPriority=%d pageableDeviceLocal=%d", ext_memory_priority, ext_pageable_device_local_memory);
}

BOOL VK_HW::CreateDevicePushDescriptors()
{
	// Push descriptors. The loader exports core entry points statically but not extension ones, so this
	// comes through vkGetDeviceProcAddr even though the extension is in g_DeviceExtensions. VK_KHR_push_
	// descriptor is core in Vulkan 1.4: on a device that negotiated 1.4 (device_api_version) the core
	// entry point is resolved first (same signature and semantics, and it keeps working once the extension
	// is no longer enabled); the KHR name is the fallback for 1.3 devices and for a 1.4 driver that does
	// not export the core name. The extension stays in g_DeviceExtensions either way, so the core call is
	// always legal.
	vkCmdPushDescriptorSet = nullptr;
	const char* push_entry = "vkCmdPushDescriptorSetKHR";
	if (device_api_version >= VK_API_VERSION_1_4)
	{
		vkCmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)
			vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSet");
		if (vkCmdPushDescriptorSet)
			push_entry = "vkCmdPushDescriptorSet (core 1.4)";
	}
	if (!vkCmdPushDescriptorSet)
		vkCmdPushDescriptorSet = (PFN_vkCmdPushDescriptorSetKHR)
			vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSetKHR");

	VkPhysicalDevicePushDescriptorPropertiesKHR push_props{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
	VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
	props2.pNext = &push_props;
	vkGetPhysicalDeviceProperties2(physical_device, &props2);
	max_push_descriptors = push_props.maxPushDescriptors;

	if (!vkCmdPushDescriptorSet || 0 == max_push_descriptors)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: push descriptors unavailable (entry %s, limit %u) - update your GPU driver "
			"(current drivers provide VK_KHR_push_descriptor; some older Radeon drivers do not)",
		    vkCmdPushDescriptorSet ? "ok" : "missing", max_push_descriptors);
		return FALSE;
	}
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: push descriptors via %s, up to %u per set", push_entry, max_push_descriptors);

	//	-vkcbdyn. A dynamic descriptor has a fixed range, so the ring must be able to hand out the D3D11 maximum
	//	cbuffer size (64 KB) as one range.
	cb_dyn_cap = 0;
	cb_dyn_range = 0;
	if (xrParams::HasFlag("vkcbdyn"))
	{
		const VkPhysicalDeviceLimits& limits = physical_device_props.limits;
		constexpr VkDeviceSize k_range = 65536;
		const u32 cap = _min(R5_CB_MAX_STAGE_DYN, limits.maxDescriptorSetUniformBuffersDynamic / 2);
		const char* off_reason = nullptr;
		if (limits.maxUniformBufferRange < k_range)
			off_reason = "maxUniformBufferRange below 64 KB";
		else if (0 == cap)
			off_reason = "maxDescriptorSetUniformBuffersDynamic below 2";
		if (!off_reason)
		{
			cb_dyn_cap = cap;
			cb_dyn_range = k_range;
		}
		if (off_reason)
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK cbdyn: OFF (%s)", off_reason);
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK cbdyn: ON cap/stage %u range %llu (limit %u)", cb_dyn_cap, (unsigned long long)cb_dyn_range,
				limits.maxDescriptorSetUniformBuffersDynamic);
	}
	return TRUE;
}

BOOL VK_HW::CreateDeviceDepthStencilFormat()
{
	// Depth-stencil: one format everywhere (see the header), confirmed against the device rather than
	// trusted. The depth buffer is sampled as well as rendered into (depth reconstruction, shadow maps,
	// the 3DSS depth snapshot) and shadow lookups are filtered, so the format must expose SAMPLED_IMAGE
	// and SAMPLED_IMAGE_FILTER_LINEAR as well as DEPTH_STENCIL_ATTACHMENT. A candidate with all three
	// wins; failing that, one with attachment + sampled is accepted with a warning (unfiltered lookups
	// still work); failing that, device creation fails.
	constexpr VkFormatFeatureFlags k_attach = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT;
	constexpr VkFormatFeatureFlags k_sampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
	constexpr VkFormatFeatureFlags k_linear = VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	const VkFormat candidates[] = {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT};
	VkFormatFeatureFlags cand_features[2] = {};
	for (u32 i = 0; i < 2; ++i)
	{
		VkFormatProperties cp{};
		vkGetPhysicalDeviceFormatProperties(physical_device, candidates[i], &cp);
		cand_features[i] = cp.optimalTilingFeatures;
	}
	VkFormat chosen = VK_FORMAT_UNDEFINED;
	VkFormatFeatureFlags chosen_features = 0;
	for (u32 i = 0; i < 2 && VK_FORMAT_UNDEFINED == chosen; ++i)
		if ((cand_features[i] & (k_attach | k_sampled | k_linear)) == (k_attach | k_sampled | k_linear))
		{
			chosen = candidates[i];
			chosen_features = cand_features[i];
		}
	for (u32 i = 0; i < 2 && VK_FORMAT_UNDEFINED == chosen; ++i)
		if ((cand_features[i] & (k_attach | k_sampled)) == (k_attach | k_sampled))
		{
			chosen = candidates[i];
			chosen_features = cand_features[i];
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: depth-stencil format %u lacks SAMPLED_IMAGE_FILTER_LINEAR - filtered depth/shadow lookups are invalid on this device",
				u32(chosen));
		}
	if (VK_FORMAT_UNDEFINED == chosen)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: no usable depth-stencil format (D32_SFLOAT_S8_UINT features 0x%X, D24_UNORM_S8_UINT features 0x%X; "
			"need DEPTH_STENCIL_ATTACHMENT + SAMPLED_IMAGE)",
			u32(cand_features[0]), u32(cand_features[1]));
		return FALSE;
	}
	if (chosen != depth_stencil_format)
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: D32_SFLOAT_S8_UINT is not attachment+sampled here (features 0x%X), falling back to D24_UNORM_S8_UINT",
			u32(cand_features[0]));
	depth_stencil_format = chosen;
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: depth-stencil format %u verified - attachment=%d sampled=%d filter_linear=%d (D32_SFLOAT_S8_UINT features 0x%X)",
		u32(chosen), (chosen_features & k_attach) ? 1 : 0, (chosen_features & k_sampled) ? 1 : 0,
		(chosen_features & k_linear) ? 1 : 0, u32(cand_features[0]));

	// D32_SFLOAT depth-only capability, logged for diagnostics (see vkHW.h). The spec guarantees only
	// "X8_D24_UNORM_PACK32 or D32_SFLOAT, at least one", so it is queried. The shadow-map format choice
	// (r5_shadow_depth_format in vkSH_RT.cpp) re-queries the device for the stricter
	// attach+sample+linear-filter set; neither member is read for it, and depth_stencil_format is not
	// changed here.
	VkFormatProperties d32_only_props{};
	vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_D32_SFLOAT, &d32_only_props);
	depth_only_d32_attachment_capable =
		0 != (d32_only_props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT);
	depth_only_d32_sampled_capable =
		0 != (d32_only_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);

	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: depth-stencil format %u | D32_SFLOAT depth-only: attachment=%d sampled=%d (diagnostic; shadow format re-checked in vkSH_RT.cpp)",
		depth_stencil_format, depth_only_d32_attachment_capable, depth_only_d32_sampled_capable);
	return TRUE;
}

BOOL VK_HW::CreateDeviceAllocator(DeviceCreateState& s)
{
	VmaAllocatorCreateInfo aci{};
	aci.physicalDevice = physical_device;
	aci.device = device;
	aci.instance = instance;
	aci.vulkanApiVersion = VK_API_VERSION_1_3;
	if (s.have_budget)
		aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	//	VK_EXT_memory_priority only, independent of the pageable half: VMA uses this flag to pass
	//	VkMemoryPriorityAllocateInfoEXT at allocation time, honouring VmaAllocationCreateInfo::priority for
	//	dedicated allocations only. Render targets, textures and the per-frame rings set their priorities.
	if (ext_memory_priority)
		aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
	u64 real_heap_size = 0;
	const u32 heap_index = r5_vk_largest_device_local_heap(physical_device, &real_heap_size);
	if (vmaCreateAllocator(&aci, &vma_allocator) != VK_SUCCESS)
	{
		RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vmaCreateAllocator failed");
		return FALSE;
	}
	device_local_heap_index = heap_index;
	device_local_heap_size = real_heap_size;
	RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: VMA allocator created");
	InitBreadcrumbs(); // no-op unless -gpu_breadcrumbs negotiated a mechanism above
	InitDeviceFault(); // no-op unless CreateDevice negotiated VK_EXT_device_fault
	return TRUE;
}

BOOL VK_HW::CreateDevicePoolsAndDefaults()
{
	{
		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		//	One pool on the graphics family for every load-time one-shot: render-target transitions,
		//	texture uploads, static buffers.
		pci.queueFamilyIndex = queue_family_graphics;
		//	upload_timeline, alongside upload_pool (see the member's comment in vkHW.h for why a timeline
		//	semaphore lets its waiter release queue_guard before waiting).
		VkSemaphoreTypeCreateInfo uti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
		uti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		uti.initialValue = 0;
		VkSemaphoreCreateInfo usci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		usci.pNext = &uti;
		if (VK_SUCCESS != vkCreateCommandPool(device, &pci, nullptr, &upload_pool) ||
			VK_SUCCESS != vkCreateSemaphore(device, &usci, nullptr, &upload_timeline))
		{
			RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: upload pool/timeline creation failed");
			return FALSE;
		}
		upload_timeline_next = 0;
		m_upload_submitted = 0;
		m_upload_closed_count = 0;
		m_upload_failed_count = 0;
		m_upload_dead = false;
	}

	//	Occlusion query pool. Non-precise occlusion queries (control flags 0 at vkCmdBeginQuery) need no
	//	device feature (occlusionQueryPrecise is only for VK_QUERY_CONTROL_PRECISE_BIT, set only when the
	//	feature was enabled above) and every graphics-capable queue family supports them, so there is no
	//	capability gate, unlike the timestamp pool above. A non-precise query may report any non-zero
	//	count for "visible" (a driver boolean), so no sample-count threshold may be applied to its result.
	//	Creation failure leaves the pool null: every Occq* primitive then no-ops and reports
	//	"unavailable", and callers fail open.
	{
		VkQueryPoolCreateInfo oci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		oci.queryType = VK_QUERY_TYPE_OCCLUSION;
		oci.queryCount = R5_FRAMES_IN_FLIGHT * R5_OCCQ_PER_SLOT;
		OccqClearBookkeeping();
		if (VK_SUCCESS != vkCreateQueryPool(device, &oci, nullptr, &occq_pool))
		{
			occq_pool = VK_NULL_HANDLE;
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: occlusion query pool creation failed - hardware occlusion culling unavailable (callers fail open)");
		}
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK: occlusion query pool created, %u frames x %u queries", R5_FRAMES_IN_FLIGHT, R5_OCCQ_PER_SLOT);
	}

	//	Fallback buffer + views for unpopulated buffer descriptors (vkHW.h). Host-visible so the 16 zero
	//	bytes are written in place (no staging/barrier); creation failure leaves the handles null, which
	//	callers treat as "skip the draw".
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = 16;
		bci.usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT |
			VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo vaci{};
		vaci.usage = VMA_MEMORY_USAGE_AUTO;
		vaci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo vai{};
		bool dummy_ok = VK_SUCCESS == vmaCreateBuffer(vma_allocator, &bci, &vaci, &dummy_buffer, &dummy_buffer_alloc, &vai);
		if (dummy_ok && vai.pMappedData)
		{
			memset(vai.pMappedData, 0, 16);
			vmaFlushAllocation(vma_allocator, dummy_buffer_alloc, 0, VK_WHOLE_SIZE);
		}
		else if (dummy_ok)
			dummy_ok = false; // not mappable: cannot guarantee zeroed contents
		if (dummy_ok)
			SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(dummy_buffer)), "fallback zero buffer");
		auto make_view = [&](VkFormat fmt, VkBufferView& out) {
			VkBufferViewCreateInfo vci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
			vci.buffer = dummy_buffer;
			vci.format = fmt;
			vci.offset = 0;
			vci.range = VK_WHOLE_SIZE;
			if (VK_SUCCESS != vkCreateBufferView(device, &vci, nullptr, &out))
			{
				out = VK_NULL_HANDLE;
				return false;
			}
			return true;
		};
		if (dummy_ok)
			dummy_ok = make_view(VK_FORMAT_R32G32B32A32_SFLOAT, dummy_texel_view_uniform) &&
				make_view(VK_FORMAT_R32G32B32A32_SFLOAT, dummy_texel_view_storage) &&
				make_view(VK_FORMAT_R32_UINT, dummy_texel_view_uint) &&
				make_view(VK_FORMAT_R32_SINT, dummy_texel_view_sint);
		if (!dummy_ok)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: dummy buffer / texel views unavailable - draws with unwritten buffer SRV/UAV are skipped");
			DestroyDummyBuffer();
		}
	}
	return TRUE;
}

void VK_HW::DestroyDevice()
{
	FrameLoopVK.WaitAsyncPresentIdle(); // async present: the device idle below must not overlap a present
	r5_swapchain_backoff_reset();
	hdr10_suppressed = FALSE; // a new device gets a fresh chance at HDR10
	//	The summary waits for a quiet spell, which a run that ends right after its last pipeline never gets.
	PollFxcLinkSummary(true);
	//	One idle wait up front: everything below is destroyed against an idle device. Not WaitIdle(): its
	//	drain would flush the open upload batch, and DestroyStagingRing below discards that batch on
	//	purpose because the resources it names may already be destroyed.
	if (VK_NULL_HANDLE != device)
	{
		IdleDeviceLocked("DestroyDevice");
		//	Tracy's query pool and its readback state go while the device is idle and still exists.
		vkGpuProfiler::Destroy();
	}
	//	The staging ring (and asynchronously submitted upload work) must be retired against an idle device
	//	before any of its pool/semaphore/VMA owners below go away. Unlike VK_FrameLoop::Destroy this
	//	discards the open upload batch instead of flushing it (see the policy note there).
	DestroyStagingRing();
	DestroyAllStaticBuffers();
	if (upload_timeline)
	{
		vkDestroySemaphore(device, upload_timeline, nullptr);
		upload_timeline = VK_NULL_HANDLE;
	}
	if (upload_pool)
	{
		vkDestroyCommandPool(device, upload_pool, nullptr);
		upload_pool = VK_NULL_HANDLE;
	}
	//	Deferred shader-module destroys: the device is idle, so no pipeline build can still read them.
	FlushRetiredShaderModules(TRUE);
	//	Fallback buffer + views die with the device, ahead of the allocator.
	DestroyDummyBuffer();
	//	Occlusion pool: after the idle wait (no command buffer can still reference it) and before
	//	vkDestroyDevice. The slot bookkeeping and result cache die with it: they describe queries of the
	//	pool that is going away.
	if (occq_pool)
	{
		vkDestroyQueryPool(device, occq_pool, nullptr);
		occq_pool = VK_NULL_HANDLE;
	}
	OccqClearBookkeeping();
	GpuPhaseTimerVK.Destroy();
	DestroySwapchain();
	ShutdownBreadcrumbs(); // its marker buffer must go before the allocator
	ShutdownDeviceFault();
	if (vma_allocator)
	{
		vmaDestroyAllocator(vma_allocator);
		vma_allocator = VK_NULL_HANDLE;
		device_local_heap_index = 0;
		device_local_heap_size = 0;
	}
	//	After the swapchain, which dies through Streamline's proxy, and before the device it was given.
	//	From here on WsiVK holds the native calls again for the surface and instance below.
	vk_sl_shutdown();
	if (VK_NULL_HANDLE != device)
	{
		vkDestroyDevice(device, nullptr);
		device = VK_NULL_HANDLE;
	}
	//	Every module died with the device; their handles mean nothing to the next one. m_module_uid_next
	//	keeps counting.
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		m_module_records.clear();
	}
	// Residency accelerator capability state, and the function pointer it gates, are valid only for the
	// device that just went away.
	ext_memory_priority = FALSE;
	ext_pageable_device_local_memory = FALSE;
	ext_device_fault = FALSE;
	ext_device_fault_vendor_binary = FALSE;
	has_maintenance5 = FALSE;
	gpl_supported = FALSE;
	gpl_fast_link = FALSE;
	gpl_indep_interp = FALSE;
	has_gpl = FALSE;
	has_null_descriptor = false;
	has_robust_image_access2 = false;
	ext_calibrated_timestamps = false;
	ext_calibrated_timestamps_khr = false;
	pfnGetPhysicalDeviceCalibrateableTimeDomains = nullptr;
	pfnGetCalibratedTimestamps = nullptr;
	//	Queues belong to the device that just died, and the shader feature flags describe it.
	queue_graphics = VK_NULL_HANDLE;
	has_shader_float64 = FALSE;
	has_shader_int64 = FALSE;
	has_shader_resource_min_lod = FALSE;
	has_shader_cull_distance = FALSE;
	has_shader_clip_distance = FALSE;
	has_sample_rate_shading = FALSE;
	has_shader_image_gather_extended = FALSE;
	if (VK_NULL_HANDLE != surface)
	{
		WsiVK.DestroySurfaceKHR(instance, surface, nullptr);
		surface = VK_NULL_HANDLE;
	}
	//	A pending surface rebuild belongs to the device that just went away. CreateDevice() creates its own
	//	fresh surface, so a stale TRUE would make the next RecreateSwapchain() needlessly tear down and
	//	rebuild that good surface.
	surface_recreate_pending = FALSE;
	if (VK_NULL_HANDLE != debug_messenger)
	{
		auto destroy = (PFN_vkDestroyDebugUtilsMessengerEXT)
			vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT");
		if (destroy)
			destroy(instance, debug_messenger, nullptr);
		debug_messenger = VK_NULL_HANDLE;
	}
	//	The crash handler reads device/frame state; it must not outlive them.
	r5_crash_handler_remove();
	//	Instance-level entry points die with the instance.
	ext_debug_utils = false;
	if (VK_NULL_HANDLE != instance)
	{
		vkDestroyInstance(instance, nullptr);
		instance = VK_NULL_HANDLE;
	}
}

BOOL VK_HW::test_hw()
{
	//	First Vulkan call of the process (CEngineAPI::CreateRendererList): the loader must be probed here,
	//	before any delay-loaded vk* thunk runs.
	if (!r5_vulkan_loader_available())
		return FALSE;

	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.apiVersion = VK_API_VERSION_1_3;
	VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	ci.pApplicationInfo = &app;

	VkInstance probe = VK_NULL_HANDLE;
	const VkResult create_res = vkCreateInstance(&ci, nullptr, &probe);
	if (VK_SUCCESS != create_res)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: probe vkCreateInstance failed (%d) - no usable Vulkan driver/loader, R5 unavailable", int(create_res));
		return FALSE;
	}

	u32 count = 0;
	vkEnumeratePhysicalDevices(probe, &count, nullptr);
	xr_vector<VkPhysicalDevice> devices(count);
	if (count)
		vkEnumeratePhysicalDevices(probe, &count, devices.data());
	if (0 == count)
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: probe found no Vulkan physical devices - R5 unavailable");

	//	Same verdict the real selection applies, minus the window-surface check (there is no window yet): a
	//	software renderer counts only when -vkdevice names a device, so this cannot green-light a machine
	//	the device selection would then reject.
	const bool allow_cpu = r5_parse_vkdevice_override().active;
	BOOL suitable = FALSE;
	for (u32 i = 0; i < count; ++i)
	{
		VkPhysicalDeviceProperties props;
		vkGetPhysicalDeviceProperties(devices[i], &props);
		string256 why{};
		if (r5_candidate_usable(devices[i], allow_cpu, VK_NULL_HANDLE, why, sizeof(why)))
			suitable = TRUE;
		else
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: probe: GPU [%u] [vendor:%04X] %s (Vulkan %u.%u.%u) rejected - %s",
				i, props.vendorID, props.deviceName,
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), why);
	}

	vkDestroyInstance(probe, nullptr);
	return suitable;
}
