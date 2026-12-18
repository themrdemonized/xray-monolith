//	vkUpscalerFsr.cpp : the FidelityFX Super Resolution adapter behind vkUpscaler.h.
//	The SDK is used through its C API, loaded at run time from amd_fidelityfx_loader_vk.dll beside the exe
//	(which in turn loads the upscaler provider DLL from the same directory). Only the SDK headers are in the
//	tree; there is no import library.
//
//	Engine facts the flags and scales below encode:
//	  - Depth is standard (0 near, 1 far), so FFX_UPSCALE_ENABLE_DEPTH_INVERTED stays off.
//	  - The motion vectors are taken before the jitter is added to the vertex position, so they carry no jitter
//	    and FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION stays off.
//	  - No exposure, reactive or transparency resource is supplied; the provider's auto exposure is used.

#include "stdafx.h"
#include "vkUpscaler.h"
#include "vkLog.h"
#include "vkStreamline.h" // WsiVK.DeviceWaitIdle

#include "api/include/ffx_api.h"
#include "api/include/vk/ffx_api_vk.h"
#include "upscalers/include/ffx_upscale.h"

namespace
{
//	After this many consecutive failed frames vk_fsr_available() turns false until the context is released
//	(vk_fsr_release_context for a target rebuild, vk_fsr_release for device teardown).
constexpr int kMaxFailedFrames = 3;

constexpr unsigned kPreferredMajorVersion = 3; //	R4 ships FSR 3

struct Provider
{
	uint64_t id = 0;
	xr_string name;
};

//	Everything a context is created for. A different key means a different context.
struct ContextKey
{
	VkExtent2D render = {};
	VkExtent2D output = {};
	bool hdr = false;
	uint64_t provider = 0;

	bool operator==(const ContextKey& o) const
	{
		return render.width == o.render.width && render.height == o.render.height && output.width == o.output.width &&
		    output.height == o.output.height && hdr == o.hdr && provider == o.provider;
	}
};

struct FsrState
{
	HMODULE dll = nullptr;
	PfnFfxCreateContext create_fn = nullptr;
	PfnFfxDestroyContext destroy_fn = nullptr;
	PfnFfxQuery query_fn = nullptr;
	PfnFfxDispatch dispatch_fn = nullptr;
	bool load_attempted = false; //	the library is loaded once until vk_fsr_release()
	bool unfit_depth_logged = false;

	bool providers_queried = false;
	xr_vector<Provider> providers;
	size_t chosen = 0; //	index into providers

	ffxContext ctx = nullptr;
	ContextKey key;
	bool fresh = false; //	the context has not dispatched yet, so it has no history

	bool create_failed = false; //	creation failed for failed_key; logged once, not retried
	ContextKey failed_key;

	int failed_frames = 0;
	bool disabled = false;
	bool bad_input_logged = false;
	bool bad_depth_logged = false;
};

FsrState g;

void ffx_message(uint32_t type, const wchar_t* message)
{
	char text[512];
	text[0] = 0;
	if (message)
		WideCharToMultiByte(CP_UTF8, 0, message, -1, text, int(sizeof(text)), nullptr, nullptr);
	text[sizeof(text) - 1] = 0;
	VkLog(ELogCategory::Pipeline, FFX_API_MESSAGE_TYPE_ERROR == type ? ELogSeverity::Error : ELogSeverity::Warning,
	    EVkLogVisibility::MainAndDedicated, "FSR: runtime: %s", text);
}

const char* return_code_name(ffxReturnCode_t rc)
{
	switch (rc)
	{
	case FFX_API_RETURN_OK: return "OK";
	case FFX_API_RETURN_ERROR: return "ERROR";
	case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "ERROR_UNKNOWN_DESCTYPE";
	case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "ERROR_RUNTIME_ERROR";
	case FFX_API_RETURN_NO_PROVIDER: return "NO_PROVIDER";
	case FFX_API_RETURN_ERROR_MEMORY: return "ERROR_MEMORY";
	case FFX_API_RETURN_ERROR_PARAMETER: return "ERROR_PARAMETER";
	case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "PROVIDER_NO_SUPPORT_NEW_DESCTYPE";
	}
	return "?";
}

//	One failed frame toward the latch.
void count_failed_frame()
{
	if (++g.failed_frames < kMaxFailedFrames || g.disabled)
		return;
	g.disabled = true;
	VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
	    "FSR: disabled after %d consecutive failed frames", kMaxFailedFrames);
}

// ---------------------------------------------------------------------------
// Library
// ---------------------------------------------------------------------------

