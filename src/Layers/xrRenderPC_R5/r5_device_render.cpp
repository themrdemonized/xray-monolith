// r5_device_render.cpp - CRenderDeviceRenderR5: the Vulkan device render the
// engine drives (device create/destroy/reset, the swapchain recreate bracket,
// frame Begin/End and their census), the window/display-mode handling it owns
// and the one CResourceManager (r5_resources()).

#include "stdafx.h"
#include "r5_stubs.h"
#include "r5_stubs_internal.h"
#include "../../Include/xrRender/UISequenceVideoItem.h"
#include "../../Include/xrRender/UIShader.h"
#include "../../Include/xrRender/StatGraphRender.h"
#include "../../Include/xrRender/ConsoleRender.h"
#include "../../Include/xrRender/RenderDeviceRender.h"
#include "../../Include/xrRender/ApplicationRender.h"
#include "../../Include/xrRender/WallMarkArray.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../../Include/xrRender/StatsRender.h"
#include "../../Include/xrRender/LensFlareRender.h"
#include "../../Include/xrRender/ThunderboltRender.h"
#include "../../Include/xrRender/ThunderboltDescRender.h"
#include "../../Include/xrRender/RainRender.h"
#include "../../Include/xrRender/ImGuiRender.h"
#include "../../Include/xrRender/EnvironmentRender.h"
#include "../../Include/xrRender/FontRender.h"
#include "../../Include/xrRender/particles_systems_library_interface.hpp"
#include "../../xrEngine/XR_IOConsole.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "r5_create_shader.h"
#include "r5_corpus_shader.h"
#include "r5_rendertarget.h"
#include "r5_upscaler.h"
#include "r5_latency.h"
#include "r5_hdr10_screenshot.h" // r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra - HDR10 screenshots
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe quality/scale clamps
#include "r5_bus_buffers.h"
#include "r5_bus_readback.h"
#include "r5_bus_textures.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_bus_passes.h"
#include "r5_bus_lifecycle.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderVK/vkStreamline.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkVertexLayout.h"
#include "../xrRenderVK/vkConstantRing.h"
#include "../xrRenderVK/vkIndirectRing.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkPipeline.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_tasks_resume/_stop_and_wait
#include "../xrRenderVK/vkResidency.h" // r5_vk_residency_resume/_stop_and_wait/_tick
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRender/FVF.h"
// DEV: the one CResourceManager accessor the shared layer reaches through, so
// the standard-binder attach below consults the SAME per-renderer setup list
// CBlender_Compile::SetMapping walks.
#include "../xrRender/dxRenderDeviceRender.h"
#include "r5_debug_render.h"
#include "r5_output_grade.h"
#include "../xrRender/xrRender_console.h"
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"

//////////////////////////////////////////////////////////////////////////
// window properties: ports dx10HW::updateWindowProps (dx10HW.cpp)
// into the R5 device render so the game window is positioned, styled, and
// shown. Without this the HWND sits hidden, the swapchain surface has no
// pixels, and the engine either loops in Sleep(1) (b_is_Active==FALSE) or
// retries OUT_OF_DATE recreates forever.

extern u32 g_screenmode;
extern void GetMonitorResolution(u32& horizontal, u32& vertical);
extern void GetMonitorPosition(int& x, int& y);

//	TRUE when fullscreen switched the display mode away from the desktop's;
//	the switch must be undone when leaving fullscreen and at device teardown
//	or the desktop stays at the game resolution.
static bool g_display_mode_changed = false;

//	TRUE between an Alt-Tab deactivate that put the desktop mode back and the
//	reactivate that owes the fullscreen mode again (see
//	CRenderDeviceRenderR5::OnAppDeactivate).
static bool g_display_mode_suspended = false;

static void r5_restore_display_mode()
{
	if (!g_display_mode_changed)
		return;
	g_display_mode_changed = false;
	ChangeDisplaySettings(nullptr, 0);
}

//	Puts the display in the mode g_screenmode asks for: the requested
//	resolution/refresh for fullscreen, the desktop's own mode otherwise.
static void r5_sync_display_mode()
{
	g_display_mode_suspended = false;
	//	Fullscreen is a real display-mode switch, matching what DXGI's exclusive
	//	fullscreen does for R4; without it "fullscreen 800x600" is only a
	//	native-res borderless. GetMonitorResolution reads live monitor info, so
	//	the sizing below picks the new mode up unmodified.
	//	ponytail: primary display only - ChangeDisplaySettingsEx with the
	//	startup monitor's device name if multi-monitor fullscreen matters.
	if (g_screenmode == 2 && psCurrentVidMode[0] && psCurrentVidMode[1])
	{
		DEVMODEA dm{};
		dm.dmSize = sizeof(dm);
		dm.dmPelsWidth = psCurrentVidMode[0];
		dm.dmPelsHeight = psCurrentVidMode[1];
		dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;

		//	Same policy as dx10HW::selectRefresh (dx10HW.cpp): rs_refresh_60hz
		//	or -60hz pins 60 Hz; otherwise the highest enumerated rate above
		//	60 Hz for this resolution wins. R4 feeds the chosen rate into
		//	DXGI's ResizeTarget; R5 has no DXGI mode-desc, so it rides the
		//	same ChangeDisplaySettingsA call that already picks the
		//	resolution, via dmDisplayFrequency.
		u32 requested_hz = 60;
		if (!psDeviceFlags.is(rsRefresh60hz) && !Core.ParamsData.test(ECoreParams::_60hz))
		{
			DEVMODEA probe{};
			probe.dmSize = sizeof(probe);
			for (int i = 0; EnumDisplaySettingsA(nullptr, i, &probe); ++i)
			{
				if (probe.dmPelsWidth == psCurrentVidMode[0] && probe.dmPelsHeight == psCurrentVidMode[1] &&
				    probe.dmDisplayFrequency > requested_hz)
					requested_hz = probe.dmDisplayFrequency;
			}
		}
		dm.dmDisplayFrequency = requested_hz;
		dm.dmFields |= DM_DISPLAYFREQUENCY;

		LONG mode_result = ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN);
		//	A driver can reject the exact resolution+frequency pair
		//	while accepting the resolution alone (DISP_CHANGE_BADMODE) -
		//	retry once without the frequency field rather than leaving the
		//	whole fullscreen switch rejected over an Hz this mode does not
		//	support at this resolution. Only on BADMODE: any other rejection
		//	(e.g. the resolution itself) would fail the retry identically.
		bool retried_without_frequency = false;
		if (DISP_CHANGE_BADMODE == mode_result)
		{
			DEVMODEA dm_retry = dm;
			dm_retry.dmFields &= ~DM_DISPLAYFREQUENCY;
			dm_retry.dmDisplayFrequency = 0;
			mode_result = ChangeDisplaySettingsA(&dm_retry, CDS_FULLSCREEN);
			retried_without_frequency = true;
		}
		const BOOL mode_ok = (DISP_CHANGE_SUCCESSFUL == mode_result);
		if (mode_ok)
			g_display_mode_changed = true;

		//	Requested-vs-actual record for both outcomes: on success this is
		//	the confirmation the operator compares against the monitor's real
		//	mode; on rejection the desktop's unchanged mode still answers "what
		//	is it running at now". n/a, not a false 0, when the query itself
		//	fails.
		DEVMODEA actual{};
		actual.dmSize = sizeof(actual);
		const BOOL got_actual = EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &actual);
		string64 actual_hz;
		if (got_actual && actual.dmDisplayFrequency > 1)
			xr_sprintf(actual_hz, sizeof(actual_hz), "%u Hz", u32(actual.dmDisplayFrequency));
		else
			xr_sprintf(actual_hz, sizeof(actual_hz), "n/a");
		string64 actual_res;
		if (got_actual && actual.dmPelsWidth && actual.dmPelsHeight)
			xr_sprintf(actual_res, sizeof(actual_res), "%ux%u", u32(actual.dmPelsWidth), u32(actual.dmPelsHeight));
		else
			xr_sprintf(actual_res, sizeof(actual_res), "n/a");

		if (mode_ok)
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK: fullscreen requested %ux%u@%uHz%s, resulting %s@%s",
			    psCurrentVidMode[0], psCurrentVidMode[1], requested_hz,
			    retried_without_frequency ? " (retried without a fixed rate)" : "", actual_res, actual_hz);
		else
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK: fullscreen display mode %ux%u@%uHz rejected (%ld)%s, staying at desktop resolution %s@%s",
			    psCurrentVidMode[0], psCurrentVidMode[1], requested_hz, mode_result,
			    retried_without_frequency ? " even after retrying without a fixed rate" : "", actual_res, actual_hz);
	}
	else
		r5_restore_display_mode();
}

