//	vkStreamline.cpp : NVIDIA Streamline behind vkStreamline.h (DLSS Super Resolution, Reflex, PC latency markers).
//	Every Streamline type stays in this file.
//
//	Streamline runs in its manual-hooking mode: the renderer keeps the native Vulkan loader and its own
//	instance and device creation, and only the swapchain, present and wait-idle calls in WsiVK are routed
//	through Streamline's proxies; surface creation and destruction stay native. The extensions and features
//	Streamline asks for are collected from slGetFeatureRequirements and handed to the caller, as the programming
//	guide asks for hosts that do not use the vkCreateInstance and vkCreateDevice proxies.
//
//	Constants that say "R4" are the values the DX11 wrapper (NGXWrapper.cpp) ships with.

#include "stdafx.h"
#include "vkStreamline.h"
#include "vkUpscaler.h"
#include "vkLog.h"
#include "vkDebugGate.h"

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdarg>
#include <cstddef>
#include <shared_mutex>

#include "sl_helpers.h"
#include "sl_helpers_vk.h"

// ---------------------------------------------------------------------------
// WsiVK
// ---------------------------------------------------------------------------

namespace
{
constexpr VK_WsiCalls kNativeWsi = {
    vkCreateWin32SurfaceKHR,
    vkDestroySurfaceKHR,
    vkCreateSwapchainKHR,
    vkDestroySwapchainKHR,
    vkGetSwapchainImagesKHR,
    vkAcquireNextImageKHR,
    vkQueuePresentKHR,
    vkDeviceWaitIdle,
};
} // namespace

VK_WsiCalls WsiVK = kNativeWsi;

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

namespace
{
constexpr u32 kNvidiaVendorId = 0x10DE;
constexpr uint32_t kApplicationId = 231313132; //	R4's id
constexpr uint32_t kViewportId = 0;            //	R4 runs one viewport

//	Each kind of runtime failure is logged once until Streamline is shut down.
enum class Failure : u32
{
	SetOptions,
	SetConstants,
	SetTags,
	Evaluate,
	OutOfVram,
	FreeResources,
	NoFrameToken,
	ReflexOptions,
	ReflexSleep,
	Marker,
};

//	What one feature asked for through slGetFeatureRequirements, copied because Streamline frees its strings
//	in slShutdown.
struct FeatureNeeds
{
	xr_vector<xr_string> instance_extensions;
	xr_vector<xr_string> device_extensions;
	xr_vector<xr_string> features12;
	xr_vector<xr_string> features13;
	const char* unusable_reason = nullptr; //	why the requirements make the feature unusable here, or null
};

struct FeatureState
{
	sl::Feature id;
	const char* name;
	FeatureNeeds needs;
	bool adapter_ok = false;         //	the selected adapter supports it
	bool needs_met = false;          //	the created instance and device have what it asked for
	bool ready = false;              //	usable on the created device
	bool unavailable_logged = false; //	the reason it is unavailable was logged

	FeatureState(sl::Feature feature, const char* feature_name) : id(feature), name(feature_name) {}
};

struct AdapterIdentity
{
	u32 vendor_id = 0;
	bool luid_valid = false;
	uint8_t luid[VK_LUID_SIZE] = {};
};

//	The exports of sl.interposer.dll this file calls, resolved with GetProcAddress: the exe does not link the
//	import library, so no Streamline export may be named outside resolve_exports. The SDK's inline helpers
//	(slDLSSSetOptions, slReflexSleep and the SL_FEATURE_FUN_IMPORT macros) call exports by name and are not used.
struct Exports
{
	PFun_slInit* init = nullptr;
	PFun_slShutdown* shutdown = nullptr;
	PFun_slGetFeatureRequirements* get_feature_requirements = nullptr;
	PFun_slIsFeatureSupported* is_feature_supported = nullptr;
	PFun_slSetVulkanInfo* set_vulkan_info = nullptr;
	PFun_slGetFeatureFunction* get_feature_function = nullptr;
	PFun_slSetConstants* set_constants = nullptr;
	PFun_slSetTagForFrame* set_tag_for_frame = nullptr;
	PFun_slEvaluateFeature* evaluate_feature = nullptr;
	PFun_slFreeResources* free_resources = nullptr;
	PFN_vkGetDeviceProcAddr proxy_device_proc = nullptr; //	the interposer's Vulkan proxy
};

//	Feature entry points resolved with slGetFeatureFunction after the device is set. The ones the latency
//	threads call live in LatencyState instead.
struct FeatureFunctions
{
	PFun_slDLSSSetOptions* dlss_set_options = nullptr;
	PFun_slReflexGetState* reflex_get_state = nullptr;
	PFun_slReflexSetOptions* reflex_set_options = nullptr;
};

//	What the render thread owns: everything the vk_dlss_* and vk_reflex_* functions and device creation touch.
//	The latency threads never read it.
struct StreamlineState
{
	bool started = false;

	HMODULE module = nullptr; //	sl.interposer.dll, loaded by full path
	Exports api;

	FeatureState dlss = FeatureState(sl::kFeatureDLSS, "DLSS");
	FeatureState reflex = FeatureState(sl::kFeatureReflex, "Reflex");
	bool reflex_low_latency_off = false; //	slReflexGetState answered and said low latency is unavailable

	xr_vector<xr_string> wanted_instance_extensions;
	xr_vector<xr_string> wanted_device_extensions;
	xr_vector<xr_string> wanted_features12;
	xr_vector<xr_string> wanted_features13;

