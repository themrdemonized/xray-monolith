// vkLog.h : the renderer's logging entry point. Every Vulkan-owned record goes
// through VkLog / RendererLog, which pick a category, a severity and a
// destination at the call site and print through xrCore's Msg.
//
// One typed, variadic function, no macro family: category, severity and
// visibility stay explicit and type-checked at every call site.

#pragma once

#include "../../xrCore/log.h"

enum class ELogSeverity : u8
{
	Trace,
	Info,
	Warning,
	Error,
	Fatal,
};

enum class ELogCategory : u8
{
	General,
	Control,
	Debug,
	Stats,
	Validation,
	Device,
	Memory,
	Resource,
	Pipeline,
	Descriptor,
	Synchronization,
	Presentation,
	Gap,
};

// DedicatedOnly:     a diagnostic record. Printed only while VkLogSinkEnabled()
//                      (-dxdebug / -vkdebug); the text is not formatted otherwise.
// MainAndDedicated:  always printed. Use for anything that must stay visible
//                      without -dxdebug: instance/device/swapchain failures,
//                      VK_ERROR_DEVICE_LOST, submit/present failure, validation
//                      ERROR, allocation failure after every fallback, a
//                      correctness-degrading fallback, fatal/assert paths, and
//                      an explicit console-requested report.
// PreferDedicated:   printed as a diagnostic record while VkLogSinkEnabled(),
//                      as a main-log record otherwise. Not dropped either way.
enum class ERendererLogVisibility : u8
{
	DedicatedOnly,
	MainAndDedicated,
	PreferDedicated,
};

using EVkLogVisibility = ERendererLogVisibility;

// True while diagnostic records are printed (RenderDebug::Enabled()).
bool VkLogSinkEnabled();

// Line formats, both written with Msg:
//   main record        "<mark> <body>"
//   diagnostic record  "<mark> [r5 <category>] <body>"
// <mark> is '!' for Error/Fatal, '~' for Warning and '*' for Trace/Info, so the
// console colouring and tooling that greps those prefixes keep working. The body
// must therefore not carry its own mark. A body too long for one Msg call is
// split at a line break (or at the limit) and every piece carries the same prefix.
void RendererLogV(ELogCategory category, ELogSeverity severity, ERendererLogVisibility visibility, LPCSTR format, va_list args);
void RendererLog(ELogCategory category, ELogSeverity severity, ERendererLogVisibility visibility, LPCSTR format, ...);
void VkLog(ELogCategory category, ELogSeverity severity, EVkLogVisibility visibility, LPCSTR format, ...);

// Writes the single control/context record that opens a -dxdebug session:
// renderer generation, Vulkan API level, device name/vendor/device id and
// driver version, then the dxdebug/dxgi_dbg gate states. Paired field-for-field
// with R4's "R4 context:" record in CHW::CreateDevice (xrRenderDX10/dx10HW.cpp).
// Called once by VK_HW::SelectPhysicalDevice when -dxdebug is on.
void VkLogWriteDeviceContext();

// ---------------------------------------------------------------------------
// Capped diagnostics: one budget table shared by every topic that reports a
// few times and then goes silent. A topic is keyed by the message pointer its
// caller passes (string literals have static storage, so identity is pointer
// equality) and reports at most `limit` times per level. One frame issues
// thousands of draws; a per-draw message would cost more than the draw did,
// and the first occurrences carry the information.
//
// Budgets are per level, not per process: the first rendered frames are the
// spawn/loading view, and a budget spent there silences the instrument for
// the gameplay a reader actually cares about. r5_report_reset() is that
// per-level tick, called at level load next to TexturesVK.ResetProbes()
// (r5_loader.cpp), for the same reason the texture registry resets its own.
//
// r5_report_once answers "should I emit now?" and leaves the message to the
// caller - for text with runtime content (texture names, multi-line dumps).
// r5_report_gap takes a constant message and emits it itself as "~ VK: %s",
// so a one-shot draw-drop site is a single call with no local state.
// ---------------------------------------------------------------------------
bool r5_report_once(LPCSTR what, u32 limit = 1);
void r5_report_gap(LPCSTR what);
void r5_report_reset();

// One diagnostic line per distinct constant name; cleared by r5_report_reset.
bool r5_slot_once(LPCSTR name);