static void UpdateWindowProperties(HWND hWnd)
{
	r5_sync_display_mode();

	u32 dwWindowStyle = 0;
	if (g_screenmode == 1) // borderless
		dwWindowStyle = WS_POPUP;
	else if (g_screenmode == 0) // windowed
	{
		//	Neither a sizing border nor a maximize box. R4 never resizes the device with its window: the DXGI backbuffer keeps
		//	the mode's size and is stretched into whatever the client becomes, and the engine lays out for that fixed size
		//	until a vid_restart. The VK swapchain is pinned to the client, so a dragged or maximized window would resize the
		//	swapchain and every screen-sized target under an engine (UI, cursor clip, camera) that was never told, and a
		//	window dragged tiny would size targets to nothing. A fixed window cannot get there.
		dwWindowStyle = WS_BORDER | (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX));
		if (!Core.ParamsData.test(ECoreParams::no_dialog_header))
			dwWindowStyle |= WS_DLGFRAME | WS_SYSMENU | WS_MINIMIZEBOX;
	}
	else // fullscreen
		dwWindowStyle = WS_POPUP | WS_VISIBLE;

	SetWindowLongPtr(hWnd, GWL_STYLE, dwWindowStyle);

	u32 monW, monH;
	GetMonitorResolution(monW, monH);
	int monX, monY;
	GetMonitorPosition(monX, monY);

	if (psCurrentVidMode[0] == 0 || psCurrentVidMode[1] == 0)
		GetMonitorResolution(psCurrentVidMode[0], psCurrentVidMode[1]);

	LONG res_w = (g_screenmode == 0) ? psCurrentVidMode[0] : monW;
	LONG res_h = (g_screenmode == 0) ? psCurrentVidMode[1] : monH;

	//	Signed: a windowed mode larger than the monitor centres at a negative origin; unsigned monW - res_w wraps to a
	//	huge positive one and the window lands off screen.
	const LONG mon_w = LONG(monW), mon_h = LONG(monH);
	RECT rc;
	SetRect(&rc, (mon_w - res_w) / 2, (mon_h - res_h) / 2,
	        (mon_w + res_w) / 2, (mon_h + res_h) / 2);

	//	Windowed only: grow the rect so the CLIENT area equals the requested
	//	mode. R4/DX10 skips this and gets away with it because DXGI stretches
	//	its exact-size backbuffer into the smaller client; the VK swapchain is
	//	pinned to the client (caps.currentExtent), so without the adjust a
	//	requested 800x600 renders at 784x561 - borders and title bar eaten out
	//	of the image. The outer window ends up slightly larger than DX11's; the
	//	rendered pixels are the mode exactly.
	if (g_screenmode == 0)
		AdjustWindowRectEx(&rc, dwWindowStyle, FALSE, 0);

	SetWindowPos(hWnd, HWND_NOTOPMOST,
	             monX + rc.left, monY + rc.top,
	             rc.right - rc.left, rc.bottom - rc.top,
	             SWP_SHOWWINDOW | SWP_NOCOPYBITS | SWP_DRAWFRAME);

	ShowWindow(hWnd, SW_SHOW);
	SetForegroundWindow(hWnd);
	ShowCursor(FALSE);

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: window positioned, rect=(%d,%d %dx%d) mode=%d",
	    monX + rc.left, monY + rc.top,
	    rc.right - rc.left, rc.bottom - rc.top,
	    g_screenmode);
}

//	BORDERLESS RENDER-SCALE. The swapchain extent is pinned to the window client area (VK_HW::CreateSwapchain takes
//	caps.currentExtent, and Win32 reports min == max == current), and a borderless window is always monitor-sized, so a
//	sub-native vid_mode CANNOT shrink the swapchain the way DXGI shrinks R4's backbuffer. Parity comes from the other end: the
//	ENGINE stays at the vid_mode and the stretch falls out of existing paths:
//	  - every render target sizes off Device.dwWidth (CRenderTarget::Create),
//	  - the UI lays out off Device.dwWidth (ui_core::OnDeviceReset) and maps its pixel-space TL vertices to NDC through
//	    screen_res, also Device.dwWidth (the cl_screen_res binder feeding stub_notransform_t.vs),
//	  - the viewport comes from the ATTACHMENT, not Device (vkDraw.cpp's CBackend::Render), so the swapchain scope is
//	    monitor-sized.
//	A vid_mode-space image therefore covers the whole monitor, exactly DXGI's stretch, for the scene (phase_combine_final's
//	fullscreen triangle samples a vid_mode rt_scene) and the UI drawn on top. The scissor, authored in Device pixels, is the one
//	place that must know the difference (see vkDraw.cpp's CBackend::Render).
//	Only STRICTLY SMALLER qualifies: equal is the native case, and larger would be render-then-downscale, which DXGI does not
//	do either.
static bool r5_render_scale(u32 w, u32 h)
{
	const VkExtent2D& ext = HWVK.swapchain_extent;
	return 1 == g_screenmode && w && h && ext.width && ext.height &&
		w <= ext.width && h <= ext.height && (w < ext.width || h < ext.height);
}

//////////////////////////////////////////////////////////////////////////
// device render: the one real implementation. Drives vkHW + VK_FrameLoop,
// so an engine-driven frame is a validated clear until the pipeline exists.

// The one CResourceManager R5 owns. A global rather than a member because the
// shared layer reaches it through the DEV macro (dxRenderDeviceRender.h), not
// through the device-render object.
static CResourceManager* g_ResourcesR5 = nullptr;
CResourceManager* r5_resources() { return g_ResourcesR5; }

//	CGammaControl state, defined in r5_rendertarget_ssfx.cpp next to the g_FinalPS
//	tail that reads it every frame - the same bare cross-TU extern idiom this
//	file already uses for g_screenmode/ps_r_screenshot_token/r2_sun_static
//	above, no header needed for a file-pair this small.
extern float g_r5_display_gamma;
extern float g_r5_display_brightness;
extern float g_r5_display_contrast;
extern Fvector g_r5_display_balance;

// Reset phases: entry/drained/initial_idle/retired/recreated/resumed.
// Each boundary emits one correlated record to the available log sinks.
enum class ER5ResetPhase
{
	Entry,
	InitialIdle,
	Drained,
	Retired,
	Recreated,
	Resumed,
};

// RecreateSwapchain() has not run yet for Entry/InitialIdle/Drained/Retired -
// Pending there, never a guessed Success, so a reader can never mistake "not
// attempted yet" for "attempted and passed".
enum class ER5ResetOutcome { Pending, Success, Failure };

static LPCSTR r5_reset_phase_name(ER5ResetPhase phase)
{
	switch (phase)
	{
	case ER5ResetPhase::Entry:       return "entry";
	case ER5ResetPhase::InitialIdle: return "initial_idle";
	case ER5ResetPhase::Drained:     return "drained";
	case ER5ResetPhase::Retired:     return "retired";
	case ER5ResetPhase::Recreated:   return "recreated";
	case ER5ResetPhase::Resumed:     return "resumed";
	default:                         return "?";
	}
}

static LPCSTR r5_reset_outcome_name(ER5ResetOutcome outcome)
{
	switch (outcome)
	{
	case ER5ResetOutcome::Pending: return "pending";
	case ER5ResetOutcome::Success: return "success";
	case ER5ResetOutcome::Failure: return "failure";
	default:                       return "?";
	}
}

// Formats a value that is only meaningful when `valid` holds as "n/a"
// rather than a false 0/VK_SUCCESS - matching this file's existing
// client_extent/swapchain_extent n/a convention (Reset(), below).
static void r5_reset_format_vkresult(char* out, size_t cap, bool valid, VkResult r)
{
	if (valid)
		xr_sprintf(out, cap, "%d", int(r));
	else
		xr_sprintf(out, cap, "n/a");
}

static void r5_reset_format_u64(char* out, size_t cap, bool valid, u64 v)
{
	if (valid)
		xr_sprintf(out, cap, "%llu", (unsigned long long)v);
	else
		xr_sprintf(out, cap, "n/a");
}

static void r5_reset_format_u32(char* out, size_t cap, bool valid, u32 v)
{
	if (valid)
		xr_sprintf(out, cap, "%u", v);
	else
		xr_sprintf(out, cap, "n/a");
}

// One sequential pass over every owner this episode reports on. Each Snapshot*/telemetry call
// (VK_RenderTargets::SnapshotMemory, VK_TextureRegistry::SnapshotMemory, VK_HW::SnapshotResetMemory,
// r5_vk_residency_telemetry) takes and releases its OWN owner lock - no two owner locks are held at once, so this is not one
// atomic cross-owner instant: a worker can mutate live/retired/residency state between two reads.
// rt.retire_min/retire_max are Retired::timeline_value KEYS (the timeline value a retiree becomes safe to free at), never
// byte sizes. tex byte fields are RecordBytes() estimates and tex.candidate_* is a SUBSET of tex.live_*, never additive.
// hw.staging_* covers only NoteStagingAlloc/NoteStagingFree-tracked transient buffers; persistent video staging stays
// untracked.
struct R5_ResetEpisodeSample
{
	VK_RenderTargets::MemorySnapshot rt;
	VK_TextureRegistry::MemorySnapshot tex;
	VK_HW::ResetMemorySnapshot hw;
	VK_ResidencyTelemetry residency;
	u32 ram_payload_count = 0;
	u64 ram_payload_bytes = 0;
	VkSemaphore timeline_handle = VK_NULL_HANDLE;
	u64 timeline_next = 0;
	u64 timeline_completed = 0;
	// Placeholder until timeline_query_ran is true - not a real driver
	// result, and never formatted unless that flag confirms the query ran.
	VkResult timeline_query_result = VkResult(0x7FFFFFFF);
	bool timeline_query_ran = false;
};

static R5_ResetEpisodeSample r5_reset_episode_sample()
{
	R5_ResetEpisodeSample s;
	s.rt = RenderTargetsVK.SnapshotMemory();
	s.tex = TexturesVK.SnapshotMemory();
	s.hw = HWVK.SnapshotResetMemory();
	r5_ram_payload_snapshot(s.ram_payload_count, s.ram_payload_bytes);
	r5_vk_residency_telemetry(s.residency);

	// FrameLoop identity, not VK_HW's own: RecreateSwapchain() (below)
	// destroys and recreates VK_FrameLoop (and its timeline semaphore)
	// around a successful swapchain rebuild, so this handle can legitimately
	// change between the retired and recreated phases of the SAME episode -
	// that is the "changed timeline domain" this field exists to show, not
	// a stale read.
	s.timeline_handle = FrameLoopVK.timeline;
	s.timeline_next = FrameLoopVK.timeline_next;
	if (HWVK.device && FrameLoopVK.timeline)
	{
		s.timeline_query_ran = true;
		s.timeline_query_result =
		    vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &s.timeline_completed);
	}
	return s;
}

