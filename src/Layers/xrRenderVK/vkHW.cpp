// vkHW.cpp - VK_HW (instance, physical device, queues, device, swapchain, VMA
// allocator, the retired static-buffer collector) and VK_FrameLoop (per-frame
// command buffer, acquire/submit/present). Everything else in xrRenderVK
// assumes these are up.
//
// Baseline is Vulkan 1.3 with dynamic rendering, synchronization2, timeline
// semaphores and push descriptors REQUIRED, not probed: the rest of the layer
// has no fallback path for any of them, so SelectPhysicalDevice rejects a
// device that lacks one rather than failing later and further away.
//
// No vkQueueWaitIdle / vkDeviceWaitIdle belongs anywhere here except full
// teardown - today that is DestroyDevice and VK_FrameLoop::Destroy, and
// nowhere else in the layer. The frame loop is pipelined on timeline
// semaphores; a wait added for convenience serialises CPU and GPU and the cost
// shows up as an unexplained framerate ceiling, not as a bug.
//
// A static buffer freed mid-frame may still be referenced by command buffers
// in flight, so DestroyStaticBuffer RETIRES rather than destroys and
// CollectStaticBuffers releases once the frame that could have used it has
// completed. Do not shortcut that to a direct vmaDestroyBuffer.

#include "stdafx.h"
#include "vkHW.h"
#include "vkPipeline.h" // PipelineManagerVK.PurgeModule on module destroy
#include "vkConstantTable.h" // RemapGraphicsSets on the way into vkCreateShaderModule
#include "vkGpuPhaseTimer.h"
#include "vkInterfaceFill.h" // VS->PS interface scan at module creation, zero-fill at pipeline build
#include "vkRenderTarget.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkTexture.h"
#include "vkLog.h"
#include "vkStreamline.h"
#include "vkDraw.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/xrRender_console.h" // ps_r4_hdr10_on
//	DXGI_FEATURE_PRESENT_ALLOW_TEARING's type declarations only - the
//	factory itself is created via a dynamically-loaded dxgi.dll, so this
//	header-only include adds no dxgi.lib link dependency.
#include <dxgi1_5.h>
#include <algorithm>
#define VMA_IMPLEMENTATION
#include "vk_mem_alloc.h"

VK_HW HWVK;

//	Every periodic `* VK ...` census gates on RenderDebug::Enabled() (-dxdebug),
//	a cached flag, so no frame-time code path scans the command line.
//
//	Deliberately NOT the gate on failures or correctness-degrading fallbacks:
//	those stay unconditional in the main log via VkLog(...,
//	EVkLogVisibility::MainAndDedicated, ...) regardless of -dxdebug - a silent
//	failure with no witness is the expensive one. Routine analysis evidence
//	(this file's own DedicatedOnly records, plus every -dxdebug census) is
//	printed only in a -dxdebug run.
extern float r__vk_streaming_budget;
extern int r__vk_light_occq_precise; // r5.cpp: 0 = occlusion queries begin with flags 0, 1 = PRECISE_BIT

namespace
{
	// Explicit safety margin folded into DeviceLocalStreamingBudget's
	// reserve - covers whatever the other reserve terms do not measure
	// (driver/allocator overhead, VMA's heuristic budget when
	// VK_EXT_memory_budget is absent). Conservative and fixed, not derived -
	// a documented stand-in, never fabricated precision.
	constexpr u64 k_streaming_safety_margin_bytes = 128ull << 20; // 128 MiB
	// Additional fixed margin folded in only when the swapchain reserve term
	// below could not be measured (not yet created, or a format
	// r5_vk_swapchain_format_bytes does not recognize): a conservative fixed
	// byte reserve, never a fabricated per-pixel guess for an unknown format.
	constexpr u64 k_streaming_swapchain_unknown_reserve_bytes = 64ull << 20; // 64 MiB

	// Returns TRUE (and `out_bytes` an estimate) only for swapchain formats
	// this switch explicitly recognizes - every SDR pair and the HDR10 pair
	// CreateSwapchain negotiates. FALSE ("n/a") for anything else - never a
	// fabricated guess for an unrecognized format.
	BOOL r5_vk_swapchain_format_bytes(VkFormat f, u32& out_bytes)
	{
		switch (f)
		{
		case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
		case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
		case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
			out_bytes = 4;
			return TRUE;
		case VK_FORMAT_R16G16B16A16_SFLOAT:
			out_bytes = 8;
			return TRUE;
		default:
			out_bytes = 0;
			return FALSE;
		}
	}
} // namespace

static const char* r5_device_extensions[] =
{
	VK_KHR_SWAPCHAIN_EXTENSION_NAME,
	VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
};

//	Occurrence census keyed on (pMessageIdName x reporting scope), independent
//	of the validation layer's own duplicate_message_limit (the
//	VK_EXT_layer_settings chaining below drives that to 0, so counts are true
//	run totals rather than capped at 10). The callback data is only valid for
//	the duration of the callback, so the id, scope and first message text are
//	copied into owned storage.
//	The scope half makes a whole class attributable: one VUID reported hundreds
//	of thousands of times is a single row if keyed on the id alone, whereas one
//	row per (id, scope) names the producers and their shares. `first` keeps the
//	earliest message text per row, because printed copies of a high-volume class
//	are suppressed after the sixth.
//	Fixed 64-entry table, first-come-first-served: a pair past the 64th still
//	counts toward its classification bucket and validation_messages, it just has
//	no row in the census dump below.
struct R5_VuidCensusEntry
{
	char id[96] = {};
	char scope[48] = {};
	//	Truncated: a validation message runs to several hundred characters and
	//	the identifying head is at the front. One example per row is the point,
	//	not a verbatim transcript - the unsuppressed copies in the log are that.
	char first[192] = {};
	u32 count = 0;
};
static R5_VuidCensusEntry s_vuid_census[64];

//	Guards s_vuid_census and the six severity counters on HWVK (validation_
//	messages, vuid_errors, sync_hazards, pipeline_errors, descriptor_layout_
//	errors, other_warnings) against concurrent Vulkan validation callbacks -
//	the loader may invoke r5_debug_callback from any thread that made the
//	offending call, including a loader thread uploading through the shared
//	queue while the render thread submits. device_lost is bumped separately
//	from the submit/present VkResult checks, not from this callback, so it
//	stays outside this guard's scope.
//	Strictly innermost lock: nothing under this guard may call VkLog,
//	enqueue a log record, or otherwise touch the logger.
static xrCriticalSection s_validation_guard;

//	Returns the running occurrence count for the (id, scope) pair (1 on first
//	sight), or 0 when the id is null or the table is full - callers treat 0 as
//	"always print", so an overflowing table fails open rather than hiding
//	messages. Ids/scopes longer than their owned buffers are truncated for
//	storage and compared truncated, which can only merge two near-identical
//	pairs into one row. `scope` is never null: the caller resolves it to "n/a"
//	when the message carries no attribution, so an unattributable report is
//	its own row rather than silently merging with an attributed one.
//	Caller holds s_validation_guard.
static u32 r5_vuid_census_note(LPCSTR id, LPCSTR scope, LPCSTR msg)
{
	if (!id)
		return 0;
	for (R5_VuidCensusEntry& e : s_vuid_census)
	{
		if (e.id[0] && 0 == strncmp(e.id, id, sizeof(e.id) - 1) &&
		    0 == strncmp(e.scope, scope, sizeof(e.scope) - 1))
			return ++e.count;
		if (!e.id[0])
		{
			strncpy_s(e.id, id, sizeof(e.id) - 1);
			strncpy_s(e.scope, scope, sizeof(e.scope) - 1);
			if (msg)
				strncpy_s(e.first, msg, sizeof(e.first) - 1);
			e.count = 1;
			return 1;
		}
	}
	return 0;
}

//	Mutually exclusive classification bucket for one validation callback
//	invocation. Five here plus device_lost (bumped separately, at the
//	vkQueueSubmit2/vkQueuePresentKHR VkResult checks, not from a validation
//	message) sum to validation_messages.
enum class EValidationBucket : u8
{
	PipelineError,
	DescriptorError,
	VuidError,
	SyncHazard,
	Other,
};

//	Bumps the matching HWVK counter and returns the bucket. Caller holds
//	s_validation_guard; id/msg are already-copied strings, never the raw
//	VkDebugUtilsMessengerCallbackDataEXT pointers, which are only valid for
//	the duration of the callback.
//	Classification is by message-id prefix; it must be revisited if the layer's
//	id naming ever changes.
static EValidationBucket r5_classify_validation(bool is_error, LPCSTR id, LPCSTR msg)
{
	const bool is_vuid_error = is_error && id && 0 == strncmp(id, "VUID-", 5);

	if (is_vuid_error && msg && (strstr(msg, "vkCreateGraphicsPipelines") || strstr(msg, "vkCreateComputePipelines")))
	{
		++HWVK.pipeline_errors;
		return EValidationBucket::PipelineError;
	}
	if (is_vuid_error && msg && (strstr(msg, "vkCmdPushDescriptorSet") || strstr(msg, "Descriptor") || strstr(msg, "imageLayout")))
	{
		++HWVK.descriptor_layout_errors;
		return EValidationBucket::DescriptorError;
	}
	if (is_vuid_error)
	{
		++HWVK.vuid_errors;
		return EValidationBucket::VuidError;
	}
	if ((id && 0 == strncmp(id, "SYNC-", 5)) || (msg && strstr(msg, "hazard detected")))
	{
		++HWVK.sync_hazards;
		return EValidationBucket::SyncHazard;
	}
	++HWVK.other_warnings;
	return EValidationBucket::Other;
}

//	Log category adjudication for a classified bucket. VUID errors that
//	name a specific subsystem get that subsystem's category; everything else
//	(including plain sync hazards) stays Validation... except a sync hazard,
//	which is the one WARNING-severity bucket promoted to MainAndDedicated
//	below, so it reports as Synchronization rather than Validation to say
//	why it was promoted.
static ELogCategory r5_validation_category(EValidationBucket bucket)
{
	switch (bucket)
	{
	case EValidationBucket::PipelineError:   return ELogCategory::Pipeline;
	case EValidationBucket::DescriptorError: return ELogCategory::Descriptor;
	case EValidationBucket::SyncHazard:      return ELogCategory::Synchronization;
	default:                                 return ELogCategory::Validation;
	}
}

//	Short bucket name for the census, so a reader does not have to map an
//	ELogCategory back onto the classification that chose it.
static LPCSTR r5_validation_bucket_name(EValidationBucket bucket)
{
	switch (bucket)
	{
	case EValidationBucket::PipelineError:   return "pipeline";
	case EValidationBucket::DescriptorError: return "descriptor";
	case EValidationBucket::VuidError:       return "vuid";
	case EValidationBucket::SyncHazard:      return "sync";
	default:                                 return "other";
	}
}

//	The first message classified into each bucket, with the id and scope it
//	arrived with. The per-(id, scope) rows below cannot answer "how did this
//	run first go wrong in each class": a bucket's rows are scattered across
//	the table by id and none of them records arrival order. `seen` rather than
//	a non-empty id or message, because a report can legitimately carry
//	neither and the slot must still latch exactly once.
//	Sized from the last enumerator so adding a bucket cannot leave this
//	table short. Guarded by s_validation_guard, like s_vuid_census.
struct R5_BucketFirst
{
	bool seen = false;
	char id[96] = {};
	char scope[48] = {};
	char msg[192] = {};
};
static R5_BucketFirst s_bucket_first[u8(EValidationBucket::Other) + 1];

//	The creation-context window declared in vkHW.h. Per-thread, because module
//	compilation runs on loader threads while the render thread builds
//	pipelines; the validation callback runs on the thread that made the
//	offending call, so the thread that opened the window is the thread that
//	reads it back. `what` is stored as a pointer and MUST therefore be a string
//	literal, same contract as r5_note_hard_failure's argument, for the same
//	reason: it is read back from a different stack frame.
//	The counter is process-wide and interlocked so two threads creating at once
//	cannot mint the same number - a duplicated context number would join two
//	unrelated objects in the log, which is the one failure this must not have.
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

	//	1. Validate and copy every callback-owned pointer before doing
	//	anything else with them: VkDebugUtilsMessengerCallbackDataEXT and
	//	everything it points at is only guaranteed valid for the duration of
	//	this call, and the loader may invoke it from any thread.
	char id_copy[96] = {};
	if (data->pMessageIdName)
		strncpy_s(id_copy, data->pMessageIdName, sizeof(id_copy) - 1);
	const xr_string msg_copy = data->pMessage ? data->pMessage : "";
	//	The reporting scope, from the layer's own context - never from renderer
	//	state, which a creation-time message would read stale and which means
	//	nothing outside a begun render scope.
	//	pCmdBufLabels is ordered oldest-first, so the last entry is the
	//	innermost open vkCmdBeginDebugUtilsLabelEXT region - the pass that was
	//	recording when the offending command was recorded. It is only populated
	//	when the layer can tie one of pObjects to a labelled command buffer, so
	//	an absent list is normal and not a defect.
	//	No label and a creation window open (module or pipeline creation
	//	records nothing into a command buffer, so it can never have one) means
	//	the message belongs to that create call, and the context number joins
	//	this row to the "VK module:"/"VK pipeline:" identity record carrying the
	//	same number.
	//	Neither available is reported as "n/a" rather than blank: an
	//	unattributed row must read as "attribution unavailable", not as an
	//	attributed row whose scope happened to be empty.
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

	//	2. Count, classify and budget under the guard only - never call the
	//	logger while it is held (step 5 is outside this scope).
	EValidationBucket bucket;
	u32 seen;
	{
		xrCriticalSectionGuard guard(s_validation_guard);
		++HWVK.validation_messages;
		bucket = r5_classify_validation(is_error, id_copy[0] ? id_copy : nullptr,
			msg_copy.empty() ? nullptr : msg_copy.c_str());
		R5_BucketFirst& bf = s_bucket_first[u8(bucket)];
		if (!bf.seen)
		{
			bf.seen = true;
			strncpy_s(bf.id, id_copy[0] ? id_copy : "n/a", sizeof(bf.id) - 1);
			strncpy_s(bf.scope, scope_copy, sizeof(bf.scope) - 1);
			strncpy_s(bf.msg, msg_copy.empty() ? "n/a" : msg_copy.c_str(), sizeof(bf.msg) - 1);
		}
		//	Census carries true totals with duplicate_message_limit
		//	defeated, so only the first few instances of each id print - an
		//	unthrottled warning class otherwise pays a VkLog() per draw and
		//	writes a multi-hundred-megabyte log (observed 953K
		//	ShaderOutputNotConsumed lines in one run). Counting continues;
		//	only the printing stops (existing duplicate suppression policy,
		//	preserved as-is).
		seen = r5_vuid_census_note(id_copy[0] ? id_copy : nullptr, scope_copy,
			msg_copy.empty() ? nullptr : msg_copy.c_str());
	}
	//	Shared census (RenderDebug::Census): the same message keyed by the layer's
	//	numeric messageIdNumber and the scope, so the crash handler's lock-free
	//	RenderDebug::OnCrash() reports R5's validation totals alongside every other
	//	renderer's - this file's own census above sits behind an xrCriticalSection
	//	and cannot be read from a crash filter. emit = false: this callback
	//	prints its own per-message line below, in the established R5 format. Taken
	//	after s_validation_guard is released (the census has its own spin lock and
	//	the guard is the strictly innermost lock).
	RenderDebug::Census().Note(
		is_error ? RenderDebug::ValidationCensus::Error : RenderDebug::ValidationCensus::Warning,
		u32(data->messageIdNumber), scope_copy, msg_copy.c_str(), false);
	//	3/4. Guard released. Only the copies made in step 1 and the immutable
	//	seen/bucket results from step 2 are touched from here on.
	if (seen > 6)
		return VK_FALSE; // still counted above, just not printed again

	//	6. ERROR is always MainAndDedicated. WARNING/performance defaults to
	//	DedicatedOnly unless it is a known synchronization hazard - a missed
	//	barrier can silently lose or corrupt a frame's contents with an
	//	otherwise clean-looking validation log, so it is promoted too. No
	//	VUID-tagged bucket (Pipeline/Descriptor/Vuid) can occur at WARNING
	//	severity: r5_classify_validation requires is_error for all three.
	//	The warning arm additionally routes on VkLogSinkEnabled(), not on the
	//	validation flag: a validation-only run has diagnostic records off, and
	//	VkLog drops a DedicatedOnly record then, so the warning classes - which
	//	is where the high-volume attachment findings live - would vanish from
	//	the only run that can produce them. Errors and sync hazards keep
	//	MainAndDedicated unconditionally, per this file's stated contract.
	const EVkLogVisibility vis =
		(is_error || EValidationBucket::SyncHazard == bucket) ? EVkLogVisibility::MainAndDedicated
		: VkLogSinkEnabled()                                  ? EVkLogVisibility::DedicatedOnly
		                                                      : EVkLogVisibility::MainAndDedicated;
	const ELogSeverity log_sev = is_error ? ELogSeverity::Error : ELogSeverity::Warning;
	const ELogCategory cat = r5_validation_category(bucket);

	//	5. Call VkLog last, with the guard long released. The scope rides on
	//	every printed line, not only the census, because the six copies a class
	//	is allowed are the only ones a reader ever sees in full and a message
	//	body does not name the pass that produced it.
	if (6 == seen)
		VkLog(cat, log_sev, vis,
			"VK: further '%s' reports in [%s] suppressed from the log, census keeps counting",
			id_copy[0] ? id_copy : "?", scope_copy);
	else
		VkLog(cat, log_sev, vis, "VK: [%s] %s", scope_copy, msg_copy.c_str());
	return VK_FALSE;
}

void r5_report_validation(BOOL full_census)
{
	//	7. Snapshot counters and census under the guard, then format/log
	//	outside it - formatting/logging must never happen while held.
	u32 total, vuid, sync, pipeline, descriptor, other;
	R5_VuidCensusEntry snapshot[64];
	R5_BucketFirst bucket_snapshot[u8(EValidationBucket::Other) + 1];
	{
		xrCriticalSectionGuard guard(s_validation_guard);
		total = HWVK.validation_messages;
		vuid = HWVK.vuid_errors;
		sync = HWVK.sync_hazards;
		pipeline = HWVK.pipeline_errors;
		descriptor = HWVK.descriptor_layout_errors;
		other = HWVK.other_warnings;
		if (full_census)
		{
			memcpy(snapshot, s_vuid_census, sizeof(snapshot));
			memcpy(bucket_snapshot, s_bucket_first, sizeof(bucket_snapshot));
		}
	}
	//	device_lost/surface_lost are bumped from the render thread's
	//	submit/present VkResult checks, not from this callback, so both are
	//	outside s_validation_guard's protection scope and read unguarded here.
	//	Visibility follows VkLogSinkEnabled(), which is NOT the same question as
	//	whether validation was asked for: a validation-only run has diagnostic
	//	records off, and VkLog DROPS a DedicatedOnly record then. A
	//	validation-only run is the only run that produces validation data at
	//	all, so it must not be the one run that reports no census. Bounded on
	//	purpose: this is the exit summary plus its census rows, never a
	//	per-callback record.
	const EVkLogVisibility vis = VkLogSinkEnabled()
		                             ? EVkLogVisibility::DedicatedOnly
		                             : EVkLogVisibility::MainAndDedicated;
	VkLog(ELogCategory::Validation, ELogSeverity::Info, vis,
		"VK validation: %u total | %u vuid, %u sync, %u pipeline, %u descriptor, %u device_lost, %u other"
		" | %u surface_lost (WSI, surface+swapchain recovery attempted, not necessarily successful)",
		total, vuid, sync, pipeline, descriptor, HWVK.device_lost.load(std::memory_order_relaxed), other,
		HWVK.surface_lost.load(std::memory_order_relaxed));
	if (!full_census)
		return;
	//	One row per (VUID, scope) pair with its own count, then that row's first
	//	message. A bare per-VUID total cannot say which pass owns a class; these
	//	counts are whole-run occurrence totals for the pair, not rates, and they
	//	sum per id to what a per-VUID census would have printed.
	for (const R5_VuidCensusEntry& e : snapshot)
	{
		if (!e.id[0])
			continue;
		VkLog(ELogCategory::Validation, ELogSeverity::Info, vis,
			"VK vuid census: %s [%s] x%u", e.id, e.scope, e.count);
		VkLog(ELogCategory::Validation, ELogSeverity::Info, vis,
			"VK vuid first: %s [%s] %s", e.id, e.scope, e.first[0] ? e.first : "n/a");
	}
	//	One example per classification bucket, in arrival order within the
	//	bucket - what the (id, scope) rows above cannot say, since they are
	//	ordered by first appearance of the pair and carry no bucket.
	for (u8 b = 0; b < u8(EValidationBucket::Other) + 1; ++b)
	{
		const R5_BucketFirst& bf = bucket_snapshot[b];
		if (!bf.seen)
			continue;
		VkLog(ELogCategory::Validation, ELogSeverity::Info, vis,
			"VK validation first: %s | %s [%s] %s",
			r5_validation_bucket_name(EValidationBucket(b)), bf.id, bf.scope, bf.msg);
	}
}

void r5_note_hard_failure(LPCSTR what)
{
	HWVK.hard_failures.fetch_add(1, std::memory_order_relaxed);
	LPCSTR expected = nullptr; // first failure wins; losers of the race keep the winner's text
	HWVK.hard_failure_first.compare_exchange_strong(expected, what, std::memory_order_release, std::memory_order_relaxed);
}

//	vulkan-1.dll is delay-loaded by the executable (xrEngine.vcxproj), so a
//	machine without a Vulkan loader would otherwise raise an unhandled
//	delay-load exception at the first vk* call instead of reaching any
//	message. Probed with the plain search order the delay-load helper itself
//	uses; the module handle is deliberately never released, so the helper's
//	own LoadLibrary resolves to this same already-mapped module. The loader
//	must also be 1.3 or newer: the first 1.3 core export a 1.1/1.2 loader
//	lacks (vkQueueSubmit2, vkCmdBeginRendering) would otherwise raise the
//	same unhandled delay-load exception. A loader older than 1.1 does not
//	export vkEnumerateInstanceVersion at all, which reads as 1.0. The
//	verdict is latched: the first caller (VK_HW::test_hw) logs, later ones
//	just read it.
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
			VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: the Vulkan loader (vulkan-1.dll) is version %u.%u.%u, R5 needs 1.3 or newer - update the GPU "
				"driver (or the Vulkan Runtime), or start a DirectX build of the game.",
				VK_VERSION_MAJOR(loader_version), VK_VERSION_MINOR(loader_version), VK_VERSION_PATCH(loader_version));
			return false;
		}
		const DWORD err = GetLastError();
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vulkan-1.dll could not be loaded (Win32 error %lu). The Vulkan loader ships with the "
			"graphics driver - install or update the GPU driver (or the Vulkan Runtime), or start a "
			"DirectX build of the game.", err);
		return false;
	}();
	return available;
}

//	Appends the names in `wanted` that `offered` lists and `extensions` does not hold yet. Returns the wanted
//	names that are not offered, separated by spaces; empty when every one is enabled.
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
	//	Earliest point in the renderer's life, and ahead of every consumer:
	//	nothing logs a census before a Vulkan instance exists.
	if (!r5_vulkan_loader_available())
		return FALSE;

	//	Streamline has to be running before the instance it will be handed is created. The probe instance
	//	in test_hw stays outside it.
	vk_sl_startup();

	VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app.pApplicationName = "S.T.A.L.K.E.R. Anomaly";
	app.pEngineName = "X-Ray R5";
	//	Ask for Vulkan 1.4 only when the loader reports it (an older
	//	loader would reject a newer apiVersion on some drivers) and -vkapi13 is
	//	absent. The device still has to report 1.4 itself for 1.4 core to be
	//	available; instance 1.4 + device 1.3 is legal and leaves 1.3 behaviour.
	u32 loader_version = VK_API_VERSION_1_0;
	if (auto enumerate_version = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"))
		enumerate_version(&loader_version);
	const bool force_13 = RenderDebug::Api13Requested();
	app.apiVersion = (!force_13 && loader_version >= VK_API_VERSION_1_4) ? VK_API_VERSION_1_4 : VK_API_VERSION_1_3;
	instance_api_version = app.apiVersion;

	xr_vector<const char*> extensions;
	extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
	extensions.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);

	//	VK_EXT_swapchain_colorspace: prerequisite for CreateSwapchain's HDR10
	//	negotiation to see or select anything beyond
	//	the SDR pair - without it enabled, the spec limits
	//	vkGetPhysicalDeviceSurfaceFormatsKHR to reporting
	//	VK_COLOR_SPACE_SRGB_NONLINEAR_KHR alone. Probed and pushed only when
	//	the loader actually has it, the same pattern as the validation layer
	//	check just below: a machine without it still creates its instance
	//	exactly as before. The negotiation itself only runs when
	//	ps_r4_hdr10_on is set; otherwise the only observable effect of this
	//	push is extra format/color-space pairs in the
	//	"* VK: surface format" census CreateSwapchain already logs.
	//	The same list answers whether the loader offers VK_EXT_debug_utils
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
		// only request the layer if the loader actually has it, else
		// vkCreateInstance fails outright on machines without the SDK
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
			VkLog(ELogCategory::Validation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: validation requested but VK_LAYER_KHRONOS_validation not present");
	}

	//	VK_EXT_debug_utils: pass labels and object names for RenderDoc/Nsight and
	//	for the validation layer's own messages. Wanted whenever markers are
	//	(RenderDebug::MarkersEnabled(): -dxdebug, -gpu_markers, a debugger,
	//	renderdoc.dll) - NOT only under validation - or when the validation layer
	//	is active (the messenger needs it). Requested once however many of those
	//	hold, and only when something offers it: the extension list is checked
	//	against the loader first, then against the validation layer, which on
	//	some installs is the only provider.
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
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: VK_EXT_debug_utils not offered by the loader%s - pass labels and object names are off",
				layers.empty() ? "" : " or the validation layer, validation messages lose their scope");
	}

	//	Synchronization validation, on top of the core layer. Core validation
	//	only catches API misuse - a call that is illegal on its face. It says
	//	nothing about a MISSING barrier, because every individual call in that
	//	case is legal; the defect is the gap between two of them. That class
	//	shows up as a target that silently loses contents or reads a stale
	//	value, with a clean validation log, which is indistinguishable from a
	//	logic bug by inspection and is why it has to be instrumented rather
	//	than reasoned about.
	//	Chained rather than replacing pNext: the struct is only linked when the
	//	layer is actually present, so a machine without the SDK still creates its
	//	instance normally.
	VkValidationFeatureEnableEXT vf_enable[] = {
	    VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT,
	};
	VkValidationFeaturesEXT vf{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
	vf.enabledValidationFeatureCount = u32(std::size(vf_enable));
	vf.pEnabledValidationFeatures = vf_enable;

	//	VK_EXT_layer_settings: the only in-code way to drive
	//	VK_LAYER_KHRONOS_validation's duplicate_message_limit (default 10) to
	//	0, so it stops silently un-inviting r5_debug_callback for a VUID after
	//	its 10th occurrence - which would otherwise undercount exactly what
	//	the per-VUID census above exists to report. Queried against the
	//	validation layer by name, not pLayerName=nullptr: the spec only returns
	//	implementation/implicit-layer extensions for a nullptr query, and on
	//	stock loader+SDK installs VK_EXT_layer_settings is advertised as
	//	VK_LAYER_KHRONOS_validation's own layer extension - so a nullptr query
	//	never sees it and duplicate_message_limit silently keeps its default of
	//	10 however new the loader is.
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
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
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

	VkResult res = vkCreateInstance(&ci, nullptr, &instance);
	if (VK_SUCCESS != res && app.apiVersion > VK_API_VERSION_1_3)
	{
		//	Graceful 1.3 fallback: a loader/driver stack that refuses a 1.4
		//	instance still gets the 1.3 one R5 has always used.
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: vkCreateInstance with apiVersion 1.4 failed (%d) - retrying with 1.3", res);
		instance = VK_NULL_HANDLE;
		app.apiVersion = VK_API_VERSION_1_3;
		instance_api_version = VK_API_VERSION_1_3;
		res = vkCreateInstance(&ci, nullptr, &instance);
	}
	if (VK_SUCCESS != res)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkCreateInstance failed (%d)", res);
		vk_sl_shutdown();
		return FALSE;
	}
	instance_extensions_enabled.assign(extensions.begin(), extensions.end());

	ext_debug_utils = enable_debug_utils;
	if (ext_debug_utils)
		InitDebugUtils();
	//	Fatal paths (asserts, the unhandled-exception filter) dump the validation
	//	census and the GPU/frame state through this; removed in DestroyDevice.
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

// returns TRUE when the device carries every feature R5 requires; on
// FALSE, *out_reason (when non-null) names the first requirement this
// candidate failed, so a per-candidate rejection can be logged instead of
// only the aggregate list every requirement gets folded into.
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
	//	scalarBlockLayout is required, not probed-and-fallback: DXC's
	//	-fvk-use-dx-layout compiles every corpus shader against this
	//	layout unconditionally, with no mismatched-layout fallback.
	if (!f12.scalarBlockLayout)
	{
		if (out_reason) *out_reason = "scalarBlockLayout";
		return FALSE;
	}

	//	geometryShader: the fluid simulation's base grid pass compiles and
	//	binds a real geometry-shader module with no CPU-side substitute
	//	(r5_fluid_sim.cpp fluid_load_gs/RCache.set_GS) - a device that cannot
	//	bind a GS stage cannot run that pass, so this is a selection
	//	requirement rather than a degrade-and-warn feature.
	if (!f2.features.geometryShader)
	{
		if (out_reason) *out_reason = "geometryShader";
		return FALSE;
	}
	//	samplerAnisotropy: VK_SamplerCache::GetOrCreate enables anisotropic
	//	sampling whenever the console aniso setting is above 1x with no
	//	feature check of its own - VUID-VkSamplerCreateInfo-anisotropyEnable-
	//	01070 makes that a validation error on a device that does not report
	//	the feature, not a graceful fallback, so this is a selection
	//	requirement too.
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