//	Full path of the loader DLL. It lives beside the exe, not in the working directory or the default search
//	order. Empty when the exe path cannot be resolved or has no directory part, because LOAD_WITH_ALTERED_SEARCH_PATH
//	needs an absolute path. Wide characters, because the install directory can hold
//	names the ANSI code page cannot spell.
std::wstring loader_path()
{
	std::wstring path(MAX_PATH, L'\0');
	for (;;)
	{
		const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
		if (0 == n)
			return std::wstring();
		if (n < path.size())
		{
			path.resize(n);
			break;
		}
		//	Truncated: the call fills the buffer and reports its size. Long paths run to 32767 characters.
		if (path.size() >= 32768)
			return std::wstring();
		path.resize(path.size() * 2);
	}
	const size_t slash = path.find_last_of(L"\\/");
	if (slash == std::wstring::npos)
		return std::wstring();
	path.resize(slash + 1);
	path += L"amd_fidelityfx_loader_vk.dll";
	return path;
}

xr_string utf8_of(const std::wstring& wide)
{
	const int bytes = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), nullptr, 0, nullptr, nullptr);
	if (bytes <= 0)
		return xr_string();
	xr_string out;
	out.resize(size_t(bytes));
	WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), int(wide.size()), &out[0], bytes, nullptr, nullptr);
	return out;
}

bool resolve_entry_points()
{
	g.create_fn = (PfnFfxCreateContext)GetProcAddress(g.dll, "ffxCreateContext");
	g.destroy_fn = (PfnFfxDestroyContext)GetProcAddress(g.dll, "ffxDestroyContext");
	g.query_fn = (PfnFfxQuery)GetProcAddress(g.dll, "ffxQuery");
	g.dispatch_fn = (PfnFfxDispatch)GetProcAddress(g.dll, "ffxDispatch");
	return g.create_fn && g.destroy_fn && g.query_fn && g.dispatch_fn;
}

//	Attempted once. The library is loaded with its own directory first in the search order, so the loader finds
//	the provider DLL next to itself.
bool load_library()
{
	if (g.load_attempted)
		return nullptr != g.dll;
	g.load_attempted = true;

	const std::wstring path = loader_path();
	if (path.empty())
	{
		//	Not every empty result comes from a failed call (a path with no directory part), so the code can be stale.
		const DWORD err = GetLastError();
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: unavailable, cannot resolve the exe directory (error %lu)", err);
		return false;
	}
	g.dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g.dll)
	{
		//	Read before utf8_of runs: WideCharToMultiByte can overwrite the thread's last error.
		const DWORD err = GetLastError();
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: unavailable, cannot load '%s' (error %lu)", utf8_of(path).c_str(), err);
		return false;
	}
	if (!resolve_entry_points())
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: unavailable, '%s' lacks ffxCreateContext, ffxDestroyContext, ffxQuery or ffxDispatch",
		    utf8_of(path).c_str());
		FreeLibrary(g.dll);
		g.dll = nullptr;
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Providers
// ---------------------------------------------------------------------------

VkDeviceContext device_context()
{
	VkDeviceContext dc{};
	dc.vkDevice = HWVK.device;
	dc.vkPhysicalDevice = HWVK.physical_device;
	dc.vkDeviceProcAddr = vkGetDeviceProcAddr;
	return dc;
}

//	The loader lists only the FSR 3.1 analytic provider when the query carries no device, so the real device
//	context is passed.
bool query_providers(xr_vector<Provider>& out)
{
	VkDeviceContext dc = device_context();
	uint64_t count = 0;
	ffxQueryDescGetVersions q{};
	q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
	q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	q.device = &dc;
	q.outputCount = &count;
	ffxReturnCode_t rc = g.query_fn(nullptr, &q.header);
	if (FFX_API_RETURN_OK != rc || 0 == count)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: unavailable, provider count query failed (%s, %llu providers)", return_code_name(rc),
		    (unsigned long long)count);
		return false;
	}

	xr_vector<uint64_t> ids(size_t(count), 0);
	xr_vector<const char*> names(size_t(count), nullptr);
	q.versionIds = ids.data();
	q.versionNames = names.data();
	rc = g.query_fn(nullptr, &q.header);
	if (FFX_API_RETURN_OK != rc)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: unavailable, provider list query failed (%s)", return_code_name(rc));
		return false;
	}
	for (uint64_t i = 0; i < count && i < ids.size(); ++i)
	{
		Provider p;
		p.id = ids[size_t(i)];
		p.name = names[size_t(i)] ? names[size_t(i)] : "?";
		out.push_back(p);
	}
	return !out.empty();
}

