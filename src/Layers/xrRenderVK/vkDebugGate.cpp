#include "stdafx.h"
#include "vkDebugGate.h"

namespace RenderDebug
{
	std::atomic<u32> g_flags{ 0 };

	static bool IsSeparator(char c)
	{
		return c == ' ' || c == '\t';
	}

	//	True when `params` holds a token that is `name` once its leading dashes
	//	are stripped. Both are lowercase: Core.Params is lowercased at startup.
	static bool HasFlag(const char* params, const char* name)
	{
		const size_t length = xr_strlen(name);
		const char* p = params;
		while (*p)
		{
			while (IsSeparator(*p))
				++p;
			const char* end = p;
			while (*end && !IsSeparator(*end))
				++end;
			if (*p == '-')
			{
				const char* word = p;
				while (word < end && *word == '-')
					++word;
				if (size_t(end - word) == length && strncmp(word, name, length) == 0)
					return true;
			}
			p = end;
		}
		return false;
	}

	void Init()
	{
		const auto& p = Core.ParamsData;
		const char* params = Core.Params ? Core.Params : "";
		const bool debug = p.test(ECoreParams::dxdebug) || HasFlag(params, "dxdebug") || HasFlag(params, "vkdebug");
		const bool validate = p.test(ECoreParams::dxgi_dbg) || HasFlag(params, "dxgi-dbg") ||
			HasFlag(params, "dxgi_dbg") || HasFlag(params, "vkvalidate");

		u32 f = kInit;
		if (debug)
			f |= kEnabled;
		if (validate)
			f |= kValidation;
		//	Any reason to believe a human or a capture tool is looking at the GPU
		//	timeline makes naming worthwhile; none of these reads happen again.
		if (debug || validate || HasFlag(params, "gpu-markers") || HasFlag(params, "gpu_markers") ||
			p.test(ECoreParams::renderdoc) || IsDebuggerPresent() || GetModuleHandleA("renderdoc.dll") != nullptr)
			f |= kMarkers;
		if (HasFlag(params, "vkapi13"))
			f |= kApi13;
		if (HasFlag(params, "vkrobust"))
			f |= kRobust;
		if (HasFlag(params, "gpu_breadcrumbs") || HasFlag(params, "gpu-breadcrumbs"))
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
	void ValidationCensus::Lock()
	{
		while (m_lock.exchange(true, std::memory_order_acquire))
			YieldProcessor();
	}

	bool ValidationCensus::TryLockBounded()
	{
		for (int i = 0; i < 200; ++i)
		{
			if (!m_lock.exchange(true, std::memory_order_acquire))
				return true;
			YieldProcessor();
		}
		return false;
	}

	static const char* BucketName(u32 b)
	{
		static const char* const names[ValidationCensus::kBuckets] =
			{ "corruption", "error", "warning", "info", "message" };
		return b < ValidationCensus::kBuckets ? names[b] : "?";
	}

	static ELogSeverity BucketSeverity(u32 b)
	{
		switch (b)
		{
		case ValidationCensus::Corruption:
		case ValidationCensus::Error: return ELogSeverity::Error;
		case ValidationCensus::Warning: return ELogSeverity::Warning;
		case ValidationCensus::Info: return ELogSeverity::Info;
		default: return ELogSeverity::Trace;
		}
	}

	bool ValidationCensus::Note(Bucket bucket, u32 id, LPCSTR scope, LPCSTR text, bool emit)
	{
		if (bucket >= kBuckets)
			bucket = Message;
		if (!scope)
			scope = "-";
		if (!text)
			text = "";

		bool log_it = false;
		u32 copy = 0;
		Lock();
		{
			++m_total[bucket];

			Slot* slot = nullptr;
			for (u32 i = 0; i < m_used; ++i)
			{
				if (m_slots[i].id == id && strncmp(m_slots[i].scope, scope, sizeof(m_slots[i].scope) - 1) == 0)
				{
					slot = &m_slots[i];
					break;
				}
			}
			if (!slot && m_used < kSlots)
			{
				slot = &m_slots[m_used++];
				slot->id = id;
				slot->count = 0;
				slot->bucket = bucket;
				strncpy_s(slot->scope, sizeof(slot->scope), scope, _TRUNCATE);
			}

			if (slot)
			{
				copy = ++slot->count;
			}
			else
			{
				//	Table full: unseen keys share one budget instead of each getting six.
				copy = ++m_overflow;
			}
			log_it = copy <= kCopyCap;

			First& first = m_first[bucket];
			if (m_total[bucket] == 1)
			{
				first.id = id;
				strncpy_s(first.scope, sizeof(first.scope), scope, _TRUNCATE);
				strncpy_s(first.text, sizeof(first.text), text, _TRUNCATE);
			}
		}
		Unlock();

		if (log_it && emit)
		{
			//	PreferDedicated: -dxgi-dbg does not imply -dxdebug, so diagnostic
			//	records may be off; a validation message must still be printed.
			VkLog(ELogCategory::Validation, BucketSeverity(bucket), ERendererLogVisibility::PreferDedicated,
				"validation %s id=%u scope=\"%s\" copy %u/%u: %s",
				BucketName(bucket), id, scope, copy, kCopyCap, text);
		}
		return log_it;
	}

	void ValidationCensus::Report(bool final)
	{
		//	Logging may do synchronous I/O and re-enter Note() through the info queue,
		//	so the lock only covers the copy; the log lines are written after it.
		Snapshot snapshot;
		if (final)
		{
			//	Crash handlers cannot wait on a lock the crashing thread may hold:
			//	try for a bounded while, then read unlocked. A torn read of a text
			//	buffer is better than no report.
			const bool locked = TryLockBounded();
			snapshot = TakeSnapshotLocked(true);
			if (locked)
				Unlock();
		}
		else
		{
			Lock();
			snapshot = TakeSnapshotLocked(false);
			Unlock();
		}
		Emit(snapshot);
	}

	ValidationCensus::Snapshot ValidationCensus::TakeSnapshotLocked(bool final)
	{
		Snapshot snapshot;
		snapshot.final = final;

		u32 total = 0;
		for (u32 b = 0; b < kBuckets; ++b)
		{
			snapshot.total[b] = m_total[b];
			total += m_total[b];
		}
		if (total == m_reported_total && !(final && total))
			return snapshot;
		m_reported_total = total;
		snapshot.due = true;

		snapshot.used = m_used;
		snapshot.overflow = m_overflow;
		for (u32 i = 0; i < m_used; ++i)
			if (m_slots[i].count > kCopyCap)
				snapshot.suppressed += m_slots[i].count - kCopyCap;
		if (m_overflow > kCopyCap)
			snapshot.suppressed += m_overflow - kCopyCap;

		if (!final)
			return snapshot;

		for (u32 b = 0; b < kBuckets; ++b)
			snapshot.first[b] = m_first[b];

		//	The noisiest keys, worst first; three is enough to name the culprit.
		const Slot* ranked[kNoisiest] = {};
		for (u32 rank = 0; rank < kNoisiest; ++rank)
		{
			const Slot* worst = nullptr;
			for (u32 i = 0; i < m_used; ++i)
			{
				const Slot& s = m_slots[i];
				if (s.count <= kCopyCap || (worst && s.count <= worst->count))
					continue;
				bool taken = false;
				for (u32 r = 0; r < rank; ++r)
					taken |= (&s == ranked[r]);
				if (!taken)
					worst = &s;
			}
			if (!worst)
				break;
			ranked[rank] = worst;
			snapshot.noisiest[rank] = *worst;
			++snapshot.noisiest_count;
		}
		return snapshot;
	}

	void ValidationCensus::Emit(const Snapshot& snapshot)
	{
		if (!snapshot.due)
			return;

		VkLog(ELogCategory::Validation, ELogSeverity::Info, ERendererLogVisibility::PreferDedicated,
			"validation census%s: corruption %u error %u warning %u info %u message %u | unique %u/%u"
			" | suppressed %u | table_overflow %u",
			snapshot.final ? " (final)" : "",
			snapshot.total[Corruption], snapshot.total[Error], snapshot.total[Warning], snapshot.total[Info],
			snapshot.total[Message], snapshot.used, kSlots, snapshot.suppressed, snapshot.overflow);

		if (!snapshot.final)
			return;

		for (u32 b = 0; b < kBuckets; ++b)
		{
			if (!snapshot.total[b])
				continue;
			const First& f = snapshot.first[b];
			VkLog(ELogCategory::Validation, BucketSeverity(b), ERendererLogVisibility::PreferDedicated,
				"validation first %s: id=%u scope=\"%s\": %s", BucketName(b), f.id, f.scope, f.text);
		}

		for (u32 rank = 0; rank < snapshot.noisiest_count; ++rank)
		{
			const Slot& worst = snapshot.noisiest[rank];
			VkLog(ELogCategory::Validation, ELogSeverity::Info, ERendererLogVisibility::PreferDedicated,
				"validation noisiest #%u: %s id=%u scope=\"%s\" x%u",
				rank + 1, BucketName(worst.bucket), worst.id, worst.scope, worst.count);
		}
	}

	ValidationCensus& Census()
	{
		static ValidationCensus census;
		return census;
	}

	void OnCrash()
	{
		Census().Report(true);
	}
}
