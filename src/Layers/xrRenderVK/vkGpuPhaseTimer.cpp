// vkGpuPhaseTimer.cpp : see vkGpuPhaseTimer.h.

#include "stdafx.h"
#include "vkGpuPhaseTimer.h"
#include "vkDebugGate.h"
#include "vkLog.h"

VK_GpuPhaseTimer GpuPhaseTimerVK;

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
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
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
		if (VK_SUCCESS != vkCreateQueryPool(HWVK.device, &ci, nullptr, &slot.pool))
		{
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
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
	{
		slot.stamps = 0;
		slot.overflowed = false;
		slot.submitted = false;
	}
	m_recording = nullptr;
	m_cmd = VK_NULL_HANDLE;
}

void VK_GpuPhaseTimer::Stamp(u8 event)
{
	Slot& slot = *m_recording;
	if (kStampsPerSlot == slot.stamps)
	{
		slot.overflowed = true;
		return;
	}
	slot.events[slot.stamps] = event;
	vkCmdWriteTimestamp2(m_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, slot.pool, slot.stamps);
	++slot.stamps;
}

void VK_GpuPhaseTimer::Harvest(Slot& slot)
{
	const u32 count = slot.stamps;
	const bool submitted = slot.submitted;
	slot.stamps = 0;
	slot.submitted = false;
	if (count < 2)
		return;
	if (slot.overflowed || !submitted)
	{
		++m_totals.dropped;
		return;
	}

	//	No WAIT flag. The submission that wrote these has completed, so the values are there; a command buffer that
	//	was recorded and never executed leaves them unavailable, and VK_NOT_READY drops that frame.
	u64 ticks[kStampsPerSlot];
	if (VK_SUCCESS != vkGetQueryPoolResults(HWVK.device, slot.pool, 0, count, count * sizeof(u64), ticks, sizeof(u64),
	                                        VK_QUERY_RESULT_64_BIT))
	{
		++m_totals.dropped;
		return;
	}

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
		else if (kFrameEdge != event)
		{
			if (depth < kMaxDepth)
				open[depth] = event;
			++depth;
		}

		const u64 ns = u64(double((ticks[i + 1] - ticks[i]) & m_tick_mask) * m_ns_per_tick);
		m_totals.frame_ns += ns;
		if (depth)
			m_totals.phase_ns[open[(depth < kMaxDepth ? depth : kMaxDepth) - 1]] += ns;
		else
			m_totals.unattributed_ns += ns;
	}
	++m_totals.frames;
}

void VK_GpuPhaseTimer::BeginFrame(VkCommandBuffer cmd, u32 slot_index)
{
	if (!RenderDebug::Enabled())
		return;
	if (State::Untried == m_state)
		m_state = Create() ? State::Ready : State::Unavailable;
	if (State::Ready != m_state)
		return;

	Slot& slot = m_slots[slot_index];
	Harvest(slot);
	slot.overflowed = false;
	//	A query has to be reset before it is written again.
	vkCmdResetQueryPool(cmd, slot.pool, 0, kStampsPerSlot);
	m_recording = &slot;
	m_cmd = cmd;
	Stamp(kFrameEdge);
}

void VK_GpuPhaseTimer::EndFrame()
{
	if (!m_recording)
		return;
	Stamp(kFrameEdge);
	m_recording = nullptr;
	m_cmd = VK_NULL_HANDLE;
}

void VK_GpuPhaseTimer::Enter(u32 phase)
{
	VERIFY(phase < kMaxPhases);
	if (m_recording)
		Stamp(u8(phase));
}

void VK_GpuPhaseTimer::Leave()
{
	if (m_recording)
		Stamp(kLeave);
}

void VK_GpuPhaseTimer::TakeTotals(Totals& out)
{
	out = m_totals;
	m_totals = {};
}
