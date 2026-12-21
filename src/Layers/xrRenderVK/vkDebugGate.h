#pragma once
//	Diagnostics surface for the Vulkan renderer: cached command-line gates, a
//	throttle and a (VUID, scope) validation census.
//
//	Every gate is a cached-flag test: the process command line is parsed once,
//	on first use, and no call below reads a clock, a timer or a parameter string
//	afterwards.
//
//	The gates are deliberately orthogonal, mirroring the command-line contract:
//	  Enabled()              -dxdebug, -vkdebug     timing-representative telemetry
//	  ValidationEnabled()    -dxgi-dbg, -vkvalidate API validation layers (slow by design)
//	  MarkersEnabled()       -gpu-markers, -gpu_markers, -renderdoc, or any of: dxdebug,
//	                         dxgi_dbg, a debugger, renderdoc.dll. Says "naming GPU
//	                         objects is worthwhile".
//	  RobustRequested()      -vkrobust              request robustBufferAccess
//	  BreadcrumbsRequested() -gpu_breadcrumbs,      GPU crash breadcrumbs
//	                         -gpu-breadcrumbs
//	Flags are matched by xrParams::HasFlag: a whole command-line token after its
//	leading dashes, '-' and '_' interchangeable, so -flag and --flag both count
//	and -flagx does not.

#include <atomic>
#include "vkLog.h"

namespace RenderDebug
{
	enum : u32
	{
		kInit        = 0x80000000u,	//	parameters sampled
		kEnabled     = 1u << 0,
		kValidation  = 1u << 1,
		kMarkers     = 1u << 2,
		kRobust      = 1u << 3,
		kBreadcrumbs = 1u << 4
	};

	extern std::atomic<u32> g_flags;
	void Init();	//	idempotent, benign if two threads race the first call

	inline u32 Flags()
	{
		u32 f = g_flags.load(std::memory_order_relaxed);
		if (!(f & kInit))
		{
			Init();
			f = g_flags.load(std::memory_order_relaxed);
		}
		return f;
	}

	inline bool Enabled()           { return (Flags() & kEnabled) != 0; }
	inline bool ValidationEnabled() { return (Flags() & kValidation) != 0; }
	inline bool MarkersEnabled()    { return (Flags() & kMarkers) != 0; }
	inline bool RobustRequested()   { return (Flags() & kRobust) != 0; }
	inline bool BreadcrumbsRequested() { return (Flags() & kBreadcrumbs) != 0; }

	//	Wrap-safe throttle on the engine clock (Device.dwTimeGlobal, milliseconds).
	//	True at most once per period_ms for a given last_ms; a zero last_ms means
	//	"never fired", so the first call always passes.
	bool Throttled(u32& last_ms, u32 period_ms);

	//	Validation messages grouped by (VUID string, scope). Each key counts every occurrence, but callers
	//	print only its first kCopyCap copies (Note returns the occurrence number); the first message of every
	//	kind is latched for the final report. Thread-safe: the validation layer calls back from whichever thread
	//	made the offending call, and the crash handler reads it with a bounded try-lock.
	class ValidationCensus
	{
	public:
		//	Mutually exclusive bucket of one message. The caller classifies; the census only counts.
		enum class Kind : u32 { Pipeline, Descriptor, Vuid, Sync, Other, kCount };
		static constexpr u32 kKinds   = u32(Kind::kCount);
		static constexpr u32 kSlots   = 64;
		static constexpr u32 kCopyCap = 6;

		//	id is the layer's pMessageIdName; a null or empty id and a null scope are recorded as "n/a".
		//	Returns the 1-based occurrence number of the (id, scope) key. A key that finds no free slot shares
		//	one overflow count with every other such key, so a full table suppresses instead of flooding.
		u32 Note(Kind kind, LPCSTR id, LPCSTR scope, LPCSTR text);

		//	One summary line, then with `rows` one line pair per (id, scope) key and the first message of every
		//	kind. device_lost / surface_lost belong to the device and are only printed. crash == true takes a
		//	bounded try-lock instead of waiting (the crashing thread may hold it) and prints nothing when no
		//	message was ever noted.
		void Report(bool rows, bool crash, u32 device_lost, u32 surface_lost);

	private:
		struct Slot
		{
			char id[96];
			char scope[48];
			char first[192];	//	earliest message text of the key
			u32 count;
		};
		struct First
		{
			bool seen;
			char id[96];
			char scope[48];
			char text[192];
		};
		struct Summary
		{
			u32 total[kKinds];
			u32 used;
			u32 overflow;
			u32 suppressed;
		};

		Slot  m_slots[kSlots] = {};
		First m_first[kKinds] = {};
		u32   m_total[kKinds] = {};
		u32   m_used = 0;
		u32   m_overflow = 0;	//	occurrences whose key found no free slot
		std::atomic<bool> m_lock{ false };

		//	Lock waits; a crash acquire tries for a bounded while. Returns whether the lock is held, which
		//	is what Release must be given.
		bool Acquire(bool crash);
		void Release(bool held) { if (held) m_lock.store(false, std::memory_order_release); }
	};

	ValidationCensus& Census();

	//	Crash-handler body: prints the final census. Takes no engine locks.
	void OnCrash(u32 device_lost, u32 surface_lost);
}
