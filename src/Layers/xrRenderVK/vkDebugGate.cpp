#include "stdafx.h"
#include "vkDebugGate.h"

namespace RenderDebug
{
	std::atomic<u32> g_flags{ 0 };

	void Init()
	{
		const auto& p = Core.ParamsData;
		const bool debug = p.test(ECoreParams::dxdebug) || xrParams::HasFlag("vkdebug");
		const bool validate = p.test(ECoreParams::dxgi_dbg) || xrParams::HasFlag("vkvalidate");

		u32 f = kInit;
		if (debug)
			f |= kEnabled;
		if (validate)
			f |= kValidation;
		//	Any reason to believe a human or a capture tool is looking at the GPU
		//	timeline makes naming worthwhile; none of these reads happen again.
		if (debug || validate || xrParams::HasFlag("gpu_markers") ||
			p.test(ECoreParams::renderdoc) || IsDebuggerPresent() || GetModuleHandleA("renderdoc.dll") != nullptr)
			f |= kMarkers;
		if (xrParams::HasFlag("vkrobust"))
			f |= kRobust;
		if (xrParams::HasFlag("gpu_breadcrumbs"))
			f |= kBreadcrumbs;

		g_flags.fetch_or(f, std::memory_order_relaxed);
	}

	bool Throttled(u32& last_ms, u32 period_ms)
	{
		//	0 in last_ms means "never armed", so a clock that reads 0 is taken as 1 both when stamping and when
		//	measuring; otherwise a call at clock 0 would see a stamp of 1 ahead of the clock and pass again.
		const u32 now = Device.dwTimeGlobal ? Device.dwTimeGlobal : 1;
		if (last_ms != 0 && u32(now - last_ms) < period_ms)
			return false;
		last_ms = now;
		return true;
	}

	//	-----------------------------------------------------------------------
	//	ValidationCensus
	//	-----------------------------------------------------------------------
	bool ValidationCensus::Acquire(bool crash)
	{
		if (!crash)
		{
			while (m_lock.exchange(true, std::memory_order_acquire))
				YieldProcessor();
			return true;
		}
		//	A torn read of a text buffer is better than no crash report.
		for (int i = 0; i < 200; ++i)
		{
			if (!m_lock.exchange(true, std::memory_order_acquire))
				return true;
			YieldProcessor();
		}
		return false;
	}

	static const char* KindName(ValidationCensus::Kind kind)
	{
		switch (kind)
		{
		case ValidationCensus::Kind::Pipeline:   return "pipeline";
		case ValidationCensus::Kind::Descriptor: return "descriptor";
		case ValidationCensus::Kind::Vuid:       return "vuid";
		case ValidationCensus::Kind::Sync:       return "sync";
		default:                                 return "other";
		}
	}

	u32 ValidationCensus::Note(Kind kind, LPCSTR id, LPCSTR scope, LPCSTR text)
	{
		if (!id || !*id)
			id = "n/a";
		if (!scope || !*scope)
			scope = "n/a";
		if (!text)
			text = "";

		u32 copy;
		const bool held = Acquire(false);
		{
			++m_total[u32(kind)];

			Slot* slot = nullptr;
			for (u32 i = 0; i < m_used; ++i)
			{
				if (0 == strncmp(m_slots[i].id, id, sizeof(m_slots[i].id) - 1) &&
				    0 == strncmp(m_slots[i].scope, scope, sizeof(m_slots[i].scope) - 1))
				{
					slot = &m_slots[i];
					break;
				}
			}
			if (!slot && m_used < kSlots)
			{
				slot = &m_slots[m_used++];
				strncpy_s(slot->id, sizeof(slot->id), id, _TRUNCATE);
				strncpy_s(slot->scope, sizeof(slot->scope), scope, _TRUNCATE);
				strncpy_s(slot->first, sizeof(slot->first), text, _TRUNCATE);
				slot->count = 0;
			}
			copy = slot ? ++slot->count : ++m_overflow;

			First& first = m_first[u32(kind)];
			if (!first.seen)
			{
				first.seen = true;
				strncpy_s(first.id, sizeof(first.id), id, _TRUNCATE);
				strncpy_s(first.scope, sizeof(first.scope), scope, _TRUNCATE);
				strncpy_s(first.text, sizeof(first.text), text, _TRUNCATE);
			}
		}
		Release(held);
		return copy;
	}

