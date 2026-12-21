// vkGpuProfiler.h : Tracy GPU timeline and per-frame renderer counters for the Vulkan renderer.
//
// One TracyVkCtx, "Vulkan Graphics", carries every GPU zone. Phases (R5_PHASE / R5P_*) and named
// scopes (RENDER_SCOPE) share ONE LIFO scope stack, so the zones Tracy sees always nest strictly.
// VK_RenderScope's own per-pass timestamps stay on VK_GpuPhaseTimer and never reach this context:
// they overlap the phase brackets and would break the nesting.
//
// Without XR_PROFILER_ENABLED every function below is an empty inline and the counters cost nothing.
// This header includes no Tracy header; <tracy/TracyVulkan.hpp> is included by vkGpuProfiler.cpp only.
//
// Threading: Enter/Leave/Begin/End/Collect belong to the thread that records the frame command
// buffer (Collect re-binds to its caller). Calls from other threads are ignored. The Note*() counters
// are thread-safe.

#pragma once

#include "../../xrCore/profiler.h"

// vkHW.h defines this before its own <vulkan/vulkan.h>; defining it here as well keeps the result
// the same whichever of the two headers a translation unit reaches first.
#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include <vulkan/vulkan.h>

namespace vkGpuProfiler
{
constexpr u32 no_scope = u32(-1);
constexpr u32 kMaxPhases = 64;

// Counts since the previous TakeFrameCounters(); the caller owns the plotting.
struct FrameCounters
{
	u64 pso_hits = 0;
	u64 pso_misses = 0;
	u64 pso_builds = 0;
	u64 push_descriptors = 0;
	u64 set0_fallback_allocs = 0;
	// -vkcbdyn: cb set binds recorded, binds skipped because the command buffer already held them, draws that took
	// a transient set, persistent sets written.
	u64 cb_binds = 0;
	u64 cb_skipped = 0;
	u64 cb_transient_sets = 0;
	u64 cb_set_creates = 0;
	u64 barriers = 0;
	u64 emergency_evictions = 0;
	u64 render_scopes = 0;
	// Image barriers recorded with oldLayout UNDEFINED at the render-target and compute
	// sites that pass their barrier array to NoteUndefinedTransitions. Swapchain, upload
	// and screenshot transitions are not counted. `barriers` above counts every
	// vk_barrier::Record call.
	u64 undefined_transitions = 0;
	// Per-draw descriptor delta outcome (VK_DrawStateCache::DescPush): nothing pushed,
	// only the buffer offsets pushed, whole set pushed.
	u64 desc_push_none = 0;
	u64 desc_push_buffers = 0;
	u64 desc_push_all = 0;
};

#if XR_PROFILER_ENABLED
// Init once the device, the graphics queue and the queue-family index exist (end of CreateDevice).
// Destroy against an idle device, before vkDestroyDevice. Init after Init replaces the context.
void Init();
void Destroy();

// Recreates the Tracy Vulkan context if an unsubmitted frame recorded queries or pool resets into
// its command buffer (caller must ensure device idle). No-op when nothing was recorded for the frame.
void AbandonFrame();

// Frame end, after the last zone closed and before vkEndCommandBuffer. Closes any zone still open
// on `cmd`, then reads back finished timestamps. Tier 1 resets queries on the host on steady frames;
// disconnect resets and tiers 2/3 record vkCmdResetQueryPool into `cmd`, so always call it outside
// a render pass. Call NoteSubmitted() once the command buffer actually reaches the queue.
void Collect(VkCommandBuffer cmd);
void NoteSubmitted();

// Phase scopes (R5_PHASE / R5P_smap). `name` must be a string literal: the first name given for a
// phase index is kept for the rest of the process. LeavePhase closes the innermost open phase and
// any named scope still open inside it.
void EnterPhase(VkCommandBuffer cmd, u32 phase, LPCSTR name, u32 color);
void LeavePhase(VkCommandBuffer cmd);
// Zones and phases open right now. A frame may be split into another command buffer (VK_FrameLoop::SubmitPart)
// only while this is 0: a zone must close on the buffer it began on.
u32 OpenDepth();

// Named scopes (RENDER_SCOPE). BeginScope returns no_scope when nothing records it, which EndScope
// accepts. The handle is unique: one a phase exit already closed is ignored, never aliased.
u32 BeginScope(VkCommandBuffer cmd, LPCWSTR name);
void EndScope(VkCommandBuffer cmd, u32 scope);

// Per-frame counters.
void NotePsoHit();
void NotePsoMiss();
void NotePsoBuild();
void NotePushDescriptor();
void NoteSet0FallbackAlloc();
void NoteCbBind();
void NoteCbSkipped();
void NoteCbTransientSet();
void NoteCbSetCreate();
void NoteBarrier();
void NoteEmergencyEviction();
void NoteRenderScope();
void NoteUndefinedTransitions(const VkImageMemoryBarrier2* images, u32 count);
// `kind` is VK_DrawStateCache::DescPush: 0 none, 1 buffers, 2 all.
void NoteDescriptorPush(u32 kind);
FrameCounters TakeFrameCounters();
#else
inline void Init() {}
inline void Destroy() {}
inline void AbandonFrame() {}
inline void Collect(VkCommandBuffer) {}
inline void NoteSubmitted() {}
inline void EnterPhase(VkCommandBuffer, u32, LPCSTR, u32) {}
inline void LeavePhase(VkCommandBuffer) {}
inline u32 OpenDepth() { return 0; }
inline u32 BeginScope(VkCommandBuffer, LPCWSTR) { return no_scope; }
inline void EndScope(VkCommandBuffer, u32) {}
inline void NotePsoHit() {}
inline void NotePsoMiss() {}
inline void NotePsoBuild() {}
inline void NotePushDescriptor() {}
inline void NoteSet0FallbackAlloc() {}
inline void NoteCbBind() {}
inline void NoteCbSkipped() {}
inline void NoteCbTransientSet() {}
inline void NoteCbSetCreate() {}
inline void NoteBarrier() {}
inline void NoteEmergencyEviction() {}
inline void NoteRenderScope() {}
inline void NoteUndefinedTransitions(const VkImageMemoryBarrier2*, u32) {}
inline void NoteDescriptorPush(u32) {}
inline FrameCounters TakeFrameCounters() { return {}; }
#endif

#if XR_PROFILER_ENABLED
// Profiler-only GPU sub-zone on the "Vulkan Graphics" timeline, nested in whichever R5_PHASE is open.
// Each name has a twin in the R4 files (R4_GPU_SUBZONE in dx10GpuProfiler.h) with the same literal so
// one script pairs the two renderers. It calls BeginScope/EndScope directly: RENDER_SCOPE would also add
// a capture label and an r__gpu_timeline row, and the zone must change nothing but the Tracy timeline.
// It is a template over the frame loop so this header needs no vkHW.h; R5_GPU_SUBZONE passes
// FrameLoopVK, which every expansion site already sees. Declare it in the block it measures (RAII, so
// every exit closes it).
template <class Loop> struct SubZone
{
	Loop& loop;
	u32 scope;
	SubZone(Loop& l, LPCWSTR name)
	    : loop(l), scope(l.m_frame_valid ? BeginScope(l.current().cmd, name) : no_scope)
	{
	}
	~SubZone() { EndScope(loop.m_frame_valid ? loop.current().cmd : VK_NULL_HANDLE, scope); }
	SubZone(const SubZone&) = delete;
	SubZone& operator=(const SubZone&) = delete;
};
#endif
} // namespace vkGpuProfiler

#if XR_PROFILER_ENABLED
#define R5_GPU_SUBZONE_CAT2(a, b) a##b
#define R5_GPU_SUBZONE_CAT(a, b) R5_GPU_SUBZONE_CAT2(a, b)
#define R5_GPU_SUBZONE(Name) \
	vkGpuProfiler::SubZone R5_GPU_SUBZONE_CAT(r5_gpu_subzone_, __COUNTER__)(FrameLoopVK, L##Name)
#else
#define R5_GPU_SUBZONE(Name) ((void)0)
#endif