	AdapterIdentity adapter;
	FeatureFunctions fn;
};

StreamlineState g;

//	What the engine's threads read through the latency functions below. Streamline documents
//	slGetNewFrameToken, slReflexSleep and slPCLSetMarker as thread safe, so the lock only keeps vk_sl_shutdown
//	from tearing the library down under a call that is still running. Readers share it; vk_sl_shutdown owns it.
//	The members are written while g_latency_live is false or under the exclusive lock, and read under the
//	shared lock once g_latency_live is true.
struct LatencyState
{
	PFun_slGetNewFrameToken* get_new_frame_token = nullptr;
	PFun_slReflexSleep* reflex_sleep = nullptr;
	PFun_slPCLSetMarker* pcl_set_marker = nullptr;
	bool reflex_ready = false;
	bool pcl_ready = false;
};

std::shared_mutex g_latency_lock;
LatencyState g_latency;
std::atomic<bool> g_latency_live{false}; //	set and cleared under the exclusive lock; read without it as a first test
std::atomic<sl::FrameToken*> g_frame_token{nullptr};
std::atomic<u32> g_ping_message{0}; //	the window message that asks for a ping; 0 when there is none
std::atomic<u32> g_failures_logged{0};

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------

void log_line(ELogSeverity severity, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	RendererLogV(ELogCategory::Device, severity, ERendererLogVisibility::MainAndDedicated, format, args);
	va_end(args);
}

void report_failure_once(Failure kind, const char* text)
{
	const u32 bit = 1u << u32(kind);
	if (g_failures_logged.fetch_or(bit) & bit)
		return;
	log_line(ELogSeverity::Warning, "Streamline: %s (logged once)", text);
}

void report_call_failure_once(Failure kind, const char* call, sl::Result result)
{
	string256 text;
	xr_sprintf(text, "%s failed: %s", call, sl::getResultAsStr(result));
	report_failure_once(kind, text);
}

void report_unavailable_once(FeatureState& feature, const char* reason)
{
	if (feature.unavailable_logged)
		return;
	feature.unavailable_logged = true;
	log_line(ELogSeverity::Warning, "Streamline: %s is not available: %s", feature.name, reason);
}

// ---------------------------------------------------------------------------
// Files
// ---------------------------------------------------------------------------

//	Directory of the exe with a trailing separator; empty when the path cannot be resolved. Wide characters
//	throughout: an install path with non-ASCII characters has no faithful ANSI form.
std::wstring exe_directory()
{
	wchar_t exe[MAX_PATH] = {};
	const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
	if (0 == n || n >= MAX_PATH)
		return std::wstring();
	std::wstring path(exe, n);
	const size_t slash = path.find_last_of(L"\\/");
	path.resize(slash == std::wstring::npos ? 0 : slash + 1);
	return path;
}

//	Full path of a file beside the exe when it exists and is not a directory; empty otherwise.
std::wstring existing_file_beside_exe(const wchar_t* name)
{
	std::wstring path = exe_directory();
	if (path.empty())
		return path;
	path += name;
	const DWORD attributes = GetFileAttributesW(path.c_str());
	if (INVALID_FILE_ATTRIBUTES == attributes || (attributes & FILE_ATTRIBUTE_DIRECTORY))
		return std::wstring();
	return path;
}

// ---------------------------------------------------------------------------
// Hardware probe
// ---------------------------------------------------------------------------

//	True when any Vulkan physical device has this vendor id. Uses a throwaway native instance created through
//	the loader's own entry points, so no Streamline proxy and no renderer state is involved.
bool physical_device_from_vendor(u32 vendor_id)
{
	const HMODULE loader = LoadLibraryA("vulkan-1.dll"); //	never released, as vkHW.cpp does
	if (!loader)
		return false;
	const auto get_instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
	if (!get_instance_proc)
		return false;
	const auto create = reinterpret_cast<PFN_vkCreateInstance>(get_instance_proc(nullptr, "vkCreateInstance"));
	if (!create)
		return false;

	VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	VkInstance instance = VK_NULL_HANDLE;
	if (create(&info, nullptr, &instance) != VK_SUCCESS)
		return false;

	const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get_instance_proc(instance, "vkDestroyInstance"));
	const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_instance_proc(instance, "vkEnumeratePhysicalDevices"));
	const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(get_instance_proc(instance, "vkGetPhysicalDeviceProperties"));

	bool found = false;
	if (enumerate && get_properties)
	{
		VkPhysicalDevice devices[16];
		u32 count = 16;
		const VkResult r = enumerate(instance, &count, devices); //	VK_INCOMPLETE still fills the array
		if (r == VK_SUCCESS || r == VK_INCOMPLETE)
		{
			for (u32 i = 0; i < count && !found; ++i)
			{
				VkPhysicalDeviceProperties properties;
				get_properties(devices[i], &properties);
				found = properties.vendorID == vendor_id;
			}
		}
	}
	if (destroy)
		destroy(instance, nullptr);
	return found;
}

// ---------------------------------------------------------------------------
// Startup
// ---------------------------------------------------------------------------

//	Loaded with its own directory first in the search order, so the interposer finds the plugin DLLs beside it.
bool load_interposer(const std::wstring& path)
{
	g.module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g.module)
		log_line(ELogSeverity::Warning, "Streamline: sl.interposer.dll could not be loaded (Win32 error %lu), Streamline stays off", GetLastError());
	return g.module != nullptr;
}

//	Logs the first export that is missing and stops there.
template <class Pfn>
bool bind_export(Pfn& out, const char* name)
{
	out = reinterpret_cast<Pfn>(GetProcAddress(g.module, name));
	if (!out)
		log_line(ELogSeverity::Warning, "Streamline: sl.interposer.dll does not export %s, Streamline stays off", name);
	return out != nullptr;
}

bool resolve_exports()
{
	Exports& e = g.api;
	return bind_export(e.init, "slInit") && bind_export(e.shutdown, "slShutdown") &&
	    bind_export(e.get_feature_requirements, "slGetFeatureRequirements") &&
	    bind_export(e.is_feature_supported, "slIsFeatureSupported") && bind_export(e.set_vulkan_info, "slSetVulkanInfo") &&
	    bind_export(e.get_feature_function, "slGetFeatureFunction") && bind_export(e.set_constants, "slSetConstants") &&
	    bind_export(e.set_tag_for_frame, "slSetTagForFrame") && bind_export(e.evaluate_feature, "slEvaluateFeature") &&
	    bind_export(g_latency.get_new_frame_token, "slGetNewFrameToken") && bind_export(e.free_resources, "slFreeResources") &&
	    bind_export(e.proxy_device_proc, "vkGetDeviceProcAddr");
}

//	Unloads the DLL and forgets everything learned from it. Only for a library that is not running.
void unload_interposer()
{
	if (g.module)
		FreeLibrary(g.module);
	g = StreamlineState();
	g_latency = LatencyState();
}