//	The newest provider whose version string starts with the preferred major version, else the first one the
//	loader lists (its own default).
size_t choose_provider(const xr_vector<Provider>& providers)
{
	size_t best = 0;
	uint32_t best_version = 0;
	bool found = false;
	for (size_t i = 0; i < providers.size(); ++i)
	{
		unsigned part[3] = {0, 0, 0};
		(void)sscanf(providers[i].name.c_str(), "%u.%u.%u", &part[0], &part[1], &part[2]);
		if (kPreferredMajorVersion != part[0])
			continue;
		const uint32_t version = FFX_UPSCALER_MAKE_VERSION(part[0], part[1], part[2]);
		if (!found || version > best_version)
		{
			best = i;
			best_version = version;
			found = true;
		}
	}
	return best;
}

//	Queries the providers once per library load. False when the device offers none.
bool providers_ready()
{
	if (g.providers_queried)
		return !g.providers.empty();
	if (VK_NULL_HANDLE == HWVK.device || VK_NULL_HANDLE == HWVK.physical_device)
		return false;
	g.providers_queried = true;
	if (query_providers(g.providers))
		g.chosen = choose_provider(g.providers);
	return !g.providers.empty();
}

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------

void destroy_context()
{
	if (g.ctx)
	{
		//	Frames in flight reference the context's internal images and pipelines. The idle wait runs under
		//	queue_guard because loader threads submit on the same queue; the upload drain stays outside it and
		//	the flush inside it keeps the queue_guard, then upload batch guard order.
		if (HWVK.device)
		{
			(void)HWVK.DrainUploads();
			VK_QueueGuard guard(HWVK.queue_guard);
			HWVK.FlushUploadBatch();
			WsiVK.DeviceWaitIdle(HWVK.device);
		}
		g.destroy_fn(&g.ctx, nullptr);
		g.ctx = nullptr;
	}
	g.key = ContextKey();
	g.fresh = false;
}

//	Current backend descriptor, the API version the application was built against, and the provider pin.
ffxReturnCode_t create_with_backend(ffxCreateContextDescUpscale& cd, const VkDeviceContext& dc, uint64_t provider,
    ffxContext* out)
{
	ffxCreateBackendVKDesc backend{};
	backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	backend.deviceContext = dc;
	ffxCreateContextDescUpscaleVersion version{};
	version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
	version.version = FFX_UPSCALER_VERSION;
	ffxOverrideVersion pin{};
	pin.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
	pin.versionId = provider;

	cd.header.pNext = &backend.header;
	backend.header.pNext = &version.header;
	version.header.pNext = &pin.header;
	return g.create_fn(out, &cd.header, nullptr);
}

//	The FSR 3.1.4 Vulkan provider predates VkDeviceContext and the version descriptor: it recognises only the
//	deprecated backend descriptor, which carries the same three handles.
ffxReturnCode_t create_with_deprecated_backend(ffxCreateContextDescUpscale& cd, const VkDeviceContext& dc,
    uint64_t provider, ffxContext* out)
{
	ffxCreateBackendVKDesc_DEPRECATED backend{};
	backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED;
	backend.vkDevice = dc.vkDevice;
	backend.vkPhysicalDevice = dc.vkPhysicalDevice;
	backend.vkDeviceProcAddr = dc.vkDeviceProcAddr;
	ffxOverrideVersion pin{};
	pin.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
	pin.versionId = provider;

	cd.header.pNext = &backend.header;
	backend.header.pNext = &pin.header;
	return g.create_fn(out, &cd.header, nullptr);
}

ffxCreateContextDescUpscale describe_context(const ContextKey& key)
{
	ffxCreateContextDescUpscale cd{};
	cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	//	The colour is display-encoded at this point, so the non-linear flags go on here and in the dispatch
	//	(R4 sets only auto exposure). Unclamped FP16 colour adds the HDR flag.
	cd.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
	if (key.hdr)
		cd.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
	cd.maxRenderSize = {key.render.width, key.render.height};
	cd.maxUpscaleSize = {key.output.width, key.output.height};
	cd.fpMessage = ffx_message;
	return cd;
}

