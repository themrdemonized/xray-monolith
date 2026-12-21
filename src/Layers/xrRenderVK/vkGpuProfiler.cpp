// vkGpuProfiler.cpp : Tracy GPU timeline and per-frame counters. See vkGpuProfiler.h.
//
// Tracy context, by what the device offers (vkHW.h: calibrated timestamps are requested only in a
// Tracy build, and only when the device advertises them):
//   1. host-calibrated   hostQueryReset + the QPC time domain. No command buffer and no queue work at
//                        creation; the CPU/GPU clocks stay calibrated.
//   2. calibrated        the QPC time domain only. Tracy runs a one-shot command buffer through the
//                        graphics queue to reset its query pool.
//   3. uncalibrated      neither: the same one-shot submit, and one CPU/GPU clock offset taken at creation.
// Tier 1 collects and resets the consumed queries on the host (TracyVkCollectHost) on every steady
// frame; it falls back to vkCmdResetQueryPool on the frame command buffer only for the one-shot
// reset after a profiler disconnect. Tiers 2 and 3 reset with vkCmdResetQueryPool on the frame
// command buffer every frame, which executes in submission order after the GPU wrote the queries.

#include "stdafx.h"
#include "vkGpuProfiler.h"

#if XR_PROFILER_ENABLED

#include "vkBarrier.h"
#include "vkHW.h"
#include "vkLog.h"

#include <tracy/TracyVulkan.hpp>

#include <atomic>
#include <deque>
#include <new>
#include <string>
#include <string_view>
#include <unordered_map>

namespace vkGpuProfiler
{
namespace
{
	constexpr u32 k_max_depth = 32;
	constexpr u32 k_max_name = 128;
	// Tracy reads at most this many calibrateable time domains (TracyVulkan.hpp, FindAvailableTimeDomains)
	constexpr u32 k_tracy_domain_cap = 4;

	using Scope = tracy::VkCtxScope;

	enum class Kind : u8 { Phase, Named };

	// One open zone. `active` is false for a phase entered while no profiler was connected (or with an
	// unusable index): it holds its place in the stack so LeavePhase stays paired, but owns no Scope.
	struct Entry
	{
		VkCommandBuffer cmd;
		u32 token; // Named only: the handle BeginScope returned
		Kind kind;
		bool active;
	};

	TracyVkCtx s_ctx = nullptr;
	bool s_host_reset = false; // tier 1: Collect reads and resets queries on the host (not after a disconnect)
	std::atomic<DWORD> s_thread{0};

	alignas(Scope) unsigned char s_storage[k_max_depth][sizeof(Scope)];
	Entry s_stack[k_max_depth];
	u32 s_depth = 0;
	u32 s_phase_overflow = 0; // EnterPhase calls past k_max_depth; their LeavePhase calls are swallowed
	u32 s_next_token = 1;
	// A zone was created on s_ctx since the last Collect: only then does AbandonFrame have query slots to discard
	bool s_recorded_this_frame = false;
	// A zone was created while connected and no Collect has seen the disconnect yet. Tracy's disconnected Collect
	// resets the query pool with vkCmdResetQueryPool, which must not race the timestamps still in flight.
	bool s_was_connected = false;

	// Tracy keeps a source location's address until the profiler shuts down; a phase's lives here.
	tracy::SourceLocationData s_phase_loc[kMaxPhases] = {};

	// Tracy keeps the source location pointer and its name until the profiler shuts down, so each
	// distinct scope name is interned once and lives for the rest of the process.
	struct Zone
	{
		std::wstring wide;
		char name[k_max_name];
		tracy::SourceLocationData loc;
	};

	struct Zones
	{
		std::deque<Zone> storage; // stable addresses
		std::unordered_map<std::wstring_view, Zone*> by_name;
	};

