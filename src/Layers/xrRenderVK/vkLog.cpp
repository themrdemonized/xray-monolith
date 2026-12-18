// vkLog.cpp : see vkLog.h. Formats a record and prints it through Msg. The only
// state kept here is the report-dedupe tables below (r5_report_once /
// r5_slot_once). Records come from the render thread and from loader and
// residency workers, so nothing below holds shared formatting state.

#include "stdafx.h"
#include "vkLog.h"
#include "vkHW.h"
#include "../xrRenderVK/vkDebugGate.h"
#include <mutex>
#include <string>

namespace
{
	//	Msg formats into a 4096-byte buffer and drops a record of 4095 characters
	//	or more. A piece, with its prefix, stays well below that.
	constexpr size_t kMsgPieceMax = 3800;

	char SeverityMark(ELogSeverity severity)
	{
		if (severity >= ELogSeverity::Error)
			return '!';
		if (severity == ELogSeverity::Warning)
			return '~';
		return '*';
	}

	const char* CategoryName(ELogCategory category)
	{
		static const char* const names[] = {
			"general", "control", "debug", "stats", "validation", "device", "memory",
			"resource", "pipeline", "descriptor", "synchronization", "presentation", "gap" };
		const size_t i = size_t(category);
		return i < sizeof(names) / sizeof(names[0]) ? names[i] : "?";
	}

	//	Prints `body` as one record, or as several when it does not fit a Msg call:
	//	each piece ends at the last line break in its second half, else at the limit.
	//	`category` is null for a main record, which carries no tag.
	void PrintRecord(char mark, const char* category, const char* body, size_t len)
	{
		char prefix[64];
		size_t prefix_len = 0;
		if (category)
			prefix_len = size_t(xr_sprintf(prefix, sizeof(prefix), "%c [r5 %s] ", mark, category));
		else
		{
			prefix[0] = mark;
			prefix[1] = ' ';
			prefix[2] = 0;
			prefix_len = 2;
		}
		const size_t room = kMsgPieceMax - prefix_len;

		if (len <= room)
		{
			Msg("%s%s", prefix, body);
			return;
		}

		char piece[kMsgPieceMax + 1];
		size_t pos = 0;
		while (pos < len)
		{
			size_t n = len - pos;
			size_t skip = 0;
			if (n > room)
			{
				n = room;
				for (size_t k = n; k > room / 2; --k)
				{
					if (body[pos + k - 1] == '\n')
					{
						n = k - 1;
						skip = 1;
						break;
					}
				}
			}
			memcpy(piece, body + pos, n);
			piece[n] = 0;
			Msg("%s%s", prefix, piece);
			pos += n + skip;
		}
	}
}

bool VkLogSinkEnabled()
{
	return RenderDebug::Enabled();
}

void RendererLogV(ELogCategory category, ELogSeverity severity, ERendererLogVisibility visibility, LPCSTR format, va_list args)
{
	if (!format)
		return;
	const bool diagnostics = RenderDebug::Enabled();
	if (visibility == ERendererLogVisibility::DedicatedOnly && !diagnostics)
		return;
	const bool tagged = visibility == ERendererLogVisibility::DedicatedOnly ||
		(visibility == ERendererLogVisibility::PreferDedicated && diagnostics);
	const char mark = SeverityMark(severity);
	const char* const tag = tagged ? CategoryName(category) : nullptr;

	char stack[2048];
	va_list measure;
	va_copy(measure, args);
	const int n = _vscprintf(format, measure);
	va_end(measure);
	if (n < 0)
		return;
	if (size_t(n) < sizeof(stack))
	{
		_vsnprintf_s(stack, sizeof(stack), _TRUNCATE, format, args);
		PrintRecord(mark, tag, stack, size_t(n));
	}
	else
	{
		std::string big(size_t(n) + 1, '\0');
		_vsnprintf_s(&big[0], big.size(), _TRUNCATE, format, args);
		PrintRecord(mark, tag, big.c_str(), size_t(n));
	}
}

void RendererLog(ELogCategory category, ELogSeverity severity, ERendererLogVisibility visibility, LPCSTR format, ...)
{
	va_list args;
	va_start(args, format);
	RendererLogV(category, severity, visibility, format, args);
	va_end(args);
}

void VkLog(ELogCategory category, ELogSeverity severity, EVkLogVisibility visibility, LPCSTR format, ...)
{
	va_list args;
	va_start(args, format);
	RendererLogV(category, severity, visibility, format, args);
	va_end(args);
}