// Single emit site for all six phases - see CRenderDeviceRenderR5::
// RecreateSwapchainBracket (below) for the call sites and the phase-boundary
// contract each one honours. elapsed_ms is since Entry; phase_ms is the
// boundary-to-boundary interval since the PREVIOUS phase of this same
// episode - it INCLUDES that previous emit's own sample/format/log cost,
// not code time alone. sample_ms is the extra cost of
// r5_reset_episode_sample() just below THIS emit, reported separately so
// the two are never conflated.
static void r5_reset_episode_emit(ER5ResetPhase phase, u32 ordinal, u64 entry_tick, u64& io_last_phase_tick,
    ER5ResetOutcome recreate_outcome, bool did_wait_idle, VkResult wait_idle_result,
    u32 requested_w, u32 requested_h)
{
	const u64 phase_tick = CPU::QPC();
	const double to_ms = CPU::qpc_freq ? 1000.0 / double(CPU::qpc_freq) : 0.0;
	const double elapsed_ms = double(phase_tick - entry_tick) * to_ms;
	const double phase_ms = double(phase_tick - io_last_phase_tick) * to_ms;
	io_last_phase_tick = phase_tick;

	const u64 sample_t0 = CPU::QPC();
	const R5_ResetEpisodeSample s = r5_reset_episode_sample();
	const double sample_ms = double(CPU::QPC() - sample_t0) * to_ms;

	string16 wait_idle_str;
	r5_reset_format_vkresult(wait_idle_str, sizeof(wait_idle_str), did_wait_idle, wait_idle_result);
	string32 timeline_completed_str;
	r5_reset_format_u64(timeline_completed_str, sizeof(timeline_completed_str),
	    s.timeline_query_ran && VK_SUCCESS == s.timeline_query_result, s.timeline_completed);
	string16 timeline_query_result_str;
	r5_reset_format_vkresult(timeline_query_result_str, sizeof(timeline_query_result_str),
	    s.timeline_query_ran, s.timeline_query_result);
	string32 retire_min_str, retire_max_str;
	r5_reset_format_u64(retire_min_str, sizeof(retire_min_str), s.rt.retired_count != 0, s.rt.retire_min);
	r5_reset_format_u64(retire_max_str, sizeof(retire_max_str), s.rt.retired_count != 0, s.rt.retire_max);

	// vma_valid FALSE means no allocator/device/device-local heap was
	// available for this snapshot - the vma_* fields below are unmeasured
	// zero defaults then, never a real reading, so they print n/a rather
	// than a false 0. vmaGetHeapBudgets is one call but its block/
	// allocation/usage/budget counters are independently-updated VMA
	// internals, not one atomic tuple either - sample=sequential_nonatomic
	// below applies inside this single owner's snapshot too, not only
	// across RT/tex/HW/residency.
	string16 vma_heap_str, vma_block_count_str, vma_alloc_count_str;
	string32 vma_block_bytes_str, vma_alloc_bytes_str, vma_slack_bytes_str, vma_usage_str, vma_budget_str;
	r5_reset_format_u32(vma_heap_str, sizeof(vma_heap_str), !!s.hw.vma_valid, s.hw.vma_heap);
	r5_reset_format_u32(vma_block_count_str, sizeof(vma_block_count_str), !!s.hw.vma_valid, s.hw.vma_block_count);
	r5_reset_format_u32(vma_alloc_count_str, sizeof(vma_alloc_count_str), !!s.hw.vma_valid, s.hw.vma_allocation_count);
	r5_reset_format_u64(vma_block_bytes_str, sizeof(vma_block_bytes_str), !!s.hw.vma_valid, s.hw.vma_block_bytes);
	r5_reset_format_u64(vma_alloc_bytes_str, sizeof(vma_alloc_bytes_str), !!s.hw.vma_valid, s.hw.vma_allocation_bytes);
	r5_reset_format_u64(vma_slack_bytes_str, sizeof(vma_slack_bytes_str), !!s.hw.vma_valid, s.hw.vma_slack_bytes);
	r5_reset_format_u64(vma_usage_str, sizeof(vma_usage_str), !!s.hw.vma_valid, s.hw.vma_usage);
	r5_reset_format_u64(vma_budget_str, sizeof(vma_budget_str), !!s.hw.vma_valid, s.hw.vma_budget);

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK reset memory: ord=%u phase=%s outcome=%s | elapsed_ms=%.3f phase_ms=%.3f sample_ms=%.3f "
	    "(sample=sequential_nonatomic memory_totals=nonadditive) | "
	    "req %ux%u engine %ux%u swapchain %ux%u images=%u | "
	    "wait_idle_vkresult=%s | "
	    "timeline handle=%p valid=%s next=%llu completed=%s query_vkresult=%s | "
	    "rt live=%u/%lluB retired=%u/%lluB retire_ts_min=%s retire_ts_max=%s (timeline keys, not bytes) | "
	    "tex live=%u/%lluB retired=%u/%lluB candidate=%u/%lluB (candidate subset of live, RecordBytes estimate) | "
	    "vma valid=%s heap=%s blocks=%s/%sB allocs=%s/%sB slack=%sB usage=%sB budget=%sB | "
	    "hw_static live=%u/%lluB retired=%u/%lluB | "
		"staging(tracked only, persistent video staging excluded) cur=%lluB peak=%lluB | "
		"ram_ready cpu=%u/%lluB (awaiting upload, not GPU/upload staging) | "
		"residency workers=%u/%lluB completions=%u/%lluB pending_textures=%u",
	    ordinal, r5_reset_phase_name(phase), r5_reset_outcome_name(recreate_outcome),
	    elapsed_ms, phase_ms, sample_ms,
	    requested_w, requested_h, Device.dwWidth, Device.dwHeight,
	    HWVK.swapchain_extent.width, HWVK.swapchain_extent.height, u32(HWVK.swapchain_images.size()),
	    wait_idle_str,
	    (void*)s.timeline_handle, (VK_NULL_HANDLE != s.timeline_handle) ? "yes" : "no",
	    (unsigned long long)s.timeline_next, timeline_completed_str, timeline_query_result_str,
	    s.rt.live_count, (unsigned long long)s.rt.live_bytes, s.rt.retired_count,
	    (unsigned long long)s.rt.retired_bytes, retire_min_str, retire_max_str,
	    s.tex.live_count, (unsigned long long)s.tex.live_bytes, s.tex.retired_count,
	    (unsigned long long)s.tex.retired_bytes, s.tex.candidate_count, (unsigned long long)s.tex.candidate_bytes,
	    s.hw.vma_valid ? "yes" : "no", vma_heap_str, vma_block_count_str,
	    vma_block_bytes_str, vma_alloc_count_str,
	    vma_alloc_bytes_str, vma_slack_bytes_str,
	    vma_usage_str, vma_budget_str,
	    s.hw.static_live_count, (unsigned long long)s.hw.static_live_bytes, s.hw.static_retired_count,
	    (unsigned long long)s.hw.static_retired_bytes,
	    (unsigned long long)s.hw.staging_current_bytes, (unsigned long long)s.hw.staging_peak_bytes,
		s.ram_payload_count, (unsigned long long)s.ram_payload_bytes,
	    s.residency.worker_count, (unsigned long long)s.residency.worker_bytes,
	    s.residency.completion_count, (unsigned long long)s.residency.completion_bytes,
	    s.residency.pending_worker_textures);
}

// r5_loader.cpp: forgets the per-model pipeline warm memo (see its definition).
void r5_model_warm_reset_seen();

std::atomic<DWORD> g_r5_engine_thread_id{0};

//	pureAppActivate/pureAppDeactivate: the display-mode fullscreen is a plain
//	ChangeDisplaySettings(CDS_FULLSCREEN) switch with no DXGI exclusive-mode
//	machinery behind it, so nothing hands the desktop back when the player
//	Alt-Tabs away. The engine fires these on every WM_ACTIVATE edge
//	(CRenderDevice::OnWM_Activate); only this R5 device render listens, so the
//	DirectX renderers (which get this from DXGI) are untouched.
class CRenderDeviceRenderR5 : public IRenderDeviceRender, public pureAppActivate, public pureAppDeactivate
{
	HWND m_hwnd = nullptr;

public:
	~CRenderDeviceRenderR5()
	{
		// DestroyHW removes these too; this covers a device that is destroyed without it.
		Device.seqAppActivate.Remove(this);
		Device.seqAppDeactivate.Remove(this);
	}

private:
	// EstablishFrame()'s retry gate for a failed RecreateSwapchainBracket on a surface
	// that has pixels: without it a refused or failed recreate repeats the whole
	// idle-wait / pipeline-purge / target-rebuild cycle every frame. First retry
	// after 250 ms, doubling to 2 s; cleared by any successful recreate.
	// m_recreate_had_pixels tells EstablishFrame() whether the last bracket call got past
	// the minimized check (a minimized window is never gated).
	bool m_recreate_had_pixels = false;
	u32 m_recreate_backoff_ms = 0;
	u64 m_recreate_retry_at = 0;
	void RecreateGateClear()
	{
		m_recreate_backoff_ms = 0;
		m_recreate_retry_at = 0;
	}
	void RecreateGateArm()
	{
		m_recreate_backoff_ms = m_recreate_backoff_ms ? (m_recreate_backoff_ms * 2 > 2000 ? 2000 : m_recreate_backoff_ms * 2) : 250;
		m_recreate_retry_at = CPU::QPC() + u64(m_recreate_backoff_ms) * CPU::qpc_freq / 1000;
	}

