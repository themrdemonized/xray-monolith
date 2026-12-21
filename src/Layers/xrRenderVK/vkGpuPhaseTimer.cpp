// vkGpuPhaseTimer.cpp : see vkGpuPhaseTimer.h.

#include "stdafx.h"
#include "vkGpuPhaseTimer.h"
#include "vkDebugGate.h"
#include "vkLog.h"
#include "../xrRender/GpuTimeline.h"
#include "../xrRender/xrRender_console.h"

VK_GpuPhaseTimer GpuPhaseTimerVK;

namespace
{
//	Device-local heap against its budget, and the host heaps as the non-local side.
gpu_timeline::VramInfo QueryVram()
{
	gpu_timeline::VramInfo info = {};
	if (VK_NULL_HANDLE == HWVK.vma_allocator || VK_NULL_HANDLE == HWVK.physical_device)
		return info;

	VkPhysicalDeviceMemoryProperties props{};
	vkGetPhysicalDeviceMemoryProperties(HWVK.physical_device, &props);
	VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
	vmaGetHeapBudgets(HWVK.vma_allocator, budgets);
	for (u32 h = 0; h < props.memoryHeapCount; ++h)
	{
		if (h == HWVK.device_local_heap_index)
		{
			info.local_usage = budgets[h].usage;
			info.local_budget = budgets[h].budget;
		}
		else if (!(props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT))
		{
			info.nonlocal_usage += budgets[h].usage;
			info.nonlocal_budget += budgets[h].budget;
		}
	}
	info.valid = true;
	return info;
}

const bool s_registered = []() {
	gpu_timeline::Backend backend;
	backend.query_vram = QueryVram;
	gpu_timeline::SetBackend(backend);
	return true;
}();
} // namespace

bool VK_GpuPhaseTimer::Create()
{
	u32 family_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(HWVK.physical_device, &family_count, nullptr);
	xr_vector<VkQueueFamilyProperties> families(family_count);
	vkGetPhysicalDeviceQueueFamilyProperties(HWVK.physical_device, &family_count, families.data());

	const u32 valid_bits =
		HWVK.queue_family_graphics < family_count ? families[HWVK.queue_family_graphics].timestampValidBits : 0;
	const float period = HWVK.physical_device_props.limits.timestampPeriod;
	if (0 == valid_bits || period <= 0.f)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		      "VK gpu timer: the graphics queue has no timestamps - no GPU phase times");
		return false;
	}
	//	A counter narrower than 64 bits wraps; the mask makes a difference across the wrap come out right.
	m_tick_mask = valid_bits >= 64 ? ~u64(0) : (u64(1) << valid_bits) - 1;
	m_ns_per_tick = double(period);

	VkQueryPoolCreateInfo ci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
	ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
	ci.queryCount = kStampsPerSlot;
	for (Slot& slot : m_slots)
	{
		slot.scopes.reserve(256);
		if (VK_SUCCESS != vkCreateQueryPool(HWVK.device, &ci, nullptr, &slot.pool))
		{
			RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
			      "VK gpu timer: vkCreateQueryPool failed - no GPU phase times");
			Destroy();
			return false;
		}
	}
	return true;
}

void VK_GpuPhaseTimer::Destroy()
{
	for (Slot& slot : m_slots)
	{
		if (slot.pool)
			vkDestroyQueryPool(HWVK.device, slot.pool, nullptr);
		slot = Slot();
	}
	m_recording = nullptr;
	m_cmd = VK_NULL_HANDLE;
	m_thread = 0;
	m_open_depth = 0;
	m_totals = {};
	m_state = State::Untried;
}

void VK_GpuPhaseTimer::NoteSubmitted(u32 slot)
{
	if (State::Ready == m_state && slot < R5_FRAMES_IN_FLIGHT)
		m_slots[slot].submitted = true;
}

void VK_GpuPhaseTimer::ClearBookkeeping()
{
	for (Slot& slot : m_slots)
		Discard(slot);
	m_recording = nullptr;
	m_cmd = VK_NULL_HANDLE;
	m_thread = 0;
	m_open_depth = 0;
}

void VK_GpuPhaseTimer::Discard(Slot& slot)
{
	slot.stamps = 0;
	slot.overflowed = false;
	slot.submitted = false;
	slot.scopes.clear();
}

u32 VK_GpuPhaseTimer::Stamp(u8 event)
{
	Slot& slot = *m_recording;
	if (kStampsPerSlot == slot.stamps)
	{
		slot.overflowed = true;
		return kNoStamp;
	}
	slot.events[slot.stamps] = event;
	vkCmdWriteTimestamp2(m_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, slot.pool, slot.stamps);
	return slot.stamps++;
}

u32 VK_GpuPhaseTimer::OpenScope(LPCWSTR name, u32 stamp)
{
	if (kNoStamp == stamp)
	{
		gpu_timeline::NoteDrop(gpu_timeline::Drop::Scope);
		return gpu_timeline::no_scope;
	}
	u32 parent = gpu_timeline::no_scope;
	for (u32 d = _min(m_open_depth, kMaxDepth); d && gpu_timeline::no_scope == parent; --d)
		parent = m_open[d - 1];

	Slot& slot = *m_recording;
	const u32 index = u32(slot.scopes.size());
	slot.scopes.push_back({name, parent, stamp, kNoStamp, CPU::QPC(), 0, RCache.stat.calls, RCache.stat.polys, RCache.stat.verts});
	return index;
}