	Zone* intern(LPCWSTR name)
	{
		// Never destroyed: the profiler thread can still read a source location during static destruction
		static Zones* const zones = new Zones;

		const std::wstring_view key(name);
		const auto it = zones->by_name.find(key);
		if (it != zones->by_name.end())
			return it->second;

		zones->storage.emplace_back();
		Zone& z = zones->storage.back();
		z.wide.assign(key);

		// Scope names are identifiers, so narrowing each character is enough
		u32 n = 0;
		for (; n < k_max_name - 1 && n < z.wide.size(); ++n)
			z.name[n] = char(z.wide[n]);
		z.name[n] = '\0';

		z.loc = {z.name, z.name, __FILE__, uint32_t(__LINE__), 0};
		zones->by_name.emplace(std::wstring_view(z.wide), &z);
		return &z;
	}

	bool recording_thread() { return GetCurrentThreadId() == s_thread.load(std::memory_order_relaxed); }

	// Closes entries down to `depth`. An entry still on `recording` gets its closing timestamp; one left
	// by a frame that never reached Collect (its command buffer reset, or gone) is dropped unclosed,
	// which writes nothing into a buffer that is no longer recording. Dropping needs no destructor:
	// a Scope owns no resource.
	void pop_to(u32 depth, VkCommandBuffer recording)
	{
		while (s_depth > depth)
		{
			const u32 i = --s_depth;
			if (s_stack[i].active && VK_NULL_HANDLE != recording && s_stack[i].cmd == recording)
				reinterpret_cast<Scope*>(s_storage[i])->~Scope();
		}
	}

	// A frame that was abandoned between its first zone and Collect leaves entries on another command buffer.
	void drop_stale(VkCommandBuffer cmd)
	{
		if (s_depth && s_stack[0].cmd != cmd)
		{
			pop_to(0, VK_NULL_HANDLE);
			s_phase_overflow = 0;
		}
	}

	// Tracy looks at the first 4 calibrateable domains only: a QPC domain reported beyond them would be
	// invisible to it, so it is not counted here either.
	bool probe_qpc_domain()
	{
		if (!HWVK.pfnGetPhysicalDeviceCalibrateableTimeDomains || !HWVK.pfnGetCalibratedTimestamps)
			return false;
		u32 count = 0;
		if (VK_SUCCESS != HWVK.pfnGetPhysicalDeviceCalibrateableTimeDomains(HWVK.physical_device, &count, nullptr) ||
		    0 == count)
			return false;
		if (count > k_tracy_domain_cap)
			count = k_tracy_domain_cap;
		VkTimeDomainEXT domains[k_tracy_domain_cap];
		const VkResult res = HWVK.pfnGetPhysicalDeviceCalibrateableTimeDomains(HWVK.physical_device, &count, domains);
		if (VK_SUCCESS != res && VK_INCOMPLETE != res)
			return false;
		for (u32 i = 0; i < count; ++i)
			if (VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_EXT == domains[i])
				return true;
		return false;
	}

	// Tracy writes timestamps with vkCmdWriteTimestamp on the graphics queue, and converts them with the period.
	bool graphics_queue_has_timestamps()
	{
		if (!(HWVK.physical_device_props.limits.timestampPeriod > 0.f))
			return false;
		u32 n = 0;
		vkGetPhysicalDeviceQueueFamilyProperties(HWVK.physical_device, &n, nullptr);
		if (HWVK.queue_family_graphics >= n)
			return false;
		xr_vector<VkQueueFamilyProperties> props(n);
		vkGetPhysicalDeviceQueueFamilyProperties(HWVK.physical_device, &n, props.data());
		return props[HWVK.queue_family_graphics].timestampValidBits > 0;
	}

	// Tiers 2 and 3: Tracy begins, ends, submits and waits for `cmd` on the graphics queue itself, up to
	// three times (reset, timestamp, reset), so it takes a command buffer that is not recording. It
	// re-begins one it already ran, hence RESET_COMMAND_BUFFER on a pool of its own.
	TracyVkCtx create_with_queue(bool calibrated)
	{
		VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		pci.queueFamilyIndex = HWVK.queue_family_graphics;
		VkCommandPool pool = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkCreateCommandPool(HWVK.device, &pci, nullptr, &pool))
			return nullptr;