	// FALSE = surface has no pixels right now (minimized) or the recreate
	// failed. Either way there is no frame loop and Begin/End must no-op:
	// building one on a dead swapchain acquires on VK_NULL_HANDLE.
	BOOL RecreateSwapchain(u32 w, u32 h)
	{
		FrameLoopVK.Destroy();
		//	WSI: VK_ERROR_SURFACE_LOST_KHR (vkHW.cpp EndFrame) sets this alongside m_recreate_pending. CreateSwapchain below
		//	rebuilds against the existing `surface` handle only, so a genuinely lost surface needs this extra step first or the
		//	rebuild just re-fails. Ordinary resize/minimize/OUT_OF_DATE recreates never set it. It stays set across ANY failure below
		//	(the contract m_recreate_pending uses), so a failed RecreateSurface/CreateSwapchain/Create retries the surface rebuild next
		//	attempt instead of rebuilding against a dead surface handle.
		if (HWVK.surface_recreate_pending && !HWVK.RecreateSurface(m_hwnd))
			return FALSE;
		if (!HWVK.CreateSwapchain(w, h))
			return FALSE;
		if (!FrameLoopVK.Create())
			return FALSE;
		HWVK.surface_recreate_pending = FALSE;
		return TRUE;
	}

	// One bracket for a Reset() resolution change and a mid-frame swapchain out-of-date recovery alike: the swapchain and
	// every screen-sized target it drives resize together, or a live drag-resize (which only reaches EstablishFrame()'s recovery, never
	// Reset()) leaves the G-buffer at the old extent while the swapchain is at the new one.
	//
	// Minimized (or not yet shown) is checked FIRST, with nothing beyond a Win32 query: the surface then reports a zero extent no
	// vkCreateSwapchainKHR call turns into pixels, so a long minimization costs one cheap preflight per retry instead of a full
	// admission-stop/reset_begin/reset_end cycle every frame.
	//
	// A surface the swapchain request cannot use is declined here with nothing touched: the old swapchain, frame loop and Target
	// stay live and keep working, and no recreate is left pending on the frame loop's behalf.
	//
	// Past the preflight the bracket always runs stop->...->resume to completion, success or failure: reset_begin/reset_end and
	// the admission stop/resume are matched pairs, so a failed recreate still leaves Target intact (rebuilt at its prior extent,
	// never null) and admission open.
	//
	// allow_swapchain_only (EstablishFrame()'s retry, from VK_FrameLoop::m_recreate_swapchain_only: a live rs_v_sync toggle or
	// VK_SUBOPTIMAL_KHR) first tries replacing ONLY the swapchain, its views and the frame loop's per-image sync objects, skipping
	// render-target teardown/rebuild, PipelineManagerVK invalidation and the timeline rebuild. That is sound only while everything
	// those steps protect is unchanged, so it is accepted only if the new swapchain has the same extent, image format, colour
	// space and image count (usage is a CreateSwapchain constant) and the window mode did not change; otherwise the full bracket
	// below runs. Reset() never asks for it.
	BOOL RecreateSwapchainBracket(u32& w, u32& h, bool allow_swapchain_only = false)
	{
		m_recreate_had_pixels = false;
		if (IsIconic(m_hwnd))
			return FALSE;
		RECT rc;
		if (!GetClientRect(m_hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
			return FALSE;
		m_recreate_had_pixels = true;

		// A surface that cannot back the swapchain would make CreateSwapchain
		// refuse only after the teardown below has destroyed the live chain,
		// Target and frame loop. Decline up front with nothing touched; the
		// caller's retry gate keeps this from running every frame.
		static bool s_unsupported_logged = false;
		if (!HWVK.SwapchainRequestSupported(!s_unsupported_logged))
		{
			s_unsupported_logged = true;
			return FALSE;
		}
		s_unsupported_logged = false;

		// One reset episode per call that reaches here - the two early
		// returns above are the "not a started reset" preflight and stay
		// silent, unchanged. r5_reset_episode_emit runs exactly six times
		// below, success or failure alike, all on episode_ordinal/
		// episode_entry_tick/episode_last_phase_tick declared here.
		static u32 s_reset_episode_ordinal = 0;
		const u32 episode_ordinal = s_reset_episode_ordinal++;
		const u32 requested_w = w, requested_h = h;
		const u64 episode_entry_tick = CPU::QPC();
		u64 episode_last_phase_tick = episode_entry_tick;
		r5_reset_episode_emit(ER5ResetPhase::Entry, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, false, VkResult(0x7FFFFFFF), requested_w, requested_h);

		// Workers can submit while draining; wait for device idle only afterward.
		bool did_wait_idle = false;
		VkResult wait_idle_result = VkResult(0x7FFFFFFF);

		r5_texture_tasks_stop_and_wait();
		r5_vk_residency_stop_and_wait();
		r5_reset_episode_emit(ER5ResetPhase::Drained, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result, requested_w, requested_h);

		// Teardown-shaped, so the OnDeviceDestroy idle-wait rule applies:
		// the destroy below tears down every frame-in-flight slot's command
		// buffer and sync objects, not just the one slot EstablishFrame()'s own
		// BeginFrame call just waited out.
		if (HWVK.device)
		{
			// Workers are stopped (above), so no new upload batch can open:
			// submit and complete any open one before the idle wait, or it
			// could be submitted later against what the teardown destroys.
			HWVK.DrainUploads();
			wait_idle_result = WsiVK.DeviceWaitIdle(HWVK.device);
			did_wait_idle = true;
		}
		r5_reset_episode_emit(ER5ResetPhase::InitialIdle, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result, requested_w, requested_h);

		// Swapchain-only fast path (see this function's header comment). Only
		// the swapchain handles change: RT/ZB/texture contents, every
		// vkState*-keyed pipeline (attachment format unchanged), static
		// buffers and the timeline (hence timeline_epoch and every
		// timeline-gated retire) are untouched, so none of the Collect*/
		// PipelineManagerVK/reset_begin steps below apply. RCache and the
		// render scope still hold the OLD swapchain views by identity, so both
		// are cleared exactly as the full path does. Device idle + stopped
		// workers (above) satisfy CreateSwapchain's immediate retire of the
		// old swapchain and views.
		if (allow_swapchain_only && did_wait_idle && VK_SUCCESS == wait_idle_result)
		{
			RCache.Invalidate();
			RenderScopeVK.Invalidate();
			if (HWVK.RebuildSwapchainSameShape(w, h) && FrameLoopVK.RebuildSwapchainSync())
			{
				VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				    "VK: swapchain rebuilt in place (%ux%u, %u images, format %d), render targets and pipelines kept, "
				    "%.3f ms",
				    HWVK.swapchain_extent.width, HWVK.swapchain_extent.height, u32(HWVK.swapchain_images.size()),
				    int(HWVK.swapchain_format),
				    CPU::qpc_freq ? double(CPU::QPC() - episode_entry_tick) * 1000.0 / double(CPU::qpc_freq) : 0.0);
				r5_reset_episode_emit(ER5ResetPhase::Retired, episode_ordinal, episode_entry_tick,
				    episode_last_phase_tick, ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result,
				    requested_w, requested_h);
				r5_reset_episode_emit(ER5ResetPhase::Recreated, episode_ordinal, episode_entry_tick,
				    episode_last_phase_tick, ER5ResetOutcome::Success, did_wait_idle, wait_idle_result,
				    requested_w, requested_h);
				r5_texture_tasks_resume();
				r5_vk_residency_resume();
				r5_reset_episode_emit(ER5ResetPhase::Resumed, episode_ordinal, episode_entry_tick,
				    episode_last_phase_tick, ER5ResetOutcome::Success, did_wait_idle, wait_idle_result,
				    requested_w, requested_h);
				RecreateGateClear();
				return TRUE;
			}
			VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK: in-place swapchain rebuild not applicable (shape/window mode changed or create failed), "
			    "running the full reset bracket");
		}

		//	Shader bus texture aliases hold surfaces that are about to be
		//	destroyed or replaced (render targets are not refcounted, so an alias
		//	would keep a dead handle); the next EstablishFrame() re-applies the new ones.
		//	The bus passes and targets are dropped too and rebuilt, cleared, at the next
		//	EstablishFrame(): the target CRTs are registered with the resource manager, whose
		//	reset_begin/reset_end below would otherwise recreate them with undefined contents.
		r5_bus_on_device_reset();

		// Both caches are about to go stale the moment reset_begin below
		// deletes Target: RCache's raw RT/ZB/texture identity table, and
		// the VK render scope's belief that it is open on a command buffer
		// and attachment views the recreate below also destroys. Clear both
		// before either destroy runs, not after. Invalidate() directly, not
		// OnFrameBegin()/OnFrameEnd() - this mid-EstablishFrame() recovery is not a
		// frame boundary, and routing through either would double-count
		// this frame's begin/end pair.
		RCache.Invalidate();
		RenderScopeVK.Invalidate();
		// PipelineManagerVK keys pipelines on the vkState/SDeclaration uids
		// (vkPipeline.h: monotonic, never reused), so a stale entry can no
		// longer match a recycled address. reset_begin below releases the
		// states CResourceManager registered in v_states (SState::state) and
		// deletes Target, whose teardown releases every vkState the render
		// target and the other R5 passes created through vkState::Create
		// (r5_release_state). The cache is dropped first so the pipelines
		// built for those states are destroyed now instead of lingering
		// unreachable.
		PipelineManagerVK.Invalidate();

		//	The upscaler state is sized for the render targets reset_begin deletes. The device is idle here, and
		//	the libraries stay loaded for the targets built next.
		r5_upscaler_on_reset();

		if (g_ResourcesR5)
			g_ResourcesR5->reset_begin();

		// Release old-epoch allocations before replacing their timeline.
		// A failed idle wait does not authorize forced destruction.
		if (did_wait_idle && VK_SUCCESS == wait_idle_result)
		{
			HWVK.CollectStaticBuffers(TRUE);
			TexturesVK.CollectGarbage(TRUE);
			RenderTargetsVK.CollectGarbage(TRUE);
			//	Samplers superseded by a console bias/aniso sweep carry the
			//	old timeline's values; the device is idle, so destroy them now
			//	rather than strand them behind a timeline that restarts.
			SamplerCacheVK.CollectGarbage(TRUE);
			r5_screenshot_mirror_release();
			r5_model_warm_reset_seen();
		}
		r5_reset_episode_emit(ER5ResetPhase::Retired, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result, requested_w, requested_h);

		const BOOL recreated = RecreateSwapchain(w, h);
		if (recreated)
		{
			// The surface may have clamped the request; match what the
			// swapchain actually is, as R4 re-reads m_ChainDesc - EXCEPT
			// under borderless render-scale, where the engine deliberately
			// stays below the swapchain (r5_render_scale's own header
			// comment above).
			const bool scaled = r5_render_scale(w, h);
			if (!scaled && HWVK.swapchain_extent.width && HWVK.swapchain_extent.height)
			{
				w = HWVK.swapchain_extent.width;
				h = HWVK.swapchain_extent.height;
			}
			// CRenderTarget::Create() (r5_rendertarget.cpp) reads
			// Device.dwWidth/dwHeight directly, not a parameter, and
			// CameraManager/XR_IOConsole read Device.fWidth_2/fHeight_2 the
			// same way - Reset()'s own by-reference params already alias
			// all four Device fields, EstablishFrame()'s retry locals do not, so
			// write all four explicitly instead of relying on that
			// aliasing.
			Device.dwWidth = w;
			Device.dwHeight = h;
			Device.fWidth_2 = float(w / 2);
			Device.fHeight_2 = float(h / 2);
		}
		// else: the preflight above already ruled out minimized, so this is
		// some other transient failure - leave w/h/Device.dwWidth/dwHeight
		// exactly as they were rather than resizing dependents against a
		// swapchain extent that never actually updated.
		//	Both outcomes: reset_end builds the render targets from the sizes and the upscaler mode as they
		//	stand now, and a console mode change that asked for this restart must reach them either way.
		r5_upscaler_settle_sizes(Device.dwWidth, Device.dwHeight);
		r5_reset_episode_emit(ER5ResetPhase::Recreated, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    recreated ? ER5ResetOutcome::Success : ER5ResetOutcome::Failure, did_wait_idle, wait_idle_result,
		    requested_w, requested_h);

		if (g_ResourcesR5)
			g_ResourcesR5->reset_end();

		r5_texture_tasks_resume();
		r5_vk_residency_resume();
		r5_reset_episode_emit(ER5ResetPhase::Resumed, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    recreated ? ER5ResetOutcome::Success : ER5ResetOutcome::Failure, did_wait_idle, wait_idle_result,
		    requested_w, requested_h);

		if (recreated)
			RecreateGateClear();
		return recreated;
	}

public:
	virtual void Copy(IRenderDeviceRender&) {}
	//	Store into the state r5_output_grade_apply() reads every frame through
	//	its own extern declaration. updateGamma() needs no body on R5: there is
	//	no hardware ramp to defer an upload to.
	virtual void setGamma(float f) { g_r5_display_gamma = f; }
	virtual void setBrightness(float f) { g_r5_display_brightness = f; }
	virtual void setContrast(float f) { g_r5_display_contrast = f; }
	virtual void updateGamma() {}