//	First graphics+compute queue family of `pd` that can present to `surface`;
//	u32(-1) when there is none. The graphics family also carries every compute
//	dispatch (HDAO-ultra, fluid, SSFX): all of it is recorded into the
//	graphics command buffer and submitted on queue_graphics, so COMPUTE_BIT is
//	required here, not just graphics + present. `families` receives the
//	family table for the caller's own use.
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

//	-vkdevice <index|substring>: pick the GPU explicitly on a multi-GPU rig.
//	A number selects by vkEnumeratePhysicalDevices order (the "VK: device [n]"
//	lines the selection logs); anything else is a case-insensitive substring
//	of the device name, optionally double-quoted when it holds spaces. The
//	command line is lower-cased at startup, hence the case-insensitive match.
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
	constexpr size_t k_flag_len = 9; // strlen("-vkdevice")
	for (const char* p = Core.Params; p && (p = strstr(p, "-vkdevice")); p += k_flag_len)
	{
		if (p != Core.Params && ' ' != p[-1] && '\t' != p[-1])
			continue; // the text sits inside another token, not a flag of its own
		const char* v = p + k_flag_len;
		if (*v != ' ' && *v != '\t' && *v != '=')
			continue; // a longer flag that merely starts with -vkdevice
		while (*v == ' ' || *v == '\t' || *v == '=')
			++v;
		if (!*v)
			break; // flag given without a value
		if ('-' == *v)
			continue; // bare flag before another one; a later -vkdevice may still carry the value
		const char* end;
		if ('"' == *v)
		{
			++v;
			end = strchr(v, '"');
			if (!end)
				end = v + strlen(v);
		}
		else
		{
			end = v;
			while (*end && ' ' != *end && '\t' != *end)
				++end;
		}
		const size_t n = _min(size_t(end - v), sizeof(o.text) - 1);
		if (!n)
			break;
		memcpy(o.text, v, n);
		o.text[n] = 0;
		o.active = true;
		o.by_index = true;
		for (size_t i = 0; i < n; ++i)
			if (o.text[i] < '0' || o.text[i] > '9')
			{
				o.by_index = false;
				break;
			}
		if (o.by_index)
			o.index = u32(atoi(o.text));
		break;
	}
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

//	Automatic ranking: a real display GPU beats a slower one, and a CPU
//	implementation ranks below everything (it only gets here when forced).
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

//	One candidate's verdict: TRUE when R5 can run on it, otherwise `why`
//	receives the exact reason. A CPU implementation is refused unless
//	`allow_cpu` (an explicit -vkdevice pick). `surface` may be null (the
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
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: no Vulkan devices present");
		return FALSE;
	}
	xr_vector<VkPhysicalDevice> devices(count);
	vkEnumeratePhysicalDevices(instance, &count, devices.data());

	const R5DeviceOverride override_request = r5_parse_vkdevice_override();
	if (override_request.active)
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			"VK: -vkdevice override requested: %s \"%s\"",
			override_request.by_index ? "index" : "name containing", override_request.text);

	//	Every candidate is logged once, with the same index -vkdevice takes, so
	//	a multi-GPU user can see what was offered and why a device lost.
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
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				"VK: device [%u] [vendor:%04X] %s (%s, Vulkan %u.%u.%u) usable",
				i, props.vendorID, props.deviceName, r5_device_type_name(props.deviceType),
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));
		else
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				"VK: device [%u] [vendor:%04X] %s (%s, Vulkan %u.%u.%u) rejected - %s",
				i, props.vendorID, props.deviceName, r5_device_type_name(props.deviceType),
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), why);
		if (!usable)
			continue;

		if (is_forced_pick && VK_NULL_HANDLE == forced)
			forced = pd;
		//	Type first; between two devices of the same type the larger
		//	DEVICE_LOCAL heap wins, and enumeration order breaks a full tie.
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
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: -vkdevice \"%s\" matched no usable device - falling back to automatic selection",
				override_request.text);
	}
	if (VK_NULL_HANDLE == best)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: no device meets R5 requirements (see the per-device lines above; needs Vulkan 1.3, "
			"dynamic rendering, sync2, timeline semaphores, scalarBlockLayout, push descriptors, "
			"geometryShader, samplerAnisotropy, and a graphics+compute queue that can present to the window)");
		return FALSE;
	}

	physical_device = best;
	vkGetPhysicalDeviceProperties(physical_device, &physical_device_props);
	device_api_version = _min(instance_api_version, physical_device_props.apiVersion);

	//	The driver's own name/info strings and the raw packed driverVersion:
	//	VK_VERSION_* decoding is only right for vendors that follow the Vulkan
	//	packing (NVIDIA and Intel pack it their own way), so the hex value is
	//	logged undecoded next to what the driver says about itself. Device API
	//	1.3 was required by r5_device_suitable, so the 1.2 properties exist.
	//	Queried first: the device-context record below prints driver_desc.
	VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
	VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
	p2.pNext = &p12;
	vkGetPhysicalDeviceProperties2(physical_device, &p2);
	xr_sprintf(driver_desc, sizeof(driver_desc), "%s %s (raw 0x%08X)", p12.driverName, p12.driverInfo,
	    physical_device_props.driverVersion);
	// -dxdebug is the sole gate of the diagnostic records (see vkLog.h): write
	// the context record once, after physical_device_props is available and
	// before the first device line. There is no runtime console toggle.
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
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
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
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: no graphics+compute+present queue family");
		return FALSE;
	}
	{
		const VkQueueFamilyProperties& g = families[queue_family_graphics];
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			"VK: queue family - graphics %u flags 0x%X (graphics=%d compute=%d transfer=%d, %u queues, timestampValidBits %u)",
			queue_family_graphics, u32(g.queueFlags),
			(g.queueFlags & VK_QUEUE_GRAPHICS_BIT) ? 1 : 0, (g.queueFlags & VK_QUEUE_COMPUTE_BIT) ? 1 : 0,
			(g.queueFlags & VK_QUEUE_TRANSFER_BIT) ? 1 : 0, g.queueCount, g.timestampValidBits);
	}
	return TRUE;
}

//	Vulkan has no equivalent of R4's DXGI_FEATURE_PRESENT_ALLOW_TEARING
//	factory query, and no IDXGIFactory of its own, so a throwaway one is
//	created here purely to ask this one question, then released. Loaded
//	dynamically (dxgi.dll from System32 only, not the DLL search path) so
//	this Vulkan-only translation unit never needs a static dxgi.lib link.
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

//	Swapchain recreate backoff/streak state (defined with the suboptimal
//	throttle below): a new device starts with none of its predecessor's.
static void r5_swapchain_backoff_reset();

//	Raises, in `enabled`, every VkBool32 flag of `wanted` that `supported` also has, over the byte range
//	[first, end) of the three feature structs (all the same type). Returns how many wanted flags `supported`
//	lacks.
static u32 r5_enable_supported_flags(void* enabled, const void* wanted, const void* supported, size_t first, size_t end)
{
	u32 unsupported = 0;
	for (size_t at = first; at < end; at += sizeof(VkBool32))
	{
		VkBool32& enabled_flag = *reinterpret_cast<VkBool32*>(static_cast<char*>(enabled) + at);
		const VkBool32 wanted_flag = *reinterpret_cast<const VkBool32*>(static_cast<const char*>(wanted) + at);
		const VkBool32 supported_flag = *reinterpret_cast<const VkBool32*>(static_cast<const char*>(supported) + at);
		if (!wanted_flag)
			continue;
		if (supported_flag)
			enabled_flag = VK_TRUE;
		else
			++unsupported;
	}
	return unsupported;
}

static u32 r5_enable_supported_features(VkPhysicalDeviceVulkan12Features& enabled,
	const VkPhysicalDeviceVulkan12Features& wanted, const VkPhysicalDeviceVulkan12Features& supported)
{
	constexpr size_t first = offsetof(VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge);
	constexpr size_t end = offsetof(VkPhysicalDeviceVulkan12Features, subgroupBroadcastDynamicId) + sizeof(VkBool32);
	return r5_enable_supported_flags(&enabled, &wanted, &supported, first, end);
}