		TracyVkCtx ctx = nullptr;
		VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		ai.commandPool = pool;
		ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		ai.commandBufferCount = 1;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (VK_SUCCESS == vkAllocateCommandBuffers(HWVK.device, &ai, &cmd))
		{
			// The queue is shared with upload threads
			xrCriticalSectionGuard guard(HWVK.queue_guard);
			ctx = calibrated
				? TracyVkContextCalibrated(HWVK.physical_device, HWVK.device, HWVK.queue_graphics, cmd,
					  HWVK.pfnGetPhysicalDeviceCalibrateableTimeDomains, HWVK.pfnGetCalibratedTimestamps)
				: TracyVkContext(HWVK.physical_device, HWVK.device, HWVK.queue_graphics, cmd);
		}
		// Tracy waited for the queue to go idle, so nothing still uses the pool
		vkDestroyCommandPool(HWVK.device, pool, nullptr);
		return ctx;
	}

	// One cache line per counter: they are bumped from the render thread and from loader and pipeline-build
	// threads, and adjacent atomics would bounce one line between those cores on every bump.
	struct alignas(64) Counter
	{
		std::atomic<u64> v{0};
	};

	struct Counters
	{
		Counter pso_hits;
		Counter pso_misses;
		Counter pso_builds;
		Counter push_descriptors;
		Counter set0_fallback_allocs;
		Counter cb_binds;
		Counter cb_skipped;
		Counter cb_transient_sets;
		Counter cb_set_creates;
		Counter barriers;
		Counter emergency_evictions;
		Counter render_scopes;
		Counter undefined_transitions;
		Counter desc_push[3];
	} s_counters;

	void bump(Counter& c, u64 n = 1) { c.v.fetch_add(n, std::memory_order_relaxed); }
} // namespace

void Init()
{
	if (s_ctx)
		Destroy();

	// Tiers 2 and 3 submit to the graphics queue and wait for it, which never returns on a lost device
	if (0 != HWVK.device_lost.load(std::memory_order_relaxed))
		return;

	if (!graphics_queue_has_timestamps())
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK: Tracy GPU timeline off - the graphics queue family has no timestamp support");
		return;
	}

	const bool qpc = probe_qpc_domain();
	int tier = 0;
	if (HWVK.has_host_query_reset && qpc)
	{
		// Core since 1.2 and required of a 1.3 device, so the core name always resolves
		const auto reset = reinterpret_cast<PFN_vkResetQueryPoolEXT>(vkGetDeviceProcAddr(HWVK.device, "vkResetQueryPool"));
		if (reset)
		{
			s_ctx = TracyVkContextHostCalibrated(HWVK.physical_device, HWVK.device, reset,
				HWVK.pfnGetPhysicalDeviceCalibrateableTimeDomains, HWVK.pfnGetCalibratedTimestamps);
			s_host_reset = true;
			tier = 1;
		}
	}
	if (!s_ctx)
	{
		s_ctx = create_with_queue(qpc);
		s_host_reset = false;
		tier = qpc ? 2 : 3;
	}
	if (!s_ctx)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: Tracy GPU timeline off - could not create the Vulkan context");
		return;
	}

	TracyVkContextName(s_ctx, "Vulkan Graphics", 15);
	s_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
	s_depth = 0;
	s_phase_overflow = 0;
	RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK: Tracy GPU timeline on, tier %d (%s)", tier,
		1 == tier ? "host-calibrated" : (2 == tier ? "calibrated" : "uncalibrated"));
}

void Destroy()
{
	if (!s_ctx)
		return;
	// Open zones are abandoned, not closed: teardown comes after the frame command buffers stopped recording
	s_depth = 0;
	s_phase_overflow = 0;
	s_recorded_this_frame = false;
	s_was_connected = false;
	TracyVkDestroy(s_ctx);
	s_ctx = nullptr;
	s_host_reset = false;
	s_thread.store(0, std::memory_order_relaxed);
}