	virtual void OnDeviceDestroy(BOOL bKeepTextures)
	{
		// Close admission and drain the texture-load and residency workers
		// FIRST, as the reset bracket does: they submit to the device queue, so
		// an idle wait taken while they run proves nothing, and one that
		// outlives the wait would retain or publish textures through the
		// teardown below. Admission stays closed through DestroyHW (nothing
		// resumes it until the next device's Create); both stops are
		// idempotent. No lock is held here.
		r5_texture_tasks_stop_and_wait();
		r5_vk_residency_stop_and_wait();

		// Teardown path, so the one legal device-idle wait applies: the last
		// frame's command buffer still references the dynamic streams and every
		// resource the manager is about to destroy. D3D gets this for free from
		// COM refcounts; Vulkan destruction is immediate.
		if (HWVK.device)
		{
			// An open upload batch may name resources destroyed below: submit
			// and complete it before the idle wait.
			HWVK.DrainUploads();
			WsiVK.DeviceWaitIdle(HWVK.device);
		}

		// Every raw RT/ZB/texture identity RCache is caching is about to go
		// stale below; clear it before anything it points to is destroyed.
		// Invalidate() directly, not the g_dedicated_server-gated
		// OnFrameEnd(): full device teardown must invalidate unconditionally.
		RCache.Invalidate();

		//	Shader bus texture aliases and their lane-texture references, before
		//	the resource manager they are registered in goes away.
		r5_bus_on_device_destroy();

		//	Releases the scratch render target and compiled shader/pipeline
		//	state r5_output_grade_apply() (called from End() below) lazily
		//	creates - while HWVK.device is still valid, matching every other
		//	explicit-teardown call in this function.
		r5_output_grade_shutdown();
		//	The debug renderer retires its VS/PS modules, state and geometry
		//	while HWVK.device is still valid, same contract as the line above;
		//	without it those modules leak on vid_restart.
		g_r5DebugRender.OnDeviceDestroy();

		//	The persistent pre-grade frame mirrors
		//	(r5_screenshot_mirror_update_pregrade and the async latch it
		//	feeds, both driven from End() below, plus any mirror a resize
		//	retired) - device-local VkImages,
		//	freed the same as every other explicit-teardown call here,
		//	while HWVK.device is still valid.
		r5_screenshot_mirror_free();
		r5_model_warm_reset_seen();

		if (g_ResourcesR5)
			g_ResourcesR5->OnDeviceDestroy(bKeepTextures);
		RCache.OnDeviceDestroy();
	}
	virtual void ValidateHW() {}

	//	Leaving the game in display-mode fullscreen: restore the desktop's own
	//	resolution so the other application is usable, and remember the mode is
	//	owed. Windowed/borderless never changed the mode, and a fullscreen
	//	request the driver rejected has nothing to give back. The window itself
	//	is minimized, as R4 does (CHW::OnAppDeactivate): left monitor-sized at
	//	the old mode it would sit over the desktop that was just given back. The
	//	system restores it when the player returns, and OnAppActivate refits it.
	virtual void OnAppDeactivate()
	{
		if (g_screenmode != 2)
			return;
		if (g_display_mode_changed)
		{
			r5_restore_display_mode();
			g_display_mode_suspended = true;
		}
		if (m_hwnd)
			ShowWindow(m_hwnd, SW_MINIMIZE);
	}

	//	Coming back: switch to the fullscreen mode again and refit the window to
	//	the (re-changed) monitor. Not a full UpdateWindowProperties: that also
	//	ShowCursor(FALSE)s and takes the foreground, which the engine's own
	//	activation handling does right after this listener returns - doing it
	//	twice would unbalance the cursor's show counter.
	virtual void OnAppActivate()
	{
		if (!g_display_mode_suspended)
			return;
		if (g_screenmode != 2)
		{
			g_display_mode_suspended = false;
			return;
		}
		r5_sync_display_mode();
		if (m_hwnd)
		{
			u32 monW, monH;
			GetMonitorResolution(monW, monH);
			int monX, monY;
			GetMonitorPosition(monX, monY);
			SetWindowPos(m_hwnd, HWND_NOTOPMOST, monX, monY, int(monW), int(monH),
			             SWP_NOCOPYBITS | SWP_NOACTIVATE);
		}
	}

	virtual void DestroyHW()
	{
		Device.seqAppActivate.Remove(this);
		Device.seqAppDeactivate.Remove(this);
		g_display_mode_suspended = false;
		//	A retry backoff armed for the swapchain about to die must not gate the
		//	next device's first recreate.
		RecreateGateClear();
		//	Full device shutdown. CResourceManager::~CResourceManager does NOT
		//	walk-delete every CTexture; texture death is refcount-driven
		//	(last ref_texture release -> CTexture::~CTexture -> Unload +
		//	_DeleteTexture). Owners can release their last references during
		//	the teardown below, and TexturesVK/HWVK follow immediately. The
		//	texture-load and residency workers were stopped and drained in
		//	OnDeviceDestroy, which the engine always runs right before this
		//	(CRenderDevice::Destroy), so none can retain or publish through that
		//	release window, nor read the registries after teardown. See
		//	vkSH_Texture.h and vkResidency.h.
		r5_texture_prefetch_release_all();

		//	Final validation census, while the layer's counters are still live.
		r5_report_validation(TRUE);

		//	The upscaler context belongs to the device that is about to be destroyed.
		r5_upscaler_release();

		FrameLoopVK.Destroy();

		// Shader objects pinned by refs that outlive the device (the static
		// UI shader cache in dxUIShader.cpp dies at xrGame detach, after this)
		// would leak their modules into vkDestroyDevice. Free the modules now;
		// the late destructors skip the null handles left behind.
		if (g_ResourcesR5)
			g_ResourcesR5->_ReleaseHWShaders();

		VK_SetResourceManager(nullptr);
		xr_delete(g_ResourcesR5);
		PipelineManagerVK.Destroy();
		RenderTargetsVK.DestroyAll();
		TexturesVK.Destroy();
		ConstantRingVK.Destroy();
		IndirectRingVK.Destroy();
		SamplerCacheVK.Destroy();
		ShaderCompilerVK.Destroy();
		//	The pending-query table names lights and a timeline epoch
		//	of the device about to go; none of it may outlive the query pool.
		RImplementation.occq_clear_pending();
		HWVK.DestroyDevice();
		r5_free_vid_mode_list();
		//	Leave the desktop at its own resolution if fullscreen changed it.
		r5_restore_display_mode();
	}