static u32 r5_enable_supported_features(VkPhysicalDeviceVulkan13Features& enabled,
	const VkPhysicalDeviceVulkan13Features& wanted, const VkPhysicalDeviceVulkan13Features& supported)
{
	constexpr size_t first = offsetof(VkPhysicalDeviceVulkan13Features, robustImageAccess);
	constexpr size_t end = offsetof(VkPhysicalDeviceVulkan13Features, maintenance4) + sizeof(VkBool32);
	return r5_enable_supported_flags(&enabled, &wanted, &supported, first, end);
}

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
	VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
	sci.hinstance = GetModuleHandle(nullptr);
	sci.hwnd = hwnd;
	if (VK_SUCCESS != WsiVK.CreateWin32SurfaceKHR(instance, &sci, nullptr, &surface))
	{
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkCreateWin32SurfaceKHR failed");
		return FALSE;
	}

	if (!SelectPhysicalDevice())
		return FALSE;
	vk_sl_adapter_chosen(physical_device);
	if (!SelectQueueFamilies())
		return FALSE;

	//	Cached once per device bring-up rather than re-probed on every
	//	swapchain (re)creation - the OS/driver factory answer does not
	//	change within one device's lifetime.
	supports_present_allow_tearing = r5_query_present_allow_tearing();

	const float priority = 1.f;
	//	One queue on the graphics+compute+present family: every upload, copy and
	//	compute dispatch is recorded for and submitted on it (see upload_pool in
	//	vkHW.h). There is no dedicated transfer queue.
	VkDeviceQueueCreateInfo queues[1]{};
	u32 queue_count = 0;
	queues[queue_count] = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	queues[queue_count].queueFamilyIndex = queue_family_graphics;
	queues[queue_count].queueCount = 1;
	queues[queue_count].pQueuePriorities = &priority;
	++queue_count;

	VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	f13.dynamicRendering = VK_TRUE;
	f13.synchronization2 = VK_TRUE;
	//	Every r3 shader with a `clip()` or `discard` - the whole alpha-tested
	//	half of the world corpus - compiles to OpDemoteToHelperInvocation, and
	//	vkCreateShaderModule rejects the module outright if the feature is off.
	//	Vulkan 1.3 requires it of every implementation, so there is nothing to
	//	probe for.
	f13.shaderDemoteToHelperInvocation = VK_TRUE;
	VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	f12.pNext = &f13;
	f12.timelineSemaphore = VK_TRUE;
	//	Required by r5_device_suitable above (DXC's -fvk-use-dx-layout
	//	compilation needs it, no fallback), so this is unconditional like
	//	timelineSemaphore just above rather than a query-then-enable - a
	//	device reaching CreateDevice already reported it, and enabling a
	//	feature the device does not report fails vkCreateDevice outright
	//	regardless.
	f12.scalarBlockLayout = VK_TRUE;
	//	f11 is the tail of the core-feature chain (f2 -> f12 -> f13 -> f11); the
	//	extension feature structs below are prepended to f2.pNext, so they sit in
	//	front of f12. It carries only the FidelityFX upscaler's optional bits,
	//	each copied from the support probe further down.
	VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
	f13.pNext = &f11;
	VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	f2.pNext = &f12;
	//	Core features the shader corpus uses. A SPIR-V module declaring the
	//	Tessellation capability against a device created without the feature is
	//	a validation error at vkCreateShaderModule time - the module is created
	//	long before any pipeline would exercise the stage.
	//	tessellationShader is queried rather than assumed: enabling a
	//	VkPhysicalDeviceFeatures member the device does not report fails
	//	vkCreateDevice outright (VUID-VkDeviceCreateInfo-pEnabledFeatures-
	//	shaderStorageImageMultisample-... family - any unsupported enabled
	//	feature is a hard error), which would turn a card that boots R4 fine
	//	into one that cannot boot R5 at all. tessellationShader degrades
	//	gracefully (the pipeline layer skips patch topology and the tess.hs/
	//	tess.ds blenders render flat, matching R4's own pre-FL11 behaviour),
	//	so it is left out of r5_device_suitable; geometryShader and
	//	samplerAnisotropy have no such fallback in this backend and are
	//	selection requirements instead - see r5_device_suitable above.
	VkPhysicalDeviceFeatures supported{};
	vkGetPhysicalDeviceFeatures(physical_device, &supported);
	has_tessellation = supported.tessellationShader ? TRUE : FALSE;
	f2.features.tessellationShader = has_tessellation;   // SSS tess.hs / tess.ds
	if (!has_tessellation)
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: tessellationShader not supported - tess.hs/tess.ds blenders render flat (R4 parity gap)");

	//	rt_ssao (D3DFMT_R16F -> VK_FORMAT_R16_SFLOAT) wants VK_IMAGE_USAGE_
	//	STORAGE_BIT for the HDAO-ultra compute kernel. R16_SFLOAT storage-image
	//	support is not in Vulkan's core-mandatory set (only R8G8B8A8_*, R32_*,
	//	R32G32_* and R32G32B32A32_* are guaranteed) - it needs this feature.
	//	The feature bit is the spec-level guarantee; the format query below is
	//	the direct answer for this one format and mirrors the depth-stencil
	//	format probe later in this function.
	has_storage_ext_formats = supported.shaderStorageImageExtendedFormats ? TRUE : FALSE;
	f2.features.shaderStorageImageExtendedFormats = has_storage_ext_formats;
	if (has_storage_ext_formats)
	{
		VkFormatProperties ssao_fmt{};
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_R16_SFLOAT, &ssao_fmt);
		if (!(ssao_fmt.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
			has_storage_ext_formats = FALSE;
	}
	if (!has_storage_ext_formats)
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: shaderStorageImageExtendedFormats not supported - HDAO-ultra cannot run, falls back to the pixel-shader HDAO path");

	//	Texel-buffer features the shader bus buffer lanes need (vkHW.h
	//	has_bus_texel_*). Format-property queries only; no device feature is
	//	involved. A missing feature leaves the matching flag FALSE and the bus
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
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: texel buffer features incomplete (uniform %s, storage %s, R32_UINT atomic %s) - shader bus "
				"buffer lanes and compute buffer passes are refused",
				has_bus_texel_srv ? "yes" : "no", has_bus_texel_uav ? "yes" : "no",
				has_bus_texel_atomic ? "yes" : "no");
	}

	//	D3DDECLTYPE_UDEC3 / DEC3N elements are fetched as A2B10G10R10 UINT and
	//	SNORM, which must be vertex-buffer capable (VUID-00623); off, those
	//	elements fail as unmapped instead of creating an invalid pipeline. The
	//	SINT format (the signedness coercion) is probed separately so its absence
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
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: A2B10G10R10 UINT/SNORM vertex fetch unsupported - UDEC3/DEC3N declarations are refused");
		if (!fetch_sint_ok)
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: A2B10G10R10 SINT vertex fetch unsupported - signed-coerced 10-bit declarations are refused");
	}

	//	Unknown-format storage images. The shader compiler asks DXC for an
	//	Unknown OpTypeImage format on every storage image the source leaves
	//	unannotated, so a mounted RWTexture2D<float> with no
	//	[[vk::image_format]] needs these two rather than a lucky guess at the
	//	view's format. Probed and enabled the same way as the two above -
	//	enabling an unreported VkPhysicalDeviceFeatures member fails
	//	vkCreateDevice outright - and both halves are required together
	//	because an HLSL RWTexture load is an OpImageRead and a store is an
	//	OpImageWrite.
	has_storage_image_read_without_format = supported.shaderStorageImageReadWithoutFormat ? TRUE : FALSE;
	has_storage_image_write_without_format = supported.shaderStorageImageWriteWithoutFormat ? TRUE : FALSE;
	f2.features.shaderStorageImageReadWithoutFormat = has_storage_image_read_without_format;
	f2.features.shaderStorageImageWriteWithoutFormat = has_storage_image_write_without_format;
	has_unformatted_storage_images =
		(has_storage_image_read_without_format && has_storage_image_write_without_format) ? TRUE : FALSE;
	if (!has_unformatted_storage_images)
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: unformatted storage images unavailable (read %s, write %s) - any compute kernel declaring "
			"RWTexture without an explicit format is refused rather than bound with a guessed format",
			has_storage_image_read_without_format ? "yes" : "no",
			has_storage_image_write_without_format ? "yes" : "no");

	//	geometryShader and samplerAnisotropy are already required by
	//	r5_device_suitable above, so these two are TRUE here by construction -
	//	queried and enabled the same way regardless, so a future change to
	//	that gate can never silently start requesting an unreported feature.
	has_geometry_shader = supported.geometryShader ? TRUE : FALSE;
	f2.features.geometryShader = has_geometry_shader;   // r3 .gs stages, fluid-sim base grid

	has_sampler_anisotropy = supported.samplerAnisotropy ? TRUE : FALSE;
	f2.features.samplerAnisotropy = has_sampler_anisotropy;   // D3DTEXF_ANISOTROPIC samplers

	//	shaderClipDistance: enabled whenever the adapter reports it. The
	//	mounted accum_volumetric.vs declares SV_ClipDistance0/1 and fills all
	//	six components from dot(hpos, FrustumClipPlane[i]) with no branch, and
	//	the pass has no variant that omits them - the module comes from mounted
	//	text this backend does not edit. An adapter that does NOT report the
	//	feature runs that module invalid, so the queried value is logged
	//	unconditionally below rather than inferred from a symptom later. Not a
	//	selection requirement: no adapter has been observed refusing it, and
	//	rejecting a device on an unmeasured feature bit would trade a possible
	//	invalid module for a certain failure to start.
	f2.features.shaderClipDistance = supported.shaderClipDistance ? VK_TRUE : VK_FALSE;   // accum_volumetric.vs SV_ClipDistance0/1
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		"VK: shaderClipDistance %s - accum_volumetric.vs writes SV_ClipDistance0/1 unconditionally",
		supported.shaderClipDistance ? "reported, enabled" : "NOT reported (clip-distance writes invalid)");

	//	maintenance4: enabled whenever the adapter reports it, for the same
	//	reason as shaderClipDistance above - the interface it legalises is
	//	authored in mounted text this backend does not edit. The winning sky2
	//	pair declares TEXCOORD0 as float4 leaving the vertex stage (xyz cube
	//	direction plus a tonemap scale in w) and float3 entering the pixel
	//	stage, which reads only xyz. Without maintenance4 an output wider than
	//	its matching input is invalid; with it the extra component is defined
	//	to be discarded, which is exactly what the pixel stage already does.
	//	Not a selection requirement: absent the feature nothing breaks that is
	//	not already broken, the interface simply stays reported.
	//	f13 above is the REQUEST struct; dynamicRendering and its neighbours
	//	are set unconditionally because r5_device_suitable already required
	//	them. maintenance4 is not required, so it needs its own support read.
	VkPhysicalDeviceVulkan13Features supported_13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	//	supported_12 rides the same probe for samplerMirrorClampToEdge (see below).
	VkPhysicalDeviceVulkan12Features supported_12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	supported_12.pNext = &supported_13;
	//	supported_11 rides the same probe for the FidelityFX feature set (below).
	VkPhysicalDeviceVulkan11Features supported_11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
	supported_13.pNext = &supported_11;
	VkPhysicalDeviceFeatures2 probe_13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
	probe_13.pNext = &supported_12;
	vkGetPhysicalDeviceFeatures2(physical_device, &probe_13);
	f13.maintenance4 = supported_13.maintenance4;   // sky2 v2p TEXCOORD0 float4 -> float3
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		"VK: maintenance4 %s - sky2 v2p TEXCOORD0 is float4 out, float3 in",
		supported_13.maintenance4 ? "reported, enabled" : "NOT reported (wider-output interface stays invalid)");

	//	fillModeNonSolid degrades like tessellationShader above. Live callers
	//	of a non-solid fill mode exist (R5DebugRender::SetFillMode, the
	//	uber_deffer wireframe passes -> VK_PipelineKey::fill_mode ->
	//	r5_polygon_mode, vkPipeline.cpp), so a device without the feature
	//	must see them clamped to FILL by the pipeline layer (see has_fill_
	//	mode_non_solid, vkHW.h): VUID-VkPipelineRasterizationStateCreateInfo-
	//	polygonMode-01507.
	has_fill_mode_non_solid = supported.fillModeNonSolid ? TRUE : FALSE;
	f2.features.fillModeNonSolid = has_fill_mode_non_solid;   // rs_wireframe

	//	independentBlend: per-attachment write masks, so a colour attachment the
	//	pixel shader never writes can be masked off (VK_PipelineManager::Build).
	//	Optional: without it every attachment keeps the one canonical entry.
	has_independent_blend = supported.independentBlend ? TRUE : FALSE;
	f2.features.independentBlend = has_independent_blend;

	//	sampleRateShading: the live pixel shaders that declare
	//	SV_SampleIndex compile to SPIR-V with the SampleRateShading capability,
	//	which the device may only run with this feature enabled. Requested only
	//	when reported (an unreported feature fails vkCreateDevice). At 1x
	//	rendering no pipeline sets sampleShadingEnable, so enabling it is a
	//	no-op for every draw.
	const BOOL sample_rate_shading = supported.sampleRateShading ? TRUE : FALSE;
	f2.features.sampleRateShading = sample_rate_shading;
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: sampleRateShading %s", sample_rate_shading ? "reported, enabled"
		: "NOT reported (SV_SampleIndex shaders cannot be created)");

	//	imageCubeArray gates the CUBE_ARRAY views a DDS cube array needs
	//	(vkTexture.cpp); without it such a DDS is refused with a log line.
	has_image_cube_array = supported.imageCubeArray ? TRUE : FALSE;
	f2.features.imageCubeArray = has_image_cube_array;   // sky cubes (plain VK_IMAGE_VIEW_TYPE_CUBE only)

	//	Features the DX-derived shader/texture corpus can legitimately
	//	need, each enabled only when the device reports it (enabling an
	//	unreported feature fails vkCreateDevice outright).
	//	- textureCompressionBC: the BC1-BC7 DDS texture formats. Desktop GPUs
	//	  all report it; the feature is the spec-level licence to create/
	//	  sample those formats.
	//	- samplerMirrorClampToEdge: D3D's D3DTADDRESS_MIRRORONCE.
	//	- shaderImageGatherExtended: Gather with non-constant/offset operands
	//	  (HLSL GatherRed(sampler, uv, offset)) compiles to ImageGatherExtended.
	//	- depthClamp: enabled when reported, but NO pipeline sets
	//	  depthClampEnable. D3D11 R4 never clears DepthClipEnable (verified in
	//	  dx10StateUtils.cpp / dx10StateCache.cpp / tss_def.cpp), so R5 shadow
	//	  casters stay depth-CLIPPED like DX11; turning clamp on would diverge.
	//	- fragmentStoresAndAtomics: pixel-shader UAV writes.
	//	- robustImageAccess (Vulkan 1.3 core, required by the spec of a 1.3
	//	  device): out-of-bounds image access is well defined rather than UB;
	//	  near-free, unlike robustBufferAccess.
	//	robustBufferAccess stays OFF by default - it adds bounds checks to
	//	every buffer access on some vendors - and is enabled only by -vkrobust,
	//	for tracking down an out-of-bounds buffer access.
	f2.features.textureCompressionBC = supported.textureCompressionBC;
	f2.features.shaderImageGatherExtended = supported.shaderImageGatherExtended;
	f2.features.depthClamp = supported.depthClamp;
	has_multi_draw_indirect = supported.multiDrawIndirect ? TRUE : FALSE;
	f2.features.multiDrawIndirect = supported.multiDrawIndirect;   // 5B shadow groups: one vkCmdDrawIndexedIndirect per (pass, geometry)
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: multiDrawIndirect %d maxDrawIndirectCount %u", has_multi_draw_indirect,
		physical_device_props.limits.maxDrawIndirectCount);
	f2.features.fragmentStoresAndAtomics = supported.fragmentStoresAndAtomics;
	//	occlusionQueryPrecise: only for the r__vk_light_occq_precise A/B (OccqBegin
	//	sets VK_QUERY_CONTROL_PRECISE_BIT); enabled whenever reported so the cvar
	//	can be flipped live. It does not change queries begun with flags 0.
	has_occlusion_query_precise = supported.occlusionQueryPrecise ? TRUE : FALSE;
	f2.features.occlusionQueryPrecise = supported.occlusionQueryPrecise;
	f12.samplerMirrorClampToEdge = supported_12.samplerMirrorClampToEdge;
	//	hostQueryReset: the per-frame vkCmdResetQueryPool of the occlusion
	//	pool becomes a host vkResetQueryPool. The -vkdebug timestamp pool
	//	always resets on the command buffer.
	has_host_query_reset = supported_12.hostQueryReset ? TRUE : FALSE;
	f12.hostQueryReset = supported_12.hostQueryReset;
	has_mirror_clamp_to_edge = supported_12.samplerMirrorClampToEdge ? TRUE : FALSE;
	if (!has_mirror_clamp_to_edge)
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: samplerMirrorClampToEdge not supported - MIRRORONCE samplers fall back to CLAMP_TO_EDGE");
	f13.robustImageAccess = supported_13.robustImageAccess;

	//	Features the FidelityFX upscaler's compute kernels and backend declare
	//	(16/8-bit and subgroup shader capabilities, the memory model, descriptor
	//	arrays, and depth-only barriers on a combined depth/stencil image, which
	//	VUID-VkImageMemoryBarrier-image-03320 allows only with
	//	separateDepthStencilLayouts). Each is copied from what the device
	//	reports, so an unreported bit stays off and device creation is not
	//	refused for it. Nothing else in this backend reads them.
	f2.features.shaderInt16 = supported.shaderInt16;
	f11.storageBuffer16BitAccess = supported_11.storageBuffer16BitAccess;
	f11.uniformAndStorageBuffer16BitAccess = supported_11.uniformAndStorageBuffer16BitAccess;
	f12.separateDepthStencilLayouts = supported_12.separateDepthStencilLayouts;
	f12.shaderFloat16 = supported_12.shaderFloat16;
	f12.shaderInt8 = supported_12.shaderInt8;
	f12.storageBuffer8BitAccess = supported_12.storageBuffer8BitAccess;
	f12.uniformAndStorageBuffer8BitAccess = supported_12.uniformAndStorageBuffer8BitAccess;
	f12.shaderSubgroupExtendedTypes = supported_12.shaderSubgroupExtendedTypes;
	f12.vulkanMemoryModel = supported_12.vulkanMemoryModel;
	f12.vulkanMemoryModelDeviceScope = supported_12.vulkanMemoryModel ? supported_12.vulkanMemoryModelDeviceScope : VK_FALSE;
	f12.bufferDeviceAddress = supported_12.bufferDeviceAddress;
	f12.descriptorBindingPartiallyBound = supported_12.descriptorBindingPartiallyBound;
	f12.shaderStorageBufferArrayNonUniformIndexing = supported_12.shaderStorageBufferArrayNonUniformIndexing;
	f13.subgroupSizeControl = supported_13.subgroupSizeControl;
	f13.computeFullSubgroups = supported_13.subgroupSizeControl ? supported_13.computeFullSubgroups : VK_FALSE;
	f13.shaderIntegerDotProduct = supported_13.shaderIntegerDotProduct;

	//	Streamline's own feature bits, each enabled only where the device reports it, so a bit the device
	//	lacks never fails vkCreateDevice. Streamline reads the structs as enabled and decides per feature.
	//	Nothing is requested while Streamline is not active.
	VkPhysicalDeviceVulkan12Features sl_wanted_12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
	VkPhysicalDeviceVulkan13Features sl_wanted_13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
	vk_sl_wanted_features(sl_wanted_12, sl_wanted_13);
	const u32 sl_unsupported_features = r5_enable_supported_features(f12, sl_wanted_12, supported_12) +
		r5_enable_supported_features(f13, sl_wanted_13, supported_13);
	if (0 != sl_unsupported_features)
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			"VK: Streamline asked for %u Vulkan 1.2/1.3 feature bit(s) the GPU does not support",
			sl_unsupported_features);

	const BOOL want_robust_buffer = RenderDebug::RobustRequested() ? TRUE : FALSE;
	f2.features.robustBufferAccess = (want_robust_buffer && supported.robustBufferAccess) ? VK_TRUE : VK_FALSE;
	if (want_robust_buffer && !supported.robustBufferAccess)
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: -vkrobust requested but robustBufferAccess is not supported by this device");

	//	One aggregate line rather than four: geometryShader/samplerAnisotropy
	//	firing here would mean r5_device_suitable and this query have drifted
	//	out of sync (see above), and fillModeNonSolid/imageCubeArray firing
	//	is routine on hardware missing either. DedicatedOnly because this is
	//	a one-shot device-capability record, not an operator-facing failure.
	if (!has_geometry_shader || !has_sampler_anisotropy || !has_fill_mode_non_solid || !has_image_cube_array ||
	    !has_independent_blend)
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
			"VK: optional features - geometryShader %s, samplerAnisotropy %s, fillModeNonSolid %s, "
			"imageCubeArray %s, independentBlend %s",
			has_geometry_shader ? "yes" : "no",
			has_sampler_anisotropy ? "yes" : "no",
			has_fill_mode_non_solid ? "yes" : "no",
			has_image_cube_array ? "yes" : "no",
			has_independent_blend ? "yes" : "no");

	//	Optional decoration-only extensions. DXC's -fspv-reflect (the name-based
	//	binding contract) marks modules with SPV_GOOGLE_hlsl_functionality1 and
	//	SPV_GOOGLE_user_type; the matching device extensions exist precisely to
	//	declare those decorations legal and cost nothing at runtime. Enabled
	//	when the driver advertises them; without them the modules still work,
	//	validation just flags every vkCreateShaderModule.
	static const char* optional_exts[] =
	{
		"VK_GOOGLE_hlsl_functionality1",
		"VK_GOOGLE_user_type",
	};
	xr_vector<const char*> extensions;
	extensions.assign(r5_device_extensions, r5_device_extensions + std::size(r5_device_extensions));
	BOOL have_budget = FALSE;
	//	The write mask (in the blend signature) and fill_mode stay baked into
	//	VK_PipelineKey (static in core Vulkan 1.3): VK_EXT_extended_dynamic_state3
	//	is not enabled.

	//	Residency accelerator features (vkHW.h has the full member comment).
	//	Declared here, outside the enumeration block below: both structs must
	//	stay alive and addressable through the vkCreateDevice call at the
	//	bottom of this function, past the block's closing brace.
	VkPhysicalDeviceMemoryPriorityFeaturesEXT mem_priority_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT};
	VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT pageable_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PAGEABLE_DEVICE_LOCAL_MEMORY_FEATURES_EXT};
	BOOL want_memory_priority = FALSE;
	BOOL want_pageable = FALSE;
	//	Optional extension features (enabled structs; the matching supported_*
	//	query structs live inside the probe block below). Declared here so they
	//	outlive the block, same reason as the structs above.
	VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
	VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT var_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_ROBUSTNESS_FEATURES_EXT};
	VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
	VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
	VkPhysicalDeviceShaderFloat8FeaturesEXT float8_feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
	VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_feat{
		VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
	BOOL upscaler_coop_matrix = FALSE;
	BOOL upscaler_float8 = FALSE;
	BOOL upscaler_derivatives = FALSE;
	has_primitive_shading_rate = FALSE;
	has_custom_border_color = FALSE;
	has_custom_border_color_without_format = FALSE;
	max_custom_border_color_samplers = 0;
	has_vertex_attribute_robustness = FALSE;
	{
		u32 count = 0;
		vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, nullptr);
		xr_vector<VkExtensionProperties> available(count);
		vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count, available.data());
		auto advertised = [&](const char* name) {
			for (const VkExtensionProperties& e : available)
				if (0 == strcmp(e.extensionName, name))
					return true;
			return false;
		};
		ext_google_hlsl_functionality1 = FALSE;
		ext_google_user_type = FALSE;
		for (const char* opt : optional_exts)
		{
			if (advertised(opt))
			{
				extensions.push_back(opt);
				if (0 == strcmp(opt, "VK_GOOGLE_hlsl_functionality1"))
					ext_google_hlsl_functionality1 = TRUE;
				else if (0 == strcmp(opt, "VK_GOOGLE_user_type"))
					ext_google_user_type = TRUE;
			}
			else
				VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
					"VK: %s not available - SPV_GOOGLE_* words are stripped from the module copy handed to the driver", opt);
		}

		//	VK_EXT_memory_budget. Without it VMA answers vmaGetHeapBudgets from
		//	its own bookkeeping: budget = heapSize * 0.8, usage = the bytes VMA
		//	itself has blocked. That knows nothing about the driver's real
		//	commit or about other processes holding VRAM, so it reads "over
		//	budget" while allocations still succeed and then fails with no
		//	warning. The texture pressure policy below is only as honest as
		//	these numbers, so it wants the driver's.
		if (advertised(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME))
		{
			extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
			have_budget = TRUE;
		}
		else
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: VK_EXT_memory_budget not available - heap pressure falls back to VMA's heapSize heuristic");

		//	VK_EXT_memory_priority / VK_EXT_pageable_device_local_memory.
		//	Both extension names must be advertised before it is safe to
		//	chain their feature structs at all - vkGetPhysicalDeviceFeatures2
		//	with an sType the driver does not recognise is undefined by
		//	spec, so an unadvertised extension's struct is simply never
		//	linked into the query below. Pageable device-local memory
		//	depends on memory priority (see vkHW.h's member comment): its
		//	extension is only requested, and its feature only enabled, when
		//	memory priority's extension AND feature are also TRUE.
		const bool have_memory_priority_ext = advertised(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
		const bool have_pageable_ext = advertised(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
		if (have_memory_priority_ext || have_pageable_ext)
		{
			VkPhysicalDeviceFeatures2 fq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
			if (have_memory_priority_ext && have_pageable_ext)
			{
				mem_priority_feat.pNext = &pageable_feat;
				fq.pNext = &mem_priority_feat;
			}
			else if (have_memory_priority_ext)
				fq.pNext = &mem_priority_feat;
			else
				fq.pNext = &pageable_feat;
			vkGetPhysicalDeviceFeatures2(physical_device, &fq);

			if (have_memory_priority_ext && mem_priority_feat.memoryPriority)
			{
				extensions.push_back(VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME);
				mem_priority_feat.pNext = f2.pNext;
				f2.pNext = &mem_priority_feat;
				want_memory_priority = TRUE;
			}
			if (want_memory_priority && have_pageable_ext && pageable_feat.pageableDeviceLocalMemory)
			{
				extensions.push_back(VK_EXT_PAGEABLE_DEVICE_LOCAL_MEMORY_EXTENSION_NAME);
				pageable_feat.pNext = f2.pNext;
				f2.pNext = &pageable_feat;
				want_pageable = TRUE;
			}
		}
		if (!want_memory_priority)
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: VK_EXT_memory_priority not available - RES-01 accelerator path stays off, portable streamer unaffected");
		else if (!want_pageable)
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: VK_EXT_pageable_device_local_memory not available - memory priority alone still usable, portable streamer unaffected");

		//	Optional extensions. Each is requested only when its extension is
		//	advertised AND the matching feature reads TRUE in a query whose
		//	structs are only chained for advertised extensions (an unknown sType
		//	in vkGetPhysicalDeviceFeatures2 is undefined). Both depend only on
		//	Vulkan 1.3 core, which r5_device_suitable already required.
		{
			VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
			const bool adv_cbc = advertised(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
			VkPhysicalDeviceVertexAttributeRobustnessFeaturesEXT var_q{
				VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_ROBUSTNESS_FEATURES_EXT};
			const bool adv_var = advertised(VK_EXT_VERTEX_ATTRIBUTE_ROBUSTNESS_EXTENSION_NAME);
			VkPhysicalDeviceFragmentShadingRateFeaturesKHR rate_q{
				VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR};
			const bool adv_rate = advertised(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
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
				cbc_feat.customBorderColors = VK_TRUE;
				cbc_feat.customBorderColorWithoutFormat = cbc_q.customBorderColorWithoutFormat;
				cbc_feat.pNext = f2.pNext;
				f2.pNext = &cbc_feat;
				extensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
				has_custom_border_color = TRUE;
				has_custom_border_color_without_format = cbc_q.customBorderColorWithoutFormat ? TRUE : FALSE;
			}
			//	Robust vertex attribute access: with it the layout builder leaves an
			//	unfed VS input undescribed (it reads (0,0,0,1)); without it the
			//	builder adds a stream-0 placeholder (vkVertexLayout.cpp).
			if (adv_var && var_q.vertexAttributeRobustness)
			{
				var_feat.vertexAttributeRobustness = VK_TRUE;
				var_feat.pNext = f2.pNext;
				f2.pNext = &var_feat;
				extensions.push_back(VK_EXT_VERTEX_ATTRIBUTE_ROBUSTNESS_EXTENSION_NAME);
				has_vertex_attribute_robustness = TRUE;
			}
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: VK_EXT_vertex_attribute_robustness %s",
				has_vertex_attribute_robustness ? "reported, enabled" : "not enabled (unfed inputs use a stream-0 placeholder)");
			//	A shading rate per primitive, written by the vertex shader. The primitive
			//	feature builds on the pipeline one, so it is both or neither.
			if (adv_rate && rate_q.pipelineFragmentShadingRate && rate_q.primitiveFragmentShadingRate)
			{
				rate_feat.pipelineFragmentShadingRate = VK_TRUE;
				rate_feat.primitiveFragmentShadingRate = VK_TRUE;
				rate_feat.pNext = f2.pNext;
				f2.pNext = &rate_feat;
				extensions.push_back(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME);
				has_primitive_shading_rate = TRUE;
			}
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: VK_KHR_fragment_shading_rate %s",
				has_primitive_shading_rate ? "reported, enabled (shaders see R5_SHADING_RATE)"
				                           : "not enabled (a shader that writes SV_ShadingRate is refused)");
		}

		//	FidelityFX upscaler extensions, same advertise-then-query pattern: a
		//	feature struct is chained into the query only for an advertised
		//	extension, and the extension is requested only when its feature reads
		//	TRUE. float8 needs the shaderFloat16 bit copied above; its cooperative
		//	matrix half is only requested together with the cooperative matrix
		//	extension. The FSR 4 compute shaders declare ComputeDerivativeGroup*KHR
		//	(VUID-VkShaderModuleCreateInfo-pCode-08740/08742).
		{
			VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
			const bool adv_coop = advertised(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
			VkPhysicalDeviceShaderFloat8FeaturesEXT float8_q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
			const bool adv_f8 = advertised(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
			VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_q{
				VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
			const bool adv_csd = advertised(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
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
				coop_feat.cooperativeMatrix = VK_TRUE;
				coop_feat.pNext = f2.pNext;
				f2.pNext = &coop_feat;
				extensions.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
				upscaler_coop_matrix = TRUE;
			}
			if (adv_csd && (csd_q.computeDerivativeGroupQuads || csd_q.computeDerivativeGroupLinear))
			{
				csd_feat.computeDerivativeGroupQuads = csd_q.computeDerivativeGroupQuads;
				csd_feat.computeDerivativeGroupLinear = csd_q.computeDerivativeGroupLinear;
				csd_feat.pNext = f2.pNext;
				f2.pNext = &csd_feat;
				extensions.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
				upscaler_derivatives = TRUE;
			}
			if (adv_f8 && float8_q.shaderFloat8 && f12.shaderFloat16)
			{
				float8_feat.shaderFloat8 = VK_TRUE;
				float8_feat.shaderFloat8CooperativeMatrix =
					(upscaler_coop_matrix && float8_q.shaderFloat8CooperativeMatrix) ? VK_TRUE : VK_FALSE;
				float8_feat.pNext = f2.pNext;
				f2.pNext = &float8_feat;
				extensions.push_back(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
				upscaler_float8 = TRUE;
			}
		}

		//	GPU crash breadcrumbs: strictly opt-in (-gpu_breadcrumbs), never implied
		//	by -dxdebug or validation. NV checkpoints first (no buffer, no feature
		//	struct), AMD buffer markers second; neither advertised leaves the mode
		//	Off and says so. Neither extension needs a feature bit.
		breadcrumb_mode = EGpuBreadcrumbs::Off;
		if (RenderDebug::BreadcrumbsRequested())
		{
			if (advertised(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME))
			{
				extensions.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
				breadcrumb_mode = EGpuBreadcrumbs::NvCheckpoint;
			}
			else if (advertised(VK_AMD_BUFFER_MARKER_EXTENSION_NAME))
			{
				extensions.push_back(VK_AMD_BUFFER_MARKER_EXTENSION_NAME);
				breadcrumb_mode = EGpuBreadcrumbs::AmdMarker;
			}
			else
				VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
					"VK: -gpu_breadcrumbs requested but neither VK_NV_device_diagnostic_checkpoints nor "
					"VK_AMD_buffer_marker is advertised; the core vkCmdFillBuffer fallback is not implemented "
					"(it needs a scope-ending barrier that would distort timing) - breadcrumbs off");
		}

		//	Added last so a name an earlier request already holds (VK_KHR_push_descriptor) is not listed twice.
		//	`extensions` keeps pointers into Streamline's list, which outlives vkCreateDevice. That list never
		//	names an extension a core 1.2 feature replaces (the EXT and KHR forms of buffer device address,
		//	which VUID-VkDeviceCreateInfo-pNext-04748 forbids beside the core feature), so nothing is filtered here.
		const xr_string sl_missing_device_extensions =
			r5_append_wanted_extensions(extensions, vk_sl_wanted_device_extensions(), available);
		if (!sl_missing_device_extensions.empty())
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: Streamline asked for device extensions the GPU does not advertise (%s)",
				sl_missing_device_extensions.c_str());
	}

	VkDeviceCreateInfo ci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	ci.pNext = &f2;
	ci.queueCreateInfoCount = queue_count;
	ci.pQueueCreateInfos = queues;
	ci.enabledExtensionCount = u32(extensions.size());
	ci.ppEnabledExtensionNames = extensions.data();

	VkResult res = vkCreateDevice(physical_device, &ci, nullptr, &device);
	if (VK_SUCCESS != res)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkCreateDevice failed (%d)", res);
		return FALSE;
	}

	vkGetDeviceQueue(device, queue_family_graphics, 0, &queue_graphics);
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
		facts.device_extensions = &extensions;
		facts.features12 = &f12;
		facts.features13 = &f13;
		vk_sl_device_created(facts);
	}
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: device created, graphics family %u", queue_family_graphics);

	//	Enabled feature set, one line, so a validation report naming a missing
	//	feature (VUID ...01079 family) can be checked against what was asked for.
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		"VK: enabled features - robustBufferAccess %d (-vkrobust), robustImageAccess %d, textureCompressionBC %d, "
		"samplerMirrorClampToEdge %d, shaderImageGatherExtended %d, depthClamp %d, fragmentStoresAndAtomics %d, "
		"tessellationShader %d, geometryShader %d, samplerAnisotropy %d, fillModeNonSolid %d, imageCubeArray %d, "
		"shaderClipDistance %d, maintenance4 %d, occlusionQueryPrecise %d",
		int(f2.features.robustBufferAccess), int(f13.robustImageAccess), int(f2.features.textureCompressionBC),
		int(f12.samplerMirrorClampToEdge), int(f2.features.shaderImageGatherExtended), int(f2.features.depthClamp),
		int(f2.features.fragmentStoresAndAtomics), int(f2.features.tessellationShader), int(f2.features.geometryShader),
		int(f2.features.samplerAnisotropy), int(f2.features.fillModeNonSolid), int(f2.features.imageCubeArray),
		int(f2.features.shaderClipDistance), int(f13.maintenance4), int(f2.features.occlusionQueryPrecise));

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: upscaler feature set - shaderInt16 %d, 16bit storage %d/%d, 8bit storage %d/%d, shaderFloat16 %d, "
		"shaderInt8 %d, separateDepthStencilLayouts %d, subgroupExtendedTypes %d, memoryModel %d/%d, "
		"bufferDeviceAddress %d, partiallyBound %d, ssboArrayNonUniform %d, subgroupSizeControl %d, "
		"computeFullSubgroups %d, integerDotProduct %d, cooperativeMatrix %d, shaderFloat8 %d (coopmat %d), "
		"computeShaderDerivatives %d",
		int(f2.features.shaderInt16), int(f11.storageBuffer16BitAccess), int(f11.uniformAndStorageBuffer16BitAccess),
		int(f12.storageBuffer8BitAccess), int(f12.uniformAndStorageBuffer8BitAccess), int(f12.shaderFloat16),
		int(f12.shaderInt8), int(f12.separateDepthStencilLayouts), int(f12.shaderSubgroupExtendedTypes),
		int(f12.vulkanMemoryModel), int(f12.vulkanMemoryModelDeviceScope), int(f12.bufferDeviceAddress),
		int(f12.descriptorBindingPartiallyBound), int(f12.shaderStorageBufferArrayNonUniformIndexing),
		int(f13.subgroupSizeControl), int(f13.computeFullSubgroups), int(f13.shaderIntegerDotProduct),
		int(upscaler_coop_matrix), int(upscaler_float8), int(float8_feat.shaderFloat8CooperativeMatrix),
		int(upscaler_derivatives));

	ext_memory_priority = want_memory_priority;
	ext_pageable_device_local_memory = want_pageable;

	if (has_custom_border_color)
	{
		VkPhysicalDeviceCustomBorderColorPropertiesEXT cbc_props{
			VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
		VkPhysicalDeviceProperties2 cbc_p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		cbc_p2.pNext = &cbc_props;
		vkGetPhysicalDeviceProperties2(physical_device, &cbc_p2);
		max_custom_border_color_samplers = cbc_props.maxCustomBorderColorSamplers;
	}
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		"VK: API instance %u.%u device %u.%u; hostQueryReset %d; "
		"custom_border_color %d (without_format %d, max samplers %u)",
		VK_VERSION_MAJOR(instance_api_version), VK_VERSION_MINOR(instance_api_version),
		VK_VERSION_MAJOR(device_api_version), VK_VERSION_MINOR(device_api_version),
		int(has_host_query_reset), int(has_custom_border_color),
		int(has_custom_border_color_without_format), max_custom_border_color_samplers);

	//	vkSetDeviceMemoryPriorityEXT is deliberately not loaded: its only caller
	//	(VK_TextureRegistry::SetPriority) had no call site and is gone. The
	//	extension/feature stay enabled so the driver may page device-local memory.
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: memoryPriority=%d pageableDeviceLocal=%d", ext_memory_priority, ext_pageable_device_local_memory);

	// Push descriptors. The loader exports core entry points statically but not
	// extension ones, so this has to come through vkGetDeviceProcAddr even
	// though the extension is in g_DeviceExtensions and device creation would
	// have failed without it. VK_KHR_push_descriptor is core in Vulkan 1.4: on a
	// device that negotiated 1.4 (device_api_version) the core entry
	// point is resolved first - same signature, same semantics, and it keeps
	// working once the extension is no longer enabled - and the KHR name stays
	// the fallback for 1.3 devices (where it is still an extension) and for a
	// 1.4 driver that does not export the core name. The extension remains in
	// g_DeviceExtensions either way, so the core call is always legal here.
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
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: push descriptors unavailable (entry %s, limit %u)",
		    vkCmdPushDescriptorSet ? "ok" : "missing", max_push_descriptors);
		return FALSE;
	}
	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: push descriptors via %s, up to %u per set", push_entry, max_push_descriptors);

	// Depth-stencil: one format everywhere (see the header), but confirm the
	// device really offers it rather than trusting that it is universal. The
	// depth buffer is sampled as well as rendered into (depth reconstruction,
	// shadow maps, the 3DSS depth snapshot), and shadow lookups are filtered,
	// so the format has to expose SAMPLED_IMAGE and SAMPLED_IMAGE_FILTER_LINEAR
	// too, not just DEPTH_STENCIL_ATTACHMENT. A candidate with all three wins;
	// failing that, one with attachment + sampled is accepted with a warning
	// (unfiltered lookups still work); failing that, device creation fails.
	{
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
				VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
					"VK: depth-stencil format %u lacks SAMPLED_IMAGE_FILTER_LINEAR - filtered depth/shadow lookups are invalid on this device",
					u32(chosen));
			}
		if (VK_FORMAT_UNDEFINED == chosen)
		{
			VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: no usable depth-stencil format (D32_SFLOAT_S8_UINT features 0x%X, D24_UNORM_S8_UINT features 0x%X; "
				"need DEPTH_STENCIL_ATTACHMENT + SAMPLED_IMAGE)",
				u32(cand_features[0]), u32(cand_features[1]));
			return FALSE;
		}
		if (chosen != depth_stencil_format)
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				"VK: D32_SFLOAT_S8_UINT is not attachment+sampled here (features 0x%X), falling back to D24_UNORM_S8_UINT",
				u32(cand_features[0]));
		depth_stencil_format = chosen;
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			"VK: depth-stencil format %u verified - attachment=%d sampled=%d filter_linear=%d (D32_SFLOAT_S8_UINT features 0x%X)",
			u32(chosen), (chosen_features & k_attach) ? 1 : 0, (chosen_features & k_sampled) ? 1 : 0,
			(chosen_features & k_linear) ? 1 : 0, u32(cand_features[0]));

		// D32_SFLOAT depth-only capability, logged for diagnostics (see
		// vkHW.h). Not unconditionally guaranteed by spec (only
		// "X8_D24_UNORM_PACK32 or D32_SFLOAT, at least one" is), so query it
		// explicitly rather than assume the near-universal desktop case. The
		// shadow-map format choice (vkSH_RT.cpp's r5_shadow_depth_format)
		// re-queries the device for the stricter attach+sample+linear-filter
		// set; neither member is read for it, and depth_stencil_format is
		// not changed here.
		VkFormatProperties d32_only_props{};
		vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_D32_SFLOAT, &d32_only_props);
		depth_only_d32_attachment_capable =
			0 != (d32_only_props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT);
		depth_only_d32_sampled_capable =
			0 != (d32_only_props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT);

		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			"VK: depth-stencil format %u | D32_SFLOAT depth-only: attachment=%d sampled=%d (diagnostic; shadow format re-checked in vkSH_RT.cpp)",
			depth_stencil_format, depth_only_d32_attachment_capable, depth_only_d32_sampled_capable);
	}

	VmaAllocatorCreateInfo aci{};
	aci.physicalDevice = physical_device;
	aci.device = device;
	aci.instance = instance;
	aci.vulkanApiVersion = VK_API_VERSION_1_3;
	if (have_budget)
		aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
	//	VK_EXT_memory_priority only, independent of the pageable half - VMA
	//	uses this flag to honor VmaAllocationCreateInfo::priority and to
	//	call vkSetDeviceMemoryPriorityEXT itself on dedicated allocations.
	//	No per-resource priority is set here; the flag alone makes VMA's own
	//	priority machinery usable by a later consumer.
	if (ext_memory_priority)
		aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT;
	if (vmaCreateAllocator(&aci, &vma_allocator) != VK_SUCCESS)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vmaCreateAllocator failed");
		return FALSE;
	}
	device_local_heap_size = 0;
	device_local_heap_index = r5_vk_largest_device_local_heap(physical_device, &device_local_heap_size);
	VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: VMA allocator created");
	InitBreadcrumbs(); // no-op unless -gpu_breadcrumbs negotiated a mechanism above

	{
		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
		//	One pool on the graphics family for every load-time one-shot:
		//	render-target transitions, texture uploads, static buffers.
		pci.queueFamilyIndex = queue_family_graphics;
		//	upload_timeline, alongside upload_pool - see the member's own
		//	comment for why a timeline semaphore lets its waiter release
		//	queue_guard before waiting.
		VkSemaphoreTypeCreateInfo uti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
		uti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		uti.initialValue = 0;
		VkSemaphoreCreateInfo usci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		usci.pNext = &uti;
		if (VK_SUCCESS != vkCreateCommandPool(device, &pci, nullptr, &upload_pool) ||
			VK_SUCCESS != vkCreateSemaphore(device, &usci, nullptr, &upload_timeline))
		{
			VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: upload pool/timeline creation failed");
			return FALSE;
		}
		upload_timeline_next = 0;
		m_upload_submitted = 0;
		m_upload_closed_count = 0;
		m_upload_failed_count = 0;
		m_upload_dead = false;
	}

	//	Occlusion query pool. Non-precise occlusion queries (control
	//	flags 0 at vkCmdBeginQuery, the default) need no device feature -
	//	occlusionQueryPrecise is only for VK_QUERY_CONTROL_PRECISE_BIT, set only
	//	when r__vk_light_occq_precise is 1 and the feature was enabled above - and
	//	every graphics-capable queue family supports them, so there is no capability
	//	gate to test, unlike the timestamp pool above. A non-precise query may
	//	report ANY non-zero count for "visible" (a driver boolean), so no
	//	sample-count threshold may be applied to its result. Creation failure leaves
	//	the pool null: every Occq* primitive is then a no-op that reports
	//	"unavailable" and callers fail open. Runs once per device, so the
	//	failure line is naturally logged once.
	{
		VkQueryPoolCreateInfo oci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
		oci.queryType = VK_QUERY_TYPE_OCCLUSION;
		oci.queryCount = R5_FRAMES_IN_FLIGHT * R5_OCCQ_PER_SLOT;
		OccqClearBookkeeping();
		if (VK_SUCCESS != vkCreateQueryPool(device, &oci, nullptr, &occq_pool))
		{
			occq_pool = VK_NULL_HANDLE;
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: occlusion query pool creation failed - hardware occlusion culling unavailable (callers fail open)");
		}
		else
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK: occlusion query pool created, %u frames x %u queries", R5_FRAMES_IN_FLIGHT, R5_OCCQ_PER_SLOT);
	}

	//	Fallback buffer + views for unpopulated buffer descriptors (vkHW.h). Host-visible so the 16 zero bytes
	//	are written in place (no staging/barrier needed); creation failure only
	//	leaves the handles null, which callers treat as "skip the draw".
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
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: dummy buffer / texel views unavailable - draws with unwritten buffer SRV/UAV are skipped");
			DestroyDummyBuffer();
		}
	}

	const BOOL swapchain_created = CreateSwapchain(width, height);
	sl_guard.created = FALSE != swapchain_created;
	return swapchain_created;
}

void VK_HW::DestroyDummyBuffer()
{
	if (VK_NULL_HANDLE != device)
	{
		if (VK_NULL_HANDLE != dummy_texel_view_uniform)
			vkDestroyBufferView(device, dummy_texel_view_uniform, nullptr);
		if (VK_NULL_HANDLE != dummy_texel_view_storage)
			vkDestroyBufferView(device, dummy_texel_view_storage, nullptr);
		if (VK_NULL_HANDLE != dummy_texel_view_uint)
			vkDestroyBufferView(device, dummy_texel_view_uint, nullptr);
		if (VK_NULL_HANDLE != dummy_texel_view_sint)
			vkDestroyBufferView(device, dummy_texel_view_sint, nullptr);
	}
	dummy_texel_view_uniform = dummy_texel_view_storage = dummy_texel_view_uint = dummy_texel_view_sint =
		VK_NULL_HANDLE;
	if (vma_allocator && VK_NULL_HANDLE != dummy_buffer)
		vmaDestroyBuffer(vma_allocator, dummy_buffer, dummy_buffer_alloc);
	dummy_buffer = VK_NULL_HANDLE;
	dummy_buffer_alloc = VK_NULL_HANDLE;
}

// ---------------------------------------------------------------------------
// Batched upload command buffers. The span contract, the flush rules
// and the lock order are documented once, at the API in vkHW.h:
//   queue_guard -> m_upload_batch_guard -> { m_upload_list_guard, m_staging_ring_guard }
// and the batch guard is never held while queue_guard is taken.
// ---------------------------------------------------------------------------
namespace
{
//	Slice of one vkWaitSemaphores call in WaitUploadCmd. Finite so a wait whose
//	value can never signal (device lost on another thread, a failed batch whose
//	recovery failed) is noticed instead of blocking forever.
constexpr u64 k_upload_wait_slice_ns = 250ull * 1000ull * 1000ull;
//	Failed batch values remembered for SubmitUploadCmd/WaitUploadCmd; a failure
//	storm past this latches m_upload_dead instead of growing without bound.
constexpr size_t k_upload_failed_values_max = 64;
}

BOOL VK_HW::AllocateUploadCmd(VkCommandBuffer& out_cmd)
{
	out_cmd = VK_NULL_HANDLE;

	//	Held by this thread until SubmitUploadCmdAsync/SubmitUploadCmd ends the
	//	span: it serializes recording into the shared batch command buffer and
	//	every other upload_pool operation. Not queue_guard - see the lock order.
	m_upload_batch_guard.Enter();

	if (VK_NULL_HANDLE == m_upload_batch.cmd)
	{
		if (m_upload_dead.load(std::memory_order_acquire))
		{
			m_upload_batch_guard.Leave();
			return FALSE;
		}

		//	Opening a batch is the one point that frees completed batches' command
		//	buffers (batch guard = pool synchronization).
		ReapUploadCmds();

		VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandPool = upload_pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkAllocateCommandBuffers(device, &cai, &cmd))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: upload command buffer allocation failed");
			m_upload_batch_guard.Leave();
			return FALSE;
		}

		VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (VK_SUCCESS != vkBeginCommandBuffer(cmd, &bi))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: upload command buffer begin failed");
			//	Never submitted, so nothing references it on the GPU.
			vkFreeCommandBuffers(device, upload_pool, 1, &cmd);
			m_upload_batch_guard.Leave();
			return FALSE;
		}

		//	Reserve the batch's timeline value NOW: a caller that stamps
		//	upload_timeline_next before this batch is submitted must name a
		//	value this batch will signal.
		const u64 value = upload_timeline_next.load(std::memory_order_relaxed) + 1;
		m_upload_batch.cmd = cmd;
		m_upload_batch.value = value;
		m_upload_batch.copies = 0;
		m_upload_batch.bytes = 0;
		upload_timeline_next.store(value, std::memory_order_release);
	}

	out_cmd = m_upload_batch.cmd;
	return TRUE;
}

//	Batch guard held, batch open. Ends recording and queues the batch for its
//	submit; clears the open slot so the next AllocateUploadCmd opens a fresh one
//	(with the next value - closing order == opening order == value order).
void VK_HW::CloseUploadBatchLocked()
{
	ClosedUploadBatch c;
	c.value = m_upload_batch.value;
	c.cmd = m_upload_batch.cmd;
	if (m_upload_geometry_barrier_pending)
	{
		//	One barrier for every vertex/index copy in this batch (see
		//	NoteUploadedGeometryBuffer): their consumers are later submissions.
		m_upload_geometry_barrier_pending = false;
		VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
		mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		mb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
		mb.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;
		VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
		di.memoryBarrierCount = 1;
		di.pMemoryBarriers = &mb;
		vkCmdPipelineBarrier2(c.cmd, &di);
	}
	c.end_failed = (VK_SUCCESS != vkEndCommandBuffer(c.cmd));
	m_upload_batch = UploadBatch();
	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		m_upload_closed.push_back(c);
	}
	m_upload_closed_count.fetch_add(1, std::memory_order_release);
}