//	R4's feature list. Manual hooking and frame based tagging are the programming guide's modes for a host that
//	keeps the native loader. Streamline cannot see command buffer binds in that mode, so the host restores the
//	state itself (eDisableCLStateTracking); over-the-air updates stay off.
bool initialise_streamline()
{
	const sl::Feature features[] = {sl::kFeatureReflex, sl::kFeaturePCL, sl::kFeatureDLSS};
	sl::Preferences pref{};
	pref.showConsole = false;
	pref.logLevel = RenderDebug::Enabled() ? sl::LogLevel::eDefault : sl::LogLevel::eOff;
	pref.applicationId = kApplicationId;
	pref.renderAPI = sl::RenderAPI::eVulkan;
	pref.featuresToLoad = features;
	pref.numFeaturesToLoad = _countof(features);
	pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking |
	    sl::PreferenceFlags::eUseFrameBasedResourceTagging;

	const sl::Result result = g.api.init(pref, sl::kSDKVersion);
	if (result != sl::Result::eOk)
	{
		log_line(ELogSeverity::Warning, "Streamline: slInit failed: %s", sl::getResultAsStr(result));
		g.api.shutdown();
		return false;
	}
	return true;
}

void copy_names(xr_vector<xr_string>& out, uint32_t count, const char** names)
{
	for (uint32_t i = 0; i < count; ++i)
		if (names && names[i])
			out.push_back(names[i]);
}

//	The renderer creates one graphics queue and nothing else, so a feature that asks for more cannot run.
void read_needs(FeatureState& feature)
{
	sl::FeatureRequirements reqs{};
	const sl::Result result = g.api.get_feature_requirements(feature.id, reqs);
	if (result != sl::Result::eOk)
	{
		feature.needs.unusable_reason = sl::getResultAsStr(result);
		return;
	}
	copy_names(feature.needs.instance_extensions, reqs.vkNumInstanceExtensions, reqs.vkInstanceExtensions);
	copy_names(feature.needs.device_extensions, reqs.vkNumDeviceExtensions, reqs.vkDeviceExtensions);
	copy_names(feature.needs.features12, reqs.vkNumFeatures12, reqs.vkFeatures12);
	copy_names(feature.needs.features13, reqs.vkNumFeatures13, reqs.vkFeatures13);
	if (reqs.vkNumGraphicsQueuesRequired || reqs.vkNumComputeQueuesRequired)
		feature.needs.unusable_reason = "it asks for extra queues, which the renderer does not create";
}

void add_unique(xr_vector<xr_string>& list, const xr_string& name)
{
	for (const xr_string& have : list)
		if (have == name)
			return;
	list.push_back(name);
}

void add_all_unique(xr_vector<xr_string>& list, const xr_vector<xr_string>& names)
{
	for (const xr_string& name : names)
		add_unique(list, name);
}

//	Instance extensions are needed before any adapter is known, so both features contribute.
void collect_instance_extensions()
{
	for (FeatureState* feature : {&g.dlss, &g.reflex})
		if (!feature->needs.unusable_reason)
			add_all_unique(g.wanted_instance_extensions, feature->needs.instance_extensions);
}

} // namespace