	virtual void Reset(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2)
	{
		m_hwnd = hWnd;
		//	One-shot event, so no throttle. Every field a resolution-change
		//	report needs: what was asked, what the window became, what the
		//	surface allowed, what the engine ends up believing.
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK reset: entry, engine %ux%u, vid_mode %ux%u, screenmode %d",
		    dwWidth, dwHeight, psCurrentVidMode[0], psCurrentVidMode[1], g_screenmode);
		// Computed into locals, not the by-reference dwWidth/dwHeight
		// directly: those alias Device.dwWidth/dwHeight, and the bracket
		// below may refuse (minimized) without touching Target - writing
		// the selected size into Device before knowing that would leave
		// Device's dimensions (and everything that reads them - UI layout,
		// viewport) disagreeing with a Target that was deliberately left at
		// its old size.
		u32 new_w = dwWidth, new_h = dwHeight;
		SelectResolution(hWnd, new_w, new_h);
		//	Copied before the bracket below mutates new_w/new_h in place on a
		//	successful recreate - this is what the "requested" field means:
		//	the resize target SelectResolution actually computed, valid
		//	whether or not vid_mode is set (windowed resize can come from the
		//	live client rect fallback with vid_mode still 0x0).
		const u32 requested_w = new_w, requested_h = new_h;
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK reset: selected %ux%u", new_w, new_h);
		//	Window FIRST, swapchain second - the reverse loses the resolution
		//	change: Vulkan surface caps pin currentExtent to the window client
		//	area, so a swapchain recreated before the window resize comes out at
		//	the OLD size, the extent re-read below then faithfully writes that
		//	old size back into dwWidth/dwHeight, and the targets follow. The
		//	symptom of getting this wrong is that vid_restart does not stick.
		//	DX11 needs no such care because DXGI's ResizeTarget drives the window
		//	from the swapchain rather than the other way round. Independent of
		//	dwWidth/dwHeight either way - reads psCurrentVidMode/g_screenmode.
		UpdateWindowProperties(m_hwnd);

		//	The true realized client rect, read right after the window
		//	was actually resized/repositioned above - not SelectResolution's
		//	pre-resize target (new_w/new_h) - so a client size Windows quietly
		//	refused to grant shows up here instead of being masked by echoing
		//	the request back. n/a, not a false 0x0, if the handle is already
		//	invalid.
		RECT client_rc{};
		string64 client_extent;
		if (GetClientRect(hWnd, &client_rc))
			xr_sprintf(client_extent, sizeof(client_extent), "%dx%d",
			    int(client_rc.right - client_rc.left), int(client_rc.bottom - client_rc.top));
		else
			xr_sprintf(client_extent, sizeof(client_extent), "n/a");

		// dwWidth/dwHeight/fWidth_2/fHeight_2 alias Device's own fields, and
		// the bracket writes all four directly on success; on a refused/
		// failed recreate it leaves them untouched, so Target and Device's
		// dimensions stay in agreement either way with nothing left to
		// reconcile here.
		//	A restart asked for while the window has no pixels (an upscaler mode switch, say) must still reach
		//	the render targets, and that bracket returned before touching anything. Arming the recreate makes
		//	EstablishFrame() run the full bracket once the window has pixels. The other two refusals need no
		//	arm. A surface the request cannot use left the old swapchain working, and a recreate armed there
		//	would be declined on every retry with BeginFrame bailing in between. A bracket that failed past
		//	the preflight destroyed the frame loop, which keeps its own recreate pending until a rebuild
		//	succeeds.
		if (!RecreateSwapchainBracket(new_w, new_h) && !m_recreate_had_pixels)
			FrameLoopVK.ArmRecreate(FALSE);