BOOL VK_HW::SubmitUploadCmdAsync(VkCommandBuffer cmd, StagingSlice* staging)
{
	(void)cmd; // always the open batch's command buffer; the span holds m_upload_batch_guard
	const u64 value = m_upload_batch.value;

	//	The slice is read by the batch, so it recycles when the BATCH's value
	//	signals (reserved at open, hence valid before the batch is submitted).
	if (staging)
	{
		m_upload_batch.bytes += staging->size;
		StagingCommit(*staging, value);
	}
	++m_upload_batch.copies;

	const bool full = m_upload_batch.copies >= k_upload_batch_max_copies ||
		m_upload_batch.bytes >= k_upload_batch_max_bytes;
	if (full)
		CloseUploadBatchLocked();
	m_upload_batch_guard.Leave();

	if (!full)
		return TRUE;
	//	Batch guard released above: queue_guard is only ever taken without it.
	SubmitClosedUploadBatches();
	return !UploadValueFailed(value);
}

BOOL VK_HW::SubmitUploadCmd(VkCommandBuffer cmd, u64& out_value)
{
	(void)cmd;
	const u64 value = m_upload_batch.value;
	++m_upload_batch.copies;
	CloseUploadBatchLocked();
	m_upload_batch_guard.Leave();

	SubmitClosedUploadBatches();
	if (UploadValueFailed(value))
		return FALSE;
	out_value = value;
	return TRUE;
}

void VK_HW::SubmitClosedUploadBatches()
{
	if (0 == m_upload_closed_count.load(std::memory_order_acquire))
		return;

	//	The only place batches reach the queue. Popped and submitted under
	//	queue_guard, so even if a later batch's thread gets here first, it
	//	drains the earlier ones first: submit order == value order.
	VK_QueueGuard queue_lock(queue_guard);
	for (;;)
	{
		ClosedUploadBatch b;
		{
			xrCriticalSectionGuard list_guard(m_upload_list_guard);
			if (m_upload_closed.empty())
				break;
			b = m_upload_closed.front();
			m_upload_closed.pop_front();
		}
		SubmitUploadBatchLocked(b);
		//	After the submit: "0" means every closed batch has reached the queue.
		m_upload_closed_count.fetch_sub(1, std::memory_order_release);
	}
}

BOOL VK_HW::SignalUploadValueLocked(u64 value)
{
	VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	signal.semaphore = upload_timeline;
	signal.value = value;
	signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
	si.signalSemaphoreInfoCount = 1;
	si.pSignalSemaphoreInfos = &signal;
	const VkResult res = vkQueueSubmit2(queue_graphics, 1, &si, VK_NULL_HANDLE);
	if (VK_ERROR_DEVICE_LOST == res)
		device_lost.fetch_add(1, std::memory_order_relaxed);
	return VK_SUCCESS == res;
}

//	queue_guard held.
void VK_HW::SubmitUploadBatchLocked(const ClosedUploadBatch& b)
{
	VkResult res = VK_SUCCESS;
	bool ok = !b.end_failed;
	if (ok)
	{
		VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
		cbi.commandBuffer = b.cmd;
		VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
		signal.semaphore = upload_timeline;
		signal.value = b.value;
		signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
		si.commandBufferInfoCount = 1;
		si.pCommandBufferInfos = &cbi;
		si.signalSemaphoreInfoCount = 1;
		si.pSignalSemaphoreInfos = &signal;

		res = vkQueueSubmit2(queue_graphics, 1, &si, VK_NULL_HANDLE);
		if (VK_ERROR_DEVICE_LOST == res)
			device_lost.fetch_add(1, std::memory_order_relaxed);
		ok = (VK_SUCCESS == res);
	}

	if (!ok)
	{
		//	Whatever joined this batch never ran. Say so once, count every
		//	occurrence, remember the value so SubmitUploadCmd/WaitUploadCmd report
		//	failure for it, and still signal it (signal-only submit: ordered after
		//	every earlier submit) so nothing waits on or retires against a value
		//	that never arrives. The batch command buffer joins the pending list
		//	either way and is freed once the value has signalled.
		static std::atomic<bool> s_reported_batch_failure{false};
		if (!s_reported_batch_failure.exchange(true, std::memory_order_relaxed))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK: upload batch submit failed (%s %d, value %llu) - the copies recorded in it are lost; "
			    "later failures are counted only",
			    b.end_failed ? "vkEndCommandBuffer" : "vkQueueSubmit2", int(res), (unsigned long long)b.value);
		r5_note_hard_failure("VK upload: batch submit");
		{
			xrCriticalSectionGuard list_guard(m_upload_list_guard);
			if (m_upload_failed_values.size() < k_upload_failed_values_max)
				m_upload_failed_values.push_back(b.value);
			else
				m_upload_dead.store(true, std::memory_order_release);
			m_upload_failed_count.fetch_add(1, std::memory_order_release);
		}
		if (!SignalUploadValueLocked(b.value))
			m_upload_dead.store(true, std::memory_order_release);
	}

	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		m_pending_upload_cmds.push_back({b.value, b.cmd});
	}
	m_upload_submitted.store(b.value, std::memory_order_release);
}

BOOL VK_HW::UploadValueFailed(u64 value)
{
	if (0 == m_upload_failed_count.load(std::memory_order_acquire))
		return FALSE;
	xrCriticalSectionGuard list_guard(m_upload_list_guard);
	for (u64 v : m_upload_failed_values)
		if (v == value)
			return TRUE;
	return FALSE;
}

void VK_HW::FlushUploadBatch()
{
	//	Everything reserved is already on the queue: nothing to do, no lock.
	if (upload_timeline_next.load(std::memory_order_acquire) <= m_upload_submitted.load(std::memory_order_acquire))
		return;
	{
		xrCriticalSectionGuard batch_guard(m_upload_batch_guard);
		if (VK_NULL_HANDLE != m_upload_batch.cmd)
			CloseUploadBatchLocked();
	}
	SubmitClosedUploadBatches();
}

BOOL VK_HW::DrainUploads()
{
	if (VK_NULL_HANDLE == device || VK_NULL_HANDLE == upload_timeline)
		return TRUE;
	const u64 value = upload_timeline_next.load(std::memory_order_acquire);
	if (0 == value)
		return TRUE;
	u64 completed = 0;
	if (VK_SUCCESS == vkGetSemaphoreCounterValue(device, upload_timeline, &completed) && completed >= value)
		return TRUE;
	//	Flushes first when the value is not submitted yet.
	return WaitUploadCmd(value);
}

BOOL VK_HW::WaitUploadCmd(u64 value)
{
	//	A value past m_upload_submitted belongs to a batch that is still open or
	//	closed-but-queued: submit it, or this wait could outlast the next frame
	//	boundary (or never end, if no frame runs).
	if (value > m_upload_submitted.load(std::memory_order_acquire))
		FlushUploadBatch();

	VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
	wi.semaphoreCount = 1;
	wi.pSemaphores = &upload_timeline;
	wi.pValues = &value;
	// No lock held here by contract - see the declaration's comment
	// (vkHW.h). Finite slices, not UINT64_MAX: a loss another thread observed
	// (device_lost bumped) or a batch that failed unrecoverably ends the wait.
	const u32 lost_at_entry = device_lost.load(std::memory_order_relaxed);
	VkResult res;
	for (;;)
	{
		res = vkWaitSemaphores(device, &wi, k_upload_wait_slice_ns);
		if (VK_TIMEOUT != res)
			break;
		if (device_lost.load(std::memory_order_relaxed) != lost_at_entry ||
		    m_upload_dead.load(std::memory_order_acquire))
		{
			VkLog(ELogCategory::Synchronization, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: upload timeline wait abandoned (device lost or upload batch unrecoverable) for value %llu",
				(unsigned long long)value);
			return FALSE;
		}
	}
	if (VK_SUCCESS == res)
		return !UploadValueFailed(value);

	VkLog(ELogCategory::Synchronization, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		"VK: upload timeline wait failed (%d) for value %llu", int(res), (unsigned long long)value);
	if (VK_ERROR_DEVICE_LOST == res)
	{
		device_lost.fetch_add(1, std::memory_order_relaxed);
		return FALSE; // Device-lost cleanup may release submitted objects.
	}

	// A non-device-lost host wait error does NOT prove the submission
	// finished. Callers free staging immediately after FALSE/TRUE returns, so
	// returning FALSE without another completion proof would permit an
	// in-flight use-after-free. Rare recovery only: serialize
	// the graphics queue and prove it idle. This may block presentation, but
	// only after the normal timeline wait itself failed; correctness wins.
	{
		VK_QueueGuard guard(queue_guard);
		const VkResult idle = vkQueueWaitIdle(queue_graphics);
		if (VK_SUCCESS == idle)
		{
			VkLog(ELogCategory::Synchronization, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: upload timeline wait recovered by queue idle (value %llu)", (unsigned long long)value);
			return !UploadValueFailed(value);
		}
		if (VK_ERROR_DEVICE_LOST == idle)
			device_lost.fetch_add(1, std::memory_order_relaxed);
		VkLog(ELogCategory::Synchronization, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: upload queue-idle recovery failed (%d) for value %llu", int(idle), (unsigned long long)value);
	}
	return FALSE;
}

//	No-op: the command buffer belongs to the batch and is freed by
//	ReapUploadCmds once the batch's value has signalled (see vkHW.h).
void VK_HW::FreeUploadCmd(VkCommandBuffer cmd)
{
	(void)cmd;
}

//	Batch guard held. Frees the completed batches' command buffers: values only
//	ever grow along the deque (appended in submit order, which is value order),
//	so the finished ones are a prefix.
void VK_HW::ReapUploadCmds()
{
	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		if (m_pending_upload_cmds.empty())
			return;
	}
	u64 completed = 0;
	if (VK_SUCCESS != vkGetSemaphoreCounterValue(device, upload_timeline, &completed))
		return;
	VkCommandBuffer batch[64];
	constexpr u32 k_batch = u32(sizeof(batch) / sizeof(batch[0]));
	for (;;)
	{
		u32 n = 0;
		{
			xrCriticalSectionGuard list_guard(m_upload_list_guard);
			while (n < k_batch && !m_pending_upload_cmds.empty() && m_pending_upload_cmds.front().value <= completed)
			{
				batch[n++] = m_pending_upload_cmds.front().cmd;
				m_pending_upload_cmds.pop_front();
			}
		}
		if (0 == n)
			return;
		vkFreeCommandBuffers(device, upload_pool, n, batch);
	}
}

//	Teardown only, device idle. The open batch, the closed-but-unsubmitted
//	batches and the pending ones are freed WITHOUT being submitted: the
//	resources they name (textures, static buffers, render targets) may already
//	be gone, and submitting commands against a destroyed image is worse than
//	losing a copy nobody can sample any more.
void VK_HW::DiscardUploadBatches()
{
	if (VK_NULL_HANDLE == upload_pool)
		return;
	xrCriticalSectionGuard batch_guard(m_upload_batch_guard);
	xr_vector<VkCommandBuffer> cmds;
	if (VK_NULL_HANDLE != m_upload_batch.cmd)
		cmds.push_back(m_upload_batch.cmd);
	m_upload_batch = UploadBatch();
	m_upload_geometry_barrier_pending = false;
	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		for (const ClosedUploadBatch& c : m_upload_closed)
			cmds.push_back(c.cmd);
		m_upload_closed.clear();
		for (const PendingUploadCmd& p : m_pending_upload_cmds)
			cmds.push_back(p.cmd);
		m_pending_upload_cmds.clear();
		m_upload_failed_values.clear();
	}
	m_upload_closed_count.store(0, std::memory_order_release);
	m_upload_failed_count.store(0, std::memory_order_release);
	if (!cmds.empty())
		vkFreeCommandBuffers(device, upload_pool, u32(cmds.size()), cmds.data());

	//	Values reserved by the discarded batches will never signal. Forget them
	//	(the device is idle, so the counter is final): otherwise a later
	//	DrainUploads/WaitUploadCmd on upload_timeline_next - e.g. the texture
	//	registry's teardown running after this - would wait forever. Resources
	//	stamped with a forgotten value are only ever force-freed at teardown.
	u64 completed = 0;
	if (VK_NULL_HANDLE != upload_timeline &&
	    VK_SUCCESS == vkGetSemaphoreCounterValue(device, upload_timeline, &completed))
	{
		upload_timeline_next.store(completed, std::memory_order_release);
		m_upload_submitted.store(completed, std::memory_order_release);
	}
}


//	HDR10 surface-format negotiation, R5's counterpart of R4's hdr10 branch. R4
//	negotiates one HDR pair (DXGI_FORMAT_R10G10B10A2_UNORM +
//	RGB_FULL_G2084_NONE_P2020, checked with CheckColorSpaceSupport) and falls
//	back to its SDR pair. Vulkan has no "is this pair supported" query on a
//	chosen format; the only interface is enumerating every offered (format,
//	colorSpace) pair via vkGetPhysicalDeviceSurfaceFormatsKHR and checking
//	membership, so the preference is an ordered list:
//
//	1. VK_FORMAT_A2B10G10R10_UNORM_PACK32 + VK_COLOR_SPACE_HDR10_ST2084_EXT: the
//	signal R4 sends (10-bit RGB, PQ transfer; Rec.2020 primaries implied). There
//	is deliberately no scRGB (R16G16B16A16_SFLOAT + EXTENDED_SRGB_LINEAR) second
//	choice: the output shaders emit PQ Rec.2020, which an extended-linear
//	surface would misinterpret.
//	2. VK_FORMAT_B8G8R8A8_UNORM, then VK_FORMAT_R8G8B8A8_UNORM, both +
//	VK_COLOR_SPACE_SRGB_NONLINEAR_KHR: the SDR pick (R4's RGB_FULL_G22_NONE_P709
//	fallback), used whenever want_hdr is FALSE or the HDR pair is not offered.
//	See r5_select_swapchain_format for the ordering rationale and the formats[0]
//	last resort.
//
//	formats[0] is the only spec-guaranteed choice if neither SDR pair is offered
//	(the list is never empty once format_count > 0, which CreateSwapchain checks
//	first), but nothing verifies it is 8-bit SDR. r5_format_is_wide flags the
//	class that would break the "never present un-tonemapped HDR-shaped values"
//	invariant of the SDR path (any 10-bit-or-wider integer or floating-point
//	colour format); CreateSwapchain logs a distinct warning when it fires.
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

	//	SDR fallback ordering, both pairs matching R4 byte-for-byte and both
	//	paired with SRGB_NONLINEAR - Vulkan's only guaranteed SDR space, which
	//	the ICD hands the DWM as DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, the
	//	exact space R4 selects for SDR (there is no sRGB transfer function to
	//	declare in DXGI; G22 is the mirrored pair a swapchain translation layer
	//	maps to SRGB_NONLINEAR). The present path therefore decodes gamma 2.2 in
	//	both backends; the sRGB toe near black never reaches the DWM.
	//	1. VK_FORMAT_B8G8R8A8_UNORM - R4's DXGI_FORMAT_R8G8B8A8_UNORM backbuffer,
	//	   byte-swapped channel order, identical 8-bit UNORM precision. The pick
	//	   whenever it is offered.
	//	2. VK_FORMAT_R8G8B8A8_UNORM - R4's literal channel order. Some
	//	   surfaces/compositors offer only this pair, not the BGRA one; trying
	//	   it before formats[0] keeps the pick 8-bit SDR UNORM instead of
	//	   falling through to an unverified format.
	static constexpr VkFormat k_sdr_formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
	for (VkFormat want : k_sdr_formats)
		for (const VkSurfaceFormatKHR& f : formats)
			if (want == f.format && VK_COLOR_SPACE_SRGB_NONLINEAR_KHR == f.colorSpace)
				return f;

	//	3. Neither known-SDR UNORM pair was offered. formats[0] is the last
	//	   resort - flagged via out_risky_fallback whenever it is 10-bit-or-
	//	   wider or floating point, so CreateSwapchain logs a distinct warning
	//	   instead of silently presenting through it.
	*out_risky_fallback = r5_format_is_wide(formats[0].format);
	return formats[0];
}

//	rs_v_sync is live-settable but CreateSwapchain is the only site that
//	reads it, so BeginFrame compares this snapshot against the live flag
//	every frame and arms the ordinary swapchain-recreate path on a change
//	(a console toggle takes effect on the next frame, no vid_restart).
//	The achieved VkPresentModeKHR is recorded alongside the requested-flag
//	snapshot rather than inferred from it: the boolean alone cannot tell a
//	FIFO fallback (no MAILBOX/IMMEDIATE offered) from a genuine vsync-on
//	choice.
static bool s_swapchain_vsync_requested_at_create = false;
static VkPresentModeKHR s_swapchain_present_mode_at_create = VK_PRESENT_MODE_FIFO_KHR;

static const char* r5_present_mode_name(VkPresentModeKHR m)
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

//	VK_SUBOPTIMAL_KHR (acquire or present): the swapchain still presents but
//	no longer matches the surface exactly (DPI/size change racing the
//	OUT_OF_DATE that usually follows). Rebuild it - but a driver that keeps
//	reporting SUBOPTIMAL for a swapchain it just built (a surface whose
//	currentExtent/transform can never be matched) must not turn into one full
//	device-idle recreate per frame. Hence: at most one suboptimal-driven
//	rebuild per backoff window (1 s, doubling to 16 s), and none at all after
//	k_suboptimal_max_consecutive rebuilds in a row without a single clean
//	present in between. A clean present (SUCCESS, no suboptimal at acquire)
//	resets both. Single-threaded: only VK_FrameLoop::BeginFrame/EndFrame touch
//	this state, both on the render thread.
static constexpr u32 k_suboptimal_max_consecutive = 4;
static bool s_acquire_suboptimal = false;
static u32 s_suboptimal_consecutive = 0;
static ULONGLONG s_suboptimal_next_ms = 0;
static ULONGLONG s_suboptimal_backoff_ms = 1000;

static bool r5_suboptimal_rebuild_due(const char* where)
{
	if (s_suboptimal_consecutive >= k_suboptimal_max_consecutive)
	{
		if (k_suboptimal_max_consecutive == s_suboptimal_consecutive)
		{
			++s_suboptimal_consecutive; // log the give-up exactly once per streak
			VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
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
	VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		"VK: SUBOPTIMAL_KHR at %s, swapchain rebuild pending (%u/%u)",
		where, s_suboptimal_consecutive, k_suboptimal_max_consecutive);
	return true;
}

static void r5_suboptimal_clean_present()
{
	s_suboptimal_consecutive = 0;
	s_suboptimal_next_ms = 0;
	s_suboptimal_backoff_ms = 1000;
}

//	Device bring-up/teardown: the throttle's streak, window and doubled backoff
//	belong to the swapchain that is going away, and statics outlive the device.
//	Without this a vid_restart or device re-create starts already suppressed
//	(or with a stale 16 s window) and can never rebuild on SUBOPTIMAL again.
static void r5_swapchain_backoff_reset()
{
	r5_suboptimal_clean_present();
	s_acquire_suboptimal = false;
}

//	Wall-clock throttle shared by every periodic diagnostic (r5.h). Declared
//	rather than included: r5.h is the renderer layer above this one, and the
//	two link into the same binary.
bool r5_throttled(u32& next, u32 period_ms);

//	No recovery exists for a lost device or out-of-memory: recreating the
//	swapchain or surface cannot fix either, and nothing in this renderer
//	can rebuild a VkDevice from scratch. Terminates via the engine's
//	existing fatal-exit primitive rather than returning a failure the
//	caller would just retry forever.
static void r5_wsi_fatal(LPCSTR call, VkResult res)
{
	//	Immediate mode first, so the records below are written on this thread
	//	and not left in the async queue of a process about to terminate
	//	(do_exit's own FlushLog is only a request).
	xrLogger::SetImmediateMode(true);
	//	A lost device is a GPU hang/TDR/driver reset, not a window-system
	//	fault: name it as such, because "WSI failure" sends a reader after the
	//	wrong component.
	const bool device_lost = VK_ERROR_DEVICE_LOST == res;
	VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		"VK: %s reported %d%s - no recovery path for this result, terminating", call, int(res),
		device_lost ? " (VK_ERROR_DEVICE_LOST: Vulkan GPU device lost / TDR)" : "");
	//	The process is still healthy here, so the driver may be asked: completed
	//	timeline value, NV checkpoint readback, then the validation census.
	r5_log_gpu_state(call, true);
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

//	Shared VkResult classification for this file's WSI call sites. Arms
//	surface_recreate_pending on VK_ERROR_SURFACE_LOST_KHR; terminates via
//	r5_wsi_fatal on device-lost/out-of-memory. Returns TRUE when `res` was
//	one of those (already logged; caller propagates FALSE); FALSE means
//	the caller still owns `res` itself (success, VK_INCOMPLETE, or an
//	unclassified error).
static bool r5_wsi_classify(LPCSTR call, VkResult res)
{
	if (VK_ERROR_SURFACE_LOST_KHR == res)
	{
		HWVK.surface_lost.fetch_add(1, std::memory_order_relaxed);
		HWVK.surface_recreate_pending = TRUE;
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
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

//	WSI surface-loss recovery - see vkHW.h's declaration comment. Only the
//	surface and swapchain are believed lost here; instance/physical
//	device/logical device are untouched.
BOOL VK_HW::RecreateSurface(HWND hwnd)
{
	//	A swapchain outliving its surface is invalid Vulkan usage; drop it
	//	first - the same teardown CreateSwapchain's own resize path performs
	//	on its OLD swapchain, just unconditional here since the surface
	//	underneath is already gone either way.
	DestroySwapchain();
	if (VK_NULL_HANDLE != surface)
	{
		WsiVK.DestroySurfaceKHR(instance, surface, nullptr);
		surface = VK_NULL_HANDLE;
	}

	//	Same bring-up CreateDevice performs once at startup, callable again
	//	mid-session: only the surface is believed lost, not the instance,
	//	physical device or logical device. Built into a local handle first -
	//	a failed vkCreateWin32SurfaceKHR does not guarantee its output
	//	parameter is left untouched, so `surface` is only ever assigned from
	//	a call that actually succeeded.
	VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
	sci.hinstance = GetModuleHandle(nullptr);
	sci.hwnd = hwnd;
	VkSurfaceKHR recreated = VK_NULL_HANDLE;
	const VkResult create_res = WsiVK.CreateWin32SurfaceKHR(instance, &sci, nullptr, &recreated);
	if (VK_SUCCESS != create_res)
	{
		if (r5_wsi_classify("vkCreateWin32SurfaceKHR (surface recovery)", create_res))
			return FALSE;
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkCreateWin32SurfaceKHR failed recreating a lost surface (%d)", create_res);
		return FALSE;
	}

	//	The present-capable queue family was validated against the ORIGINAL
	//	surface at startup (SelectQueueFamilies); a fresh VkSurfaceKHR on the
	//	same HWND/adapter is expected to present on that same family, but
	//	re-checking rather than assuming avoids passing CreateSwapchain only
	//	to fail invisibly at the first vkQueuePresentKHR. This query's own
	//	VkResult is checked before `present_supported` is trusted - a failed
	//	query leaves that output undefined.
	VkBool32 present_supported = VK_FALSE;
	const VkResult support_res = vkGetPhysicalDeviceSurfaceSupportKHR(
		physical_device, queue_family_graphics, recreated, &present_supported);
	if (VK_SUCCESS != support_res)
	{
		WsiVK.DestroySurfaceKHR(instance, recreated, nullptr);
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceSupportKHR (surface recovery)", support_res))
			return FALSE;
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: present-support query on the recreated surface failed (%d)", support_res);
		return FALSE;
	}
	if (!present_supported)
	{
		WsiVK.DestroySurfaceKHR(instance, recreated, nullptr);
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: recreated surface no longer supports presentation on the selected queue family");
		return FALSE;
	}
	surface = recreated;
	return TRUE;
}

//	windowed(0)/borderless(1)/fullscreen(2), owned by xrEngine. Declared
//	rather than included since xrEngine links into the same binary as
//	this renderer layer.
extern u32 g_screenmode;

//	g_screenmode as CreateSwapchain last saw it. RebuildSwapchainSameShape
//	refuses the in-place path when it differs: a window-mode change alters the
//	present-mode eligibility and the surface/window pairing, which is the full
//	bracket's business, not a swapchain-only rebuild's.
static u32 s_swapchain_screenmode_at_create = 0;

//	The first composite-alpha mode the surface offers, in the order the
//	swapchain would rather have it: OPAQUE is what it always asked for, the
//	others only matter to an alpha-blended window. 0 when the surface offers
//	none (VUID-01280 requires one of them to be supported).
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

//	Swapchain image usage: COLOR_ATTACHMENT for the frame, TRANSFER_DST for the
//	clear/blit paths, and TRANSFER_SRC as well because CRender::RenderToTarget
//	captures the finished backbuffer into a $user$ target (the 3D PDA screen),
//	which is R4's CopyResource-from-GetBuffer(0) - a transfer read of this image.
static constexpr VkImageUsageFlags k_swapchain_image_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;

//	Why a surface cannot back the swapchain this renderer needs. Shared by
//	CreateSwapchain and SwapchainRequestSupported so both refuse the same set.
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
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: surface image usage 0x%X lacks swapchain usage 0x%X - swapchain not created",
			u32(caps.supportedUsageFlags), u32(k_swapchain_image_usage));
	else if (R5SwapchainRefusal::CompositeAlpha == why)
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: surface offers no composite alpha mode - swapchain not created");
}

//	The extent a swapchain created now would get: the surface's own current extent, or the request clamped to the surface's
//	limits when the surface leaves the size to the swapchain (currentExtent -1). {0,0} is a window with no pixels.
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
	//	A lost surface's handle is dead and a failed query is transient: neither
	//	says anything about support, so leave the verdict to the full rebuild,
	//	which recreates the surface and classifies WSI errors.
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
	VkSurfaceCapabilitiesKHR caps;
	const VkResult caps_res = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps);
	if (VK_SUCCESS != caps_res)
	{
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", caps_res))
			return FALSE;
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed (%d)", caps_res);
		return FALSE;
	}

	// The swapchain size is whatever the surface reports, not what the caller
	// asked for: a minimized window reports currentExtent {0,0} while
	// psCurrentVidMode is still a full resolution, so guarding on the requested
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
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkGetPhysicalDeviceSurfaceFormatsKHR (count) failed (%d)", fmt_res);
		return FALSE;
	}
	if (0 == format_count)
	{
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: surface reports no formats");
		return FALSE;
	}
	xr_vector<VkSurfaceFormatKHR> formats(format_count);
	fmt_res = vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &format_count, formats.data());
	//	VK_INCOMPLETE here means the surface offered fewer formats than the
	//	count just queried above - legal (the surface's own set can shrink
	//	between the two calls) and not a loss condition. The call rewrites
	//	format_count to the number ACTUALLY written either way, so formats
	//	is resized to match rather than trusted at its original, possibly
	//	larger, allocated size - r5_select_swapchain_format below must never
	//	iterate a stale tail entry from the pre-VK_INCOMPLETE size.
	if (VK_SUCCESS != fmt_res && VK_INCOMPLETE != fmt_res)
	{
		if (r5_wsi_classify("vkGetPhysicalDeviceSurfaceFormatsKHR (data)", fmt_res))
			return FALSE;
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: vkGetPhysicalDeviceSurfaceFormatsKHR (data) failed (%d)", fmt_res);
		return FALSE;
	}
	formats.resize(format_count);
	if (formats.empty())
	{
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: surface reports no formats after VK_INCOMPLETE shrink");
		return FALSE;
	}

	//	Report every offered pair once per (re)creation. Creation is
	//	init/resize-only, never per-frame, so this cannot spam. This is the
	//	empirical answer to "does this driver offer anything beyond
	//	SRGB_NONLINEAR" (e.g. PASS_THROUGH via VK_EXT_swapchain_colorspace) -
	//	query the machine, don't assume.
	for (u32 i = 0; i < format_count; ++i)
		VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			"VK: surface format %u: format %d, color space %d", i, formats[i].format, formats[i].colorSpace);

	//	The HDR10 request is ps_r4_hdr10_on, re-read only on a full rebuild
	//	(relatch_hdr10_request): that path also recreates the render targets
	//	that read the same cvar, so swapchain and targets stay in agreement.
	//	The in-place rebuild keeps the targets, so it keeps the request.
	if (relatch_hdr10_request)
		hdr10_requested = !!ps_r4_hdr10_on && !hdr10_suppressed;
	const BOOL want_hdr = hdr10_requested && ext_swapchain_colorspace;
	BOOL is_hdr = FALSE, risky_fallback = FALSE;
	VkSurfaceFormatKHR chosen = r5_select_swapchain_format(formats, want_hdr, &is_hdr, &risky_fallback);
	VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: HDR10 negotiation: %s (requested %d, colorspace ext %d) -> format %d, color space %d",
	    is_hdr ? "HDR10 selected" : (want_hdr ? "unsupported, SDR fallback" : "disabled, SDR"),
	    hdr10_requested, ext_swapchain_colorspace, chosen.format, chosen.colorSpace);
	//	Neither known-SDR UNORM pair (B8G8R8A8/R8G8B8A8 +
	//	SRGB_NONLINEAR) was in the surface's offered list, so the picked
	//	format is an unverified formats[0] AND it is 10-bit-or-wider or
	//	floating point - the one shape that could present un-tonemapped
	//	values as if they were SDR. This should not happen on any real
	//	desktop driver; if it fires, report the GPU/driver from this line.
	if (risky_fallback)
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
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
	//	A usage the surface does not support fails vkCreateSwapchainKHR
	//	(VUID-VkSwapchainCreateInfoKHR-imageUsage-01274), and so does a missing
	//	composite alpha mode, only after the old chain has been retired. Refused
	//	here instead, before anything is retired. The caller's teardown has
	//	usually already run by now; SwapchainRequestSupported lets it ask first.
	const R5SwapchainRefusal refusal = r5_swapchain_refusal(caps);
	if (R5SwapchainRefusal::None != refusal)
	{
		r5_log_swapchain_refusal(refusal, caps);
		return FALSE;
	}
	ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ci.preTransform = caps.currentTransform;
	ci.compositeAlpha = r5_pick_composite_alpha(caps.supportedCompositeAlpha);
	//	Honour rs_v_sync, the way the D3D path does (it picks IMMEDIATE when the
	//	flag is clear). FIFO is the only mode guaranteed to exist, so it stays
	//	the fallback, but it caps the frame rate at the refresh interval
	//	regardless of what the console asked for - so any frame-rate measurement
	//	taken on FIFO measures the cap, not the renderer.
	ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
	if (!psDeviceFlags.test(rsVSync))
	{
		u32 mode_count = 0;
		VkResult mode_res = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &mode_count, nullptr);
		if (VK_SUCCESS != mode_res && VK_INCOMPLETE != mode_res)
		{
			if (r5_wsi_classify("vkGetPhysicalDeviceSurfacePresentModesKHR (count)", mode_res))
				return FALSE;
			VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: vkGetPhysicalDeviceSurfacePresentModesKHR (count) failed (%d)", mode_res);
			return FALSE;
		}
		xr_vector<VkPresentModeKHR> modes(mode_count);
		mode_res = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &mode_count, modes.data());
		if (VK_SUCCESS != mode_res && VK_INCOMPLETE != mode_res)
		{
			if (r5_wsi_classify("vkGetPhysicalDeviceSurfacePresentModesKHR (data)", mode_res))
				return FALSE;
			VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: vkGetPhysicalDeviceSurfacePresentModesKHR (data) failed (%d)", mode_res);
			return FALSE;
		}
		//	VK_INCOMPLETE rewrites mode_count to the number actually written,
		//	same as the format enumeration above - resized so the two finds
		//	below never look past the real data.
		modes.resize(mode_count);

		//	Vsync off means IMMEDIATE only when the surface offers it AND the
		//	DXGI factory reports DXGI_FEATURE_PRESENT_ALLOW_TEARING, in every
		//	window mode - R4's own gate. IMMEDIATE being offered only means the
		//	ICD CAN present without waiting for vblank, a necessary but not
		//	sufficient condition: this swapchain is a window the compositor
		//	may still compose, and the fullscreen mode here is a display-mode
		//	switch on that same window, not an exclusive flip chain that tears
		//	natively.
		const bool tearing_eligible =
			(modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR)) &&
			supports_present_allow_tearing;
		if (tearing_eligible)
			ci.presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
		else if (modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR))
			//	IMMEDIATE (tearing) must never be selected outside the
			//	eligible branch above - not even as a last-resort fallback,
			//	or an exclusive-fullscreen session (or a vsync-off session
			//	without factory-proven tearing support) could tear when R4
			//	never would. MAILBOX unavailable here falls through to
			//	ci.presentMode's FIFO default above.
			ci.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
		if (VK_PRESENT_MODE_FIFO_KHR == ci.presentMode)
			VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: vsync off requested but resolved to FIFO (present_allow_tearing %s, "
				"immediate offered %s, mailbox offered %s)",
				supports_present_allow_tearing ? "yes" : "no",
				(modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_IMMEDIATE_KHR)) ? "yes" : "no",
				(modes.end() != std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR)) ? "yes" : "no");
	}
	VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: present mode %s (%u) (vsync %s, screenmode %u)", r5_present_mode_name(ci.presentMode), u32(ci.presentMode),
	    psDeviceFlags.test(rsVSync) ? "on" : "off", g_screenmode);
	ci.clipped = VK_TRUE;
	ci.oldSwapchain = old;

	VkResult res = WsiVK.CreateSwapchainKHR(device, &ci, nullptr, &swapchain);
	//	The old swapchain (if any) is retired by this call whatever it returned,
	//	so the negotiated flag - which describes the old one - stops being true
	//	here, not only on a vkCreateSwapchainKHR failure: an in-place rebuild
	//	(RebuildSwapchainSameShape) enters with the flag TRUE, and a later
	//	zero-image or image-view failure would otherwise leave hdr10_active()
	//	answering for a half-built chain. No reader inside CreateSwapchain (the
	//	HDR decision reads hdr10_requested and the surface formats) and none in
	//	RebuildSwapchainSameShape (it compares extent/format/colour space/count),
	//	so nothing needs the old value; the latch on success is at the end.
	hdr10_negotiated = FALSE;
	if (VK_NULL_HANDLE != old)
	{
		for (VkImageView v : swapchain_views)
			vkDestroyImageView(device, v, nullptr);
		swapchain_views.clear();
		WsiVK.DestroySwapchainKHR(device, old, nullptr);
	}
	//	One reclaim-and-retry on device-memory exhaustion before it becomes
	//	fatal. Every caller reaches here with workers stopped and the frame
	//	loop torn down or idle, so no demotion can run (those are worker-built
	//	and published by the render tick); what can be freed is VRAM held by
	//	retired textures/targets/buffers whose release the idle wait just made
	//	legal - the same three force-collects the full reset bracket runs. The
	//	failed call already retired `old` (destroyed above), so the retry names
	//	no old swapchain.
	if (VK_ERROR_OUT_OF_DEVICE_MEMORY == res)
	{
		swapchain = VK_NULL_HANDLE;
		ci.oldSwapchain = VK_NULL_HANDLE;
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			"VK: vkCreateSwapchainKHR ran out of device memory - reclaiming retired resources and retrying once");
		VkResult idle_res;
		{
			VK_QueueGuard queue_lock(queue_guard);
			idle_res = WsiVK.DeviceWaitIdle(device);
		}
		if (VK_SUCCESS != idle_res)
		{
			VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: vkDeviceWaitIdle before the swapchain retry failed (%d)", int(idle_res));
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
			VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				"VK: swapchain retry after reclaim %s (%d)", VK_SUCCESS == res ? "succeeded" : "failed", int(res));
		}
	}
	if (VK_SUCCESS != res)
	{
		if (!r5_wsi_classify("vkCreateSwapchainKHR", res))
			VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: vkCreateSwapchainKHR failed (%d)", res);
		swapchain = VK_NULL_HANDLE;
		// the old swapchain is already gone, so its images are dead handles.
		// Leaving them would let VK_FrameLoop::Create size render_done from a
		// stale count and BeginFrame acquire on VK_NULL_HANDLE.
		swapchain_images.clear();
		swapchain_views.clear();
		swapchain_extent = VkExtent2D{0, 0};
		return FALSE;
	}
	swapchain_format = chosen.format;
	swapchain_color_space = chosen.colorSpace;
	swapchain_extent = extent;
	//	Snapshot only once creation succeeded - a failed vkCreateSwapchainKHR
	//	leaves no live swapchain to compare against and returns before this
	//	point.
	s_swapchain_vsync_requested_at_create = !!psDeviceFlags.test(rsVSync);
	s_swapchain_present_mode_at_create = ci.presentMode;
	s_swapchain_screenmode_at_create = g_screenmode;

	//	A failure after vkCreateSwapchainKHR leaves a chain that is neither the
	//	old one nor a usable new one: drop all of it, so the caller sees no
	//	swapchain and an extent no in-place rebuild can match. hdr10_negotiated
	//	is already FALSE here (cleared right after the create).
	auto discard_chain = [this]() {
		DestroySwapchain();
		swapchain_extent = VkExtent2D{0, 0};
		return FALSE;
	};

	//	Complete enumeration required, not the count-then-single-data-call
	//	shape the surface-format query above tolerates: VK_INCOMPLETE here
	//	means the swapchain owns MORE images than this array holds, and a
	//	short swapchain_images/swapchain_views pair is not a harmless subset
	//	the way a shrunk format list is - vkAcquireNextImageKHR (BeginFrame,
	//	this file) can return any index up to the swapchain's real image
	//	count, including one this array was never sized for. Standard
	//	requery-until-VK_SUCCESS loop; no surface-recreate classification for
	//	this call (it takes no VkSurfaceKHR and cannot legally return
	//	VK_ERROR_SURFACE_LOST_KHR), so a failure routes straight to the
	//	unconditional terminal path.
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
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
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
			VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: swapchain image view %u creation failed", i);
			return discard_chain();
		}
		swapchain_views[i] = view;
		if (ext_debug_utils && RenderDebug::MarkersEnabled())
		{
			string64 sc_name;
			xr_sprintf(sc_name, sizeof(sc_name), "swapchain image %u", i);
			SetObjectName(VK_OBJECT_TYPE_IMAGE, u64(uintptr_t(swapchain_images[i])), sc_name);
			SetObjectName(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(swapchain_views[i])), sc_name);
		}
	}
	//	Latched only once the swapchain, its images and every view exist: it was
	//	cleared right after vkCreateSwapchainKHR, so every failure return above
	//	leaves it FALSE and hdr10_active() never answers for a half-built chain.
	hdr10_negotiated = is_hdr;

	VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: swapchain %ux%u, %u images, format %d, color space %d",
	    extent.width, extent.height, count, swapchain_format, chosen.colorSpace);

	//	Capability DECISIONS, not raw support. "This device advertises X" is not
	//	what a vendor-path investigation needs; what it needs is what this
	//	session actually ended up using on that device. Paired with R4's
	//	"R4 caps:" record (xrRenderDX10/dx10HW.cpp, CHW::CreateDevice) - the
	//	leading run is the same four decisions in the same order, and each
	//	renderer's own untranslatable choices follow behind a named tail.
	//
	//	vram_mb is the largest DEVICE_LOCAL heap, the same quantity DXGI reports
	//	as DedicatedVideoMemory. Resolved inline: memory properties are fixed for
	//	the life of the device and this runs once per swapchain build.
	VkPhysicalDeviceMemoryProperties mem_props{};
	vkGetPhysicalDeviceMemoryProperties(physical_device, &mem_props);
	VkDeviceSize vram = 0;
	for (u32 h = 0; h < mem_props.memoryHeapCount; ++h)
		if ((mem_props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
			mem_props.memoryHeaps[h].size > vram)
			vram = mem_props.memoryHeaps[h].size;

	VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK caps: vram_mb %u | hdr requested %s granted %s | vsync %s | tearing %s"
	    " | vk swapchain_format %d color_space %d present_mode %u images %u",
	    u32(vram >> 20),
	    want_hdr ? "yes" : "no",
	    is_hdr ? "yes" : "no",
	    psDeviceFlags.test(rsVSync) ? "on" : "off",
	    //	IMMEDIATE is the mode that presents without waiting for vblank - the
	    //	same question R4's DXGI_PRESENT_ALLOW_TEARING answers. MAILBOX is
	    //	uncapped but never tears, so it is correctly reported as unavailable.
	    (VK_PRESENT_MODE_IMMEDIATE_KHR == ci.presentMode) ? "allowed" : "unavailable",
	    swapchain_format, chosen.colorSpace, u32(ci.presentMode), count);
	return TRUE;
}