bool vk_sl_startup()
{
	if (g.started)
		return true;
	const std::wstring interposer = existing_file_beside_exe(L"sl.interposer.dll");
	if (interposer.empty() || !physical_device_from_vendor(kNvidiaVendorId))
		return false;
	if (!load_interposer(interposer))
		return false;
	if (!resolve_exports() || !initialise_streamline())
	{
		unload_interposer();
		return false;
	}

	g.started = true;
	read_needs(g.dlss);
	read_needs(g.reflex);
	collect_instance_extensions();
	log_line(ELogSeverity::Info, "Streamline: SDK %d.%d.%d started in manual hooking mode", SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
	return true;
}

bool vk_sl_active()
{
	return g.started;
}

const xr_vector<xr_string>& vk_sl_wanted_instance_extensions()
{
	return g.wanted_instance_extensions;
}

const xr_vector<xr_string>& vk_sl_wanted_device_extensions()
{
	return g.wanted_device_extensions;
}

// ---------------------------------------------------------------------------
// Instance and adapter
// ---------------------------------------------------------------------------

namespace
{
template <class Pfn>
Pfn device_proxy(VkDevice device, const char* name)
{
	return reinterpret_cast<Pfn>(g.api.proxy_device_proc(device, name));
}

AdapterIdentity read_adapter_identity(VkPhysicalDevice physical_device)
{
	VkPhysicalDeviceIDProperties id = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
	VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
	vkGetPhysicalDeviceProperties2(physical_device, &properties);

	AdapterIdentity identity;
	identity.vendor_id = properties.properties.vendorID;
	identity.luid_valid = id.deviceLUIDValid == VK_TRUE;
	memcpy(identity.luid, id.deviceLUID, VK_LUID_SIZE);
	return identity;
}

//	Null when the adapter supports the feature, otherwise the reason. Streamline is asked with the adapter's
//	LUID: a query without one answers "supported" whatever the adapter (sl.cpp, slIsFeatureSupported).
const char* unsupported_reason(const FeatureState& feature)
{
	if (feature.needs.unusable_reason)
		return feature.needs.unusable_reason;
	if (g.adapter.vendor_id != kNvidiaVendorId)
		return "the selected GPU is not an NVIDIA GPU";
	if (!g.adapter.luid_valid)
		return "the driver reports no LUID for the selected GPU";

	sl::AdapterInfo adapter{};
	adapter.deviceLUID = g.adapter.luid;
	adapter.deviceLUIDSizeInBytes = VK_LUID_SIZE;
	const sl::Result result = g.api.is_feature_supported(feature.id, adapter);
	return result == sl::Result::eOk ? nullptr : sl::getResultAsStr(result);
}

//	Updates adapter_ok and logs why a feature is out.
void judge_adapter(FeatureState& feature)
{
	const char* reason = unsupported_reason(feature);
	feature.adapter_ok = reason == nullptr;
	if (reason)
		report_unavailable_once(feature, reason);
}

//	What the interposer adds to every device it creates (wrapper.cpp, vkCreateDevice) and its base layer relies
//	on: the manual-hooking host has to provide it itself. Both features need it, and neither can run without it.
//	The timeline semaphore and buffer device address extensions are left out because the core 1.2 features
//	below cover them.
const FeatureNeeds& base_needs()
{
	static const FeatureNeeds needs = []() {
		FeatureNeeds n;
		n.device_extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
		n.features12.push_back("timelineSemaphore");
		n.features12.push_back("descriptorIndexing");
		n.features12.push_back("bufferDeviceAddress");
		return n;
	}();
	return needs;
}

//	The Vulkan 1.2 feature that makes an extension redundant on a 1.2 device, or null. Streamline's chi layer
//	calls the core entry points (vkGetSemaphoreCounterValue, vkGetBufferDeviceAddress). VUID-VkDeviceCreateInfo-
//	pNext-04748 forbids VK_EXT_buffer_device_address next to the core bufferDeviceAddress feature, and
//	VUID-VkDeviceCreateInfo-ppEnabledExtensionNames-03328 forbids its KHR and EXT names together.
const char* core_feature_replacing(const xr_string& extension)
{
	if (extension == VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME)
		return "timelineSemaphore";
	if (extension == VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME || extension == VK_EXT_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME)
		return "bufferDeviceAddress";
	return nullptr;
}

bool contains_name(const xr_vector<xr_string>& list, const char* name)
{
	return std::find(list.begin(), list.end(), name) != list.end();
}

void drop_extensions_replaced_by_core_features()
{
	xr_vector<xr_string>& list = g.wanted_device_extensions;
	const auto replaced = [](const xr_string& extension) {
		const char* feature = core_feature_replacing(extension);
		return feature && contains_name(g.wanted_features12, feature);
	};
	list.erase(std::remove_if(list.begin(), list.end(), replaced), list.end());
}

void add_needs(const FeatureNeeds& needs)
{
	add_all_unique(g.wanted_device_extensions, needs.device_extensions);
	add_all_unique(g.wanted_features12, needs.features12);
	add_all_unique(g.wanted_features13, needs.features13);
}

void collect_device_needs()
{
	g.wanted_device_extensions.clear();
	g.wanted_features12.clear();
	g.wanted_features13.clear();
	if (!g.dlss.adapter_ok && !g.reflex.adapter_ok)
		return;

	add_needs(base_needs());
	for (FeatureState* feature : {&g.dlss, &g.reflex})
		if (feature->adapter_ok)
			add_needs(feature->needs);
	drop_extensions_replaced_by_core_features();
}

//	The feature structs keep their VkBool32 members in one run between these two.
constexpr size_t kFirstFeature12 = offsetof(VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge);
constexpr size_t kLastFeature12 = offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId);
constexpr size_t kFirstFeature13 = offsetof(VkPhysicalDeviceVulkan13Features, robustImageAccess);
constexpr size_t kLastFeature13 = offsetof(VkPhysicalDeviceVulkan13Features, maintenance4);

//	Sets in `dst` every VkBool32 in `src` between the two member offsets (inclusive) that is true.
template <class Features>
void or_feature_bits(Features& dst, const Features& src, size_t first_offset, size_t last_offset)
{
	char* to = reinterpret_cast<char*>(&dst);
	const char* from = reinterpret_cast<const char*>(&src);
	for (size_t offset = first_offset; offset <= last_offset; offset += sizeof(VkBool32))
		if (*reinterpret_cast<const VkBool32*>(from + offset))
			*reinterpret_cast<VkBool32*>(to + offset) = VK_TRUE;
}

//	True when `named` sets at least one VkBool32 and `have` sets all of those. A name the SDK helper does not
//	know sets none, so it counts as not enabled: nothing can confirm it.
template <class Features>
bool named_features_enabled(const Features& have, const Features& named, size_t first_offset, size_t last_offset)
{
	const char* held = reinterpret_cast<const char*>(&have);
	const char* asked = reinterpret_cast<const char*>(&named);
	bool any = false;
	for (size_t offset = first_offset; offset <= last_offset; offset += sizeof(VkBool32))
	{
		if (!*reinterpret_cast<const VkBool32*>(asked + offset))
			continue;
		if (!*reinterpret_cast<const VkBool32*>(held + offset))
			return false;
		any = true;
	}
	return any;
}

xr_vector<const char*> c_strings(const xr_vector<xr_string>& names)
{
	xr_vector<const char*> out;
	out.reserve(names.size());
	for (const xr_string& name : names)
		out.push_back(name.c_str());
	return out;
}
} // namespace

void vk_sl_wanted_features(VkPhysicalDeviceVulkan12Features& f12, VkPhysicalDeviceVulkan13Features& f13)
{
	if (!g.started)
		return;
	//	Not const: the SDK helpers take `const char**`.
	xr_vector<const char*> names12 = c_strings(g.wanted_features12);
	xr_vector<const char*> names13 = c_strings(g.wanted_features13);
	const VkPhysicalDeviceVulkan12Features wanted12 = sl::getVkPhysicalDeviceVulkan12Features(uint32_t(names12.size()), names12.data());
	const VkPhysicalDeviceVulkan13Features wanted13 = sl::getVkPhysicalDeviceVulkan13Features(uint32_t(names13.size()), names13.data());
	or_feature_bits(f12, wanted12, kFirstFeature12, kLastFeature12);
	or_feature_bits(f13, wanted13, kFirstFeature13, kLastFeature13);
}

void vk_sl_adapter_chosen(VkPhysicalDevice physical_device)
{
	if (!g.started)
		return;
	g.adapter = read_adapter_identity(physical_device);
	judge_adapter(g.dlss);
	judge_adapter(g.reflex);
	collect_device_needs();
}

// ---------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------