		string64 swapchain_extent;
		if (HWVK.swapchain_extent.width && HWVK.swapchain_extent.height)
			xr_sprintf(swapchain_extent, sizeof(swapchain_extent), "%ux%u",
			    HWVK.swapchain_extent.width, HWVK.swapchain_extent.height);
		else
			xr_sprintf(swapchain_extent, sizeof(swapchain_extent), "n/a");

		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK reset: done, requested %ux%u, engine %ux%u, client %s, swapchain %s%s",
		    requested_w, requested_h, dwWidth, dwHeight, client_extent, swapchain_extent,
		    r5_render_scale(dwWidth, dwHeight) ? " - render-scale ACTIVE (upscaled to fill)" : "");
	}

	virtual void SetupStates() {}

	virtual void OnDeviceCreate(LPCSTR shName)
	{
		// The R4 sequence (dxRenderDeviceRender.cpp) minus gamma (no
		// gamma ramp yet) and the editor wire/selection shaders (they would be
		// the first ref_shader::create calls - deferred until the UI path
		// needs shaders and can prove them).
		//	Device_CalcUpscaling() ran between Create() and here, before the device could say which upscalers
		//	it offers. Settle again now, so the render targets created below see a mode the device can run.
		r5_upscaler_settle_sizes(Device.dwWidth, Device.dwHeight);
		r5_latency_device_created();
		RCache.OnDeviceCreate();
		g_ResourcesR5->OnDeviceCreate(shName);
		::Render->create();
		Device.Statistic->OnDeviceCreate();
		//	Shader bus: script render targets, pixel and compute passes and buffer lanes run on R5
		//	(r5_bus_targets.h, r5_bus_passes.h, r5_bus_buffers.h) and so do readbacks
		//	(r5_bus_readback.h), and masks (r5_bus_mask.h): the object masks draw into R32_SFLOAT
		//	targets through a blend factor, so a device that cannot blend into that format keeps
		//	enable_mask uncalled and scripts that ask (masks()) are told no. R5 has no MSAA, which the
		//	mask targets need off.
		ShaderBus::set_enable_targets(true);
		if (RenderTargetsVK.SupportsColorBlend(VK_FORMAT_R32_SFLOAT))
		{
			ShaderBus::enable_mask();
			ShaderBus::set_mask_msaa(false);
		}
		if (r5_bus_buffers_supported())
			ShaderBus::enable_buffers();
		//	enable_gpu_lanes is what advertises readbacks (set_readback) and lets a script register a
		//	compute pass. A pass that writes a buffer lane is refused per pass when the device has no
		//	storage texel buffers with atomics (r5_bus_buffers_gpu_supported, r5_bus_passes.cpp).
		ShaderBus::enable_gpu_lanes();
		ShaderBus::set_pass_slots(_min(CBackend::mtMaxPixelShaderTextures, CBackend::mtMaxComputeShaderTextures));
	}

	static void SelectResolution(HWND hWnd, u32& dwWidth, u32& dwHeight)
	{
		// mirrors dx10HW::selectResolution: windowed = client rect, else vid_mode
		if (psCurrentVidMode[0] && psCurrentVidMode[1])
		{
			dwWidth = psCurrentVidMode[0];
			dwHeight = psCurrentVidMode[1];
		}
		RECT rc;
		if ((!dwWidth || !dwHeight) && GetClientRect(hWnd, &rc))
		{
			dwWidth = u32(rc.right);
			dwHeight = u32(rc.bottom);
		}
		if (!dwWidth || !dwHeight)
		{
			dwWidth = 1280;
			dwHeight = 720;
		}
	}

	virtual void Create(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2, bool)
	{
		m_hwnd = hWnd;
		//	CRenderDevice::Create and Run both execute on the engine's main thread.
		g_r5_engine_thread_id.store(::GetCurrentThreadId(), std::memory_order_relaxed);
		//	New device and swapchain: start with no recreate backoff.
		RecreateGateClear();
		Device.seqAppActivate.Remove(this); // never double-registered
		Device.seqAppDeactivate.Remove(this);
		Device.seqAppActivate.Add(this);
		Device.seqAppDeactivate.Add(this);
		r5_fill_vid_mode_list();
		SelectResolution(hWnd, dwWidth, dwHeight);
		//	Window BEFORE the device, for the same reason Reset resizes the
		//	window before recreating the swapchain: the surface pins its extent
		//	to the window client area, so a swapchain created against the
		//	pre-styled boot window ignores everything SelectResolution chose.
		UpdateWindowProperties(m_hwnd);

		//	Validation is its OWN flag (-dxgi-dbg/-vkvalidate), not -dxdebug: tying them
		//	together means any run carrying diagnostics also carries the
		//	validation layers, which distort frame timings by roughly 10x.
		const BOOL validation = RenderDebug::ValidationEnabled();
		R_ASSERT2(HWVK.CreateInstance(validation),
		    "Vulkan instance creation failed (vulkan-1.dll missing or no Vulkan 1.3 driver) - see the log for the exact reason");
		//	Said loudly and unconditionally, because a timing read off a
		//	validation run is worthless and the log is the only way to know.
		if (validation)
			VkLog(ELogCategory::Validation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK: validation layers ACTIVE (-dxgi-dbg/-vkvalidate) - FRAME TIMINGS ARE NOT "
			    "REPRESENTATIVE, expect roughly 10x. Do not quote perf from this run.");
		else
			VkLog(ELogCategory::Validation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK: validation layers off - timings are representative");
		R_ASSERT2(HWVK.CreateDevice(hWnd, dwWidth, dwHeight), "Vulkan device creation failed");
		//	A missing or SPIR-V-less dxcompiler.dll (e.g. a Windows SDK copy shadowing the Vulkan SDK one) is
		//	reported here, at startup, instead of as a failure on the first shader compile.
		if (!ShaderCompilerVK.Initialize())
		{
			const xr_string why = ShaderCompilerVK.InitFailureMessage();
			R_ASSERT2(0, why.empty() ? "DXC shader compiler unavailable: dxcompiler.dll is missing or has no SPIR-V "
			                           "support - see the log"
			                         : why.c_str());
		}
		R_ASSERT(FrameLoopVK.Create());
		//	16 MB per frame in flight. A single $Globals block is ~7.6 KB and a
		//	frame issues thousands of draws, so a slice sized for the menu runs
		//	dry mid-frame on a real level, and everything after the ring is
		//	exhausted silently loses its constants - including the UI, which draws
		//	last.
		R_ASSERT(ConstantRingVK.Create(16 * 1024 * 1024));
		//	Optional (null when multiDrawIndirect is absent or the
		//	allocation fails; Alloc() then returns nullptr and callers fall back
		//	to direct draws), so no R_ASSERT.
		IndirectRingVK.Create();
		R_ASSERT(TexturesVK.Init());

		// Same point in the sequence where dxRenderDeviceRender::Create does
		// it (dxRenderDeviceRender.cpp). OnDeviceCreate below loads
		// shaders.xr into it once the engine flips b_is_Ready.
		g_ResourcesR5 = xr_new<CResourceManager>();
		VK_SetResourceManager(g_ResourcesR5);
		//	Fresh device (first boot, or after OnDeviceDestroy's stop_and_wait on a
		//	full teardown cycle) - admission defaults open on process
		//	start, but OnDeviceDestroy leaves it closed, so a device recreated
		//	after a full teardown needs this to admit its first texture load
		//	at all. See vkSH_Texture.h.
		r5_texture_tasks_resume();
		r5_vk_residency_resume(); // same bracket, own task pool - defaults open, explicit for symmetry

		//	The extent the swapchain actually got, exactly as Reset re-reads it.
		//	In borderless the window is monitor-sized, so a sub-native vid_mode
		//	would otherwise leave Device/targets/UI below the swapchain and the
		//	menu would draw magnified and cropped. That case is the render-scale
		//	feature (r5_render_scale above): the engine is ALLOWED to stay below
		//	the swapchain in borderless, and the frame is upscaled to fill it.
		//	The re-read owns every other case - windowed, fullscreen, and a
		//	vid_mode the surface clamped.
		const bool scaled = r5_render_scale(dwWidth, dwHeight);
		if (!scaled && HWVK.swapchain_extent.width && HWVK.swapchain_extent.height)
		{
			dwWidth = HWVK.swapchain_extent.width;
			dwHeight = HWVK.swapchain_extent.height;
		}
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK create: engine %ux%u, swapchain %ux%u%s",
		    dwWidth, dwHeight, HWVK.swapchain_extent.width, HWVK.swapchain_extent.height,
		    scaled ? " - render-scale ACTIVE (upscaled to fill)" : "");
		fWidth_2 = float(dwWidth / 2);
		fHeight_2 = float(dwHeight / 2);

		// needs the physical device (vendor id) and the mounted VFS
		r5_setup_shader_options();
	}

	virtual void SetupGPU(BOOL, BOOL, BOOL) {}
	virtual void overdrawBegin() {}
	virtual void overdrawEnd() {}

	virtual void DeferredLoad(BOOL E) { g_ResourcesR5->DeferredLoad(E); }
	virtual void ResourcesDeferredUpload()
	{
		g_ResourcesR5->DeferredUpload();
		// Closes the prefetch stage CRender::models_Prefetch opened
		// (IGame_Persistent::Prefetch ends with this call); a no-op for the
		// level's own pass. See vkSH_Texture.h.
		r5_texture_prefetch_stage(false);
	}
	virtual void ResourcesDeferredUnload() { g_ResourcesR5->DeferredUnload(); }
	virtual void ResourcesGetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps)
	{
		m_base = c_base = m_lmaps = c_lmaps = 0;
		if (g_ResourcesR5)
			g_ResourcesR5->_GetMemoryUsage(m_base, c_base, m_lmaps, c_lmaps);
	}
	virtual void ResourcesDestroyNecessaryTextures() { g_ResourcesR5->DestroyNecessaryTextures(); }
	virtual void ResourcesStoreNecessaryTextures() { g_ResourcesR5->StoreNecessaryTextures(); }
	virtual void ResourcesDumpMemoryUsage() { g_ResourcesR5->_DumpMemoryUsage(); }
	virtual void ResourcesPrefetchCreateTexture(LPCSTR name)
	{
		CTexture* texture = g_ResourcesR5->_CreateTexture(name);
		if (!texture)
			return;
		r5_texture_prefetch_pin(texture);
		// Initial folder/config prefetch runs with DeferredLoad(TRUE) and is
		// loaded by the later bulk DeferredUpload pass. Outside that bracket,
		// match R4's synchronous prefetch load; the pin owns the texture.
		if (Device.b_is_Ready && !g_ResourcesR5->bDeferredLoad)
			texture->Load();
	}

	//	CTheoraSurface asks this to decide whether to convert YUV to RGB on the
	//	CPU (xrTheora_Surface.cpp). Answering false makes it convert while
	//	UpdateShaderName still routes .ogm to hud\movie whose PS is yuv2rgb -
	//	two conversions, which saturates green and leaves the real image as a
	//	faint ghost. The D3D path answers true for anything SM2.0+; R5 compiles
	//	the same shader, so it is true here by construction.
	virtual bool HWSupportsShaderYUV2RGB() { return true; }
	//	CRenderDevice::Begin() calls this once per frame, ahead of Begin(), and skips the frame (and
	//	every seqRender callback) on dsLost. The frame is established here for that reason: dsOK means
	//	FrameLoopVK holds an open frame, dsLost means it holds none and nothing was acquired.
	//	It is a query that acts: the interface has no earlier per-frame call to hang the frame start on,
	//	and a second call in one frame would begin a second frame. CRenderDevice::Begin() is the only caller.
	virtual DeviceState GetDeviceState() { return EstablishFrame() ? dsOK : dsLost; }
	virtual BOOL GetForceGPU_REF() { return FALSE; }
	virtual u32 GetCacheStatPolys() { return RCache.stat.polys; }

	//	Clear colour lives here rather than at End() because it is the load op of
	//	the rendering scope BeginFrame opens, not a command issued later.
	//
	//	Black, matching the clear the D3D path issues at the top of
	//	load_draw_internal (dxApplicationRender.cpp). It must stay black: the
	//	transparent part of the loading-screen progress bar blends against it, so
	//	any tint shows through. The draw counters, not the clear colour, answer
	//	the "did anything submit" question.
	static constexpr float clear_r = 0.f, clear_g = 0.f, clear_b = 0.f;

	//	TRUE: BeginFrame succeeded (after a swapchain recreate if one was due) and this frame's per-slot
	//	setup is done. FALSE: no frame is open (minimized, recreate refused or backed off, offscreen
	//	target missing); BeginFrame itself leaves nothing acquired when it fails.
	bool EstablishFrame()
	{
		FrameLoopVK.m_frame_valid = FALSE;

		//	Presentation-suppression latch: R4's guard ahead of Present() (dxRenderDeviceRender.cpp: "if (!IsSVPFrame() &&
		//	!isCamReady) Present(...)"), inverted and moved up front, before BeginFrame chooses acquire-vs-offscreen: R5's frame loop must
		//	know up front whether THIS frame targets the swapchain or the offscreen final-frame target. CCameraManager::ApplyDevice
		//	already ran before GetDeviceState(), so isCamReady already reflects this frame's IsSVPFrame(); it is kept as a separate operand to
		//	match R4's guard exactly rather than assume that ordering never changes.
		const BOOL suppress_present = Device.m_SecondViewport.IsSVPFrame() || Device.m_SecondViewport.isCamReady;
		VkImageView offscreen_target = VK_NULL_HANDLE;
		if (suppress_present)
		{
			offscreen_target = RImplementation.Target ? RImplementation.Target->rt_frame : VK_NULL_HANDLE;
			if (VK_NULL_HANDLE == offscreen_target)
			{
				//	Suppression is mandatory here - presenting would show the
				//	scope/second-viewport camera frame the whole mechanism
				//	exists to hide. With no offscreen target to record into,
				//	the only safe choice is to skip this frame entirely -
				//	same as a minimized window - rather than fall back to
				//	acquiring/presenting the real swapchain.
				static u32 s_offscreen_missing_next = 0;
				if (r5_throttled(s_offscreen_missing_next, 5000))
					VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
					    "VK SVP: offscreen frame target unavailable, frame skipped rather than presenting the suppressed view");
				return false;
			}
		}

		bool began = FrameLoopVK.BeginFrame(clear_r, clear_g, clear_b, offscreen_target);
		if (!began)
		{
			// swapchain out of date (resize/minimize): run the same
			// recreate-and-resize bracket Reset() uses, so a live drag-resize
			// - which only ever reaches here, never Reset() - resizes the
			// G-buffer along with the swapchain instead of leaving it at the
			// old extent. Minimized or otherwise unrecreatable: the bracket
			// refuses and this frame is simply skipped (dsLost to the engine).
			u32 w = 0, h = 0;
			SelectResolution(m_hwnd, w, h);
			//	Backed off after a failed recreate on a surface with pixels: skip
			//	the frame without touching anything. A minimized window falls
			//	through to the bracket's own cheap refusal, as before.
			if (m_recreate_retry_at && CPU::QPC() < m_recreate_retry_at && !IsIconic(m_hwnd))
				return false;
			if (!RecreateSwapchainBracket(w, h, !!FrameLoopVK.m_recreate_swapchain_only))
			{
				if (m_recreate_had_pixels)
					RecreateGateArm();
				else
					RecreateGateClear();
				return false;
			}
			//	RecreateSwapchainBracket deletes and reconstructs Target
			//	(g_ResourcesR5->reset_begin()/reset_end(), r5.cpp) - any view
			//	captured off the OLD Target, offscreen_target above included,
			//	is now a dangling handle into a retired VK_RenderTargets
			//	record. Re-fetch and re-validate against the NEW Target
			//	before the retry, exactly as the first attempt did.
			if (suppress_present)
			{
				offscreen_target = RImplementation.Target ? RImplementation.Target->rt_frame : VK_NULL_HANDLE;
				if (VK_NULL_HANDLE == offscreen_target)
				{
					static u32 s_offscreen_missing_retry_next = 0;
					if (r5_throttled(s_offscreen_missing_retry_next, 5000))
						VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
						    "VK SVP: offscreen frame target unavailable after swapchain recreate, frame skipped");
					return false;
				}
			}
			began = FrameLoopVK.BeginFrame(clear_r, clear_g, clear_b, offscreen_target);
			if (!began)
				return false;
		}

		//	Apply the occlusion-query results of this frame slot's
		//	previous use (HWVK.OccqCollectSlot read them inside BeginFrame, right
		//	after the slot's timeline wait) to the lights' state, once. It lives
		//	here, not in vkHW.cpp, because applying needs CLight_R5. Reached only
		//	after BeginFrame returned TRUE, so a retried frame never applies
		//	twice; with r__vk_light_occq 0 and nothing ever issued the whole call
		//	is one array read. Same (main) thread as CRender::Render and
		//	phase_occq: CRenderDevice::on_idle runs Begin -> seqRender -> End.
		RImplementation.occq_apply_harvest();

		// Hands this frame its own constant-ring slice. Has to come after
		// BeginFrame, not before: BeginFrame is what waits out this frame
		// slot's previous submit, and rewinding the cursor any earlier would
		// let this frame overwrite constants the GPU is still reading.
		ConstantRingVK.OnFrameBegin(FrameLoopVK.frame_index);
		IndirectRingVK.OnFrameBegin(FrameLoopVK.frame_index);

		// R4 parity: dxRenderDeviceRender::Begin's RCache.OnFrameBegin() -
		// invalidates every raw RT/ZB/texture binding identity, zeroes
		// stat.r (the WHOLE struct - the overlay's dips/verts would
		// otherwise accumulate across every frame and wrap negative), and
		// under USE_VK grows/flushes the dynamic geometry rings the same way
		// the manual Vertex/Index.vk_frame_begin() calls this replaces used
		// to here directly. Same "after BeginFrame" requirement, same
		// reason.
		RCache.OnFrameBegin();

		// Frees images and geometry buffers whose retire frame the timeline has
		// passed; cheap no-ops when nothing retired. RenderTargetsVK's own retired
		// list drains the same way, same reason: a target released mid-frame
		// (the shadow buckets ensure_spot_smap_size/ensure_point_smap_size now
		// repoint rather than destroy()+create()) must not be freed while the
		// still-recording frame command buffer already references it.
		TexturesVK.CollectGarbage();
		RenderTargetsVK.CollectGarbage();
		HWVK.CollectStaticBuffers();

		//	Publish/discard whatever vk_residency (manual mip demotion/promotion)
		//	candidates finished building since the last tick - MUST run before any
		//	texture descriptor assembly this frame (vkDraw.cpp's PrepareDrawVK/
		//	vk_submit_dispatch), the same ordering requirement CollectGarbage
		//	above has for retired images. An empty queue is one guarded size
		//	check.
		r5_vk_residency_tick();

		//	Shader bus texture lanes: re-point each `$user$bus_<id>` alias at its
		//	lane texture's current surface before any draw samples it. After the
		//	residency tick (a published candidate may have replaced a surface) and
		//	after any reset bracket above (render targets may be new). Targets go
		//	first: a texture lane that points at a target created or resized this
		//	tick must see the new surface, not last frame's. Buffer lanes go before
		//	both (r5_bus_buffers.h: their fills and uploads are transfers recorded
		//	with no rendering scope open).
		r5_bus_readback_poll();
		r5_bus_buffers_update();
		r5_bus_targets_update();
		r5_bus_mask_update();
		r5_bus_passes_update();
		//	A pass compiled just now may sample mask targets that do not exist yet
		r5_bus_mask_refresh();
		//	Last of the bus updates: an alias of `$user$bus_engine_*` (a mask target or the scene
		//	scratch) is re-pointed only once the target it names has been created above, so it does
		//	not show last frame's surface (or none) for the frame the target first appears.
		r5_bus_textures_update();
		return true;
	}

	//	The frame was established by GetDeviceState(); the engine reaches this only after dsOK.
	virtual void Begin() {}

	virtual void Clear() {}

	virtual void End()
	{
		// R4 parity: dxRenderDeviceRender::End's RCache.OnFrameEnd() - under
		// USE_VK this just invalidates the same raw binding identity table
		// OnFrameBegin() clears, so a shader/texture/RT pointer this frame
		// bound is never mistaken for still-bound next frame. Guarded on
		// m_frame_valid so it pairs with EstablishFrame()'s OnFrameBegin()
		// call: a Reset() that tears the frame loop down mid-frame leaves no
		// open frame to end. Position otherwise mirrors R4: first
		// thing in End(), before any screenshot/grade/present work below.
		if (FrameLoopVK.m_frame_valid)
			RCache.OnFrameEnd();
		//	Pre-grade screenshot capture: recorded BEFORE
		//	r5_output_grade_apply() below, so what the mirror holds is the
		//	swapchain as of this point. This is the instance every
		//	screenshot path (ScreenshotImpl, TakeScreenshot,
		//	ScreenshotAsyncEnd) reads, the async one through the latch the
		//	call below freezes out of it in the same command buffer. Only
		//	recorded when r5_screenshot_mirror_wanted() says someone reads it.
		r5_screenshot_mirror_update_pregrade();
		r5_screenshot_mirror_latch_async();

		//	Shader bus readbacks of the back buffer, and of the script targets, their history and the
		//	buffer lanes at the frame's end (r5_bus_readback.h): the copies are recorded here, ahead of
		//	the grade, and stamped by r5_bus_readback_commit once the submit below has happened.
		r5_bus_readback_capture(ShaderBus::readback_backbuffer, nullptr);

		//	The post-UI gamma/brightness/contrast grading pass
		//	(r5_output_grade.cpp). Same frame position as the SVP diagnostic just
		//	above, called unconditionally in both modes: by this point Level.cpp's
		//	HUD().RenderUI() and device.cpp's console/stats/dialog draws have all
		//	already landed on this frame's active target, so this is the only
		//	point in the frame where the pass can cover the UI as well as the
		//	scene - r5_output_grade_apply() itself skips the presentation-only
		//	grade on a suppressed (offscreen) frame, see its own header comment.
		r5_output_grade_apply();

		//	EndFrame clears m_offscreen_active; latch it first. A suppressed (SVP)
		//	frame submits but never refreshes the screenshot mirror, so it must
		//	neither invalidate the last presented mirror nor count against the
		//	pending-shot timeout. The bus readback needs no such mask: its capture
		//	already skips offscreen frames, so there is nothing for its commit to stamp.
		const BOOL was_offscreen = FrameLoopVK.m_offscreen_active;
		const BOOL submitted = FrameLoopVK.EndFrame();
		const BOOL mirror_submitted = submitted && !was_offscreen;
		r5_screenshot_mirror_commit(mirror_submitted);
		r5_bus_readback_commit(submitted);
		r5_screenshot_mirror_collect_retired(false);
		r5_screenshot_service_pending(mirror_submitted);
	}

	virtual void ClearTarget() {}
	//	Not stubs: CHudInitializer swaps Device.mView/mProject to the HUD pair
	//	and then routes them here (CHudInitializer.cpp). Left empty, the render
	//	cache keeps the world projection, and HUD geometry - which sits
	//	centimetres from the camera - falls outside the near plane and is clipped
	//	away entirely, so the weapon in hand draws nothing. Bodies match
	//	dxRenderDeviceRender.cpp.
	virtual void SetCacheXform(Fmatrix& mView, Fmatrix& mProject)
	{
		RCache.set_xform_view(mView);
		RCache.set_xform_project(mProject);
	}

	virtual void SetCacheXform_prev(Fmatrix& mView, Fmatrix& mProject)
	{
		RCache.set_xform_view_prev(mView);
		RCache.set_xform_project_prev(mProject);
	}
	//	Mirrors dxRenderDeviceRender::OnAssetsChanged verbatim - a metadata-only
	//	reload of the resource manager's texture *descriptions* (materials, not
	//	pixels). The VK image registry is untouched: no teardown, no payload
	//	reload, and the live VK handles stay valid across the rescan. Newly
	//	mounted archives can shadow shader sources, so the shader cache forgets
	//	the include and file hashes it remembered.
	virtual void OnAssetsChanged()
	{
		VK_ShaderCache::InvalidateSources();
		if (g_ResourcesR5)
		{
			g_ResourcesR5->m_textures_description.UnLoad();
			g_ResourcesR5->m_textures_description.Load();
		}
	}

	//	The base IRenderDeviceRender returns false from this silently, so on R5 a "vid_monitor" pick only produced the engine's
	//	generic "live switch unavailable" line (xr_ioc_cmd.cpp), indistinguishable from a transient refusal such as a minimised
	//	window. This override says which it is. It still returns false: CRenderDevice::ChangeOutputMonitor treats false as "nothing
	//	was changed" and unwinds its own ImGui/cursor/ReShade bracket, which is right while no output swap happens, and the
	//	-vid_monitor / startup path still honours the pick on the next launch. Reported per call, not once: the only way here is an
	//	operator typing the command or moving the UI slider.
	virtual bool SwitchOutputMonitor(HMONITOR /*hTargetMon*/, HWND /*hWnd*/, u32 g_screenmode_,
	                                 u32& vidModeW, u32& vidModeH)
	{
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "vid_monitor: live monitor switching is unsupported on R5 - the pick is saved and "
		    "applies on the next launch. Current mode %ux%u, screenmode %u kept",
		    vidModeW, vidModeH, g_screenmode_);
		return false;
	}
};

// The RenderDeviceRender factory product; the class is defined in this file.
R5_FACTORY_IMPL(RenderDeviceRender, CRenderDeviceRenderR5)