bool create_context(const ContextKey& key)
{
	const VkDeviceContext dc = device_context();
	ffxCreateContextDescUpscale cd = describe_context(key);
	ffxContext ctx = nullptr;
	const ffxReturnCode_t modern = create_with_backend(cd, dc, key.provider, &ctx);
	ffxReturnCode_t legacy = FFX_API_RETURN_OK;
	if (FFX_API_RETURN_OK != modern || !ctx)
	{
		ctx = nullptr;
		legacy = create_with_deprecated_backend(cd, dc, key.provider, &ctx);
	}
	if (FFX_API_RETURN_OK != legacy || !ctx)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: context creation failed for render %ux%u output %ux%u (backend %s, deprecated backend %s)",
		    key.render.width, key.render.height, key.output.width, key.output.height, return_code_name(modern),
		    return_code_name(legacy));
		return false;
	}

	g.ctx = ctx;
	g.key = key;
	g.fresh = true;
	const Provider& p = g.providers[g.chosen];
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "FSR: context created, render %ux%u output %ux%u hdr %d, provider id=0x%llx '%s'", key.render.width,
	    key.render.height, key.output.width, key.output.height, int(key.hdr), (unsigned long long)p.id, p.name.c_str());
	return true;
}

//	True when a context for exactly this key exists afterwards. A key change destroys the old context first,
//	and a key whose creation failed is not retried.
bool ensure_context(const ContextKey& key)
{
	if (g.ctx && g.key == key)
		return true;
	if (g.create_failed && g.failed_key == key)
		return false;
	destroy_context();
	g.create_failed = !create_context(key);
	if (g.create_failed)
		g.failed_key = key;
	return !g.create_failed;
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

bool image_usable(const VK_UpscaleImage& img)
{
	return VK_NULL_HANDLE != img.image && 0 != img.extent.width && 0 != img.extent.height &&
	    FFX_API_SURFACE_FORMAT_UNKNOWN != ffxApiGetSurfaceFormatVK(img.format);
}

bool covers(const VK_UpscaleImage& img, VkExtent2D size)
{
	return img.extent.width >= size.width && img.extent.height >= size.height;
}

bool frame_usable(const VK_UpscaleFrame& f)
{
	return VK_NULL_HANDLE != f.cmd && 0 != f.render_size.width && 0 != f.render_size.height &&
	    image_usable(f.color) && image_usable(f.depth) && image_usable(f.motion) && image_usable(f.output) &&
	    covers(f.color, f.render_size) && covers(f.depth, f.render_size) && covers(f.motion, f.render_size);
}

//	FidelityFX reads depth as floating point; a D24 image maps to an integer surface format it cannot use.
bool depth_format_is_float(VkFormat format)
{
	return VK_FORMAT_D32_SFLOAT_S8_UINT == format || VK_FORMAT_D32_SFLOAT == format || VK_FORMAT_D16_UNORM == format;
}

//	Refusals are logged once each, then counted like any other failed frame.
bool accept_frame(const VK_UpscaleFrame& f)
{
	if (!frame_usable(f))
	{
		if (!g.bad_input_logged)
		{
			g.bad_input_logged = true;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "FSR: dispatch refused, bad input (cmd %p, render %ux%u, color %p/%d %ux%u, depth %p/%d %ux%u, "
			    "motion %p/%d %ux%u, output %p/%d %ux%u)",
			    (void*)f.cmd, f.render_size.width, f.render_size.height, (void*)f.color.image, int(f.color.format),
			    f.color.extent.width, f.color.extent.height, (void*)f.depth.image, int(f.depth.format),
			    f.depth.extent.width, f.depth.extent.height, (void*)f.motion.image, int(f.motion.format),
			    f.motion.extent.width, f.motion.extent.height, (void*)f.output.image, int(f.output.format),
			    f.output.extent.width, f.output.extent.height);
		}
		return false;
	}
	if (!depth_format_is_float(f.depth.format))
	{
		if (!g.bad_depth_logged)
		{
			g.bad_depth_logged = true;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "FSR: dispatch refused, depth format %d is not floating point (need D32_SFLOAT[_S8_UINT] or D16_UNORM)",
			    int(f.depth.format));
		}
		return false;
	}
	return true;
}

//	The description carries the image's own extent, which can exceed render_size for the inputs and is the
//	upscale size for the output. For a depth-stencil image the SDK helper adds the depth and stencil usage
//	bits the backend rebuilds the image format from.
FfxApiResource describe_image(const VK_UpscaleImage& img, VkImageUsageFlags usage, uint32_t state)
{
	VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ci.imageType = VK_IMAGE_TYPE_2D;
	ci.format = img.format;
	ci.extent = {img.extent.width, img.extent.height, 1};
	ci.mipLevels = 1;
	ci.arrayLayers = 1;
	ci.samples = VK_SAMPLE_COUNT_1_BIT;
	ci.usage = usage;
	return ffxApiGetResourceVK((void*)img.image, ffxApiGetImageResourceDescriptionVK(img.image, ci, 0), state);
}