void VK_GpuPhaseTimer::CloseScope(u32 scope, u32 stamp)
{
	Scope& s = m_recording->scopes[scope];
	s.end = stamp;
	s.cpu_end = CPU::QPC();
	s.draws = RCache.stat.calls - s.draws;
	s.polys = RCache.stat.polys - s.polys;
	s.verts = RCache.stat.verts - s.verts;
}

void VK_GpuPhaseTimer::Push(u32 scope)
{
	if (m_open_depth < kMaxDepth)
		m_open[m_open_depth] = scope;
	++m_open_depth;
}

u32 VK_GpuPhaseTimer::Pop()
{
	if (!m_open_depth)
		return gpu_timeline::no_scope;
	--m_open_depth;
	return m_open_depth < kMaxDepth ? m_open[m_open_depth] : gpu_timeline::no_scope;
}

void VK_GpuPhaseTimer::Harvest(Slot& slot)
{
	const u32 count = slot.stamps;
	const bool submitted = slot.submitted;
	slot.stamps = 0;
	slot.submitted = false;
	if (count < 2)
	{
		slot.scopes.clear();
		return;
	}
	if (slot.overflowed || !submitted)
	{
		m_totals.dropped += slot.totals;
		if (slot.timeline)
			gpu_timeline::NoteDrop(gpu_timeline::Drop::Unready);
		slot.scopes.clear();
		return;
	}

	//	No WAIT flag. The submission that wrote these has completed, so the values are there; a command buffer that
	//	was recorded and never executed leaves them unavailable, and VK_NOT_READY drops that frame.
	u64 ticks[kStampsPerSlot];
	if (VK_SUCCESS != vkGetQueryPoolResults(HWVK.device, slot.pool, 0, count, count * sizeof(u64), ticks, sizeof(u64),
	                                        VK_QUERY_RESULT_64_BIT))
	{
		m_totals.dropped += slot.totals;
		if (slot.timeline)
			gpu_timeline::NoteDrop(gpu_timeline::Drop::Unready);
		slot.scopes.clear();
		return;
	}

	if (slot.timeline)
		SubmitTimeline(slot, ticks, count);
	slot.scopes.clear();
	if (!slot.totals)
		return;

	//	Replay the stamps as a stack of open phases. The interval after stamp i belongs to whatever is innermost once
	//	stamp i has taken effect.
	u8 open[kMaxDepth];
	u32 depth = 0;
	for (u32 i = 0; i + 1 < count; ++i)
	{
		const u8 event = slot.events[i];
		if (kLeave == event)
		{
			if (depth)
				--depth;
		}
		else if (kFrameEdge != event && kMark != event && kPartEnd != event && kPartBegin != event)
		{
			if (depth < kMaxDepth)
				open[depth] = event;
			++depth;
		}

		const u64 ns = u64(double((ticks[i + 1] - ticks[i]) & m_tick_mask) * m_ns_per_tick);
		if (kPartEnd == event)
		{
			m_totals.part_gap_ns += ns;
			++m_totals.parts;
		}
		m_totals.frame_ns += ns;
		if (depth)
			m_totals.phase_ns[open[(depth < kMaxDepth ? depth : kMaxDepth) - 1]] += ns;
		else
			m_totals.unattributed_ns += ns;
	}
	++m_totals.frames;
}

//	Resolves the slot's scopes to milliseconds from its first stamp. Stamps are written in order and each waits for
//	everything before it, so a later index never reads earlier.
void VK_GpuPhaseTimer::SubmitTimeline(const Slot& slot, const u64* ticks, u32 count)
{
	const double ms_per_tick = m_ns_per_tick * 1e-6;
	auto at = [&](u32 stamp) { return double((ticks[stamp] - ticks[0]) & m_tick_mask) * ms_per_tick; };

	static xr_vector<gpu_timeline::ResolvedScope> out;
	out.clear();
	for (const Scope& s : slot.scopes)
	{
		const double begin = at(s.begin);
		out.push_back({s.name, s.parent, begin, _max(begin, at(kNoStamp == s.end ? count - 1 : s.end)), s.cpu_begin, s.cpu_end,
			s.draws, s.polys, s.verts, nullptr});
	}

	gpu_timeline::ResolvedFrame frame = {};
	frame.frame = slot.frame;
	frame.bracketed = slot.ended;
	frame.span = at(count - 1);
	frame.cpu_begin = slot.cpu_begin;
	frame.cpu_end = slot.cpu_end;
	frame.scopes = out.data();
	frame.scope_count = u32(out.size());
	gpu_timeline::SubmitResolvedFrame(frame);
}