void AbandonFrame()
{
	if (!s_ctx)
		return;
	// Each context takes a new 8-bit Tracy id and a new "Vulkan Graphics" track, so one is rebuilt only when
	// this frame wrote timestamps that were never collected.
	if (!s_recorded_this_frame)
	{
		pop_to(0, VK_NULL_HANDLE);
		s_phase_overflow = 0;
		return;
	}
	Destroy();
	Init();
}

void Collect(VkCommandBuffer cmd)
{
	if (!s_ctx)
		return;
	s_thread.store(GetCurrentThreadId(), std::memory_order_relaxed);
	pop_to(0, cmd);
	s_phase_overflow = 0;
	const bool disconnect_reset = s_was_connected && !TracyIsConnected;
	// A disconnected Collect resets the whole pool, which is only valid on the GPU timeline while the
	// previous frame may still be in flight. Otherwise the host path reads and resets finished queries,
	// leaving this frame's unsubmitted timestamps (and s_recorded_this_frame) alone.
	const bool host = s_host_reset && !disconnect_reset;
	if (VK_NULL_HANDLE == cmd)
	{
		// Without a command buffer the disconnect reset waits for the next Collect that has one
		if (host)
			TracyVkCollectHost(s_ctx);
		return;
	}
	if (disconnect_reset)
	{
		// The disconnected Collect below resets the pool on the GPU timeline
		VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
		barrier.srcStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
		barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		vk_barrier::Record(cmd, barrier);
		s_was_connected = false;
	}
	if (host)
	{
		TracyVkCollectHost(s_ctx);
		return;
	}
	// Collect records vkCmdResetQueryPool into cmd; keep the dirty bit until vkQueueSubmit2
	// succeeds so a failed vkEndCommandBuffer still triggers AbandonFrame().
	if (TracyIsConnected || disconnect_reset)
		s_recorded_this_frame = true;
	TracyVkCollect(s_ctx, cmd);
}

void NoteSubmitted()
{
	s_recorded_this_frame = false;
}

void EnterPhase(VkCommandBuffer cmd, u32 phase, LPCSTR name, u32 color)
{
	if (!s_ctx || VK_NULL_HANDLE == cmd || !recording_thread())
		return;
	drop_stale(cmd);
	if (s_depth >= k_max_depth)
	{
		++s_phase_overflow;
		return;
	}

	Entry& e = s_stack[s_depth];
	e = {cmd, 0, Kind::Phase, false};
	// An unconnected profiler makes Tracy's scope inert, so no timestamp is written either
	if (phase < kMaxPhases && name && TracyIsConnected)
	{
		tracy::SourceLocationData& loc = s_phase_loc[phase];
		if (!loc.name)
			loc = {name, name, __FILE__, uint32_t(__LINE__), color & 0x00ffffffu};
		new (s_storage[s_depth]) Scope(s_ctx, &loc, cmd, true);
		e.active = true;
		s_recorded_this_frame = true;
		s_was_connected = true;
	}
	++s_depth;
}

u32 OpenDepth()
{
	return s_depth + s_phase_overflow;
}

void LeavePhase(VkCommandBuffer cmd)
{
	if (!s_ctx || VK_NULL_HANDLE == cmd || !recording_thread())
		return;
	if (s_phase_overflow)
	{
		--s_phase_overflow;
		return;
	}
	for (u32 i = s_depth; i-- > 0;)
		if (Kind::Phase == s_stack[i].kind)
		{
			pop_to(i, cmd);
			return;
		}
}

u32 BeginScope(VkCommandBuffer cmd, LPCWSTR name)
{
	if (!s_ctx || !name || VK_NULL_HANDLE == cmd || !TracyIsConnected || !recording_thread())
		return no_scope;
	drop_stale(cmd);
	if (s_depth >= k_max_depth)
		return no_scope;

	if (++s_next_token == no_scope)
		s_next_token = 1;
	s_stack[s_depth] = {cmd, s_next_token, Kind::Named, true};
	new (s_storage[s_depth]) Scope(s_ctx, &intern(name)->loc, cmd, true);
	s_recorded_this_frame = true;
	s_was_connected = true;
	++s_depth;
	return s_next_token;
}