namespace
{
bool hand_device_to_streamline(VkInstance instance, VkPhysicalDevice physical_device, VkDevice device, u32 queue_family, u32 queue_index)
{
	sl::VulkanInfo info{};
	info.instance = instance;
	info.physicalDevice = physical_device;
	info.device = device;
	//	The renderer has one graphics queue and no queue of its own for Streamline, so every role shares it.
	info.graphicsQueueFamily = queue_family;
	info.graphicsQueueIndex = queue_index;
	info.computeQueueFamily = queue_family;
	info.computeQueueIndex = queue_index;
	const sl::Result result = g.api.set_vulkan_info(info);
	if (result != sl::Result::eOk)
		log_line(ELogSeverity::Warning, "Streamline: slSetVulkanInfo failed: %s, Streamline stays off", sl::getResultAsStr(result));
	return result == sl::Result::eOk;
}

//	All six device-level entries or none: in manual hooking mode the present proxy must run every frame, so a
//	half-routed table is worse than a native one.
bool route_device_wsi_through_streamline(VkDevice device)
{
	VK_WsiCalls routed = WsiVK;
	routed.CreateSwapchainKHR = device_proxy<PFN_vkCreateSwapchainKHR>(device, "vkCreateSwapchainKHR");
	routed.DestroySwapchainKHR = device_proxy<PFN_vkDestroySwapchainKHR>(device, "vkDestroySwapchainKHR");
	routed.GetSwapchainImagesKHR = device_proxy<PFN_vkGetSwapchainImagesKHR>(device, "vkGetSwapchainImagesKHR");
	routed.AcquireNextImageKHR = device_proxy<PFN_vkAcquireNextImageKHR>(device, "vkAcquireNextImageKHR");
	routed.QueuePresentKHR = device_proxy<PFN_vkQueuePresentKHR>(device, "vkQueuePresentKHR");
	routed.DeviceWaitIdle = device_proxy<PFN_vkDeviceWaitIdle>(device, "vkDeviceWaitIdle");
	if (!routed.CreateSwapchainKHR || !routed.DestroySwapchainKHR || !routed.GetSwapchainImagesKHR || !routed.AcquireNextImageKHR ||
	    !routed.QueuePresentKHR || !routed.DeviceWaitIdle)
	{
		log_line(ELogSeverity::Warning, "Streamline: the interposer returned no proxy for a swapchain or present call, Streamline stays off");
		return false;
	}
	WsiVK = routed;
	return true;
}

template <class F>
sl::Result resolve_function(sl::Feature feature, const char* name, F*& out)
{
	void* function = nullptr;
	const sl::Result result = g.api.get_feature_function(feature, name, function);
	out = result == sl::Result::eOk ? reinterpret_cast<F*>(function) : nullptr;
	return result;
}

//	True when every function the feature needs was resolved; otherwise logs why it is out.
bool resolve_dlss_functions()
{
	const sl::Result result = resolve_function(sl::kFeatureDLSS, "slDLSSSetOptions", g.fn.dlss_set_options);
	if (result != sl::Result::eOk)
		report_unavailable_once(g.dlss, sl::getResultAsStr(result));
	return result == sl::Result::eOk;
}

bool resolve_reflex_functions()
{
	sl::Result result = resolve_function(sl::kFeatureReflex, "slReflexGetState", g.fn.reflex_get_state);
	if (result == sl::Result::eOk)
		result = resolve_function(sl::kFeatureReflex, "slReflexSleep", g_latency.reflex_sleep);
	if (result == sl::Result::eOk)
		result = resolve_function(sl::kFeatureReflex, "slReflexSetOptions", g.fn.reflex_set_options);
	if (result != sl::Result::eOk)
		report_unavailable_once(g.reflex, sl::getResultAsStr(result));
	return result == sl::Result::eOk;
}

//	Reflex on Vulkan runs through NvLowLatencyVk.dll, which Streamline loads from beside its own DLLs. The
//	repository does not ship it, so name it when Streamline says low latency is out.
const char* low_latency_unavailable_reason()
{
	if (existing_file_beside_exe(L"NvLowLatencyVk.dll").empty())
		return "Streamline reports low latency as unavailable and NvLowLatencyVk.dll is not beside the exe; Reflex on Vulkan needs it next to the Streamline DLLs";
	return "Streamline reports low latency as unavailable; Reflex needs an NVIDIA driver newer than 455, a Maxwell or newer GPU, "
	       "the VK_NV_low_latency device extension and NvLowLatencyVk.dll loading next to the Streamline DLLs";
}

//	Caches the window message of the latency ping. It is registered once and never changes, and caching it
//	keeps vk_sl_is_ping_message free of Streamline calls, which slReflexGetState is not safe for off-thread.
//	Returns Streamline's verdict on low latency.
bool read_reflex_state()
{
	sl::ReflexState state{};
	state.statsWindowMessage = 0;
	const sl::Result result = g.fn.reflex_get_state(state);
	if (result != sl::Result::eOk)
	{
		report_unavailable_once(g.reflex, sl::getResultAsStr(result));
		return false;
	}
	g_ping_message.store(state.statsWindowMessage, std::memory_order_relaxed);
	if (!state.lowLatencyAvailable)
	{
		g.reflex_low_latency_off = true;
		report_unavailable_once(g.reflex, low_latency_unavailable_reason());
	}
	return state.lowLatencyAvailable;
}

//	Asked again after the device is set: a plugin that fails to start on the device is unloaded by Streamline,
//	which only shows here.
bool initialise_dlss()
{
	if (const char* reason = unsupported_reason(g.dlss))
	{
		report_unavailable_once(g.dlss, reason);
		return false;
	}
	return resolve_dlss_functions();
}

bool initialise_reflex()
{
	if (const char* reason = unsupported_reason(g.reflex))
	{
		report_unavailable_once(g.reflex, reason);
		return false;
	}
	return resolve_reflex_functions() && read_reflex_state();
}

//	With the Reflex plugin loaded, slPCLSetMarker hands every marker to it, and the plugin forwards them to
//	NvLowLatencyVk while it believes low latency works. It starts out believing so from the GPU and driver version
//	alone, whether or not NvLowLatencyVk was initialised on this device, and slReflexGetState is what corrects it.
//	So markers are sent once Reflex is ready, or once slReflexGetState has said low latency is unavailable, in
//	which case they reach the PCL statistics and nothing else.
void initialise_pcl()
{
	if (!g.reflex.ready && !g.reflex_low_latency_off)
	{
		log_line(ELogSeverity::Warning, "Streamline: latency markers are not sent because Reflex did not initialise on this device");
		return;
	}
	const sl::Result result = resolve_function(sl::kFeaturePCL, "slPCLSetMarker", g_latency.pcl_set_marker);
	if (result != sl::Result::eOk)
		log_line(ELogSeverity::Warning, "Streamline: latency markers are not available: %s", sl::getResultAsStr(result));
	g_latency.pcl_ready = result == sl::Result::eOk;
}

//	From here the engine's threads may use the frame token and the latency functions.
void publish_latency()
{
	std::unique_lock<std::shared_mutex> lock(g_latency_lock);
	g_latency.reflex_ready = g.reflex.ready;
	g_latency_live.store(true, std::memory_order_release);
}

void log_device_summary()
{
	log_line(ELogSeverity::Info, "Streamline: DLSS %s, Reflex %s, latency markers %s", g.dlss.ready ? "available" : "not available",
	    g.reflex.ready ? "available" : "not available", g_latency.pcl_ready ? "available" : "not available");
}

void abandon_streamline(const char* why)
{
	log_line(ELogSeverity::Warning, "Streamline: %s, shutting it down", why);
	vk_sl_shutdown();
}

//	The features the selected GPU supports, which are the ones a missing extension or feature takes away.
xr_string supported_feature_names()
{
	if (g.dlss.adapter_ok && g.reflex.adapter_ok)
		return "DLSS and Reflex";
	return g.dlss.adapter_ok ? "DLSS" : "Reflex";
}

bool lists_name(const xr_vector<const char*>* list, const xr_string& name)
{
	if (!list)
		return false;
	return std::any_of(list->begin(), list->end(), [&name](const char* have) { return name == have; });
}

bool feature12_enabled(const VkPhysicalDeviceVulkan12Features* have, const char* name)
{
	if (!have)
		return false;
	return named_features_enabled(*have, sl::getVkPhysicalDeviceVulkan12Features(1, &name), kFirstFeature12, kLastFeature12);
}

bool feature13_enabled(const VkPhysicalDeviceVulkan13Features* have, const char* name)
{
	if (!have)
		return false;
	return named_features_enabled(*have, sl::getVkPhysicalDeviceVulkan13Features(1, &name), kFirstFeature13, kLastFeature13);
}

//	A device extension counts as present when it was enabled or when the core feature that replaces it is on.
bool device_extension_present(const xr_string& name, const VK_SlDeviceFacts& facts)
{
	if (lists_name(facts.device_extensions, name))
		return true;
	const char* feature = core_feature_replacing(name);
	return feature && feature12_enabled(facts.features12, feature);
}

//	What `needs` asks for that the instance and device were not created with, space separated; empty when
//	nothing is missing.
xr_string missing_from(const FeatureNeeds& needs, const VK_SlDeviceFacts& facts)
{
	xr_string missing;
	const auto note = [&missing](const xr_string& name) {
		if (!missing.empty())
			missing += ' ';
		missing += name;
	};
	for (const xr_string& name : needs.instance_extensions)
		if (!lists_name(facts.instance_extensions, name))
			note(name);
	for (const xr_string& name : needs.device_extensions)
		if (!device_extension_present(name, facts))
			note(name);
	for (const xr_string& name : needs.features12)
		if (!feature12_enabled(facts.features12, name.c_str()))
			note(name);
	for (const xr_string& name : needs.features13)
		if (!feature13_enabled(facts.features13, name.c_str()))
			note(name);
	return missing;
}

//	Decides one feature from the facts: it stays only when its own needs are there. The others are not affected.
void judge_device(FeatureState& feature, const VK_SlDeviceFacts& facts)
{
	if (!feature.adapter_ok)
		return;
	const xr_string missing = missing_from(feature.needs, facts);
	feature.needs_met = missing.empty();
	if (feature.needs_met)
		return;
	xr_string reason = "the device or instance lacks ";
	reason += missing;
	report_unavailable_once(feature, reason.c_str());
}
} // namespace

