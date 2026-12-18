// vkGpuPhaseTimer.h : GPU time per render phase, from timestamp queries.
//
// -vkdebug telemetry. Without the flag nothing is created and every call
// returns at its first branch.
//
// A phase is a caller-chosen index below kMaxPhases. Enter and Leave bracket it
// on the frame command buffer and may nest: the time between two stamps goes to
// the innermost phase open between them. BeginFrame and EndFrame bracket the
// frame, so the time no phase covers is reported as well.
//
// A stamp latches once the GPU has finished every command recorded before it.
// A phase is therefore charged for the work it queued, not for the CPU time
// spent recording it, and a phase that records no GPU work reads zero. Results
// are read when the slot comes round again, two frames later, after its
// submission is known complete; nothing here waits on the GPU. A slot whose
// command buffer was never submitted is not read: its queries were never
// reset or written by the GPU, so they hold nothing or an older frame's ticks.

#pragma once

#include "vkHW.h"

class VK_GpuPhaseTimer
{
public:
	static constexpr u32 kMaxPhases = 64;

	struct Totals
	{
		u64 phase_ns[kMaxPhases];
		u64 unattributed_ns; // inside the frame bracket, outside every phase
		u64 frame_ns;
		u32 frames;
		u32 dropped; // frames left out: never executed, or more stamps than a slot holds
	};

	// The slot's previous submission has completed. Folds its stamps into the
	// totals, then starts recording the new frame into the slot. Call outside
	// any render pass; the first call creates the query pools.
	void BeginFrame(VkCommandBuffer cmd, u32 slot);
	void EndFrame();

	void Enter(u32 phase);
	void Leave();

	// The slot's command buffer was submitted. Without this call the slot's
	// stamps are dropped when the slot comes round again.
	void NoteSubmitted(u32 slot);

	// Forgets the frame being recorded and what every slot holds, for a frame
	// loop that is destroyed or created: its command buffers are gone and the
	// submissions that wrote the stamps no longer map to the new timeline.
	// The pools and the totals stay.
	void ClearBookkeeping();

	// The totals since the previous call.
	void TakeTotals(Totals& out);

	// Device teardown, once no command buffer can still name the pools.
	void Destroy();

private:
	static constexpr u32 kStampsPerSlot = 1024;
	static constexpr u32 kMaxDepth = 16;
	// What a stamp marks. Any other value is the phase entered there.
	static constexpr u8 kLeave = 0xFF;
	static constexpr u8 kFrameEdge = 0xFE;

	struct Slot
	{
		VkQueryPool pool = VK_NULL_HANDLE;
		u32 stamps = 0;
		bool overflowed = false;
		bool submitted = false;
		u8 events[kStampsPerSlot];
	};

	enum class State : u8
	{
		Untried,
		Ready,
		Unavailable, // the queue has no timestamps, or the pools could not be made
	};

	bool Create();
	void Harvest(Slot& slot);
	void Stamp(u8 event);

	Slot m_slots[R5_FRAMES_IN_FLIGHT];
	Slot* m_recording = nullptr;
	VkCommandBuffer m_cmd = VK_NULL_HANDLE;
	double m_ns_per_tick = 0.0;
	u64 m_tick_mask = 0;
	State m_state = State::Untried;
	Totals m_totals = {};
};

extern VK_GpuPhaseTimer GpuPhaseTimerVK;

// Enter and Leave around a block.
struct VK_GpuPhaseScope
{
	explicit VK_GpuPhaseScope(u32 phase) { GpuPhaseTimerVK.Enter(phase); }
	~VK_GpuPhaseScope() { GpuPhaseTimerVK.Leave(); }
	VK_GpuPhaseScope(const VK_GpuPhaseScope&) = delete;
	VK_GpuPhaseScope& operator=(const VK_GpuPhaseScope&) = delete;
};