	void ValidationCensus::Report(bool rows, bool crash, u32 device_lost, u32 surface_lost)
	{
		//	Logging may do synchronous I/O, so every read below copies under the lock and prints after it.
		Summary sum = {};
		{
			const bool held = Acquire(crash);
			for (u32 k = 0; k < kKinds; ++k)
				sum.total[k] = m_total[k];
			sum.used = m_used;
			sum.overflow = m_overflow;
			for (u32 i = 0; i < m_used; ++i)
				if (m_slots[i].count > kCopyCap)
					sum.suppressed += m_slots[i].count - kCopyCap;
			if (m_overflow > kCopyCap)
				sum.suppressed += m_overflow - kCopyCap;
			Release(held);
		}
		const u32 total = sum.total[u32(Kind::Pipeline)] + sum.total[u32(Kind::Descriptor)] +
			sum.total[u32(Kind::Vuid)] + sum.total[u32(Kind::Sync)] + sum.total[u32(Kind::Other)];
		if (crash && !total && !device_lost && !surface_lost)
			return;

		//	Visibility follows VkLogSinkEnabled(), not whether validation was requested: a validation-only run
		//	has diagnostic records off, and RendererLog drops a DedicatedOnly record then, yet that run is the one
		//	that produces validation data. Bounded: the exit summary plus its census rows, never a per-message record.
		const ERendererLogVisibility vis = VkLogSinkEnabled() ? ERendererLogVisibility::DedicatedOnly
		                                                : ERendererLogVisibility::MainAndDedicated;
		RendererLog(ELogCategory::Validation, ELogSeverity::Info, vis,
			"VK validation: %u total | %u vuid, %u sync, %u pipeline, %u descriptor, %u device_lost, %u other"
			" | %u surface_lost (WSI, surface+swapchain recovery attempted, not necessarily successful)",
			total, sum.total[u32(Kind::Vuid)], sum.total[u32(Kind::Sync)], sum.total[u32(Kind::Pipeline)],
			sum.total[u32(Kind::Descriptor)], device_lost, sum.total[u32(Kind::Other)], surface_lost);
		if (!rows)
			return;

		RendererLog(ELogCategory::Validation, ELogSeverity::Info, vis,
			"VK vuid census totals: unique %u/%u | printed copies suppressed %u | table_overflow %u",
			sum.used, kSlots, sum.suppressed, sum.overflow);

		//	A crash-path snapshot may have been taken without the lock, so m_used is not trusted as an index bound.
		if (sum.used > kSlots)
			sum.used = kSlots;

		//	One row per (VUID, scope) pair with its own count, then that row's first message. A bare per-VUID
		//	total cannot say which pass owns a class; these are whole-run occurrence totals for the pair, not
		//	rates, and they sum per id to what a per-VUID census would have printed.
		for (u32 i = 0; i < sum.used; ++i)
		{
			Slot row;
			const bool held = Acquire(crash);
			row = m_slots[i];
			Release(held);
			//	The crash path copies without the lock, so the text may be torn: keep it terminated.
			row.id[sizeof(row.id) - 1] = 0;
			row.scope[sizeof(row.scope) - 1] = 0;
			row.first[sizeof(row.first) - 1] = 0;
			RendererLog(ELogCategory::Validation, ELogSeverity::Info, vis,
				"VK vuid census: %s [%s] x%u", row.id, row.scope, row.count);
			RendererLog(ELogCategory::Validation, ELogSeverity::Info, vis,
				"VK vuid first: %s [%s] %s", row.id, row.scope, row.first[0] ? row.first : "n/a");
		}

		//	One example per kind: what the (id, scope) rows cannot say, since they are ordered by first
		//	appearance of the pair and carry no kind.
		for (u32 k = 0; k < kKinds; ++k)
		{
			First first;
			const bool held = Acquire(crash);
			first = m_first[k];
			Release(held);
			if (!first.seen)
				continue;
			first.id[sizeof(first.id) - 1] = 0;
			first.scope[sizeof(first.scope) - 1] = 0;
			first.text[sizeof(first.text) - 1] = 0;
			RendererLog(ELogCategory::Validation, ELogSeverity::Info, vis,
				"VK validation first: %s | %s [%s] %s", KindName(Kind(k)), first.id, first.scope,
				first.text[0] ? first.text : "n/a");
		}
	}

	ValidationCensus& Census()
	{
		static ValidationCensus census;
		return census;
	}

	void OnCrash(u32 device_lost, u32 surface_lost)
	{
		Census().Report(true, true, device_lost, surface_lost);
	}
}
