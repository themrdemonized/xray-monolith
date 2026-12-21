// vkGpuPhaseTimer.h : GPU time per render phase, from timestamp queries.
//
// Runs while -vkdebug is on or the gpu_timeline window records (r__gpu_timeline). With
// neither, nothing is created and every call returns at its first branch.
//
// A phase is a caller-chosen index below kMaxPhases. Enter and Leave bracket it
// on the frame command buffer and may nest: the time between two stamps goes to
// the innermost phase open between them. BeginFrame and EndFrame bracket the
// frame, so the time no phase covers is reported as well.
//
// While r__gpu_timeline records, every Enter given a name and every BeginScope
// also opens a timeline scope on the same stamps, with the CPU time and the
// RCache counts around it. The frame's scopes go to the gpu_timeline window
// when the slot is read.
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
		// Sum over the frames of the GPU time between a part's last stamp and the next part's first one
		u64 part_gap_ns;
		u32 frames;
		// Part boundaries seen in those frames; a frame of N parts has N - 1
		u32 parts;
		u32 dropped; // frames left out: never executed, or more stamps than a slot holds
	};

	// The slot's previous submission has completed. Folds its stamps into the
	// totals and the timeline, then starts recording the new frame into the
	// slot. Call outside any render pass; the first call creates the query pools.
	void BeginFrame(VkCommandBuffer cmd, u32 slot);
	void EndFrame();

	// A frame submitted in parts (VK_FrameLoop::SubmitPart) records the later parts into other command
	// buffers: RebindCommandBuffer points the following stamps at the new one. NotePartBoundary writes the
	// stamp that ends a part (end) or starts the next (!end), so the time between the two is reported as the
	// part gap. Both are dropped from any thread but the one that began the frame.
	void RebindCommandBuffer(VkCommandBuffer cmd);
	void NotePartBoundary(bool end);
	// Phases and scopes open on the recording frame; zero means a part boundary may be written here.
	u32 OpenDepth() const { return m_open_depth; }

	// `name` must outlive the process, it is the timeline scope's label.
	void Enter(u32 phase, LPCWSTR name = nullptr);
	void Leave();

	// A timeline scope without a phase. Returns gpu_timeline::no_scope when
	// nothing records it, which EndScope accepts. The handle names the frame it
	// was begun in: EndScope ignores one from an earlier frame. Every call that
	// writes a stamp belongs to the thread that called BeginFrame; any other
	// thread's call is dropped.
	u32 BeginScope(LPCWSTR name);
	void EndScope(u32 scope);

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
	static constexpr u32 kStampsPerSlot = 2048;
	static constexpr u32 kMaxDepth = 32;
	static constexpr u32 kNoStamp = u32(-1);
	// A scope handle is the frame generation in the high half and the scope's index in the low half. The top
	// bit stays clear, so no handle equals gpu_timeline::no_scope.
	static constexpr u32 kHandleIndexBits = 16;
	static constexpr u32 kHandleIndexMask = (1u << kHandleIndexBits) - 1;
	static constexpr u32 kHandleGenMask = 0x7FFF;
	static_assert(kStampsPerSlot < kHandleIndexMask, "a scope index must fit a handle");
	// What a stamp marks. Any other value is the phase entered there.
	static constexpr u8 kLeave = 0xFF;
	static constexpr u8 kFrameEdge = 0xFE;
	// A timeline scope edge, which changes no phase
	static constexpr u8 kMark = 0xFD;
	// The last stamp of a part that is followed by another, and the first stamp of that next part; neither
	// changes the phase
	static constexpr u8 kPartEnd = 0xFC;
	static constexpr u8 kPartBegin = 0xFB;

	struct Scope
	{
		LPCWSTR name;
		u32 parent;
		// Stamps at the scope's edges, kNoStamp for an end not written yet
		u32 begin;
		u32 end;
		u64 cpu_begin;
		u64 cpu_end;
		// RCache counters at the begin, their change by the end
		u32 draws;
		u32 polys;
		u32 verts;
	};

	struct Slot
	{
		VkQueryPool pool = VK_NULL_HANDLE;
		u32 stamps = 0;
		bool overflowed = false;
		bool submitted = false;
		bool ended = false;
		// What the frame was recorded for, the flags can change before it is read
		bool totals = false;
		bool timeline = false;
		u32 frame = 0;
		u64 cpu_begin = 0;
		u64 cpu_end = 0;
		xr_vector<Scope> scopes;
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
	void SubmitTimeline(const Slot& slot, const u64* ticks, u32 count);
	void Discard(Slot& slot);
	// Returns the stamp's index, kNoStamp once the slot is full
	u32 Stamp(u8 event);
	u32 OpenScope(LPCWSTR name, u32 stamp);
	void CloseScope(u32 scope, u32 stamp);
	void Push(u32 scope);
	u32 Pop();

	Slot m_slots[R5_FRAMES_IN_FLIGHT];
	Slot* m_recording = nullptr;
	VkCommandBuffer m_cmd = VK_NULL_HANDLE;
	// The thread that began the recording frame, and a counter of frames begun
	DWORD m_thread = 0;
	u32 m_frame_gen = 0;
	// Timeline scopes open on the recording frame, innermost last. Phases and
	// scopes without a timeline entry hold gpu_timeline::no_scope; levels past
	// kMaxDepth are only counted.
	u32 m_open[kMaxDepth];
	u32 m_open_depth = 0;
	double m_ns_per_tick = 0.0;
	u64 m_tick_mask = 0;
	State m_state = State::Untried;
	Totals m_totals = {};
};

extern VK_GpuPhaseTimer GpuPhaseTimerVK;

// Enter and Leave around a block.
struct VK_GpuPhaseScope
{
	explicit VK_GpuPhaseScope(u32 phase, LPCWSTR name = nullptr) { GpuPhaseTimerVK.Enter(phase, name); }
	~VK_GpuPhaseScope() { GpuPhaseTimerVK.Leave(); }
	VK_GpuPhaseScope(const VK_GpuPhaseScope&) = delete;
	VK_GpuPhaseScope& operator=(const VK_GpuPhaseScope&) = delete;
};