void EndScope(VkCommandBuffer cmd, u32 scope)
{
	if (no_scope == scope || !s_ctx || !recording_thread())
		return;
	// A handle whose zone a phase exit or Collect already closed is not on the stack
	for (u32 i = s_depth; i-- > 0;)
		if (Kind::Named == s_stack[i].kind && scope == s_stack[i].token)
		{
			pop_to(i, cmd);
			return;
		}
}

void NotePsoHit() { bump(s_counters.pso_hits); }
void NotePsoMiss() { bump(s_counters.pso_misses); }
void NotePsoBuild() { bump(s_counters.pso_builds); }
void NotePushDescriptor() { bump(s_counters.push_descriptors); }
void NoteSet0FallbackAlloc() { bump(s_counters.set0_fallback_allocs); }
void NoteCbBind() { bump(s_counters.cb_binds); }
void NoteCbSkipped() { bump(s_counters.cb_skipped); }
void NoteCbTransientSet() { bump(s_counters.cb_transient_sets); }
void NoteCbSetCreate() { bump(s_counters.cb_set_creates); }
void NoteBarrier() { bump(s_counters.barriers); }
void NoteEmergencyEviction() { bump(s_counters.emergency_evictions); }
void NoteRenderScope() { bump(s_counters.render_scopes); }

void NoteUndefinedTransitions(const VkImageMemoryBarrier2* images, u32 count)
{
	u32 undefined = 0;
	for (u32 i = 0; i < count; ++i)
		undefined += (VK_IMAGE_LAYOUT_UNDEFINED == images[i].oldLayout) ? 1u : 0u;
	if (undefined)
		bump(s_counters.undefined_transitions, undefined);
}

void NoteDescriptorPush(u32 kind)
{
	if (kind < 3)
		bump(s_counters.desc_push[kind]);
}

FrameCounters TakeFrameCounters()
{
	FrameCounters out;
	out.pso_hits = s_counters.pso_hits.v.exchange(0, std::memory_order_relaxed);
	out.pso_misses = s_counters.pso_misses.v.exchange(0, std::memory_order_relaxed);
	out.pso_builds = s_counters.pso_builds.v.exchange(0, std::memory_order_relaxed);
	out.push_descriptors = s_counters.push_descriptors.v.exchange(0, std::memory_order_relaxed);
	out.set0_fallback_allocs = s_counters.set0_fallback_allocs.v.exchange(0, std::memory_order_relaxed);
	out.cb_binds = s_counters.cb_binds.v.exchange(0, std::memory_order_relaxed);
	out.cb_skipped = s_counters.cb_skipped.v.exchange(0, std::memory_order_relaxed);
	out.cb_transient_sets = s_counters.cb_transient_sets.v.exchange(0, std::memory_order_relaxed);
	out.cb_set_creates = s_counters.cb_set_creates.v.exchange(0, std::memory_order_relaxed);
	out.barriers = s_counters.barriers.v.exchange(0, std::memory_order_relaxed);
	out.emergency_evictions = s_counters.emergency_evictions.v.exchange(0, std::memory_order_relaxed);
	out.render_scopes = s_counters.render_scopes.v.exchange(0, std::memory_order_relaxed);
	out.undefined_transitions = s_counters.undefined_transitions.v.exchange(0, std::memory_order_relaxed);
	out.desc_push_none = s_counters.desc_push[0].v.exchange(0, std::memory_order_relaxed);
	out.desc_push_buffers = s_counters.desc_push[1].v.exchange(0, std::memory_order_relaxed);
	out.desc_push_all = s_counters.desc_push[2].v.exchange(0, std::memory_order_relaxed);
	return out;
}
} // namespace vkGpuProfiler

#endif // XR_PROFILER_ENABLED