void VK_GpuPhaseTimer::BeginFrame(VkCommandBuffer cmd, u32 slot_index)
{
	const bool totals = RenderDebug::Enabled();
	const bool timeline = 0 != ps_r__gpu_timeline;
	if (!totals && !timeline)
	{
		//	Frames recorded while a flag was on must not surface when it comes back on.
		if (State::Ready == m_state)
			Discard(m_slots[slot_index]);
		return;
	}
	if (State::Untried == m_state)
		m_state = Create() ? State::Ready : State::Unavailable;
	if (State::Ready != m_state)
		return;

	Slot& slot = m_slots[slot_index];
	Harvest(slot);
	gpu_timeline::ServiceRequests();
	slot.overflowed = false;
	slot.ended = false;
	slot.totals = totals;
	slot.timeline = timeline;
	slot.frame = Device.dwFrame;
	slot.cpu_begin = CPU::QPC();
	slot.cpu_end = 0;
	m_open_depth = 0;
	//	A query has to be reset before it is written again.
	vkCmdResetQueryPool(cmd, slot.pool, 0, kStampsPerSlot);
	m_recording = &slot;
	m_cmd = cmd;
	m_thread = GetCurrentThreadId();
	++m_frame_gen;
	Stamp(kFrameEdge);
}

void VK_GpuPhaseTimer::RebindCommandBuffer(VkCommandBuffer cmd)
{
	if (m_recording && GetCurrentThreadId() == m_thread)
		m_cmd = cmd;
}

void VK_GpuPhaseTimer::NotePartBoundary(bool end)
{
	if (m_recording && GetCurrentThreadId() == m_thread)
		Stamp(end ? kPartEnd : kPartBegin);
}

void VK_GpuPhaseTimer::EndFrame()
{
	if (!m_recording)
		return;
	Slot& slot = *m_recording;
	const u32 stamp = Stamp(kFrameEdge);
	slot.ended = true;
	slot.cpu_end = CPU::QPC();
	//	A scope still open runs to the end of the frame.
	for (u32 d = _min(m_open_depth, kMaxDepth); d--;)
		if (gpu_timeline::no_scope != m_open[d] && kNoStamp != stamp)
			CloseScope(m_open[d], stamp);
	m_open_depth = 0;
	m_recording = nullptr;
	m_cmd = VK_NULL_HANDLE;
	m_thread = 0;
}

void VK_GpuPhaseTimer::Enter(u32 phase, LPCWSTR name)
{
	VERIFY(phase < kMaxPhases);
	if (!m_recording)
		return;
	if (GetCurrentThreadId() != m_thread)
	{
		if (name)
			gpu_timeline::NoteDrop(gpu_timeline::Drop::Foreign);
		return;
	}
	const u32 stamp = Stamp(u8(phase));
	u32 scope = gpu_timeline::no_scope;
	if (name && m_recording->timeline && m_open_depth < kMaxDepth)
		scope = OpenScope(name, stamp);
	Push(scope);
}

void VK_GpuPhaseTimer::Leave()
{
	if (!m_recording || GetCurrentThreadId() != m_thread)
		return;
	const u32 stamp = Stamp(kLeave);
	const u32 scope = Pop();
	if (gpu_timeline::no_scope != scope && kNoStamp != stamp)
		CloseScope(scope, stamp);
}

u32 VK_GpuPhaseTimer::BeginScope(LPCWSTR name)
{
	if (!m_recording)
		return gpu_timeline::no_scope;
	if (GetCurrentThreadId() != m_thread)
	{
		gpu_timeline::NoteDrop(gpu_timeline::Drop::Foreign);
		return gpu_timeline::no_scope;
	}
	if (!m_recording->timeline)
		return gpu_timeline::no_scope;
	if (m_open_depth >= kMaxDepth)
	{
		gpu_timeline::NoteDrop(gpu_timeline::Drop::Scope);
		return gpu_timeline::no_scope;
	}
	const u32 scope = OpenScope(name, Stamp(kMark));
	if (gpu_timeline::no_scope == scope)
		return gpu_timeline::no_scope;
	Push(scope);
	return ((m_frame_gen & kHandleGenMask) << kHandleIndexBits) | scope;
}

void VK_GpuPhaseTimer::EndScope(u32 handle)
{
	if (gpu_timeline::no_scope == handle || !m_recording)
		return;
	if (GetCurrentThreadId() != m_thread)
	{
		gpu_timeline::NoteDrop(gpu_timeline::Drop::Foreign);
		return;
	}
	if ((handle >> kHandleIndexBits) != (m_frame_gen & kHandleGenMask))
		return;
	const u32 scope = handle & kHandleIndexMask;
	if (scope >= m_recording->scopes.size() || kNoStamp != m_recording->scopes[scope].end)
		return;
	const u32 stamp = Stamp(kMark);
	if (kNoStamp == stamp)
		return;
	//	Scopes nest, so the one closing is on top; a scope a caller leaked above it ends here too.
	while (m_open_depth)
	{
		const u32 top = Pop();
		if (top == scope)
			break;
		if (gpu_timeline::no_scope != top)
			CloseScope(top, stamp);
	}
	CloseScope(scope, stamp);
}

void VK_GpuPhaseTimer::TakeTotals(Totals& out)
{
	out = m_totals;
	m_totals = {};
}