//	Swapchain-only rebuild (rs_v_sync toggle, VK_SUBOPTIMAL_KHR with the same
//	extent): replaces just the VkSwapchainKHR and its image views, via the same
//	oldSwapchain handoff CreateSwapchain always does, and reports whether the
//	new swapchain came out with the same extent, image format, colour space and
//	image count as the old one (image usage is a CreateSwapchain constant). TRUE
//	means everything built on the old shape - render targets, pipelines keyed on
//	the attachment format, the output-grade/screenshot scratch targets, the
//	timeline - is still valid as is. FALSE means the caller must run the full
//	reset bracket, which recreates the swapchain again from whatever state this
//	left: not attempted at all (no live swapchain, surface recovery pending,
//	window mode changed since the last create, the surface's extent already
//	differs so a new swapchain would be thrown away at once), CreateSwapchain
//	failed, or the format, colour space or image count differs.
//	CreateSwapchain destroys the OLD swapchain and its views immediately, so the
//	caller must already have drained every queue user and waited device idle,
//	and no frame may be open - exactly the state RecreateSwapchainBracket holds
//	after its own idle wait.
BOOL VK_HW::RebuildSwapchainSameShape(u32 width, u32 height)
{
	if (VK_NULL_HANDLE == swapchain || swapchain_images.empty() || surface_recreate_pending ||
	    g_screenmode != s_swapchain_screenmode_at_create)
		return FALSE;
	const VkExtent2D old_extent = swapchain_extent;
	//	The extent is the one thing known before creating anything: when the surface already asks for another size, the full
	//	bracket replaces this swapchain anyway, so building one here would only be destroyed again.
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

// ---------------------------------------------------------------------------
// Raw SPIR-V word-stream scan for OpKill/OpTerminateInvocation/
// OpDemoteToHelperInvocation(EXT) plus a BuiltIn FragDepth decoration: can
// this module ever discard a fragment or write its depth? Not a general SPIR-V
// walker: only the header layout and the opcode/decoration forms the
// fragment-stage-omission decision needs.
// A depth-only smap scope binds zero colour attachments, so a pixel shader
// that never discards and never writes depth has no observable effect there
// and its stage can be dropped (the corpus's "return 0" shadow shaders). One
// that discards (alpha-tested foliage/detail casters) MUST keep running:
// clip()/discard is what stops a killed texel writing depth, so dropping it
// would shadow those casters as fully opaque. An SV_Depth writer
// (models_scope_zwrite.ps) is likewise the draw's depth output through BuiltIn
// FragDepth.
// The "discard" name is kept (also in ModuleHasDiscard) although the question
// is "has a depth-visible effect"; every caller is in vkPipeline.cpp and asks
// the omit-or-keep question.
static bool r5_spirv_has_discard(const void* spv, size_t spv_size)
{
	// Header is 5 words (20 bytes); anything shorter cannot hold one
	// instruction, let alone the header.
	if (!spv || spv_size < 20)
		return false;

	const u32* words = (const u32*)spv;
	const size_t word_count_total = spv_size / 4;
	size_t i = 5;   // skip magic, version, generator, bound, schema
	while (i < word_count_total)
	{
		const u32 op_word = words[i];
		const u32 opcode = op_word & 0xFFFFu;
		const u32 instr_words = op_word >> 16;
		if (0 == instr_words)
			break;   // malformed stream - stop rather than loop forever
		if (252 == opcode ||    // SpvOpKill
		    4416 == opcode ||   // SpvOpTerminateInvocation
		    5380 == opcode)     // SpvOpDemoteToHelperInvocation(EXT)
			return true;
		// SpvOpDecorate <target> BuiltIn FragDepth: words are [op|count, target,
		// decoration, builtin]. Decoration 11 = BuiltIn, built-in 22 = FragDepth.
		if (71 == opcode && instr_words >= 4 && i + 3 < word_count_total &&
		    11 == words[i + 2] && 22 == words[i + 3])
			return true;
		i += instr_words;
	}
	return false;
}

// What a module does with per-primitive shading rate. `declares` is true when it needs the
// FragmentShadingRateKHR capability: it declares the capability, or decorates a variable or a struct
// member with the PrimitiveShadingRateKHR or ShadingRateKHR built-in. `writes` is true when it decorates
// something with PrimitiveShadingRateKHR, which is what HLSL SV_ShadingRate becomes in a vertex shader.
struct R5ShadingRateUse
{
	bool declares = false;
	bool writes = false;
};

static R5ShadingRateUse r5_spirv_shading_rate_use(const void* spv, size_t spv_size)
{
	constexpr u32 k_capability_fragment_shading_rate = 4422;
	constexpr u32 k_builtin_primitive_shading_rate = 4432;
	constexpr u32 k_builtin_shading_rate = 4444;

	R5ShadingRateUse use;
	if (!spv || spv_size < 20)
		return use;

	const u32* words = (const u32*)spv;
	const size_t word_count_total = spv_size / 4;
	size_t i = 5;   // past the header
	while (i < word_count_total)
	{
		const u32 opcode = words[i] & 0xFFFFu;
		const u32 instr_words = words[i] >> 16;
		if (0 == instr_words)
			break;
		// SpvOpCapability <capability>.
		if (17 == opcode && instr_words >= 2 && i + 1 < word_count_total &&
		    k_capability_fragment_shading_rate == words[i + 1])
			use.declares = true;
		// SpvOpDecorate <target> BuiltIn <builtin> and SpvOpMemberDecorate <struct> <member> BuiltIn
		// <builtin>; decoration 11 = BuiltIn. Members are what DXC emits for a built-in inside a
		// stage-output struct.
		u32 builtin = 0;
		if (71 == opcode && instr_words >= 4 && i + 3 < word_count_total && 11 == words[i + 2])
			builtin = words[i + 3];
		else if (72 == opcode && instr_words >= 5 && i + 4 < word_count_total && 11 == words[i + 3])
			builtin = words[i + 4];
		if (k_builtin_primitive_shading_rate == builtin)
			use.declares = use.writes = true;
		else if (k_builtin_shading_rate == builtin)
			use.declares = true;
		i += instr_words;
	}
	return use;
}

// The stage this module declares, read out of its own OpEntryPoint. Read from
// the words rather than passed in because CreateShaderModule is the single
// funnel every stage arrives through and its callers - the shared shader
// traits, R5's create_shader_vk family, the fluid/output-grade/render-target
// embedded shaders - share no parameter that could carry it. Same walk shape
// as r5_spirv_has_discard above and the same non-general-walker caveat.
// "n/a" when no OpEntryPoint is reachable: a truncated or malformed stream,
// which is exactly what VUID-VkShaderModuleCreateInfo-pCode-08740 reports, so
// the absence is itself the finding and must not read as a stage.
static LPCSTR r5_spirv_stage_name(const void* spv, size_t spv_size)
{
	if (!spv || spv_size < 20)
		return "n/a";

	const u32* words = (const u32*)spv;
	const size_t word_count_total = spv_size / 4;
	size_t i = 5;   // skip magic, version, generator, bound, schema
	while (i < word_count_total)
	{
		const u32 op_word = words[i];
		const u32 opcode = op_word & 0xFFFFu;
		const u32 instr_words = op_word >> 16;
		if (0 == instr_words)
			break;   // malformed stream - stop rather than loop forever
		// SpvOpEntryPoint. Word 1 is the execution model; entry points are
		// declared before any function body, so the first one found is this
		// module's stage.
		if (15 == opcode && instr_words >= 2 && i + 1 < word_count_total)
		{
			switch (words[i + 1])
			{
			case 0: return "vertex";
			case 1: return "tess_control";
			case 2: return "tess_eval";
			case 3: return "geometry";
			case 4: return "fragment";
			case 5: return "compute";
			default: return "other";
			}
		}
		i += instr_words;
	}
	return "n/a";
}

// Colour output locations a fragment module writes, from its own words: bit L
// set = an Output-class OpVariable decorated Location L (an OpTypeArray of
// outputs sets every location it covers). Returns ~0u (unknown, never mask)
// for a non-fragment module, a malformed stream, an Output variable that is
// neither Location- nor BuiltIn-decorated, a struct-typed output (member
// locations are not modelled) or an array whose length is not an OpConstant.
// DXC emits one scalar/vector Output variable per SV_Target, so the corpus
// never leaves the modelled shapes; anything else degrades to "do not mask",
// which is the behaviour before this scan existed. Same non-general-walker
// caveat as r5_spirv_has_discard above: the logical layout puts every
// annotation before every type and variable, but the scan does not rely on
// it - it only walks the stream a few times (outputs are a handful).
static u32 r5_spirv_fragment_outputs(const void* spv, size_t spv_size)
{
	constexpr u32 k_unknown = ~0u;
	if (!spv || spv_size < 20)
		return k_unknown;
	const u32* words = (const u32*)spv;
	const size_t total = spv_size / 4;

	// Walks every instruction; fn(index, opcode, instr_words) returns false to stop.
	auto walk = [&](auto&& fn) -> bool
	{
		size_t i = 5;
		while (i < total)
		{
			const u32 instr_words = words[i] >> 16;
			if (0 == instr_words || instr_words > total - i)
				return false; // malformed
			if (!fn(i, words[i] & 0xFFFFu, instr_words))
				return true;
			i += instr_words;
		}
		return true;
	};

	// Execution model of the first entry point: 4 = Fragment.
	u32 exec_model = ~0u;
	if (!walk([&](size_t i, u32 op, u32 n) {
		if (15 == op && n >= 2) { exec_model = words[i + 1]; return false; }
		return true;
	}) || 4 != exec_model)
		return k_unknown;

	u32 mask = 0;
	bool ok = true;
	if (!walk([&](size_t i, u32 op, u32 n) {
		// OpVariable [op|n, resultType, resultId, storageClass, ...]; 3 = Output.
		if (59 != op || n < 4 || 3 != words[i + 3])
			return true;
		const u32 var_type = words[i + 1];
		const u32 var_id = words[i + 2];

		// Its decorations: Location (30) or BuiltIn (11).
		u32 location = ~0u;
		bool builtin = false;
		walk([&](size_t j, u32 dop, u32 dn) {
			if (71 == dop && dn >= 3 && words[j + 1] == var_id)
			{
				if (30 == words[j + 2] && dn >= 4)
					location = words[j + 3];
				else if (11 == words[j + 2])
					builtin = true;
			}
			return true;
		});
		if (builtin)
			return true; // FragDepth / SampleMask: not a colour attachment write
		if (~0u == location)
		{
			ok = false;
			return false;
		}

		// Pointee of the pointer type: OpTypePointer [op|n, resultId, storageClass, type].
		u32 pointee = 0;
		walk([&](size_t j, u32 pop, u32 pn) {
			if (32 == pop && pn >= 4 && words[j + 1] == var_type)
			{
				pointee = words[j + 3];
				return false;
			}
			return true;
		});
		if (0 == pointee)
		{
			ok = false;
			return false;
		}

		// Locations covered: 1, or the OpTypeArray length (an OpConstant).
		u32 count = 1;
		u32 length_id = 0;
		bool is_struct = false;
		walk([&](size_t j, u32 top, u32 tn) {
			if (tn >= 2 && words[j + 1] == pointee)
			{
				if (28 == top && tn >= 4)
					length_id = words[j + 3]; // OpTypeArray [op|n, resultId, elemType, lengthId]
				else if (30 == top)
					is_struct = true;          // OpTypeStruct
				return false;
			}
			return true;
		});
		if (is_struct)
		{
			ok = false;
			return false;
		}
		if (length_id)
		{
			count = 0;
			walk([&](size_t j, u32 cop, u32 cn) {
				// OpConstant [op|n, resultType, resultId, value...]
				if (43 == cop && cn >= 4 && words[j + 2] == length_id)
				{
					count = words[j + 3];
					return false;
				}
				return true;
			});
		}
		if (0 == count || count > 32 || location >= 32 || location + count > 32)
		{
			ok = false;
			return false;
		}
		for (u32 k = 0; k < count; ++k)
			mask |= 1u << (location + k);
		return true;
	}))
		return k_unknown;
	return ok ? mask : k_unknown;
}

// FNV-1a-32 over the SPIR-V bytes: this module's byte identity, one fixed
// function of its input on every CPU and in every run, so two operators' logs
// join on it. Deliberately not the exported crc32(), which dispatches to an
// SSE4.2 instruction or a table depending on the host and so is not stable
// across machines. Deliberately not the DXC cache key either: that is a
// function of source path, defines and compiler identity, is not in hand at
// this call site, and does not exist at all for the embedded shaders that
// never go through the cache. What the creation-time SPIR-V VUIDs complain
// about is these bytes, so these bytes are what the identity record names.
static u32 r5_spirv_hash(const void* spv, size_t spv_size)
{
	u32 h = 2166136261u;
	const u8* p = (const u8*)spv;
	for (size_t i = 0; i < spv_size; ++i)
	{
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

// Builds in `out` a copy of the SPIR-V stream with every word the optional
// SPV_GOOGLE_* extensions need removed, for a device that lacks
// VK_GOOGLE_hlsl_functionality1 / VK_GOOGLE_user_type (DXC's -fspv-reflect
// emits them unconditionally; VUID-VkShaderModuleCreateInfo-pCode-08742).
// Removed whole instructions, all of which are reflection metadata that have
// no effect on execution and define no result id (so the header's id bound and
// every other instruction stay valid):
//   OpExtension "SPV_GOOGLE_*"                         opcode 10
//   OpDecorateString / OpMemberDecorateString          opcodes 5632 / 5633
//     (HlslSemanticGOOGLE, UserTypeGOOGLE strings)
//   OpDecorateId <target> HlslCounterBufferGOOGLE ...  opcode 332, decoration 5634
// Returns FALSE (out untouched) when nothing needed removing or when the stream
// is not walkable (bad magic, zero/overlong instruction): the caller then keeps
// the original words and the driver reports whatever is wrong with them.
// Never mutates `words`.
static bool r5_spirv_strip_google(const u32* words, size_t word_count, xr_vector<u32>& out)
{
	constexpr u32 k_spv_magic = 0x07230203u;
	constexpr size_t k_header_words = 5; // magic, version, generator, bound, schema
	if (!words || word_count < k_header_words || k_spv_magic != words[0])
		return false;

	auto removable = [&](size_t i, u32 opcode, u32 instr_words) -> bool {
		if (10 == opcode) // OpExtension: literal string after the opcode word
		{
			static const char k_prefix[] = "SPV_GOOGLE_";
			constexpr size_t k_prefix_len = sizeof(k_prefix) - 1;
			const size_t avail = size_t(instr_words - 1) * 4;
			if (avail < k_prefix_len)
				return false;
			return 0 == memcmp(words + i + 1, k_prefix, k_prefix_len);
		}
		if (5632 == opcode || 5633 == opcode) // OpDecorateString / OpMemberDecorateString
			return true;
		// OpDecorateId: [op|count, target, decoration, ...]
		return 332 == opcode && instr_words >= 3 && 5634 == words[i + 2];
	};

	// Pass 1: validate the walk and see whether anything is removable.
	size_t i = k_header_words;
	size_t removed_words = 0;
	while (i < word_count)
	{
		const u32 opcode = words[i] & 0xFFFFu;
		const u32 instr_words = words[i] >> 16;
		if (0 == instr_words || instr_words > word_count - i)
			return false;
		if (removable(i, opcode, instr_words))
			removed_words += instr_words;
		i += instr_words;
	}
	if (0 == removed_words)
		return false;

	// Pass 2: copy everything else verbatim.
	out.clear();
	out.reserve(word_count - removed_words);
	out.insert(out.end(), words, words + k_header_words);
	i = k_header_words;
	while (i < word_count)
	{
		const u32 opcode = words[i] & 0xFFFFu;
		const u32 instr_words = words[i] >> 16;
		if (!removable(i, opcode, instr_words))
			out.insert(out.end(), words + i, words + i + instr_words);
		i += instr_words;
	}
	return true;
}

VkShaderModule VK_HW::CreateShaderModule(const void* spv, size_t spv_size, LPCSTR debug_name)
{
	// SPIR-V is a word stream: a byte count that is not a multiple of 4, or a
	// misaligned pointer, is a truncated or mis-typed buffer rather than
	// something the driver should be handed.
	if (!spv || 0 == spv_size || 0 != (spv_size % 4))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: bad SPIR-V size %u for %s", u32(spv_size), debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}
	if (0 != (uintptr_t(spv) % alignof(u32)))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: misaligned SPIR-V buffer for %s", debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}

	//	A graphics module gets the graphics descriptor-set numbering in the copy
	//	the driver sees (canonical samplers stay in set 0, every other resource
	//	moves to set 1, the per-draw set); the bytes the caller keeps, hashes and
	//	reflects stay the compiler's output.
	xr_vector<u32> remap_words;
	const R5_SetRemap remap = VK_ConstantTable::RemapGraphicsSets(spv, spv_size, remap_words);
	if (R5_SETREMAP_FAILED == remap)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK module: descriptor-set remap FAILED for %s", debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}

	//	SV_ShadingRate, written (4432 PrimitiveShadingRateKHR) or read (4444
	//	ShadingRateKHR), needs the FragmentShadingRateKHR capability, which the device only has with the
	//	shading-rate features on. A shader is meant to test R5_SHADING_RATE first. The refusal returns a
	//	null module like every other module that cannot be created, so the caller decides what follows.
	const R5ShadingRateUse shading_rate_use = r5_spirv_shading_rate_use(spv, spv_size);
	const bool writes_shading_rate = shading_rate_use.writes;
	if (!has_primitive_shading_rate && shading_rate_use.declares)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK module: '%s' uses SV_ShadingRate but this device has no per-primitive shading rate - "
			"the shader has to test R5_SHADING_RATE", debug_name ? debug_name : "<unnamed>");
		return VK_NULL_HANDLE;
	}

	VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	//	codeSize and pCode describe the same buffer on every path.
	const bool remapped = (R5_SETREMAP_DONE == remap);
	const u32* code = remapped ? remap_words.data() : (const u32*)spv;
	size_t code_words = remapped ? remap_words.size() : spv_size / sizeof(u32);

	//	A device without the GOOGLE decoration extensions gets a copy with
	//	the SPV_GOOGLE_* words removed (in memory only - the compiler's output,
	//	its cache entry and the reflection input are never modified). Costs
	//	nothing when both extensions are enabled.
	xr_vector<u32> stripped_words;
	if (!(ext_google_hlsl_functionality1 && ext_google_user_type) &&
	    r5_spirv_strip_google(code, code_words, stripped_words))
	{
		code = stripped_words.data();
		code_words = stripped_words.size();
	}
	sci.codeSize = code_words * sizeof(u32);
	sci.pCode = code;

	VkShaderModule module = VK_NULL_HANDLE;
	//	The creation-context window brackets exactly this one call and nothing
	//	else: a VUID-VkShaderModuleCreateInfo-* report arrives from inside it,
	//	and r5_debug_callback tags that report with this number. The number
	//	doubles as the module's identity - one create call mints one context,
	//	so a second counter would carry no information the first does not - and
	//	it is what the pipeline identity record names its VS and PS by.
	const u32 ctx = r5_creation_context_open("shader module");
	const VkResult res = vkCreateShaderModule(device, &sci, nullptr, &module);
	r5_creation_context_close();

	LPCSTR const stage = r5_spirv_stage_name(spv, spv_size);
	const u32 spv_hash = r5_spirv_hash(spv, spv_size);
	//	The compiler's words, not the remapped/stripped copy: only literal
	//	operands of decorations the remap rewrites (DescriptorSet/Binding)
	//	differ, which this scan never reads.
	const u32 frag_outputs = r5_spirv_fragment_outputs(spv, spv_size);

	//	The VS->PS interface of the words the driver was handed (what the
	//	zero-fill patches later): a vertex module's user outputs, a fragment
	//	module's rewritable inputs plus a shared copy of its words. Only the
	//	stages that take part pay for the scan; a fragment module with nothing
	//	to rewrite keeps no copy.
	u32 vs_outputs = R5_IFACE_UNKNOWN;
	u32 fill_candidates = 0;
	std::shared_ptr<const xr_vector<u32>> fragment_words;
	if (VK_SUCCESS == res)
	{
		if (0 == strcmp(stage, "vertex"))
			vs_outputs = r5_spirv_vertex_output_locations(code, code_words);
		else if (0 == strcmp(stage, "fragment"))
		{
			fill_candidates = r5_spirv_fragment_fill_candidates(code, code_words);
			if (fill_candidates)
			{
				auto words = std::make_shared<xr_vector<u32>>();
				words->assign(code, code + code_words);
				fragment_words = std::move(words);
			}
		}
	}

	if (VK_SUCCESS != res)
	{
		//	Unconditional, no diagnostics gate: a refused module takes with it
		//	every pipeline that would have used it, and this is the only place
		//	that can say which shader to look at.
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK module: creation FAILED ctx %u '%s' stage %s spv %08X bytes %u VkResult %d",
			ctx, debug_name ? debug_name : "<unnamed>", stage, spv_hash, u32(spv_size), int(res));
		return VK_NULL_HANDLE;
	}

	//	A record already under this handle means a module that held the same
	//	handle value was destroyed without going through DestroyShaderModule
	//	(or the driver recycled the value): its pipelines must not be reachable
	//	through the new module. The fresh uid below already guarantees that for
	//	lookups; the purge retires the stale entries so they do not linger.
	u64 stale_uid = 0;
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		ModuleRecord& rec = m_module_records[module];
		stale_uid = rec.uid;
		rec.discards = r5_spirv_has_discard(spv, spv_size);
		rec.writes_shading_rate = writes_shading_rate;
		rec.frag_outputs = frag_outputs;
		rec.vs_outputs = vs_outputs;
		rec.fill_candidates = fill_candidates;
		rec.fragment_words = std::move(fragment_words);
		rec.id = ctx;
		rec.uid = ++m_module_uid_next;
	}
	if (stale_uid)
		PipelineManagerVK.PurgeModule(stale_uid);
	SetObjectName(VK_OBJECT_TYPE_SHADER_MODULE, u64(uintptr_t(module)), debug_name);

	//	Identity record: one line per module created (a few hundred over a load,
	//	never per frame), DedicatedOnly. Emitted when EITHER debug logging is on OR
	//	the validation layer is live: the record exists to join a creation-time VUID
	//	back to a shader, and those VUIDs only arrive in a validation run, a flag
	//	separate from debug. The failure branch above is what a plain run needs, and
	//	it is ungated.
	//	Visibility follows VkLogSinkEnabled(), not the flag: a validation-only run
	//	has diagnostic records off and VkLog DROPS a DedicatedOnly record then,
	//	so route on it or the record vanishes where it is needed.
	if (RenderDebug::Enabled() || RenderDebug::ValidationEnabled())
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info,
			VkLogSinkEnabled() ? EVkLogVisibility::DedicatedOnly
			                   : EVkLogVisibility::MainAndDedicated,
			"VK module: ctx %u '%s' stage %s spv %08X bytes %u VkResult %d",
			ctx, debug_name ? debug_name : "<unnamed>", stage, spv_hash, u32(spv_size), int(res));
	return module;
}