void vk_sl_device_created(const VK_SlDeviceFacts& facts)
{
	if (!g.started)
		return;
	if (!g.dlss.adapter_ok && !g.reflex.adapter_ok)
	{
		abandon_streamline("neither DLSS nor Reflex runs on the selected GPU");
		return;
	}
	const xr_string base_missing = missing_from(base_needs(), facts);
	if (!base_missing.empty())
	{
		xr_string why = "lost ";
		why += supported_feature_names();
		why += " because the device lacks ";
		why += base_missing;
		why += ", which Streamline's base layer needs";
		abandon_streamline(why.c_str());
		return;
	}
	judge_device(g.dlss, facts);
	judge_device(g.reflex, facts);
	if (!g.dlss.needs_met && !g.reflex.needs_met)
	{
		abandon_streamline("neither DLSS nor Reflex has what it needs on this device");
		return;
	}
	if (!hand_device_to_streamline(facts.instance, facts.physical_device, facts.device, facts.graphics_queue_family,
	        facts.graphics_queue_index) ||
	    !route_device_wsi_through_streamline(facts.device))
	{
		vk_sl_shutdown();
		return;
	}

	g.dlss.ready = g.dlss.needs_met && initialise_dlss();
	g.reflex.ready = g.reflex.needs_met && initialise_reflex();
	//	Markers alone do not keep Streamline loaded: without a feature it is shut down below, so they are not
	//	set up and the summary does not claim them.
	const bool feature_ready = g.dlss.ready || g.reflex.ready;
	if (feature_ready)
		initialise_pcl();
	log_device_summary();
	if (!feature_ready)
	{
		vk_sl_shutdown();
		return;
	}
	publish_latency();
}

void vk_sl_shutdown()
{
	std::unique_lock<std::shared_mutex> lock(g_latency_lock);
	g_latency_live.store(false, std::memory_order_release);
	g_frame_token.store(nullptr, std::memory_order_release);
	g_ping_message.store(0, std::memory_order_relaxed);
	g_failures_logged.store(0, std::memory_order_relaxed);

	WsiVK = kNativeWsi;
	if (g.started)
	{
		const sl::Result result = g.api.shutdown();
		if (result != sl::Result::eOk)
			log_line(ELogSeverity::Warning, "Streamline: slShutdown failed: %s", sl::getResultAsStr(result));
	}
	unload_interposer();
}

// ---------------------------------------------------------------------------
// DLSS Super Resolution
// ---------------------------------------------------------------------------

//	The vk_dlss_* functions and vk_reflex_set_mode run on the thread that owns the device. Streamline marks
//	slReflexSetOptions and slReflexGetState as not thread safe, so nothing here guards them.