FfxApiResource read_image(const VK_UpscaleImage& img)
{
	return describe_image(img, VK_IMAGE_USAGE_SAMPLED_BIT, FFX_API_RESOURCE_STATE_COMPUTE_READ);
}

FfxApiResource write_image(const VK_UpscaleImage& img)
{
	return describe_image(img, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
}

//	The SDK debug check rejects less than 1 ms, and a frame time can floor far below that.
float clamped_frame_time_ms(float ms)
{
	if (ms <= 0.f)
		return 16.6f;
	return ms < 1.f ? 1.f : (ms > 1000.f ? 1000.f : ms);
}

ffxDispatchDescUpscale describe_dispatch(const VK_UpscaleFrame& f)
{
	ffxDispatchDescUpscale d{};
	d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	d.commandList = f.cmd;
	d.color = read_image(f.color);
	d.depth = read_image(f.depth);
	d.motionVectors = read_image(f.motion);
	d.output = write_image(f.output);
	d.jitterOffset = {f.jitter_x, f.jitter_y};
	//	FSR wants motion from the current to the previous frame in pixels. The frame's vectors point from
	//	previous to current in UV units, so the scale negates and converts.
	d.motionVectorScale = {-float(f.render_size.width), -float(f.render_size.height)};
	d.renderSize = {f.render_size.width, f.render_size.height};
	d.upscaleSize = {f.output.extent.width, f.output.extent.height};
	d.enableSharpening = false; //	R5 sharpens in its own pass, as R4 does
	d.frameTimeDelta = clamped_frame_time_ms(f.frame_time_ms);
	d.preExposure = 1.f;
	d.reset = f.reset || g.fresh; //	a context created this frame has no history to keep
	d.cameraNear = f.near_z;
	d.cameraFar = f.far_z;
	d.cameraFovAngleVertical = f.fov_y;
	d.viewSpaceToMetersFactor = 1.f; //	X-Ray world units are metres
	d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
	return d;
}

ContextKey key_for(const VK_UpscaleFrame& f)
{
	ContextKey key;
	key.render = f.render_size;
	key.output = f.output.extent;
	key.hdr = f.hdr;
	key.provider = g.providers[g.chosen].id;
	return key;
}

bool record_dispatch(const VK_UpscaleFrame& f)
{
	ffxDispatchDescUpscale d = describe_dispatch(f);
	const ffxReturnCode_t rc = g.dispatch_fn(&g.ctx, &d.header);
	if (FFX_API_RETURN_OK != rc)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR: dispatch failed (%s, %d/%d)", return_code_name(rc), g.failed_frames + 1, kMaxFailedFrames);
		return false;
	}
	g.fresh = false;
	return true;
}
} // namespace

//	A device whose depth format FSR cannot read would build the low-resolution targets, fail every dispatch and
//	end up latched off with the frame stuck at the render size, so it is refused up front. HWVK.depth_stencil_format
//	is the one depth format of the renderer, and the upscale frame's depth image has it.
bool vk_fsr_available()
{
	if (g.disabled)
		return false;
	if (!depth_format_is_float(HWVK.depth_stencil_format))
	{
		if (!g.unfit_depth_logged)
		{
			g.unfit_depth_logged = true;
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "FSR: unavailable, depth format %d is not floating point", int(HWVK.depth_stencil_format));
		}
		return false;
	}
	return load_library() && providers_ready();
}

bool vk_fsr_dispatch(const VK_UpscaleFrame& f)
{
	if (!vk_fsr_available())
		return false;
	if (!accept_frame(f) || !ensure_context(key_for(f)) || !record_dispatch(f))
	{
		count_failed_frame();
		return false;
	}
	g.failed_frames = 0;
	return true;
}

//	The library, its entry points and the provider list belong to the loaded library and the device, so they
//	stay. What a failed run latched is cleared: a target rebuild is the user's retry.
void vk_fsr_release_context()
{
	destroy_context();
	g.create_failed = false;
	g.failed_key = ContextKey();
	g.failed_frames = 0;
	g.disabled = false;
	g.bad_input_logged = false;
	g.bad_depth_logged = false;
}

void vk_fsr_release()
{
	destroy_context();
	if (g.dll)
		FreeLibrary(g.dll);
	g = FsrState();
}