bool VK_HW::ModuleHasDiscard(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return false;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() && it->second.discards;
}

bool VK_HW::ModuleWritesShadingRate(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return false;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() && it->second.writes_shading_rate;
}

u32 VK_HW::ModuleFragmentOutputMask(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return 0;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() ? it->second.frag_outputs : ~0u;
}

VkShaderModule VK_HW::CreateInterfaceFilledFragment(VkShaderModule vs, VkShaderModule ps, u32* out_filled) const
{
	if (out_filled)
		*out_filled = 0;
	if (VK_NULL_HANDLE == vs || VK_NULL_HANDLE == ps || VK_NULL_HANDLE == device)
		return VK_NULL_HANDLE;

	u32 fill = 0;
	std::shared_ptr<const xr_vector<u32>> words;
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		const xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator vit = m_module_records.find(vs);
		const xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator pit = m_module_records.find(ps);
		if (vit == m_module_records.end() || pit == m_module_records.end())
			return VK_NULL_HANDLE;
		//	vs_outputs == R5_IFACE_UNKNOWN (~0) reads as "writes every
		//	location": nothing is filled against an interface we do not model.
		fill = pit->second.fill_candidates & ~vit->second.vs_outputs;
		if (0 == fill)
			return VK_NULL_HANDLE;
		words = pit->second.fragment_words;
	}
	if (!words)
		return VK_NULL_HANDLE;

	xr_vector<u32> patched;
	if (!r5_spirv_zero_fill_inputs(words->data(), words->size(), fill, patched))
		return VK_NULL_HANDLE;

	VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
	sci.codeSize = patched.size() * sizeof(u32);
	sci.pCode = patched.data();
	VkShaderModule module = VK_NULL_HANDLE;
	const VkResult res = vkCreateShaderModule(device, &sci, nullptr, &module);
	if (VK_SUCCESS != res)
	{
		//	The pipeline builds with the unpatched module instead (the
		//	behaviour before this existed): say so once, not per pipeline.
		static volatile LONG s_reported_fill_failed = 0;
		if (0 == ::InterlockedExchange(&s_reported_fill_failed, 1))
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK interface zero-fill: vkCreateShaderModule refused the patched fragment module "
				"(VkResult %d, fill mask 0x%X) - building with the unpatched module", int(res), fill);
		return VK_NULL_HANDLE;
	}
	if (out_filled)
		*out_filled = fill;
	return module;
}

u32 VK_HW::ModuleId(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return 0;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() ? it->second.id : 0;
}

u64 VK_HW::ModuleUid(VkShaderModule m) const
{
	if (VK_NULL_HANDLE == m)
		return 0;
	xrCriticalSectionGuard guard(m_module_records_guard);
	xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it = m_module_records.find(m);
	return it != m_module_records.end() ? it->second.uid : 0;
}

void VK_HW::ModuleUids(const VkShaderModule* in, u64* out, u32 n) const
{
	xrCriticalSectionGuard guard(m_module_records_guard);
	for (u32 i = 0; i < n; ++i)
	{
		xr_unordered_map<VkShaderModule, ModuleRecord>::const_iterator it =
			(VK_NULL_HANDLE != in[i]) ? m_module_records.find(in[i]) : m_module_records.end();
		out[i] = it != m_module_records.end() ? it->second.uid : 0;
	}
}

void VK_HW::ForgetShaderModule(VkShaderModule m)
{
	if (VK_NULL_HANDLE == m)
		return;
	u64 uid = 0;
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		xr_unordered_map<VkShaderModule, ModuleRecord>::iterator it = m_module_records.find(m);
		if (it == m_module_records.end())
			return;
		uid = it->second.uid;
		m_module_records.erase(it);
	}
	//	Outside the record lock: the manager takes its own lock and the two are
	//	never held together on any path - keep it that way.
	PipelineManagerVK.PurgeModule(uid);
}

void VK_HW::DestroyShaderModule(VkShaderModule m)
{
	if (VK_NULL_HANDLE == m)
		return;
	ForgetShaderModule(m);
	if (VK_NULL_HANDLE == device)
		return;

	//	Never destroyed inline: a pipeline create may be reading the module with
	//	the manager's lock dropped, and this may be the render thread. It is
	//	queued and the flush below destroys it when no create holds the gate.
	{
		xrCriticalSectionGuard guard(m_retired_modules_guard);
		m_retired_shader_modules.push_back(m);
		m_retired_module_count.fetch_add(1, std::memory_order_release);
	}
	FlushRetiredShaderModules();
}

void VK_HW::FlushRetiredShaderModules(BOOL force)
{
	if (0 == m_retired_module_count.load(std::memory_order_acquire))
		return;
	//	The gate keeps every pipeline create out while the modules die. A
	//	non-forced flush never waits: a create in flight means "later".
	std::unique_lock<std::shared_mutex> gate = PipelineManagerVK.LockBuildGate(FALSE != force);
	if (!gate.owns_lock())
		return;
	xr_vector<VkShaderModule> doomed;
	{
		xrCriticalSectionGuard guard(m_retired_modules_guard);
		doomed.swap(m_retired_shader_modules);
		m_retired_module_count.store(0, std::memory_order_release);
	}
	if (VK_NULL_HANDLE == device)
		return;
	for (VkShaderModule m : doomed)
		vkDestroyShaderModule(device, m, nullptr);
}

void VK_HW::RegisterStaticBuffer(VkBuffer buffer, VmaAllocation alloc)
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	m_static_buffers[buffer] = alloc;
}

namespace
{
	// The VRAM heap is the largest DEVICE_LOCAL one. Memory properties are
	// fixed for the life of the device; VK_HW resolves this once per device
	// into device_local_heap_index/device_local_heap_size.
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
			// No DEVICE_LOCAL heap (e.g. some software/CPU-only drivers): fall
			// back to the largest heap of any kind so callers always get an
			// in-range index instead of u32(-1).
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

BOOL VK_HW::LargestDeviceLocalHeapBudget(u64& out_budget, u64& out_usage, u64* out_internal_slack)
{
	out_budget = 0;
	out_usage = 0;
	if (out_internal_slack)
		*out_internal_slack = 0;
	if (VK_NULL_HANDLE == vma_allocator)
		return FALSE;

	const u32 heap = device_local_heap_index;

	VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
	vmaGetHeapBudgets(vma_allocator, budgets);
	out_budget = budgets[heap].budget;
	out_usage = budgets[heap].usage;
	// budgets[heap].usage/.budget are
	// VkPhysicalDeviceMemoryBudgetPropertiesEXT::heapUsage/heapBudget when
	// VK_EXT_memory_budget is enabled (have_budget above). The only contract VMA's
	// header (VmaBudget::usage) gives is an implementation-dependent driver
	// estimate of current usage, not a guarantee of either "every byte this
	// process allocated" or "bytes physically resident now". Do not conflate it
	// with `statistics.blockBytes`/`allocationBytes` below: those are VMA's own
	// precise sums of live suballocations/blocks and feed only out_internal_slack,
	// never out_usage/out_budget.
	//
	// COMPARABILITY of "VK memory: device-local" (vkDraw.cpp) with R4's DXGI
	// CurrentUsage (dx10HW.cpp, dx10_dxdebug_query_video_memory): NOT SHOWN
	// comparable. Both are driver/OS "current usage" estimates from different APIs
	// with only partially documented accounting; Vulkan's heapUsage has no
	// residency-vs-allocation distinction, and DXGI's CurrentUsage is subject to
	// OS cross-process trim policy that Vulkan's explicit allocation model has no
	// counterpart for. Never sum or ratio the two without that caveat.
	//
	// PAGING OBSERVABILITY: with VK_EXT_pageable_device_local_memory enabled
	// (memoryPriority=1 pageableDeviceLocal=1, logged at device create) the driver
	// MAY silently back a device-local allocation with non-local storage under
	// pressure. Nothing this build enables can see that: heapUsage does not
	// promise to reflect it and the extension has no "bytes evicted" counter.
	// `demoted-to-host-memory images` (vkResidency.cpp) is R5's own explicit
	// fallback, a different mechanism. Treat driver-level paging as NOT
	// OBSERVABLE.
	if (out_internal_slack)
	{
		const u64 blocks = budgets[heap].statistics.blockBytes;
		const u64 allocations = budgets[heap].statistics.allocationBytes;
		*out_internal_slack = (blocks > allocations) ? (blocks - allocations) : 0;
	}
	return TRUE;
}

BOOL VK_HW::DeviceLocalStreamingBudget(u64& out_target, u64& out_usage,
	                                   u64* out_raw_budget, u64* out_internal_slack,
	                                   u64* out_physical_target, VK_StreamingReserve* out_reserve,
	                                   u64* out_heap_size, float* out_budget_fraction,
	                                   u64* out_staging_current, u64* out_staging_peak)
{
	u64 raw_budget = 0;
	if (!LargestDeviceLocalHeapBudget(raw_budget, out_usage, out_internal_slack) || 0 == raw_budget)
	{
		out_target = 0;
		if (out_raw_budget)
			*out_raw_budget = 0;
		if (out_physical_target)
			*out_physical_target = 0;
		if (out_reserve)
			*out_reserve = VK_StreamingReserve();
		if (out_heap_size)
			*out_heap_size = 0;
		if (out_budget_fraction)
			*out_budget_fraction = 0.0f;
		if (out_staging_current)
			*out_staging_current = 0;
		if (out_staging_peak)
			*out_staging_peak = 0;
		return FALSE;
	}

	//	Ceiling: a fraction of the heap's PHYSICAL size - VkMemoryHeap::size,
	//	a fixed fact about the device - so it cannot itself oscillate with the
	//	driver's own live-budget re-reporting.
	const u64 heap_size = device_local_heap_size;
	//	CMD4 (xrRender_console.cpp) is the authority on the legal range;
	//	re-applied here so a config/CLI path that wrote the cvar directly
	//	cannot ask for a ceiling outside it.
	const float fraction = clampr(r__vk_streaming_budget, 0.10f, 1.00f);
	const u64 physical_target = u64(double(heap_size) * double(fraction));
	if (out_heap_size)
		*out_heap_size = heap_size;
	if (out_budget_fraction)
		*out_budget_fraction = fraction;
	if (out_physical_target)
		*out_physical_target = physical_target;

	//	Reserve: the SAME terms vkResidency.cpp's raw-headroom signal carves out of
	//	the driver's live budget, computed once here so the effective target below
	//	and every caller's raw-headroom read identical numbers. See
	//	VK_StreamingReserve (vkHW.h) for what each term covers.
	//	RenderTargetsVK.Stats/StagingCurrentBytes/StagingPeakBytes are guarded, so
	//	this is safe from a loader thread (HeapPressureSkip) and the render thread
	//	(residency tick).
	//
	//	rt_bytes is kept on the struct for the evidence breakdown ONLY and is NEVER
	//	folded into total_bytes: render targets are vmaCreateImage'd through this
	//	same vma_allocator, so rt_live_bytes is already inside `usage` below
	//	(VmaBudget::usage sums every live allocation the allocator made in the
	//	heap). Subtracting it again as a reserve double-counts those bytes and
	//	squeezes the target below real headroom. Nothing gates render-target
	//	creation on this reserve/target (RTs allocate unconditionally; only the
	//	texture loader and the residency controller consult
	//	out_target/HeapPressureSkip), so such a term would protect nothing and only
	//	cost texture quality.
	VK_StreamingReserve reserve;
	u32 rt_live = 0, rt_retired = 0;
	u64 rt_live_bytes = 0, rt_retired_bytes = 0;
	RenderTargetsVK.Stats(rt_live, rt_live_bytes, rt_retired, rt_retired_bytes);
	reserve.rt_bytes = rt_live_bytes; // diagnostic only, see above - excluded from total_bytes below

	u32 bpp = 0;
	if (VK_NULL_HANDLE != swapchain && r5_vk_swapchain_format_bytes(swapchain_format, bpp))
	{
		const u64 pixels = u64(swapchain_extent.width) * u64(swapchain_extent.height);
		reserve.swapchain_bytes = pixels * u64(bpp) * u64(swapchain_images.size());
		reserve.swapchain_known = true;
	}

	const u64 staging_current = StagingCurrentBytes();
	const u64 staging_peak = StagingPeakBytes();
	if (out_staging_current)
		*out_staging_current = staging_current;
	if (out_staging_peak)
		*out_staging_peak = staging_peak;
	//	staging_growth_bytes is diagnostic only, like rt_bytes: every staging
	//	buffer is VMA_MEMORY_USAGE_AUTO_PREFER_HOST (vkTexture.cpp,
	//	vkBufferUtils.cpp) - system RAM, not part of the device-local heap
	//	this reserve is carved out of - so it is NEVER folded into total_bytes.
	//	Subtracting it shrank the VRAM target by up to the whole-run staging
	//	peak (~280 MB) for memory that never lives there.
	reserve.staging_growth_bytes = (staging_peak > staging_current) ? (staging_peak - staging_current) : 0;
	reserve.safety_margin_bytes = k_streaming_safety_margin_bytes +
		(reserve.swapchain_known ? 0ull : k_streaming_swapchain_unknown_reserve_bytes);
	reserve.total_bytes = // rt_bytes and staging_growth_bytes deliberately excluded - see the comments above
		reserve.swapchain_bytes + reserve.safety_margin_bytes;
	if (out_reserve)
		*out_reserve = reserve;

	//	Default: live budget minus that reserve. This is what the driver is
	//	ACTUALLY willing to hand out right now (e.g. a physical
	//	~16 GB heap reporting a live budget of only ~14.5 GB once other
	//	applications/the desktop compositor hold VRAM), never a
	//	fixed slice of a physical size that may not currently be available.
	//	Bounded above by the ceiling so this default can never chase the
	//	driver's own occasional over-report all the way to 100% of physical
	//	VRAM - never silently consuming the entire WDDM budget.
	const u64 default_target = (raw_budget > reserve.total_bytes) ? (raw_budget - reserve.total_bytes) : 0;
	out_target = _min(default_target, physical_target);
	if (out_raw_budget)
		*out_raw_budget = raw_budget;
	return TRUE;
}

BOOL VK_HW::DeviceLocalBlockStats(u32& out_block_count, u32& out_alloc_count, u64& out_block_bytes, u64& out_alloc_bytes)
{
	out_block_count = 0;
	out_alloc_count = 0;
	out_block_bytes = 0;
	out_alloc_bytes = 0;
	if (VK_NULL_HANDLE == vma_allocator)
		return FALSE;

	VmaTotalStatistics tot{};
	vmaCalculateStatistics(vma_allocator, &tot);
	const VmaStatistics& s = tot.memoryHeap[device_local_heap_index].statistics;
	out_block_count = s.blockCount;
	out_alloc_count = s.allocationCount;
	out_block_bytes = s.blockBytes;
	out_alloc_bytes = s.allocationBytes;
	return TRUE;
}

VK_HW::ResetMemorySnapshot VK_HW::SnapshotResetMemory() const
{
	ResetMemorySnapshot out;

	// Current physical_device's largest DEVICE_LOCAL heap, selected fresh
	// every call - never device_local_heap_index or its non-device-local
	// fallback, so vma_valid never
	// mislabels a non-device-local heap as this snapshot's device-local
	// domain and never carries a stale index across device recreation.
	// Normally the same heap LargestDeviceLocalHeapBudget/DeviceLocalBlockStats
	// select. One vmaGetHeapBudgets sample supplies budget/usage and the
	// block/allocation counts+bytes together.
	if (VK_NULL_HANDLE != vma_allocator && VK_NULL_HANDLE != physical_device)
	{
		VkPhysicalDeviceMemoryProperties props{};
		vkGetPhysicalDeviceMemoryProperties(physical_device, &props);
		u32 heap = u32(-1);
		u64 heap_size = 0;
		for (u32 h = 0; h < props.memoryHeapCount; ++h)
		{
			if ((props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
			    props.memoryHeaps[h].size > heap_size)
			{
				heap_size = props.memoryHeaps[h].size;
				heap = h;
			}
		}
		if (u32(-1) != heap)
		{
			VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
			vmaGetHeapBudgets(vma_allocator, budgets);
			out.vma_valid = TRUE;
			out.vma_heap = heap;
			out.vma_usage = budgets[heap].usage;
			out.vma_budget = budgets[heap].budget;
			out.vma_block_count = budgets[heap].statistics.blockCount;
			out.vma_allocation_count = budgets[heap].statistics.allocationCount;
			out.vma_block_bytes = budgets[heap].statistics.blockBytes;
			out.vma_allocation_bytes = budgets[heap].statistics.allocationBytes;
			out.vma_slack_bytes = (out.vma_block_bytes > out.vma_allocation_bytes)
				? (out.vma_block_bytes - out.vma_allocation_bytes) : 0;
		}
	}

	{
		xrCriticalSectionGuard guard(m_static_buffer_guard);
		out.static_retired_count = u32(m_retired_buffers.size());
		for (const RetiredBuffer& retired_buffer : m_retired_buffers)
		{
			auto it = m_static_buffers.find(retired_buffer.buffer);
			if (it != m_static_buffers.end())
			{
				VmaAllocationInfo info{};
				vmaGetAllocationInfo(vma_allocator, it->second, &info);
				out.static_retired_bytes += info.size;
			}
		}
		out.static_live_count = u32(m_static_buffers.size()) - out.static_retired_count;
		u64 total_bytes = 0;
		for (const auto& kv : m_static_buffers)
		{
			VmaAllocationInfo info{};
			vmaGetAllocationInfo(vma_allocator, kv.second, &info);
			total_bytes += info.size;
		}
		out.static_live_bytes = total_bytes - out.static_retired_bytes;
	}

	// Coverage matches StagingCurrentBytes/StagingPeakBytes: staging not
	// bracketed by NoteStagingAlloc/NoteStagingFree at its call sites is
	// not reflected here.
	{
		xrCriticalSectionGuard guard(m_staging_guard);
		out.staging_current_bytes = m_staging_bytes_current;
		out.staging_peak_bytes = m_staging_bytes_peak;
	}

	return out;
}

u32 VK_HW::HeapPressureSkip()
{
	u64 target = 0, usage = 0, raw_budget = 0, physical_target = 0;
	u64 heap_size = 0, staging_current = 0, staging_peak = 0;
	float budget_fraction = 0.0f;
	VK_StreamingReserve reserve;
	if (!DeviceLocalStreamingBudget(target, usage, &raw_budget, nullptr, &physical_target, &reserve,
	        &heap_size, &budget_fraction, &staging_current, &staging_peak) || 0 == raw_budget)
		return 0;

	//	RAW pressure only, deliberately. This gate stops vmaCreateImage failing
	//	outright and dropping a texture to the 1x1 stand-in; it is emergency-OOM
	//	protection, not the streaming policy. Feeding the lower PHYSICAL TARGET here
	//	would make whichever textures load LAST permanently blurrier (load order
	//	deciding quality); the target belongs to the demand-aware residency
	//	controller (vkResidency.cpp), which can move a texture in both directions
	//	later.
	//
	//	The signal must NOT be a fixed percentage of the raw budget. The
	//	controller's effective target is `raw_budget - reserve`, so a controller
	//	doing its job parks raw usage at (raw_budget - reserve) / raw_budget of the
	//	budget, a high but normal fraction. Fixed 75/87/94% bands over the same raw
	//	budget fire on that correct steady state and latch the gate, loading every
	//	later texture several mips short. This is structural: both calibrations
	//	share a denominator and the controller's target sits above the gate's
	//	thresholds.
	//
	//	So the band is keyed on the RESERVE: still a raw, driver-derived signal,
	//	never the physical ceiling. `raw_free == reserve.total_bytes` means the
	//	controller is exactly on target (normal; skip NOTHING). Only when raw_free
	//	falls BELOW the reserve is something eating the margin that covers the
	//	swapchain, staging growth and safety slack, i.e. genuinely approaching
	//	allocation failure, and the bands measure how much of that margin is gone.
	//	Render-target bytes are NOT part of that margin (see VK_StreamingReserve):
	//	they are already inside `usage`/raw_free. raw_free is used rather than
	//	vkResidency's raw_headroom because that one is floored at zero and cannot
	//	express depth past the target.
	const u64 raw_free = (raw_budget > usage) ? (raw_budget - usage) : 0;
	const u64 reserve_total = reserve.total_bytes;
	const u64 consumed = (reserve_total > raw_free) ? (reserve_total - raw_free) : 0;
	const u32 consumed_percent = reserve_total ? u32((consumed * 100) / reserve_total) : 0;
	//	Logged only, so the raw signal stays visible in the evidence next to
	//	the reserve signal the band now actually uses.
	const u32 raw_percent = u32((usage * 100) / raw_budget);
	const u32 target_percent = target ? u32((usage * 100) / target) : 0;

	//	Latched band with downward hysteresis, in the same reserve-consumed units
	//	the entries are expressed in. The driver re-reports its budget frame to
	//	frame at constant usage, so a bare threshold flaps the load-time skip
	//	mid-level-load and bakes load ORDER into texture quality. Raising the band
	//	is immediate (it is the OOM guard); dropping one requires consumption to
	//	fall k_release_margin points BELOW the threshold that raised it.
	//	TODO: the OOM-guard slack scales with the reserve. The top band (90% of
	//	reserve consumed, skip 4) engages at raw_free <= 10% of the reserve, so a
	//	smaller reserve means less absolute cushion against a burst of concurrent
	//	loader-thread admissions between two HeapPressureSkip calls. Not a proven
	//	regression. Option: raise the top band's entry percent (or add a fifth band)
	//	so the absolute MB trigger of the strongest skip does not shrink with the
	//	reserve.
	static const u32 k_band_entry[] = {0, 25, 50, 75, 90}; // band i is entered at consumed_percent >= entry[i]
	static const u32 k_band_skip[] = {0, 1, 2, 3, 4}; // bounded: controller can recover one-mip transitions
	constexpr LONG k_band_last = LONG(sizeof(k_band_skip) / sizeof(k_band_skip[0])) - 1;
	constexpr u32 k_release_margin = 8;

	//	One latched band shared by every textures_load_tasks worker.
	//	Interlocked, matching this layer's established cross-thread idiom
	//	(vkPipeline.cpp's s_reported_* guards) rather than introducing a
	//	second synchronisation vocabulary. Two loaders racing here can only
	//	move the band one step further or less for one texture, and the
	//	residency controller recovers whatever a single step cost.
	static std::atomic<LONG> s_band{0};
	LONG band = s_band.load(std::memory_order_relaxed);
	if (band < 0) band = 0;
	if (band > k_band_last) band = k_band_last;
	while (band < k_band_last && consumed_percent >= k_band_entry[band + 1])
		++band;
	while (band > 0 && consumed_percent + k_release_margin < k_band_entry[band])
		--band;
	s_band.store(band, std::memory_order_relaxed);
	const u32 skip = k_band_skip[band];

	//	Last REPORTED skip, so a band change is logged once rather than per
	//	DDS load. Interlocked for the same reason the band is: this function
	//	runs on several loader threads at once, so a plain static would be a real
	//	data race. -1 initial: the first call always
	//	logs, including the skip-0 baseline.
	static std::atomic<LONG> s_reported_skip{-1};
	if (LONG(skip) != s_reported_skip.exchange(LONG(skip), std::memory_order_relaxed))
	{
		const ELogSeverity severity = skip ? ELogSeverity::Warning : ELogSeverity::Info;
		const EVkLogVisibility visibility =
			skip ? EVkLogVisibility::MainAndDedicated : EVkLogVisibility::DedicatedOnly;
		VkLog(ELogCategory::Memory, severity, visibility,
		      "VK textures: raw budget %u/%u MB (%u%% used) | reserve %u MB = swapchain %u%s + safety %u (staging-growth %u MB excluded - host memory; rt %u MB excluded - already in usage) "
		      "| raw free %u MB -> reserve consumed %u MB (%u%%) -> load-time top-mip skip %u (band %u/%u) "
		      "| physical ceiling %u MB, effective target %u MB%s (%u%% used) is the residency controller's signal, not this gate's",
		      u32(usage >> 20), u32(raw_budget >> 20), raw_percent,
		      u32(reserve_total >> 20), u32(reserve.swapchain_bytes >> 20),
		      reserve.swapchain_known ? "" : "(n/a)", u32(reserve.safety_margin_bytes >> 20), u32(reserve.staging_growth_bytes >> 20),
		      u32(reserve.rt_bytes >> 20),
		      u32(raw_free >> 20), u32(consumed >> 20), consumed_percent, skip, u32(band), u32(k_band_last),
		      u32(physical_target >> 20), u32(target >> 20),
		      target < physical_target ? " [live-budget-bound]" : " [ceiling-bound]", target_percent);

		//	Budget line, same gate as the "VK textures:" line above (first call + band
		//	transitions, the only gated emission point in this file; with no new texture
		//	loads HeapPressureSkip is not called, so nothing further is emitted, by
		//	design). Every value is already computed above, so this is a second record
		//	naming which of {raw, ceiling, target} bounds current behaviour (see the
		//	DeviceLocalStreamingBudget/HeapPressureSkip contract in vkHW.h:
		//	HeapPressureSkip is gated on the raw budget because a load-time mip decision
		//	cannot be undone, and the raw VmaBudget is what vmaCreateImage placement is
		//	weighed against, an estimate rather than a guarantee; target is a soft
		//	policy signal for vkResidency.cpp only, enforced nowhere).
		const s64 target_headroom_bytes = s64(target) - s64(usage);
		const s32 target_headroom_mb = s32(target_headroom_bytes / (1ll << 20));
		const s32 target_over_mb = (target_headroom_mb < 0) ? -target_headroom_mb : 0;
		//	Reserve-adjusted, matching vkResidency.cpp's AutoPressureSnapshot::
		//	raw_headroom_bytes exactly (same raw_free/reserve_total inputs,
		//	same floor-at-zero) so the two lanes' "raw headroom" never means
		//	two different numbers. Zero here is exactly what consumed_percent
		//	hitting 100% means: the swapchain/staging-growth/safety margin
		//	itself is now being spent, not just raw_free touching zero.
		const u64 raw_headroom = (raw_free > reserve_total) ? (raw_free - reserve_total) : 0;
		const char* bound_by =
			(0 == raw_headroom) ? "raw" : // reserve margin exhausted - vmaCreateImage failure is imminent, target is moot
			(target < physical_target) ? "target" : // live-budget default, not clipped by the fixed ceiling
			"ceiling"; // the r__vk_streaming_budget fraction of physical size clips the target below the live default
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		      "VK vram budget: heap=%u MB | raw=%u/%u MB (%u%%) | raw_headroom=%u MB | budget_fraction=%.2f | "
		      "ceiling=%u MB | target=%u MB (%u%% used) | target_headroom=%d MB | target_exceeded=%s %d MB | "
		      "bound_by=%s | reserve_total=%u MB (swapchain=%u MB%s + safety=%u MB; "
		      "staging_growth=%u MB [peak=%u MB current=%u MB] and rt=%u MB diagnostic-only, excluded from reserve_total) | "
		      "pressure_band=%u/%u | pressure_consumed_percent=%u%%",
		      u32(heap_size >> 20),
		      u32(usage >> 20), u32(raw_budget >> 20), raw_percent,
		      u32(raw_headroom >> 20),
		      double(budget_fraction),
		      u32(physical_target >> 20),
		      u32(target >> 20), target_percent,
		      target_headroom_mb,
		      target_headroom_mb < 0 ? "YES" : "NO", target_over_mb,
		      bound_by,
		      u32(reserve_total >> 20), u32(reserve.swapchain_bytes >> 20), reserve.swapchain_known ? "" : "(n/a)",
		      u32(reserve.safety_margin_bytes >> 20),
		      u32(reserve.staging_growth_bytes >> 20), u32(staging_peak >> 20), u32(staging_current >> 20),
		      u32(reserve.rt_bytes >> 20),
		      u32(band), u32(k_band_last),
		      consumed_percent);
	}
	return skip;
}

void VK_HW::LogMemoryTypes()
{
	//	One dump per level at most; the budget lives in the shared table
	//	(vkLog.h) and resets at level load, so a second-level failure still
	//	reports rather than staying silent for the rest of the process.
	if (!r5_report_once("VK memory types"))
		return;

	VkPhysicalDeviceMemoryProperties props{};
	vkGetPhysicalDeviceMemoryProperties(physical_device, &props);
	for (u32 i = 0; i < props.memoryTypeCount; ++i)
	{
		const VkMemoryPropertyFlags f = props.memoryTypes[i].propertyFlags;
		// Failure-only caller: main-visible so evidence survives without
		// -dxdebug and the modal fatal that follows the allocator refusal.
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			"VK memory type %u: heap %u%s%s%s%s", i, props.memoryTypes[i].heapIndex,
		    (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? " DEVICE_LOCAL" : "",
		    (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? " HOST_VISIBLE" : "",
		    (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? " HOST_COHERENT" : "",
		    (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? " HOST_CACHED" : "");
	}
}

void VK_HW::StaticBufferStats(u32& live, u32& retired, u64& bytes) const
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	retired = u32(m_retired_buffers.size());
	u64 retired_bytes = 0;
	for (const RetiredBuffer& retired_buffer : m_retired_buffers)
	{
		auto it = m_static_buffers.find(retired_buffer.buffer);
		if (it != m_static_buffers.end())
		{
			VmaAllocationInfo info{};
			vmaGetAllocationInfo(vma_allocator, it->second, &info);
			retired_bytes += info.size;
		}
	}
	live = u32(m_static_buffers.size()) - retired;
	bytes = 0;
	for (const auto& kv : m_static_buffers)
	{
		VmaAllocationInfo info{};
		vmaGetAllocationInfo(vma_allocator, kv.second, &info);
		bytes += info.size;
	}
	bytes -= retired_bytes;
}

u64 VK_HW::StaticBufferRetiredBytes() const
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	u64 bytes = 0;
	for (const RetiredBuffer& retired : m_retired_buffers)
	{
		auto it = m_static_buffers.find(retired.buffer);
		if (it != m_static_buffers.end())
		{
			VmaAllocationInfo info{};
			vmaGetAllocationInfo(vma_allocator, it->second, &info);
			bytes += info.size;
		}
	}
	return bytes;
}

void VK_HW::NoteStagingAlloc(u64 bytes)
{
	xrCriticalSectionGuard guard(m_staging_guard);
	m_staging_bytes_current += bytes;
	if (m_staging_bytes_current > m_staging_bytes_peak)
		m_staging_bytes_peak = m_staging_bytes_current;
}

void VK_HW::NoteStagingFree(u64 bytes)
{
	xrCriticalSectionGuard guard(m_staging_guard);
	m_staging_bytes_current -= bytes; // paired 1:1 with NoteStagingAlloc; see call sites
}

u64 VK_HW::StagingPeakBytes() const
{
	xrCriticalSectionGuard guard(m_staging_guard);
	return m_staging_bytes_peak;
}

BOOL VK_HW::FormatSupportsStorageImage(VkFormat format) const
{
	if (VK_NULL_HANDLE == physical_device || VK_FORMAT_UNDEFINED == format)
		return FALSE;
	VkFormatProperties fp{};
	vkGetPhysicalDeviceFormatProperties(physical_device, format, &fp);
	if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
		return FALSE;
	switch (format)
	{
	//	The core storage-image set (Vulkan spec, "Required Format Support"):
	//	usable without shaderStorageImageExtendedFormats.
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SNORM:
	case VK_FORMAT_R8G8B8A8_UINT:
	case VK_FORMAT_R8G8B8A8_SINT:
	case VK_FORMAT_R16G16B16A16_UINT:
	case VK_FORMAT_R16G16B16A16_SINT:
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R32_UINT:
	case VK_FORMAT_R32_SINT:
	case VK_FORMAT_R32_SFLOAT:
	case VK_FORMAT_R32G32_UINT:
	case VK_FORMAT_R32G32_SINT:
	case VK_FORMAT_R32G32_SFLOAT:
	case VK_FORMAT_R32G32B32A32_UINT:
	case VK_FORMAT_R32G32B32A32_SINT:
	case VK_FORMAT_R32G32B32A32_SFLOAT:
		return TRUE;
	default:
		return has_storage_ext_formats;
	}
}

u64 VK_HW::StagingCurrentBytes() const
{
	xrCriticalSectionGuard guard(m_staging_guard);
	return m_staging_bytes_current;
}

void VK_HW::DestroyStaticBuffer(VkBuffer buffer)
{
	//	Retired, not freed: a model can die mid-level and its vertex buffer is
	//	still named by the command buffers of the frames in flight. Same
	//	deferral the texture registry does, against the same timeline.
	if (VK_NULL_HANDLE == buffer)
		return;
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	if (m_static_buffers.find(buffer) == m_static_buffers.end())
		return;
	if (!m_retired_buffer_set.insert(buffer).second)
		return;
	RetiredBuffer r;
	r.buffer = buffer;
	// timeline_next + 1, matching VK_TextureRegistry::Release: timeline_next
	// itself is still the
	// LAST frame's already-submitted value until EndFrame's own submit
	// bumps it; a static buffer freed by a model dying mid-level, mid-frame,
	// needs to survive until THIS frame's own submit completes, not
	// whatever older submission happens to finish next.
	r.timeline_value = FrameLoopVK.timeline_next + 1;
	r.upload_value = upload_timeline_next.load();
	m_retired_buffers.push_back(r);
}

void VK_HW::CollectStaticBuffers(BOOL force)
{
	//	A force collect frees without consulting any timeline, and the pending
	//	upload batch may still name these buffers (its copy targets, stamped
	//	but not yet submitted): submit it and wait it out BEFORE taking the
	//	buffer guard, so this ordering (no upload lock under m_static_buffer_guard)
	//	can never invert. The level-unload sequence calls this first, so it also
	//	drains the batch for the texture/render-target force collects after it.
	if (force)
		DrainUploads();
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	if (m_retired_buffers.empty())
		return;

	u64 completed = 0, upload_completed = 0;
	if (!force)
	{
		vkGetSemaphoreCounterValue(device, FrameLoopVK.timeline, &completed);
		vkGetSemaphoreCounterValue(device, upload_timeline, &upload_completed);
	}

	for (u32 i = 0; i < m_retired_buffers.size();)
	{
		if (force || (m_retired_buffers[i].timeline_value <= completed &&
		              m_retired_buffers[i].upload_value <= upload_completed))
		{
			auto it = m_static_buffers.find(m_retired_buffers[i].buffer);
			if (it != m_static_buffers.end())
			{
				vmaDestroyBuffer(vma_allocator, it->first, it->second);
				m_static_buffers.erase(it);
			}
			m_retired_buffer_set.erase(m_retired_buffers[i].buffer);
			m_retired_buffers[i] = m_retired_buffers.back();
			m_retired_buffers.pop_back();
		}
		else
			++i;
	}
}

void VK_HW::DestroyAllStaticBuffers()
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	m_retired_buffers.clear();
	m_retired_buffer_set.clear();
	for (auto& kv : m_static_buffers)
		vmaDestroyBuffer(vma_allocator, kv.first, kv.second);
	m_static_buffers.clear();
}

void VK_HW::DestroyDevice()
{
	r5_swapchain_backoff_reset();
	hdr10_suppressed = FALSE; // a new device gets a fresh chance at HDR10
	//	One idle wait up front: everything below is destroyed against an idle
	//	device.
	if (VK_NULL_HANDLE != device)
		WsiVK.DeviceWaitIdle(device); // teardown only; never in the frame loop
	//	The staging ring (and asynchronously submitted upload work) must be
	//	retired against an idle device before any of its pool/semaphore/VMA
	//	owners below go away. Unlike VK_FrameLoop::Destroy this DISCARDS the
	//	open upload batch instead of flushing it - see the policy note there.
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
	//	Deferred shader-module destroys: the device is idle, so no pipeline
	//	build can still be reading them.
	FlushRetiredShaderModules(TRUE);
	//	Fallback buffer + views die with the device, ahead of the allocator.
	DestroyDummyBuffer();
	//	Occlusion pool: after the idle wait (no command buffer can still
	//	reference it) and before vkDestroyDevice below. The slot bookkeeping and
	//	result cache die with it - they describe queries of the pool that is
	//	going away.
	if (occq_pool)
	{
		vkDestroyQueryPool(device, occq_pool, nullptr);
		occq_pool = VK_NULL_HANDLE;
	}
	OccqClearBookkeeping();
	GpuPhaseTimerVK.Destroy();
	DestroySwapchain();
	ShutdownBreadcrumbs(); // its marker buffer must go before the allocator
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
	//	Every module died with the device; their handles mean nothing to the next
	//	one. m_module_uid_next deliberately keeps counting.
	{
		xrCriticalSectionGuard guard(m_module_records_guard);
		m_module_records.clear();
	}
	// Residency accelerator capability state, and the function pointer it gates,
	// are only valid for the device that just went away.
	ext_memory_priority = FALSE;
	ext_pageable_device_local_memory = FALSE;
	if (VK_NULL_HANDLE != surface)
	{
		WsiVK.DestroySurfaceKHR(instance, surface, nullptr);
		surface = VK_NULL_HANDLE;
	}
	//	A pending surface-rebuild belongs to the device that just went
	//	away. CreateDevice() always creates its own fresh surface, so a
	//	stale TRUE here would make the next RecreateSwapchain() needlessly
	//	tear down and rebuild that already-good surface.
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

//--------------------------------------------------------------------------------------------------------------
// Occlusion queries. Pool lifecycle is in CreateDevice/DestroyDevice;
// the layout, threading and result-validity rules are documented once, at the
// declarations in vkHW.h. The Begin/End/Cancel primitives are called by the
// occlusion pass in r5_rendertarget.cpp (OccqBegin ~L8089).

void VK_HW::OccqClearBookkeeping()
{
	for (u32 s = 0; s < R5_FRAMES_IN_FLIGHT; ++s)
	{
		occq_used[s] = 0;
		occq_submitted[s] = false;
		occq_epoch[s] = 0;
		occq_harvested[s] = false;
		for (u64& w : occq_invalid[s])
			w = 0;
	}
	occq_result_count = 0;
	occq_harvest_slot = R5_OCCQ_NONE;
	occq_result_epoch = 0;
	for (u32 s = 0; s < R5_FRAMES_IN_FLIGHT; ++s)
	{
		occq_reset_frame[s] = 0;
		occq_reset_cmd[s] = false;
	}
	occq_harvest_info = VK_OccqHarvestInfo{};
}

void VK_HW::OccqResetSlot(VkCommandBuffer cmd, u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT)
		return;
	//	Host bookkeeping and the GPU-side reset move together: from here this
	//	slot's use is a fresh one with no queries issued, not submitted, not
	//	harvested. Done outside any render scope (the caller is BeginFrame,
	//	before the frame target's lazy open); unconditional, so a mid-frame gate change
	//	can never leave a slot with queries that were not reset.
	occq_used[slot] = 0;
	occq_submitted[slot] = false;
	occq_harvested[slot] = false;
	occq_epoch[slot] = FrameLoopVK.timeline_epoch.load(std::memory_order_acquire);
	for (u64& w : occq_invalid[slot])
		w = 0;
	//	Host reset when supported: BeginFrame already waited out the slot's
	//	previous submit and OccqCollectSlot already read its results, so nothing
	//	can still be using or need these queries
	//	(VUID-vkResetQueryPool-firstQuery-02741). Otherwise the GPU command is
	//	recorded.
	const bool host_reset = has_host_query_reset;
	occq_reset_frame[slot] = Device.dwFrame;
	occq_reset_cmd[slot] = !host_reset;
	if (host_reset)
		vkResetQueryPool(device, occq_pool, slot * R5_OCCQ_PER_SLOT, R5_OCCQ_PER_SLOT);
	else
		vkCmdResetQueryPool(cmd, occq_pool, slot * R5_OCCQ_PER_SLOT, R5_OCCQ_PER_SLOT);
}

u32 VK_HW::OccqBegin(VkCommandBuffer cmd)
{
	//	m_frame_valid: between a successful BeginFrame and its EndFrame, the one
	//	window in which frame_index names the slot `cmd` belongs to.
	if (VK_NULL_HANDLE == occq_pool || !FrameLoopVK.m_frame_valid)
		return R5_OCCQ_NONE;
	const u32 slot = FrameLoopVK.frame_index;
	const u32 idx = occq_used[slot];
	if (idx >= R5_OCCQ_PER_SLOT)
		return R5_OCCQ_NONE;
	//	Re-read per query so the cvar toggles live; clamped to 0 when the device
	//	lacks occlusionQueryPrecise (setting the bit then is a VUID violation).
	const VkQueryControlFlags control =
		(r__vk_light_occq_precise && has_occlusion_query_precise) ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
	vkCmdBeginQuery(cmd, occq_pool, slot * R5_OCCQ_PER_SLOT + idx, control);
	occq_used[slot] = idx + 1;
	return idx;
}

void VK_HW::OccqEnd(VkCommandBuffer cmd, u32 idx)
{
	if (VK_NULL_HANDLE == occq_pool || R5_OCCQ_NONE == idx || !FrameLoopVK.m_frame_valid)
		return;
	const u32 slot = FrameLoopVK.frame_index;
	if (idx >= occq_used[slot])
		return; // never begun this use: ending it would be a VUID violation
	vkCmdEndQuery(cmd, occq_pool, slot * R5_OCCQ_PER_SLOT + idx);
}

void VK_HW::OccqCancel(u32 idx)
{
	if (VK_NULL_HANDLE == occq_pool || R5_OCCQ_NONE == idx || !FrameLoopVK.m_frame_valid)
		return;
	const u32 slot = FrameLoopVK.frame_index;
	if (idx >= occq_used[slot])
		return;
	occq_invalid[slot][idx >> 6] |= 1ull << (idx & 63);
}

void VK_HW::OccqNoteSubmitted(u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT)
		return;
	occq_submitted[slot] = true;
}