void VkLogWriteDeviceContext()
{
	//	A session marker for -dxdebug runs, not something a user asked to see
	//	without it: diagnostic only.
	//
	//	R5's half of the paired session/context record. The R4 half is in
	//	CHW::CreateDevice (xrRenderDX10/dx10HW.cpp, "R4 context: ..."); the
	//	leading renderer/api/gpu/vendor/device/driver run is identical in field
	//	order, units and meaning on both sides. The gate tail is deliberately
	//	NOT shared: each renderer names its own tail. The gate switches are the
	//	unified -dxdebug / -dxgi-dbg pair, spelled `dxdebug=`/`dxgi_dbg=`. The
	//	`gpu=`/`driver=` tokens keep their spelling.
	VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK context: renderer=\"r5\" api=\"Vulkan %u.%u.%u\" gpu=\"%s\" vendor=%04X device=%04X"
	    " driver=\"%s\" dxdebug=%d dxgi_dbg=%d",
	    VK_VERSION_MAJOR(HWVK.physical_device_props.apiVersion),
	    VK_VERSION_MINOR(HWVK.physical_device_props.apiVersion),
	    VK_VERSION_PATCH(HWVK.physical_device_props.apiVersion),
	    HWVK.physical_device_props.deviceName,
	    u32(HWVK.physical_device_props.vendorID),
	    u32(HWVK.physical_device_props.deviceID),
	    HWVK.driver_desc,
	    RenderDebug::Enabled() ? 1 : 0,
	    RenderDebug::ValidationEnabled() ? 1 : 0);
}

// One budget table for every capped diagnostic, keyed by the message pointer
// (all keys are string literals with static storage). Counts the occurrences
// actually reported, so "report at most N times" is one mechanism for both the
// one-shot draw gaps (limit 1) and the probe budgets (limit 8).
struct R5_ReportEntry
{
	LPCSTR what = nullptr;
	u32 count = 0;
};
static R5_ReportEntry s_reports[32];
//	Both dedupe tables are reached from the render thread and from loader and
//	residency workers; the find-or-insert and the reset are not atomic on their
//	own. Only diagnostic paths land here, so one uncontended lock is enough.
static std::mutex s_report_guard;

bool r5_report_once(LPCSTR what, u32 limit)
{
	std::lock_guard<std::mutex> lock(s_report_guard);
	for (R5_ReportEntry& e : s_reports)
	{
		if (e.what == what)
		{
			//	Count EVERY occurrence and gate only the printing. A count that
			//	froze at the limit would make a fault firing once and one firing
			//	every frame produce byte-identical logs, so a gap happening 60
			//	times a second would read exactly like a one-off at boot.
			++e.count;
			return e.count <= limit;
		}
		if (!e.what)
		{
			e.what = what;
			e.count = 1;
			return true;
		}
	}
	//	32 topics is far past what the renderer knows; reaching here is a
	//	wiring bug. Report rather than drop - silence is the failure mode this
	//	table exists to prevent.
	return true;
}

//	The budget above counts OCCURRENCES against one key, so a slot that misses
//	every frame starves the rest: a 12-report budget spent entirely on two
//	recurring slots hides however many others miss once. These diagnostics want
//	one line per distinct slot instead, so they dedupe on the constant name -
//	a shared_str, whose c_str() pointer is stable for the constant's lifetime.
//	Cleared by r5_report_reset with everything else, so a level transition
//	re-arms it rather than reporting the first level's slots forever.
static LPCSTR s_slot_seen[64];

bool r5_slot_once(LPCSTR name)
{
	std::lock_guard<std::mutex> lock(s_report_guard);
	for (LPCSTR& e : s_slot_seen)
	{
		if (e == name)
			return false;
		if (!e)
		{
			e = name;
			return true;
		}
	}
	return false;
}

void r5_report_gap(LPCSTR what)
{
	//	dxdebug MUST short-circuit first: r5_report_once() has the side
	//	effect of marking `what` as seen and spending its budget slot, so
	//	evaluating it while un-instrumented would silently consume the
	//	first occurrence and leave a later -dxdebug run permanently
	//	suppressed for that topic.
	if (RenderDebug::Enabled() && r5_report_once(what))
		RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: %s", what);
}

void r5_report_reset()
{
	std::lock_guard<std::mutex> lock(s_report_guard);
	for (R5_ReportEntry& e : s_reports)
	{
		e.what = nullptr;
		e.count = 0;
	}
	//	The per-slot set is capped; without this it fills during the loading
	//	screen and goes permanently silent, which reads as "no problem".
	for (LPCSTR& e : s_slot_seen)
		e = nullptr;
}