namespace
{
sl::ViewportHandle viewport()
{
	return sl::ViewportHandle(kViewportId);
}

//	R4 maps the console's id 1 (ultra quality), which VK_DlssQuality does not list, to DLAA like any other
//	unlisted id.
sl::DLSSMode dlss_mode_for(VK_DlssQuality quality)
{
	switch (quality)
	{
	case VK_DlssQuality::Quality: return sl::DLSSMode::eMaxQuality;
	case VK_DlssQuality::Balanced: return sl::DLSSMode::eBalanced;
	case VK_DlssQuality::Performance: return sl::DLSSMode::eMaxPerformance;
	case VK_DlssQuality::UltraPerformance: return sl::DLSSMode::eUltraPerformance;
	case VK_DlssQuality::NativeAA:
	default: return sl::DLSSMode::eDLAA;
	}
}

sl::Boolean boolean_of(bool value)
{
	return value ? sl::Boolean::eTrue : sl::Boolean::eFalse;
}

//	R4 sets the one preset id for every quality mode.
sl::DLSSOptions describe_dlss_options(const VK_DlssOptions& options)
{
	const sl::DLSSPreset preset = static_cast<sl::DLSSPreset>(options.preset);
	sl::DLSSOptions d{};
	d.mode = dlss_mode_for(options.quality);
	d.outputWidth = options.output_size.width;
	d.outputHeight = options.output_size.height;
	d.colorBuffersHDR = boolean_of(options.hdr);
	d.dlaaPreset = preset;
	d.ultraQualityPreset = preset;
	d.qualityPreset = preset;
	d.balancedPreset = preset;
	d.performancePreset = preset;
	d.ultraPerformancePreset = preset;
	d.useAutoExposure = sl::Boolean::eTrue;
	d.alphaUpscalingEnabled = sl::Boolean::eFalse;
	return d;
}

sl::Constants describe_dlss_constants(const VK_UpscaleFrame& f)
{
	sl::Constants c;
	//	The motion buffer is in UV units pointing from the previous to the current frame. Streamline hands
	//	NGX mvecScale times the render size and NGX wants vectors pointing back to the previous frame, so
	//	{-1, -1} is right for it (R4 value; the FSR adapter negates and scales the same way).
	c.mvecScale = sl::float2(-1.f, -1.f);
	c.jitterOffset = sl::float2(f.jitter_x, f.jitter_y); //	the frame's convention is Streamline's: pixel space, y down
	c.cameraNear = f.near_z;
	c.cameraFar = f.far_z;
	c.cameraFOV = f.fov_y;
	c.cameraAspectRatio = float(f.render_size.width) / float(f.render_size.height);
	c.cameraMotionIncluded = sl::Boolean::eTrue;
	c.motionVectorsInvalidValue = FLT_MIN;
	c.depthInverted = sl::Boolean::eFalse;
	c.motionVectors3D = sl::Boolean::eFalse;
	c.reset = boolean_of(f.reset);
	c.minRelativeLinearDepthObjectSeparation = 40.f; //	R4 value
	return c;
}

template <class Handle>
void* native_pointer(Handle handle)
{
	return reinterpret_cast<void*>(handle);
}

//	Vulkan has no way to read an image's description back, so the host states it. `usage` is informational:
//	Streamline fills it only for images it creates itself.
sl::Resource describe_image(const VK_UpscaleImage& image, VkImageLayout layout, VkImageUsageFlags usage)
{
	sl::Resource r(sl::ResourceType::eTex2d, native_pointer(image.image), nullptr, native_pointer(image.view), uint32_t(layout));
	r.width = image.extent.width;
	r.height = image.extent.height;
	r.nativeFormat = uint32_t(image.format);
	r.mipLevels = 1;
	r.arrayLayers = 1;
	r.flags = 0; //	the constructors leave it uninitialised
	r.usage = usage;
	return r;
}

//	Streamline assumes the colour aspect for a view unless told otherwise, and the depth view is depth only. The
//	tagged resource keeps a pointer to this, so it must outlive the call: it is never modified or destroyed.
sl::SubresourceRange* depth_only_range()
{
	static sl::SubresourceRange range = []() {
		sl::SubresourceRange r;
		r.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		r.baseMipLevel = 0;
		r.levelCount = VK_REMAINING_MIP_LEVELS;
		r.baseArrayLayer = 0;
		r.layerCount = VK_REMAINING_ARRAY_LAYERS;
		return r;
	}();
	return &range;
}

bool set_dlss_constants(const VK_UpscaleFrame& f, const sl::FrameToken& frame)
{
	const sl::Constants constants = describe_dlss_constants(f);
	const sl::Result result = g.api.set_constants(constants, frame, viewport());
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::SetConstants, "slSetConstants", result);
	return result == sl::Result::eOk;
}

//	The four images of one DLSS dispatch, described for Streamline in the layouts VK_UpscaleFrame names.
//	The depth resource points at a subresource range and the tag array points at these resources, so the caller
//	keeps this alive from tagging through evaluation.
struct DlssImages
{
	sl::Resource color;
	sl::Resource depth;
	sl::Resource motion;
	sl::Resource output;

	explicit DlssImages(const VK_UpscaleFrame& f)
	    : color(describe_image(f.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT)),
	      depth(describe_image(f.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT)),
	      motion(describe_image(f.motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT)),
	      output(describe_image(f.output, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_USAGE_STORAGE_BIT))
	{
		depth.next = depth_only_range();
	}
};

//	Inputs are tagged for the render-size rectangle and the output for its whole extent, as R4 does.
//
//	All four images are valid only until slEvaluateFeature returns: the renderer rewrites or transitions them
//	right after the dispatch, and DLSS reads them only inside the evaluate call. eOnlyValidNow would make
//	Streamline copy the inputs into its own images from the second frame on (resourceTaggingForFrame.cpp,
//	setTag: DLSS asks for each tag at evaluate time, so it counts as required then), and the depth copy loses
//	the depth-only aspect range. eValidUntilPresent would keep Streamline holding the output past the
//	transition that follows the dispatch.
bool tag_dlss_images(const VK_UpscaleFrame& f, DlssImages& images, const sl::FrameToken& frame)
{
	sl::Extent render_extent;
	render_extent.width = f.render_size.width;
	render_extent.height = f.render_size.height;
	sl::Extent output_extent;
	output_extent.width = f.output.extent.width;
	output_extent.height = f.output.extent.height;

	const sl::ResourceTag tags[] = {
	    sl::ResourceTag(&images.color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &render_extent),
	    sl::ResourceTag(&images.output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &output_extent),
	    sl::ResourceTag(&images.depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &render_extent),
	    sl::ResourceTag(&images.motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &render_extent),
	};
	const sl::Result result = g.api.set_tag_for_frame(frame, viewport(), tags, uint32_t(_countof(tags)), static_cast<sl::CommandBuffer*>(f.cmd));
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::SetTags, "slSetTagForFrame", result);
	return result == sl::Result::eOk;
}