bool VK_HW::OccqSlotComplete(u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT || !occq_submitted[slot] ||
	    occq_epoch[slot] != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire) || VK_NULL_HANDLE == FrameLoopVK.timeline)
		return false;
	//	The same semaphore BeginFrame waits on, compared against the same
	//	per-slot value (Frame::timeline_value, stored by EndFrame next to
	//	OccqNoteSubmitted). A counter at or past it means that submit - reset,
	//	queries and all - has fully executed.
	u64 completed = 0;
	const VkResult res = vkGetSemaphoreCounterValue(device, FrameLoopVK.timeline, &completed);
	if (VK_ERROR_DEVICE_LOST == res)
		device_lost.fetch_add(1, std::memory_order_relaxed);
	if (VK_SUCCESS != res)
		return false;
	return completed >= FrameLoopVK.frames[slot].timeline_value;
}

void VK_HW::OccqCollectSlot(u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT)
		return;
	//	Idempotent per slot use: BeginFrame can return FALSE after its timeline
	//	wait (acquire OUT_OF_DATE) and be retried for the same slot before any
	//	reset is recorded. The pool range is unchanged and so are the counts, so
	//	the retry keeps the cached entries rather than reading a second time.
	if (occq_harvested[slot] && occq_harvest_slot == slot)
		return;
	occq_harvested[slot] = true;
	occq_harvest_slot = slot;
	occq_result_epoch = FrameLoopVK.timeline_epoch.load(std::memory_order_acquire);
	occq_result_count = 0;
	memset(occq_raw_samples, 0, sizeof(occq_raw_samples));

	const u32 used = occq_used[slot];
	//	The READ use's reset provenance, before OccqResetSlot (later in BeginFrame)
	//	overwrites it for the new use. For the occlusion flip report only.
	occq_harvest_info = VK_OccqHarvestInfo{};
	occq_harvest_info.reset_frame = occq_reset_frame[slot];
	occq_harvest_info.reset_cmd = occq_reset_cmd[slot];
	occq_harvest_info.collect_frame = Device.dwFrame;
	occq_harvest_info.used = used;
	//	Epoch, submitted and the timeline counter all gate the read (see
	//	OccqSlotComplete): an un-submitted use (failed vkEndCommandBuffer) never
	//	executed its reset, so its range still holds the use before it, and an
	//	entry from before a frame-loop Create() describes a restarted timeline.
	if (0 == used || !OccqSlotComplete(slot))
		return;

	//	ONE call for the slot's `used` queries; {samples, availability} pairs.
	//	No WAIT_BIT: a CPU read must never block. VK_NOT_READY is legal (some
	//	query unavailable) and is handled per entry through the availability
	//	word.
	u64 data[R5_OCCQ_PER_SLOT * 2];
	const VkResult res = vkGetQueryPoolResults(
		device, occq_pool, slot * R5_OCCQ_PER_SLOT, used,
		sizeof(u64) * 2 * used, data, sizeof(u64) * 2,
		VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
	if (VK_ERROR_DEVICE_LOST == res)
		device_lost.fetch_add(1, std::memory_order_relaxed);
	const bool usable = (VK_SUCCESS == res || VK_NOT_READY == res); // anything else: all Invalid, fail open
	occq_harvest_info.read = true;
	occq_harvest_info.vk_result = s32(res);

	for (u32 i = 0; i < used; ++i)
	{
		EOccqResult r;
		if (!usable || (occq_invalid[slot][i >> 6] & (1ull << (i & 63))) || 0 == data[i * 2 + 1])
			r = EOccqResult::Invalid;
		else if (0 != data[i * 2])
			r = EOccqResult::Visible;
		else
			r = EOccqResult::Hidden;
		occq_result[i] = r;
		occq_raw_samples[i] = data[i * 2];
	}
	occq_result_count = used;
}

u32 VK_HW::OccqHarvest(u32 slot, EOccqResult* out, u32 n_max) const
{
	if (VK_NULL_HANDLE == occq_pool || nullptr == out || slot != occq_harvest_slot ||
	    occq_result_epoch != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire))
		return 0;
	const u32 n = _min(occq_result_count, n_max);
	for (u32 i = 0; i < n; ++i)
		out[i] = occq_result[i];
	return n;
}

u32 VK_HW::OccqRawSamples(u32 slot, u64* out, u32 n_max) const
{
	if (VK_NULL_HANDLE == occq_pool || nullptr == out || slot != occq_harvest_slot ||
	    occq_result_epoch != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire))
		return 0;
	const u32 n = _min(occq_result_count, n_max);
	for (u32 i = 0; i < n; ++i)
		out[i] = occq_raw_samples[i];
	return n;
}

//--------------------------------------------------------------------------------------------------------------
// VK_FrameLoop

VK_FrameLoop FrameLoopVK;

//	Set-0 fallback arena. First chunk per layout and slot, and the cap
//	for the doubling: a chunk holds max_sets sets of exactly one layout, so its
//	descriptor budget is per-set count x max_sets per type and the only way it
//	runs out is by sets - which is what growth answers.
static constexpr u32 k_set0_first_chunk_sets = 256;
static constexpr u32 k_set0_max_chunk_sets = 4096;

void VK_FrameLoop::DestroySet0Pools()
{
	if (VK_NULL_HANDLE == HWVK.device)
	{
		for (Frame& f : frames)
			f.set0_chunks.clear();
		return;
	}
	for (Frame& f : frames)
	{
		for (Set0Chunk& ch : f.set0_chunks)
			if (VK_NULL_HANDLE != ch.pool)
				vkDestroyDescriptorPool(HWVK.device, ch.pool, nullptr);
		f.set0_chunks.clear();
	}
}

//	Results meaning "this pool cannot give another set": grow once, then fail.
//	Some drivers report an exhausted descriptor pool as OUT_OF_DEVICE_MEMORY
//	instead of OUT_OF_POOL_MEMORY, so it must not be treated as an immediate
//	hard failure. OUT_OF_HOST_MEMORY and everything else stay fatal.
static inline bool r5_set0_pool_exhausted(VkResult res)
{
	return VK_ERROR_OUT_OF_POOL_MEMORY == res || VK_ERROR_FRAGMENTED_POOL == res ||
	       VK_ERROR_OUT_OF_DEVICE_MEMORY == res;
}

VkDescriptorSet VK_FrameLoop::AllocSet0(const VK_Set0Layout& a)
{
	Frame& f = current();

	VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
	ai.descriptorSetCount = 1;
	ai.pSetLayouts = &a.layout;

	//	Out of sets in every chunk of this layout (or none yet): the next one is
	//	twice the largest existing one for this layout.
	u32 next_sets = k_set0_first_chunk_sets;
	bool fatal = false;
	VkResult fatal_result = VK_SUCCESS;
	for (size_t i = f.set0_chunks.size(); i-- > 0;)
	{
		Set0Chunk& ch = f.set0_chunks[i];
		if (ch.layout != a.layout)
			continue;
		u32 grown = ch.max_sets * 2;
		if (grown > k_set0_max_chunk_sets)
			grown = k_set0_max_chunk_sets;
		if (grown > next_sets)
			next_sets = grown;
		if (ch.full)
			continue;
		ai.descriptorPool = ch.pool;
		VkDescriptorSet set = VK_NULL_HANDLE;
		const VkResult res = vkAllocateDescriptorSets(HWVK.device, &ai, &set);
		if (VK_SUCCESS == res)
			return set;
		if (r5_set0_pool_exhausted(res))
		{
			ch.full = true;
			continue;
		}
		fatal = true;
		fatal_result = res;
		break;
	}

	VkDescriptorSet set = VK_NULL_HANDLE;
	if (!fatal)
	{
		VkDescriptorPoolSize sizes[R5_SET0_MAX_DESC_TYPES];
		for (u32 i = 0; i < a.per_set_count; ++i)
		{
			sizes[i].type = a.per_set[i].type;
			sizes[i].descriptorCount = a.per_set[i].descriptorCount * next_sets;
		}
		VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
		pci.maxSets = next_sets;
		pci.poolSizeCount = a.per_set_count;
		pci.pPoolSizes = sizes;
		VkDescriptorPool pool = VK_NULL_HANDLE;
		VkResult res = vkCreateDescriptorPool(HWVK.device, &pci, nullptr, &pool);
		if (VK_SUCCESS == res)
		{
			Set0Chunk ch;
			ch.pool = pool;
			ch.layout = a.layout;
			ch.max_sets = next_sets;
			f.set0_chunks.push_back(ch);
			++set0_pool_creates;
			static std::atomic<u32> s_reported_set0_pool{0};
			if (s_reported_set0_pool.fetch_add(1, std::memory_order_relaxed) + 1 <= 8)
				VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				    "VK set0: allocated-set fallback pool for slot %u, %u sets x %u descriptor types "
				    "(%u pools this run)",
				    frame_index, next_sets, a.per_set_count, set0_pool_creates);

			ai.descriptorPool = pool;
			res = vkAllocateDescriptorSets(HWVK.device, &ai, &set);
			if (VK_SUCCESS == res)
				return set;
			if (r5_set0_pool_exhausted(res))
				f.set0_chunks.back().full = true; // a fresh pool this size cannot hold one set
		}
		fatal_result = res;
	}

	r5_note_hard_failure("VK set0: descriptor set allocation");
	static std::atomic<bool> s_reported_set0_fail{false};
	if (!s_reported_set0_fail.exchange(true, std::memory_order_relaxed))
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK set0: allocated-set fallback failed (VkResult %d) - draws using it are dropped", int(fatal_result));
	return VK_NULL_HANDLE;
}

void VK_FrameLoop::DestroyResources()
{
	m_ready = FALSE;
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	timeline_next = 0;

	DestroySet0Pools();

	if (VK_NULL_HANDLE != HWVK.device)
	{
		for (VkSemaphore s : render_done)
		{
			if (VK_NULL_HANDLE != s)
				vkDestroySemaphore(HWVK.device, s, nullptr);
		}

		for (Frame& f : frames)
		{
			if (VK_NULL_HANDLE != f.acquire)
				vkDestroySemaphore(HWVK.device, f.acquire, nullptr);
			if (VK_NULL_HANDLE != f.pool)
				vkDestroyCommandPool(HWVK.device, f.pool, nullptr);
		}

		if (VK_NULL_HANDLE != timeline)
			vkDestroySemaphore(HWVK.device, timeline, nullptr);
	}

	render_done.clear();
	for (Frame& f : frames)
		f = Frame{};
	timeline = VK_NULL_HANDLE;
}

//	Swapchain-only counterpart of Destroy()+Create() for the case where the
//	swapchain was just replaced by VK_HW::RebuildSwapchainSameShape (same
//	extent/format/image count). Everything NOT tied to the swapchain survives:
//	the timeline semaphore (so timeline_epoch/timeline_next and every
//	timeline-gated retire in the RT/texture/static-buffer collectors stay
//	valid), the per-slot command pools/buffers and each slot's timeline_value.
//	What is tied to the old swapchain and is replaced here: render_done (one
//	binary semaphore per swapchain image, waited by that image's present) and
//	each slot's `acquire` (could be left signalled by a frame that acquired and
//	never reached its submit). Caller has waited device idle, so no queue op
//	still references any of the semaphores destroyed below. On FALSE nothing
//	was replaced and the caller falls back to the full Destroy()+Create().
BOOL VK_FrameLoop::RebuildSwapchainSync()
{
	if (!m_ready || VK_NULL_HANDLE == HWVK.swapchain || HWVK.swapchain_images.empty())
		return FALSE;

	VkSemaphoreCreateInfo bci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	xr_vector<VkSemaphore> new_render_done(HWVK.swapchain_images.size(), VK_NULL_HANDLE);
	VkSemaphore new_acquire[R5_FRAMES_IN_FLIGHT] = {};
	BOOL ok = TRUE;
	for (VkSemaphore& s : new_render_done)
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &s))
		{
			s = VK_NULL_HANDLE;
			ok = FALSE;
			break;
		}
	for (u32 i = 0; ok && i < R5_FRAMES_IN_FLIGHT; ++i)
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &new_acquire[i]))
		{
			new_acquire[i] = VK_NULL_HANDLE;
			ok = FALSE;
		}
	if (!ok)
	{
		for (VkSemaphore s : new_render_done)
			if (VK_NULL_HANDLE != s)
				vkDestroySemaphore(HWVK.device, s, nullptr);
		for (VkSemaphore s : new_acquire)
			if (VK_NULL_HANDLE != s)
				vkDestroySemaphore(HWVK.device, s, nullptr);
		return FALSE;
	}

	for (VkSemaphore s : render_done)
		if (VK_NULL_HANDLE != s)
			vkDestroySemaphore(HWVK.device, s, nullptr);
	render_done.swap(new_render_done);
	for (u32 i = 0; i < R5_FRAMES_IN_FLIGHT; ++i)
	{
		if (VK_NULL_HANDLE != frames[i].acquire)
			vkDestroySemaphore(HWVK.device, frames[i].acquire, nullptr);
		frames[i].acquire = new_acquire[i];
	}
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	m_recreate_pending = FALSE;
	m_recreate_swapchain_only = FALSE;
	return TRUE;
}

BOOL VK_FrameLoop::Create()
{
	m_ready = FALSE;
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	GpuPhaseTimerVK.ClearBookkeeping();

	if (VK_NULL_HANDLE == HWVK.swapchain || HWVK.swapchain_images.empty())
	{
		VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: VK_FrameLoop::Create with no swapchain");
		return FALSE;
	}

	VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
	type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
	type.initialValue = 0;
	VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	sci.pNext = &type;
	VkSemaphore new_timeline = VK_NULL_HANDLE;
	if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &sci, nullptr, &new_timeline))
	{
		VkLog(ELogCategory::Synchronization, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: timeline semaphore creation failed");
		DestroyResources();
		return FALSE;
	}
	timeline = new_timeline;
	timeline_next = 0;
	HWVK.SetObjectName(VK_OBJECT_TYPE_SEMAPHORE, u64(uintptr_t(timeline)), "frame timeline");

	VkSemaphoreCreateInfo bci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	for (Frame& f : frames)
	{
		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.queueFamilyIndex = HWVK.queue_family_graphics;
		VkCommandPool new_pool = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateCommandPool(HWVK.device, &pci, nullptr, &new_pool))
		{
			DestroyResources();
			return FALSE;
		}
		f.pool = new_pool;

		VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandPool = f.pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		VkCommandBuffer new_cmd = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkAllocateCommandBuffers(HWVK.device, &cai, &new_cmd))
		{
			DestroyResources();
			return FALSE;
		}
		f.cmd = new_cmd;

		VkSemaphore new_acquire = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &new_acquire))
		{
			DestroyResources();
			return FALSE;
		}
		f.acquire = new_acquire;
		f.timeline_value = 0;
	}

	render_done.resize(HWVK.swapchain_images.size());
	for (VkSemaphore& s : render_done)
	{
		VkSemaphore new_render_done = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateSemaphore(HWVK.device, &bci, nullptr, &new_render_done))
		{
			DestroyResources();
			return FALSE;
		}
		s = new_render_done;
	}

	frame_index = 0;
	m_recreate_pending = FALSE;
	m_recreate_swapchain_only = FALSE;
	m_ready = TRUE;
	timeline_epoch.fetch_add(1, std::memory_order_release);
	//	Frame index and every timeline value restarted above while the occlusion
	//	pool survives: forget every slot's used/submitted/harvest state so no
	//	entry of the old epoch can be read against the new timeline.
	HWVK.OccqClearBookkeeping();
	return TRUE;
}

//	Upload-batch policy at teardown differs on purpose between the two owners:
//	- VK_FrameLoop::Destroy FLUSHES the open batch (below). It runs for a
//	  swapchain/device recreate as well as shutdown, with the textures and
//	  buffers the batch's copies target still alive and expected to survive, so
//	  those copies must reach the queue before the idle wait or the surviving
//	  resources would keep stale contents.
//	- VK_HW::DestroyStagingRing (vkBufferUtils.cpp, called from DestroyDevice)
//	  DISCARDS it: by then the resources the batch names may already be
//	  destroyed, so submitting would record copies into freed objects, and
//	  nothing can sample a copy after device teardown.
//	Do not unify them: flushing in DestroyStagingRing is a use-after-free,
//	discarding here would drop live uploads.
void VK_FrameLoop::Destroy()
{
	m_recreate_pending = TRUE;
	m_recreate_swapchain_only = FALSE;
	m_ready = FALSE;
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;
	GpuPhaseTimerVK.ClearBookkeeping();
	if (VK_NULL_HANDLE != HWVK.device)
	{
		//	Submit any pending upload batch BEFORE the idle wait so the wait
		//	covers it; afterwards it could still be submitted against resources
		//	the teardown below is about to free.
		HWVK.FlushUploadBatch();
		WsiVK.DeviceWaitIdle(HWVK.device); // teardown only; never in frame loop
	}
	DestroyResources();
}
static void r5_image_barrier(VkCommandBuffer cmd, VkImage image,
                             VkImageLayout from, VkImageLayout to,
                             VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                             VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);

BOOL VK_FrameLoop::BeginFrame(float r, float g, float b, VkImageView offscreen_target)
{
	//	Cleared first, before ANY early return below (m_ready, then
	//	presentation-mode m_recreate_pending) - a caller that reads
	//	m_frame_valid without checking this function's own return value must
	//	never see a stale TRUE left over from whatever the previous call did.
	m_frame_valid = FALSE;
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	m_frame_open_pending = FALSE;
	m_discard_next_open = FALSE;

	//	Frame start: submit the pending upload batch so this frame's
	//	rendering reads textures/buffers whose copies are already on the queue.
	//	Before every early return below, so no batch outlives a frame that
	//	never renders.
	HWVK.FlushUploadBatch();
	//	Deferred shader-module destroys may be due (cheap atomic when none).
	HWVK.FlushRetiredShaderModules();

	//	m_recreate_pending records damage to THIS slot's acquire semaphore and/
	//	or the swapchain's own presentability - both WSI-only concerns an
	//	offscreen call never touches (no acquire, no present). Gated on
	//	presentation mode alone: a suppressed frame still records/submits
	//	while the flag waits for the next PRESENTING frame's recreate-and-
	//	retry (CRenderDeviceRenderR5::Begin, r5_stubs.cpp) - see this flag's
	//	own comment (vkHW.h) for what it actually protects. NEVER cleared
	//	here in either mode; only Create()'s own full success does that.
	const BOOL offscreen = (VK_NULL_HANDLE != offscreen_target);
	if (!m_ready)
		return FALSE;
	//	Live rs_v_sync: the present mode is baked into the swapchain at
	//	CreateSwapchain, so a console toggle is applied by arming the same
	//	recreate the OUT_OF_DATE paths use - the caller's bracket rebuilds the
	//	swapchain (re-reading rs_v_sync) and retries this frame. Only on a
	//	PRESENTING frame: an offscreen frame has no swapchain to rebuild.
	if (!offscreen && !m_recreate_pending &&
	    s_swapchain_vsync_requested_at_create != !!psDeviceFlags.test(rsVSync))
	{
		ArmRecreate(TRUE);
		VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			"VK: rs_v_sync now %s (swapchain was presenting %s), rebuilding swapchain",
			psDeviceFlags.test(rsVSync) ? "on" : "off", r5_present_mode_name(s_swapchain_present_mode_at_create));
	}
	if (!offscreen && m_recreate_pending)
		return FALSE;
	Frame& f = current();
	//	Time the wait. With vsync off and no per-frame texture work, a frame
	//	pinned near a round frame rate is either waiting on the GPU or on the
	//	driver paging VRAM back in, and both land here rather than in any
	//	CPU-side counter. Splitting the two is the whole point: R5 never resets
	//	the engine's stat timers, so the R_RENDER figure on screen cannot
	//	answer it.
	//	The edge timers (wait, acquire, submit, present) are -dxdebug telemetry:
	//	eight QPC reads a frame that an ordinary run has no consumer for. The
	//	edge_* fields read 0 when the gate is off.
	const bool frame_timing = RenderDebug::Enabled();
	CTimer wait_timer;
	if (frame_timing)
		wait_timer.Start();

	if (f.timeline_value)
	{
		VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
		wi.semaphoreCount = 1;
		wi.pSemaphores = &timeline;
		wi.pValues = &f.timeline_value;
		//	VK_TIMEOUT is a legal return even at UINT64_MAX - the spec permits
		//	an implementation-defined internal wait granularity/overflow, not
		//	just genuine non-completion - so it is retried with the SAME
		//	request rather than treated as a failure: the slot's previous
		//	submission is neither proven complete NOR proven lost, and only
		//	completion makes vkResetCommandPool below safe.
		VkResult wait_res;
		do
		{
			wait_res = vkWaitSemaphores(HWVK.device, &wi, UINT64_MAX);
		} while (VK_TIMEOUT == wait_res);
		if (VK_SUCCESS != wait_res)
		{
			//	Every OTHER result here is unrecoverable: the slot's previous
			//	submission is not proven complete, vkResetCommandPool below
			//	would race whatever the GPU is still reading/writing through
			//	it, and no safe way exists to treat the slot as idle/reusable
			//	without that proof.
			if (VK_ERROR_DEVICE_LOST == wait_res)
				HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
			r5_wsi_fatal("vkWaitSemaphores (frame slot wait)", wait_res); // does not return
			return FALSE; // unreachable safety net
		}
	}

	if (frame_timing)
	{
		//	Ticks rather than ms so the conversion happens once per report instead
		//	of once per frame.
		edge_wait = wait_timer.GetElapsed_ticks();
	}
	else
		edge_wait = 0;

	//	This slot's previous submit (if any) is now known complete - the one
	//	point a query written two frames of this slot's use ago is guaranteed
	//	available. Occlusion queries: read this slot's previous use into the
	//	result cache now, while its pool range is still intact. The reset for
	//	the NEW use is a GPU command recorded further down and executed only
	//	after this frame's submit, so the host read here always precedes it;
	//	OccqResetSlot below clears the bookkeeping the read depends on.
	HWVK.OccqCollectSlot(frame_index);

	//	Acquire on its own. On a full presentation queue this is where the
	//	driver blocks instead of in the timeline wait above, and the two are
	//	routinely confused - a mailbox/FIFO swapchain with no free image parks
	//	HERE while gpu_wait reads zero. Skipped entirely in offscreen mode:
	//	there is no swapchain image to hand back, and image_index is left at
	//	whatever the last PRESENTING frame set it to - stale, and never read
	//	this frame (ActiveColorView()/ActiveColorImage() below read
	//	offscreen_target instead).
	s_acquire_suboptimal = false;
	if (!offscreen)
	{
		const u64 t_acquire = frame_timing ? CPU::QPC() : 0;
		VkResult res;
		do
		{
			res = WsiVK.AcquireNextImageKHR(HWVK.device, HWVK.swapchain, UINT64_MAX,
				f.acquire, VK_NULL_HANDLE, &image_index);
		} while (VK_TIMEOUT == res || VK_NOT_READY == res);
		edge_acquire = frame_timing ? CPU::QPC() - t_acquire : 0;
		if (VK_ERROR_OUT_OF_DATE_KHR == res)
			return FALSE;
		if (r5_wsi_classify("vkAcquireNextImageKHR", res))
		{
			//	r5_wsi_classify already logged/counted this VkResult.
			//	SURFACE_LOST_KHR also needs THIS frame slot's own
			//	m_recreate_pending set, so the next BeginFrame bails instead
			//	of reusing f.acquire against the (about to be rebuilt)
			//	surface.
			if (VK_ERROR_SURFACE_LOST_KHR == res)
				ArmRecreate(FALSE);
			return FALSE;
		}
		if (VK_SUCCESS != res && VK_SUBOPTIMAL_KHR != res)
		{
			//	Any remaining VkResult (e.g.
			//	VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT, which this
			//	backend never requests) - no recovery path recognized,
			//	terminate rather than return FALSE into the caller's
			//	unconditional bracket retry.
			r5_wsi_fatal("vkAcquireNextImageKHR", res); // does not return
			return FALSE; // unreachable safety net
		}
		//	SUBOPTIMAL at acquire still handed over an image AND signalled
		//	f.acquire, so this frame must run to completion (returning FALSE
		//	here would strand a signalled binary semaphore); the rebuild is
		//	requested by EndFrame once the frame has presented.
		s_acquire_suboptimal = (VK_SUBOPTIMAL_KHR == res);
	}
	else
	{
		edge_acquire = 0;
	}

	const VkResult reset_res = vkResetCommandPool(HWVK.device, f.pool, 0);
	if (VK_SUCCESS != reset_res)
		r5_wsi_fatal("vkResetCommandPool", reset_res);
	//	Same proof as the command pool above: the slot's previous submit is
	//	complete (timeline wait), so the Set-0 fallback sets its draws bound are
	//	no longer in use and the pools can recycle them all.
	for (Set0Chunk& ch : f.set0_chunks)
	{
		vkResetDescriptorPool(HWVK.device, ch.pool, 0);
		ch.full = false;
	}
	VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	const VkResult begin_res = vkBeginCommandBuffer(f.cmd, &bi);
	if (VK_SUCCESS != begin_res)
		r5_wsi_fatal("vkBeginCommandBuffer", begin_res);
	++record_serial;
	m_active_view = offscreen ? offscreen_target : HWVK.swapchain_views[image_index];
	m_offscreen_active = offscreen;
	m_frame_valid = TRUE;

	// First command after vkBeginCommandBuffer, before anything else
	// records - a query must be reset before it is written again, and this is
	// the one point every query this slot could have written last time it was
	// used is guaranteed both complete (waited above) and already read
	// (OccqCollectSlot above).
	//	Occlusion range reset: outside any render scope, unconditional.
	HWVK.OccqResetSlot(f.cmd, frame_index);
	//	-vkdebug only: read this slot's GPU phase stamps and start the new frame's.
	GpuPhaseTimerVK.BeginFrame(f.cmd, frame_index);
	//	-gpu_breadcrumbs only: rewind this slot's marker ring (its previous
	//	submit completed above) and stamp the frame start.
	HWVK.BreadcrumbResetSlot(frame_index);
	HWVK.Breadcrumb(f.cmd, "frame begin");

	// Video textures decoded during the previous frame get copied in here,
	// before any scope opens: a buffer-to-image copy inside a rendering scope
	// is invalid, and this is the one point in the frame with a live command
	// buffer and no scope.
	TexturesVK.FlushVideoUploads(f.cmd);

	// The frame target's rendering scope is opened LAZILY (see vkHW.h
	// "Lazy frame-target open"): anything that needs it goes through
	// VK_RenderScope so a later u_setrt can end it and open its own - two
	// owners calling vkCmdBeginRendering would nest, which is invalid.
	if (!offscreen)
	{
		// srcStageMask must be COLOR_ATTACHMENT_OUTPUT, not TOP_OF_PIPE: the
		// submit below waits on f.acquire at COLOR_ATTACHMENT_OUTPUT, and
		// TOP_OF_PIPE forms no execution dependency with that wait, so the
		// barrier can reorder ahead of the presentation engine's read - a
		// WRITE_AFTER_READ hazard. oldLayout is UNDEFINED so there is
		// nothing to make available; the execution dependency alone is
		// sufficient (srcAccessMask stays 0).
		r5_image_barrier(f.cmd, HWVK.swapchain_images[image_index],
		                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
		                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	}
	//	SetFrameTarget's own Transition() call handles the offscreen target's
	//	entry barrier (its resting layout is SHADER_READ_ONLY_OPTIMAL, or
	//	whatever the last frame that used it left it at - never UNDEFINED
	//	past its first creation) - unlike the swapchain, it is a registered
	//	VK_RenderTargets record, so the generic incoming-transition path
	//	already used for a G-buffer target applies to it too, and no manual
	//	barrier belongs here.
	//	The clear travels with the pending state (a deferred frame-target
	//	open takes it as its load op).
	m_pending_clear[0] = r;
	m_pending_clear[1] = g;
	m_pending_clear[2] = b;
	m_discard_next_open = FALSE;
	m_frame_open_pending = TRUE;
	return TRUE;
}

BOOL VK_FrameLoop::OpenPendingFrameScope()
{
	//	m_active_view, not m_frame_valid: EndFrame clears m_frame_valid first and
	//	still needs this for a frame nothing opened.
	if (!m_frame_open_pending || VK_NULL_HANDLE == m_active_view)
		return FALSE;
	//	Consume before the open: SetFrameTarget itself asks
	//	TakePendingFrameClear for this view and must not take it a second time.
	m_frame_open_pending = FALSE;
	const float r = m_pending_clear[0], g = m_pending_clear[1], b = m_pending_clear[2];
	RenderScopeVK.SetFrameTarget(current().cmd, m_active_view, RenderTargetsVK.ExtentOf(m_active_view), r, g, b, TRUE);
	return TRUE;
}

static void r5_image_barrier(VkCommandBuffer cmd, VkImage image,
                             VkImageLayout from, VkImageLayout to,
                             VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                             VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);
}

BOOL VK_FrameLoop::EndFrame()
{
	if (!m_frame_valid)
		return FALSE; // BeginFrame failed: nothing recorded, image_index stale
	m_frame_valid = FALSE;

	Frame& f = current();

	RenderScopeVK.End(f.cmd);
	//	A frame target nothing ever opened (no draw, no set_RT_present) still owes
	//	its clear: open it with the clear load op and close it again so the image
	//	holds defined contents before PRESENT_SRC (and the offscreen target is
	//	left in the layout the next frame expects).
	if (OpenPendingFrameScope())
		RenderScopeVK.End(f.cmd);
	m_discard_next_open = FALSE;

	//	The PRESENT_SRC transition and vkQueuePresentKHR are WSI-only:
	//	an offscreen frame never acquired an image, so there is nothing to hand
	//	back to the compositor. Everything else below - GPU frame-end
	//	timestamp, ring flush, vkEndCommandBuffer, the timeline signal -
	//	runs identically in both modes.
	if (!m_offscreen_active)
	{
		VkImage image = HWVK.swapchain_images[image_index];
		r5_image_barrier(f.cmd, image,
		                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		                 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		                 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0);
	}

	GpuPhaseTimerVK.EndFrame();

	// Host-visibility flush for whatever this frame wrote into the constant
	// ring - a CPU-side cache op, so any point before the submit below is
	// fine; no-op on the coherent heaps every desktop GPU lands on.
	ConstantRingVK.Flush();
	IndirectRingVK.Flush();
	const VkResult end_res = vkEndCommandBuffer(f.cmd);
	if (VK_SUCCESS != end_res)
	{
		//	vkEndCommandBuffer can return OUT_OF_HOST_MEMORY/
		//	OUT_OF_DEVICE_MEMORY as well as a generic recording-state
		//	failure; DEVICE_LOST is checked defensively too, matching this
		//	file's other WSI call sites. Any of those three means the
		//	device itself is in trouble, not just this command buffer -
		//	recreating the swapchain (the bracket the existing
		//	recreate-pending branch below drives into) cannot fix that,
		//	so it is terminated here first rather than blindly folded
		//	into that same recreate.
		if (VK_ERROR_DEVICE_LOST == end_res)
			HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
		if (VK_ERROR_OUT_OF_HOST_MEMORY == end_res || VK_ERROR_OUT_OF_DEVICE_MEMORY == end_res ||
		    VK_ERROR_DEVICE_LOST == end_res)
			r5_wsi_fatal("vkEndCommandBuffer", end_res); // does not return

		//	Log once: a broken command buffer here means every subsequent
		//	frame hits the same failure, and this runs once per frame.
		static bool once = false;
		if (!once)
		{
			once = true;
			VkLog(ELogCategory::Presentation, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK: vkEndCommandBuffer failed at EndFrame (%d) - submit/present skipped this frame", end_res);
		}
		//	Presentation mode only: this is the only place the
		//	COLOR_ATTACHMENT->PRESENT_SRC barrier for `image` gets recorded,
		//	and the buffer holding it just failed to close - nothing can
		//	legally present `image` now, and f.acquire is left signaled with
		//	nothing ever going to wait on it (the wait normally lives in the
		//	vkQueueSubmit2 below, which this skips). Set the flag the next
		//	presenting BeginFrame checks first (vkHW.h) so recovery runs
		//	through the SAME destroy/recreate path OUT_OF_DATE already uses.
		//	An offscreen frame never acquired anything and never recorded
		//	that barrier, so it has nothing WSI-shaped to strand - the flag
		//	would only force an unrelated future presenting frame through a
		//	swapchain rebuild it does not need.
		if (!m_offscreen_active)
			ArmRecreate(FALSE);
		//	Belt-and-braces alongside ActiveColorView/ActiveColorImage's own
		//	m_frame_valid guard (already FALSE above): a failed frame is
		//	fully outside the valid window, not just via that flag.
		m_active_view = VK_NULL_HANDLE;
		m_offscreen_active = FALSE;
		return FALSE;
	}

	// value is only committed after a successful submit: a failed submit never
	// signals, so recording it would deadlock this slot's next BeginFrame wait
	const u64 submit_value = timeline_next + 1;

	VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	wait.semaphore = f.acquire;
	wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	VkSemaphoreSubmitInfo signal[2]{};
	signal[0] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	signal[1] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	signal[1].semaphore = timeline;
	signal[1].value = submit_value;
	signal[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
	cbi.commandBuffer = f.cmd;
	VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
	si.commandBufferInfoCount = 1;
	si.pCommandBufferInfos = &cbi;
	//	Offscreen: timeline-only, no acquire to wait on and no render_done to
	//	signal - there is no WSI handoff this submit needs to participate in.
	if (!m_offscreen_active)
	{
		//	render_done only hands the swapchain image to the presentation engine. Its sole
		//	writers are colour-attachment output and transfer (clear/blit/copy): the image has
		//	no STORAGE usage (k_swapchain_image_usage), so no shader can write it. The
		//	PRESENT_SRC barrier above ends in COLOR_ATTACHMENT_OUTPUT so the layout transition
		//	sits inside this signal's first scope. The timeline value below stays at
		//	ALL_COMMANDS: it gates reuse of everything the frame recorded.
		signal[0].semaphore = render_done[image_index];
		signal[0].stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		si.waitSemaphoreInfoCount = 1;
		si.pWaitSemaphoreInfos = &wait;
		si.signalSemaphoreInfoCount = 2;
		si.pSignalSemaphoreInfos = signal;
	}
	else
	{
		si.waitSemaphoreInfoCount = 0;
		si.signalSemaphoreInfoCount = 1;
		si.pSignalSemaphoreInfos = &signal[1];
	}
	VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
	if (!m_offscreen_active)
	{
		pi.waitSemaphoreCount = 1;
		pi.pWaitSemaphores = &render_done[image_index];
		pi.swapchainCount = 1;
		pi.pSwapchains = &HWVK.swapchain;
		pi.pImageIndices = &image_index;
	}

	VkResult res;
	{
		//	Submit and present are queue operations, and loader threads are
		//	uploading through the same queue while the loading screen draws.
		//	Scoped so the lock is released before the frame bookkeeping below.
		VK_QueueGuard queue_guard(HWVK.queue_guard);

		//	Frame end: every upload batch that can hold a copy a draw recorded
		//	into this frame reads is on the queue BEFORE the frame's own submit.
		//	Inside the queue lock so no loader submit can interleave
		//	between this flush and the frame submit; queue_guard -> upload batch
		//	guard is the allowed lock direction (vkHW.h).
		HWVK.FlushUploadBatch();

		//	Submit and present timed separately, not as one "end of frame"
		//	number: they fail differently. A costly submit is command-buffer
		//	size or a driver validating state; a costly present is the
		//	compositor or a full swapchain, and shaving draw calls moves only
		//	the first. The queue lock is inside both spans on purpose - if a
		//	loader thread holds it, that IS this frame's cost.
		const bool edge_timing = RenderDebug::Enabled();
		const u64 t_submit = edge_timing ? CPU::QPC() : 0;
		res = vkQueueSubmit2(HWVK.queue_graphics, 1, &si, VK_NULL_HANDLE);
		edge_submit = edge_timing ? CPU::QPC() - t_submit : 0;
		if (VK_SUCCESS != res)
		{
			//	WSI, call-specific: vkQueueSubmit2 can legally return only
			//	OUT_OF_HOST_MEMORY, OUT_OF_DEVICE_MEMORY or DEVICE_LOST (it
			//	is not a presentation call, so OUT_OF_DATE_KHR/
			//	SURFACE_LOST_KHR are not spec-legal results from this call
			//	and are not classified here). Every one of those leaves
			//	f.acquire signaled with nothing to wait on it and no
			//	recovery path (see r5_wsi_fatal) - terminate rather than
			//	return FALSE into a next BeginFrame that reuses it.
			if (VK_ERROR_DEVICE_LOST == res)
				HWVK.device_lost.fetch_add(1, std::memory_order_relaxed);
			r5_wsi_fatal("vkQueueSubmit2", res); // does not return
			return FALSE; // unreachable safety net
		}
		timeline_next = submit_value;
		f.timeline_value = submit_value;
		//	Only here, after vkQueueSubmit2 succeeded: a use that failed at
		//	vkEndCommandBuffer returned above and never executes its reset or
		//	queries, so it must never be harvested.
		HWVK.OccqNoteSubmitted(frame_index);
		GpuPhaseTimerVK.NoteSubmitted(frame_index);

		if (!m_offscreen_active)
		{
			const u64 t_present = edge_timing ? CPU::QPC() : 0;
			Device.SetStreamlineMarker(sl::PCLMarker::ePresentStart);
			res = WsiVK.QueuePresentKHR(HWVK.queue_graphics, &pi);
			Device.SetStreamlineMarker(sl::PCLMarker::ePresentEnd);
			edge_present = edge_timing ? CPU::QPC() - t_present : 0;
		}
		else
		{
			edge_present = 0;
			res = VK_SUCCESS;
		}
	}
	//	Every branch below only classifies/logs and arms recovery flags: the
	//	submit above already succeeded and signalled the timeline, so this
	//	frame's GPU work is real and complete on schedule regardless of what
	//	presentation does with it. This function's return means "submitted",
	//	not "presented" - its one real caller (r5_stubs.cpp's End()) reads it
	//	as exactly that ("nothing on screen" vs "nothing submitted") - so none of these branches may return FALSE;
	//	they all fall through to the same slot/timeline advance every
	//	successful submit gets.
	if (!m_offscreen_active)
	{
		if (VK_ERROR_OUT_OF_DATE_KHR == res)
		{
			//	Must not be treated like VK_SUCCESS/VK_SUBOPTIMAL_KHR below
			//	(silently presenting into a swapchain Vulkan itself says no longer
			//	matches the surface). Mirror acquire's own
			//	OUT_OF_DATE handling (BeginFrame above): flag the next
			//	BeginFrame to bail into RecreateSwapchainBracket, whose
			//	existing swapchain-only rebuild is the correct, already-proven
			//	recovery for this VkResult - the surface itself is still
			//	fine, so surface_recreate_pending stays untouched.
			ArmRecreate(FALSE);
			VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
				"VK: vkQueuePresentKHR reported OUT_OF_DATE_KHR, swapchain recreate pending");
		}
		else if (r5_wsi_classify("vkQueuePresentKHR", res))
		{
			//	r5_wsi_classify already logged/counted this VkResult, and
			//	DEVICE_LOST/OOM already terminated the process inside it - only
			//	SURFACE_LOST_KHR reaches here still running. It also needs the
			//	ordinary recreate flag set (so Begin() still routes into
			//	RecreateSwapchainBracket) alongside the surface-specific flag
			//	it already set (RecreateSwapchain(), r5_stubs.cpp, checks that
			//	one before rebuilding the swapchain via VK_HW::RecreateSurface).
			if (VK_ERROR_SURFACE_LOST_KHR == res)
				ArmRecreate(FALSE);
		}
		else if (VK_SUCCESS != res && VK_SUBOPTIMAL_KHR != res)
		{
			//	Any remaining VkResult this call can report but the two
			//	branches above do not name (e.g.
			//	VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT, which this
			//	backend never requests) - render_done[image_index] is left
			//	signaled with nothing waiting on it and there is no recovery
			//	path for a result this backend does not recognize, so
			//	terminate rather than continue into an unsafe next BeginFrame.
			r5_wsi_fatal("vkQueuePresentKHR", res); // does not return
		}
		else if (VK_SUBOPTIMAL_KHR == res || s_acquire_suboptimal)
		{
			//	The frame presented (or will); the swapchain just no longer
			//	matches the surface. Arm the ordinary recreate so the next
			//	BeginFrame bails into RecreateSwapchainBracket, throttled by
			//	r5_suboptimal_rebuild_due so a swapchain that stays
			//	suboptimal after a rebuild cannot rebuild every frame.
			//	Armed swapchain-only: RecreateSwapchainBracket tries the in-place
			//	swapchain rebuild first and still runs the full bracket whenever
			//	the new swapchain's shape differs.
			if (r5_suboptimal_rebuild_due(VK_SUBOPTIMAL_KHR == res ? "present" : "acquire"))
				ArmRecreate(TRUE);
		}
		else if (VK_SUCCESS == res)
			r5_suboptimal_clean_present();
	}
	s_acquire_suboptimal = false;

	frame_index = (frame_index + 1) % R5_FRAMES_IN_FLIGHT;
	//	Outside BeginFrame/EndFrame's validity window from here on - see
	//	m_active_view's own comment (vkHW.h). The next BeginFrame overwrites
	//	both unconditionally before either is read again; cleared here too so
	//	a bug that read them between frames would find an obvious sentinel
	//	rather than one frame's stale content.
	m_active_view = VK_NULL_HANDLE;
	m_offscreen_active = FALSE;
	return TRUE;
}
//	Out-of-line because the offscreen case resolves through RenderTargetsVK
//	(vkRenderTarget.h), which vkHW.h cannot include without a circular
//	dependency (vkRenderTarget.h itself includes vkHW.h). Presentation mode
//	answers from the same swapchain_images array BeginFrame's acquire wrote
//	image_index against; VK_RenderTargets::ImageOf() has no swapchain-view
//	fallback the way FormatOf()/ExtentOf() do (nothing else needs one), so
//	the two modes read from genuinely different backing stores here.
VkImage VK_FrameLoop::ActiveColorImage()
{
	//	Guarded on m_frame_valid, not just m_active_view != VK_NULL_HANDLE -
	//	see ActiveColorView's own comment (vkHW.h) for why the latter alone
	//	is not sufficient after a failed EndFrame.
	if (!m_frame_valid || VK_NULL_HANDLE == m_active_view)
		return VK_NULL_HANDLE;
	if (m_offscreen_active)
		return RenderTargetsVK.ImageOf(m_active_view);
	//	Bounds-checked rather than trusted: image_index is only meaningful
	//	against the swapchain array BeginFrame's acquire wrote it against,
	//	and a caller reading this after a recreate swapped that array out
	//	from under a stale index must get VK_NULL_HANDLE, not an
	//	out-of-range read.
	return (image_index < HWVK.swapchain_images.size()) ? HWVK.swapchain_images[image_index] : VK_NULL_HANDLE;
}

BOOL VK_HW::test_hw()
{
	//	First Vulkan call of the process (CEngineAPI::CreateRendererList): the
	//	loader must be probed here, before any delay-loaded vk* thunk runs.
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
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: probe vkCreateInstance failed (%d) - no usable Vulkan driver/loader, R5 unavailable", int(create_res));
		return FALSE;
	}

	u32 count = 0;
	vkEnumeratePhysicalDevices(probe, &count, nullptr);
	xr_vector<VkPhysicalDevice> devices(count);
	if (count)
		vkEnumeratePhysicalDevices(probe, &count, devices.data());
	if (0 == count)
		VkLog(ELogCategory::Device, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			"VK: probe found no Vulkan physical devices - R5 unavailable");

	//	Same verdict the real selection applies, minus the window-surface
	//	check (there is no window yet): a software renderer only counts when
	//	-vkdevice names a device, so this cannot green-light a machine the
	//	device selection would then reject.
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
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				"VK: probe: GPU [%u] [vendor:%04X] %s (Vulkan %u.%u.%u) rejected - %s",
				i, props.vendorID, props.deviceName,
				VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion), why);
	}

	vkDestroyInstance(probe, nullptr);
	return suitable;
}