bool evaluate_dlss(const VK_UpscaleFrame& f, const sl::FrameToken& frame)
{
	const sl::ViewportHandle viewport_handle = viewport();
	const sl::BaseStructure* inputs[] = {&viewport_handle};
	const sl::Result result =
	    g.api.evaluate_feature(sl::kFeatureDLSS, frame, inputs, uint32_t(_countof(inputs)), static_cast<sl::CommandBuffer*>(f.cmd));
	//	The dispatch ran: Streamline reports a spent VRAM budget after a successful evaluate.
	if (result == sl::Result::eWarnOutOfVRAM)
	{
		report_failure_once(Failure::OutOfVram, "slEvaluateFeature(DLSS) reports the VRAM budget is used up, DLSS still ran");
		return true;
	}
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::Evaluate, "slEvaluateFeature(DLSS)", result);
	return result == sl::Result::eOk;
}
} // namespace

bool vk_dlss_available()
{
	return g.dlss.ready;
}

bool vk_dlss_set_options(const VK_DlssOptions& options)
{
	if (!g.dlss.ready)
		return false;
	const sl::DLSSOptions described = describe_dlss_options(options);
	const sl::Result result = g.fn.dlss_set_options(viewport(), described);
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::SetOptions, "slDLSSSetOptions", result);
	return result == sl::Result::eOk;
}

bool vk_dlss_dispatch(const VK_UpscaleFrame& f)
{
	if (!g.dlss.ready)
		return false;
	const sl::FrameToken* frame = g_frame_token.load(std::memory_order_acquire);
	if (!frame)
	{
		report_failure_once(Failure::NoFrameToken, "no frame token for this frame, DLSS cannot run");
		return false;
	}
	DlssImages images(f);
	return set_dlss_constants(f, *frame) && tag_dlss_images(f, images, *frame) && evaluate_dlss(f, *frame);
}

void vk_dlss_release_resources()
{
	if (!g.dlss.ready)
		return;
	const sl::Result result = g.api.free_resources(sl::kFeatureDLSS, viewport());
	//	Streamline answers eErrorInvalidParameter when the viewport holds nothing, which is what the caller wants.
	if (result != sl::Result::eOk && result != sl::Result::eErrorInvalidParameter)
		report_call_failure_once(Failure::FreeResources, "slFreeResources(DLSS)", result);
}

// ---------------------------------------------------------------------------
// Reflex and latency markers
// ---------------------------------------------------------------------------

namespace
{
bool reflex_mode_for(VK_ReflexMode id, sl::ReflexMode& mode)
{
	switch (id)
	{
	case VK_ReflexMode::Off: mode = sl::ReflexMode::eOff; return true;
	case VK_ReflexMode::On: mode = sl::ReflexMode::eLowLatency; return true;
	case VK_ReflexMode::Boost: mode = sl::ReflexMode::eLowLatencyWithBoost; return true;
	default: return false;
	}
}
} // namespace

bool vk_reflex_available()
{
	return g.reflex.ready;
}

//	R4 also sets useMarkersToOptimize; sl_reflex.h says to leave it unset, so it is.
bool vk_reflex_set_mode(VK_ReflexMode mode)
{
	if (!g.reflex.ready)
		return false;
	sl::ReflexOptions options{};
	if (!reflex_mode_for(mode, options.mode))
		return false;
	options.frameLimitUs = 0; //	no frame cap
	const sl::Result result = g.fn.reflex_set_options(options);
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::ReflexOptions, "slReflexSetOptions", result);
	return result == sl::Result::eOk;
}

//	Each latency function first tests g_latency_live without the lock, which costs nothing when Streamline is
//	off, then tests it again under the shared lock: vk_sl_shutdown may have cleared it in between.
void vk_sl_frame_begin()
{
	if (!g_latency_live.load(std::memory_order_acquire))
		return;
	std::shared_lock<std::shared_mutex> lock(g_latency_lock);
	if (!g_latency_live.load(std::memory_order_relaxed))
		return;
	sl::FrameToken* token = nullptr;
	if (g_latency.get_new_frame_token(token, nullptr) != sl::Result::eOk)
		token = nullptr; //	markers and DLSS skip the frame, as R4 does
	g_frame_token.store(token, std::memory_order_release);
}

void vk_sl_sleep()
{
	if (!g_latency_live.load(std::memory_order_acquire))
		return;
	std::shared_lock<std::shared_mutex> lock(g_latency_lock);
	if (!g_latency_live.load(std::memory_order_relaxed) || !g_latency.reflex_ready)
		return;
	const sl::FrameToken* frame = g_frame_token.load(std::memory_order_acquire);
	if (!frame)
		return;
	const sl::Result result = g_latency.reflex_sleep(*frame);
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::ReflexSleep, "slReflexSleep", result);
}

void vk_sl_marker(u32 pcl_marker)
{
	if (pcl_marker >= u32(sl::PCLMarker::eMaximum))
		return;
	if (!g_latency_live.load(std::memory_order_acquire))
		return;
	std::shared_lock<std::shared_mutex> lock(g_latency_lock);
	if (!g_latency_live.load(std::memory_order_relaxed) || !g_latency.pcl_ready)
		return;
	const sl::FrameToken* frame = g_frame_token.load(std::memory_order_acquire);
	if (!frame)
		return;
	const sl::Result result = g_latency.pcl_set_marker(static_cast<sl::PCLMarker>(pcl_marker), *frame);
	if (result != sl::Result::eOk)
		report_call_failure_once(Failure::Marker, "slPCLSetMarker", result);
}

//	Runs on every window message, so it only compares against the cached value.
bool vk_sl_is_ping_message(u32 window_message)
{
	const u32 ping = g_ping_message.load(std::memory_order_relaxed);
	return ping != 0 && ping == window_message;
}
