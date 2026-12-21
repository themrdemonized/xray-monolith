// vkHW.cpp - the part of VK_HW that is neither bring-up nor presentation: the VMA
// implementation, batched upload command buffers, the retired static-buffer collector,
// device-local memory budget and pressure, staging accounting and occlusion queries.
// Device creation is in vkDeviceInit.cpp, the swapchain in vkSwapchain.cpp, shader
// modules and FXC linkage in vkShaderModules.cpp and VK_FrameLoop in vkFrameLoop.cpp.
//
// vkQueueWaitIdle / vkDeviceWaitIdle belong only to teardown, device-lost recovery,
// swapchain or device recreation and similar paths outside the per-frame loop, and go
// through VK_HW::WaitIdle (present worker waited out, uploads drained, queue_guard
// held). The frame loop is pipelined on timeline semaphores; an added wait serialises
// CPU and GPU and shows up as an unexplained framerate ceiling.
//
// A static buffer freed mid-frame may still be referenced by command buffers in
// flight, so DestroyStaticBuffer RETIRES rather than destroys, and
// CollectStaticBuffers releases once the frame that could have used it has
// completed. Never shortcut that to a direct vmaDestroyBuffer.

#include "stdafx.h"
#include "vkHW.h"
#include "vkPipeline.h" // PipelineManagerVK.PurgeModule on module destroy
#include "vkConstantTable.h" // RemapGraphicsSets on the way into vkCreateShaderModule
#include "vkBarrier.h"
#include "vkGpuPhaseTimer.h"
#include "vkGpuProfiler.h"
#include "vkInterfaceFill.h" // VS->PS interface scan at module creation, zero-fill at pipeline build
#include "vkShaderCache.h" // include resolution and atomic writes for the FXC signature cache
#include "vkRenderTarget.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkTexture.h"
#include "vkLog.h"
#include "vkStreamline.h"
#include "vkDraw.h"
#include "vkFeatureBits.h"
#include "vkHash.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRender/xrRender_console.h" // ps_r4_hdr10_on
#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#define VMA_IMPLEMENTATION
#include "vk_mem_alloc.h"

VK_HW HWVK;

//	Periodic `* VK ...` census lines gate on RenderDebug::Enabled() (-dxdebug or
//	-vkdebug), a cached flag, so no frame-time path scans the command line. Failures
//	and correctness-degrading fallbacks are NOT gated: they stay in the main log via
//	RendererLog(..., ERendererLogVisibility::MainAndDedicated, ...). Routine analysis
//	evidence (this file's DedicatedOnly records and every census) prints only when
//	the gate is on.
extern float r__vk_streaming_budget;

namespace
{
	// Safety margin folded into DeviceLocalStreamingBudget's reserve; covers what the
	// other terms do not measure (driver/allocator overhead, VMA's heuristic budget when
	// VK_EXT_memory_budget is absent). Fixed, not derived.
	constexpr u64 k_streaming_safety_margin_bytes = 128ull << 20; // 128 MiB
	// Extra fixed margin used only when the swapchain term could not be measured
	// (swapchain not created, or a format r5_vk_swapchain_format_bytes does not recognize).
	constexpr u64 k_streaming_swapchain_unknown_reserve_bytes = 64ull << 20; // 64 MiB

	// Returns TRUE and an estimate only for swapchain formats this switch recognizes
	// (every SDR pair and the HDR10 pair CreateSwapchain negotiates); FALSE otherwise.
	BOOL r5_vk_swapchain_format_bytes(VkFormat f, u32& out_bytes)
	{
		switch (f)
		{
		case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
		case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
		case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
			out_bytes = 4;
			return TRUE;
		case VK_FORMAT_R16G16B16A16_SFLOAT:
			out_bytes = 8;
			return TRUE;
		default:
			out_bytes = 0;
			return FALSE;
		}
	}
} // namespace

void VK_HW::DestroyDummyBuffer()
{
	if (VK_NULL_HANDLE != device)
	{
		if (VK_NULL_HANDLE != dummy_texel_view_uniform)
			vkDestroyBufferView(device, dummy_texel_view_uniform, nullptr);
		if (VK_NULL_HANDLE != dummy_texel_view_storage)
			vkDestroyBufferView(device, dummy_texel_view_storage, nullptr);
		if (VK_NULL_HANDLE != dummy_texel_view_uint)
			vkDestroyBufferView(device, dummy_texel_view_uint, nullptr);
		if (VK_NULL_HANDLE != dummy_texel_view_sint)
			vkDestroyBufferView(device, dummy_texel_view_sint, nullptr);
	}
	dummy_texel_view_uniform = dummy_texel_view_storage = dummy_texel_view_uint = dummy_texel_view_sint =
		VK_NULL_HANDLE;
	if (vma_allocator && VK_NULL_HANDLE != dummy_buffer)
		vmaDestroyBuffer(vma_allocator, dummy_buffer, dummy_buffer_alloc);
	dummy_buffer = VK_NULL_HANDLE;
	dummy_buffer_alloc = VK_NULL_HANDLE;
}

// ---------------------------------------------------------------------------
// Batched upload command buffers. The span contract, flush rules and lock order are
// documented at the API in vkHW.h (queue_guard -> m_upload_batch_guard ->
// { m_upload_list_guard, m_staging_ring_guard }; the batch guard is never held while
// taking queue_guard).
// ---------------------------------------------------------------------------
namespace
{
//	Slice of one vkWaitSemaphores call in WaitUploadCmd. Finite so a wait whose
//	value can never signal (device lost on another thread, a failed batch whose
//	recovery failed) is noticed instead of blocking forever.
constexpr u64 k_upload_wait_slice_ns = 250ull * 1000ull * 1000ull;
//	Failed batch values remembered for SubmitUploadCmd/WaitUploadCmd; a failure
//	storm past this latches m_upload_dead instead of growing without bound.
constexpr size_t k_upload_failed_values_max = 64;
}

BOOL VK_HW::AllocateUploadCmd(VkCommandBuffer& out_cmd)
{
	out_cmd = VK_NULL_HANDLE;

	//	Held by this thread until SubmitUploadCmdAsync/SubmitUploadCmd ends the span: it
	//	serializes recording into the shared batch command buffer and every other
	//	upload_pool operation. Not queue_guard (lock order: see vkHW.h).
	m_upload_batch_guard.Enter();

	if (VK_NULL_HANDLE == m_upload_batch.cmd)
	{
		if (m_upload_dead.load(std::memory_order_acquire))
		{
			m_upload_batch_guard.Leave();
			return FALSE;
		}

		//	Opening a batch is the one point that frees completed batches' command
		//	buffers (batch guard = pool synchronization).
		ReapUploadCmds();

		VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandPool = upload_pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (VK_SUCCESS != vkAllocateCommandBuffers(device, &cai, &cmd))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: upload command buffer allocation failed");
			m_upload_batch_guard.Leave();
			return FALSE;
		}

		VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
		bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
		if (VK_SUCCESS != vkBeginCommandBuffer(cmd, &bi))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: upload command buffer begin failed");
			//	Never submitted, so nothing references it on the GPU.
			vkFreeCommandBuffers(device, upload_pool, 1, &cmd);
			m_upload_batch_guard.Leave();
			return FALSE;
		}

		//	Reserve the batch's timeline value NOW: a caller that stamps
		//	upload_timeline_next before this batch is submitted must name a
		//	value this batch will signal.
		const u64 value = upload_timeline_next.load(std::memory_order_relaxed) + 1;
		m_upload_batch.cmd = cmd;
		m_upload_batch.value = value;
		m_upload_batch.copies = 0;
		m_upload_batch.bytes = 0;
		upload_timeline_next.store(value, std::memory_order_release);
	}

	out_cmd = m_upload_batch.cmd;
	return TRUE;
}

//	Batch guard held, batch open. Ends recording and queues the batch for its
//	submit; clears the open slot so the next AllocateUploadCmd opens a fresh one
//	(with the next value - closing order == opening order == value order).
void VK_HW::CloseUploadBatchLocked()
{
	ClosedUploadBatch c;
	c.value = m_upload_batch.value;
	c.cmd = m_upload_batch.cmd;
	if (m_upload_geometry_barrier_pending)
	{
		//	One barrier for every vertex/index copy in this batch (see
		//	NoteUploadedGeometryBuffer): their consumers are later submissions.
		m_upload_geometry_barrier_pending = false;
		VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
		mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		mb.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
		mb.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT;
		vk_barrier::Record(c.cmd, mb);
	}
	c.end_failed = (VK_SUCCESS != vkEndCommandBuffer(c.cmd));
	m_upload_batch = UploadBatch();
	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		m_upload_closed.push_back(c);
	}
	m_upload_closed_count.fetch_add(1, std::memory_order_release);
}

BOOL VK_HW::SubmitUploadCmdAsync(VkCommandBuffer cmd, StagingSlice* staging)
{
	(void)cmd; // always the open batch's command buffer; the span holds m_upload_batch_guard
	const u64 value = m_upload_batch.value;

	//	The slice is read by the batch, so it recycles when the BATCH's value
	//	signals (reserved at open, hence valid before the batch is submitted).
	if (staging)
	{
		m_upload_batch.bytes += staging->size;
		StagingCommit(*staging, value);
	}
	++m_upload_batch.copies;

	const bool full = m_upload_batch.copies >= k_upload_batch_max_copies ||
		m_upload_batch.bytes >= k_upload_batch_max_bytes;
	if (full)
		CloseUploadBatchLocked();
	m_upload_batch_guard.Leave();

	if (!full)
		return TRUE;
	//	Batch guard released above: queue_guard is only ever taken without it.
	SubmitClosedUploadBatches();
	return !UploadValueFailed(value);
}

BOOL VK_HW::SubmitUploadCmd(VkCommandBuffer cmd, u64& out_value)
{
	(void)cmd;
	const u64 value = m_upload_batch.value;
	++m_upload_batch.copies;
	CloseUploadBatchLocked();
	m_upload_batch_guard.Leave();

	SubmitClosedUploadBatches();
	if (UploadValueFailed(value))
		return FALSE;
	out_value = value;
	return TRUE;
}

void VK_HW::SubmitClosedUploadBatches()
{
	if (0 == m_upload_closed_count.load(std::memory_order_acquire))
		return;

	//	The only place batches reach the queue. Popped and submitted under
	//	queue_guard, so even if a later batch's thread gets here first, it
	//	drains the earlier ones first: submit order == value order.
	xrCriticalSectionGuard queue_lock(queue_guard);
	for (;;)
	{
		ClosedUploadBatch b;
		{
			xrCriticalSectionGuard list_guard(m_upload_list_guard);
			if (m_upload_closed.empty())
				break;
			b = m_upload_closed.front();
			m_upload_closed.pop_front();
		}
		SubmitUploadBatchLocked(b);
		//	After the submit: "0" means every closed batch has reached the queue.
		m_upload_closed_count.fetch_sub(1, std::memory_order_release);
	}
}

BOOL VK_HW::SignalUploadValueLocked(u64 value)
{
	VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
	signal.semaphore = upload_timeline;
	signal.value = value;
	signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
	VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
	si.signalSemaphoreInfoCount = 1;
	si.pSignalSemaphoreInfos = &signal;
	const VkResult res = vkQueueSubmit2(queue_graphics, 1, &si, VK_NULL_HANDLE);
	if (VK_ERROR_DEVICE_LOST == res)
		device_lost.fetch_add(1, std::memory_order_relaxed);
	return VK_SUCCESS == res;
}

//	queue_guard held.
void VK_HW::SubmitUploadBatchLocked(const ClosedUploadBatch& b)
{
	VkResult res = VK_SUCCESS;
	bool ok = !b.end_failed;
	if (ok)
	{
		VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
		cbi.commandBuffer = b.cmd;
		VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
		signal.semaphore = upload_timeline;
		signal.value = b.value;
		signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
		si.commandBufferInfoCount = 1;
		si.pCommandBufferInfos = &cbi;
		si.signalSemaphoreInfoCount = 1;
		si.pSignalSemaphoreInfos = &signal;

		res = vkQueueSubmit2(queue_graphics, 1, &si, VK_NULL_HANDLE);
		if (VK_ERROR_DEVICE_LOST == res)
			device_lost.fetch_add(1, std::memory_order_relaxed);
		ok = (VK_SUCCESS == res);
	}

	if (!ok)
	{
		//	Whatever joined this batch never ran. Report once, count every occurrence, remember
		//	the value so SubmitUploadCmd/WaitUploadCmd report failure for it, and still signal
		//	it (signal-only submit, ordered after every earlier submit) so nothing waits on or
		//	retires against a value that never arrives. The batch command buffer joins the
		//	pending list either way and is freed once the value has signalled.
		static std::atomic<bool> s_reported_batch_failure{false};
		if (!s_reported_batch_failure.exchange(true, std::memory_order_relaxed))
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK: upload batch submit failed (%s %d, value %llu) - the copies recorded in it are lost; "
			    "later failures are counted only",
			    b.end_failed ? "vkEndCommandBuffer" : "vkQueueSubmit2", int(res), (unsigned long long)b.value);
		r5_note_hard_failure("VK upload: batch submit");
		{
			xrCriticalSectionGuard list_guard(m_upload_list_guard);
			if (m_upload_failed_values.size() < k_upload_failed_values_max)
				m_upload_failed_values.push_back(b.value);
			else
				m_upload_dead.store(true, std::memory_order_release);
			m_upload_failed_count.fetch_add(1, std::memory_order_release);
		}
		if (!SignalUploadValueLocked(b.value))
			m_upload_dead.store(true, std::memory_order_release);
	}

	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		m_pending_upload_cmds.push_back({b.value, b.cmd});
	}
	m_upload_submitted.store(b.value, std::memory_order_release);
}

BOOL VK_HW::UploadValueFailed(u64 value)
{
	if (0 == m_upload_failed_count.load(std::memory_order_acquire))
		return FALSE;
	xrCriticalSectionGuard list_guard(m_upload_list_guard);
	for (u64 v : m_upload_failed_values)
		if (v == value)
			return TRUE;
	return FALSE;
}

void VK_HW::FlushUploadBatch()
{
	//	Everything reserved is already on the queue: nothing to do, no lock.
	if (upload_timeline_next.load(std::memory_order_acquire) <= m_upload_submitted.load(std::memory_order_acquire))
		return;
	PROF_EVENT("VK::UploadBatchFlush");
	{
		xrCriticalSectionGuard batch_guard(m_upload_batch_guard);
		if (VK_NULL_HANDLE != m_upload_batch.cmd)
			CloseUploadBatchLocked();
	}
	SubmitClosedUploadBatches();
}

BOOL VK_HW::DrainUploads()
{
	//	Every caller that is about to wait the device idle drains the uploads first, so this is also where an
	//	asynchronous present is waited out: vkQueuePresentKHR must not overlap vkDeviceWaitIdle. Callers hold no
	//	lock (see WaitUploadCmd), so the worker's queue_guard cannot deadlock against them.
	FrameLoopVK.WaitAsyncPresentIdle();
	if (VK_NULL_HANDLE == device || VK_NULL_HANDLE == upload_timeline)
		return TRUE;
	const u64 value = upload_timeline_next.load(std::memory_order_acquire);
	if (0 == value)
		return TRUE;
	u64 completed = 0;
	if (VK_SUCCESS == vkGetSemaphoreCounterValue(device, upload_timeline, &completed) && completed >= value)
		return TRUE;
	//	Flushes first when the value is not submitted yet.
	return WaitUploadCmd(value);
}

VkResult VK_HW::IdleDeviceLocked(const char* why)
{
	VkResult res;
	{
		xrCriticalSectionGuard idle_guard(queue_guard);
		res = WsiVK.DeviceWaitIdle(device);
	}
	if (VK_SUCCESS != res)
	{
		if (VK_ERROR_DEVICE_LOST == res)
			device_lost.fetch_add(1, std::memory_order_relaxed);
		RendererLog(ELogCategory::Synchronization, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: vkDeviceWaitIdle failed (%d) at %s", int(res), why);
	}
	return res;
}

VkResult VK_HW::WaitIdle(const char* why)
{
	//	DrainUploads waits out the asynchronous present first, so the idle below never overlaps a
	//	vkQueuePresentKHR. A drain that failed (lost device, dead batch) is already logged and the idle still
	//	runs: it is what proves nothing of ours is left on the queue.
	if (!DrainUploads())
		RendererLog(ELogCategory::Synchronization, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: upload drain failed before the device idle at %s", why);
	return IdleDeviceLocked(why);
}

BOOL VK_HW::WaitUploadCmd(u64 value)
{
	//	The staging ring's backpressure wait and every DrainUploads that is not already complete end up here.
	PROF_EVENT("VK::UploadWait", PROF_CAT(Wait));
	//	A value past m_upload_submitted belongs to a batch that is still open or
	//	closed-but-queued: submit it, or this wait could outlast the next frame
	//	boundary (or never end, if no frame runs).
	if (value > m_upload_submitted.load(std::memory_order_acquire))
		FlushUploadBatch();

	VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
	wi.semaphoreCount = 1;
	wi.pSemaphores = &upload_timeline;
	wi.pValues = &value;
	// No lock is held here by contract (see WaitUploadCmd in vkHW.h). Finite slices, not
	// UINT64_MAX: a loss another thread observed (device_lost bumped before or during this
	// wait; a lost device never recovers) or an unrecoverably failed batch ends the wait.
	VkResult res;
	for (;;)
	{
		res = vkWaitSemaphores(device, &wi, k_upload_wait_slice_ns);
		if (VK_TIMEOUT != res)
			break;
		if (0 != device_lost.load(std::memory_order_relaxed) || m_upload_dead.load(std::memory_order_acquire))
		{
			RendererLog(ELogCategory::Synchronization, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK: upload timeline wait abandoned (device lost or upload batch unrecoverable) for value %llu",
				(unsigned long long)value);
			return FALSE;
		}
	}
	if (VK_SUCCESS == res)
		return !UploadValueFailed(value);

	RendererLog(ELogCategory::Synchronization, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"VK: upload timeline wait failed (%d) for value %llu", int(res), (unsigned long long)value);
	if (VK_ERROR_DEVICE_LOST == res)
	{
		device_lost.fetch_add(1, std::memory_order_relaxed);
		return FALSE; // Device-lost cleanup may release submitted objects.
	}

	// A non-device-lost host wait error does NOT prove the submission finished, and
	// callers free staging right after this returns, so FALSE without a completion proof
	// would permit an in-flight use-after-free. Rare recovery path: serialize the graphics
	// queue and prove it idle (may block presentation; correctness wins).
	{
		xrCriticalSectionGuard guard(queue_guard);
		const VkResult idle = vkQueueWaitIdle(queue_graphics);
		if (VK_SUCCESS == idle)
		{
			RendererLog(ELogCategory::Synchronization, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
				"VK: upload timeline wait recovered by queue idle (value %llu)", (unsigned long long)value);
			return !UploadValueFailed(value);
		}
		if (VK_ERROR_DEVICE_LOST == idle)
			device_lost.fetch_add(1, std::memory_order_relaxed);
		RendererLog(ELogCategory::Synchronization, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: upload queue-idle recovery failed (%d) for value %llu", int(idle), (unsigned long long)value);
	}
	return FALSE;
}

//	Batch guard held. Frees the completed batches' command buffers: values only
//	ever grow along the deque (appended in submit order, which is value order),
//	so the finished ones are a prefix.
void VK_HW::ReapUploadCmds()
{
	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		if (m_pending_upload_cmds.empty())
			return;
	}
	u64 completed = 0;
	if (VK_SUCCESS != vkGetSemaphoreCounterValue(device, upload_timeline, &completed))
		return;
	VkCommandBuffer batch[64];
	constexpr u32 k_batch = u32(sizeof(batch) / sizeof(batch[0]));
	for (;;)
	{
		u32 n = 0;
		{
			xrCriticalSectionGuard list_guard(m_upload_list_guard);
			while (n < k_batch && !m_pending_upload_cmds.empty() && m_pending_upload_cmds.front().value <= completed)
			{
				batch[n++] = m_pending_upload_cmds.front().cmd;
				m_pending_upload_cmds.pop_front();
			}
		}
		if (0 == n)
			return;
		vkFreeCommandBuffers(device, upload_pool, n, batch);
	}
}

//	Teardown only, device idle. The open, closed-but-unsubmitted and pending batches are
//	freed WITHOUT being submitted: the resources they name (textures, static buffers,
//	render targets) may already be gone, and submitting against a destroyed image is
//	worse than losing a copy nobody can sample any more.
void VK_HW::DiscardUploadBatches()
{
	if (VK_NULL_HANDLE == upload_pool)
		return;
	xrCriticalSectionGuard batch_guard(m_upload_batch_guard);
	xr_vector<VkCommandBuffer> cmds;
	if (VK_NULL_HANDLE != m_upload_batch.cmd)
		cmds.push_back(m_upload_batch.cmd);
	m_upload_batch = UploadBatch();
	m_upload_geometry_barrier_pending = false;
	{
		xrCriticalSectionGuard list_guard(m_upload_list_guard);
		for (const ClosedUploadBatch& c : m_upload_closed)
			cmds.push_back(c.cmd);
		m_upload_closed.clear();
		for (const PendingUploadCmd& p : m_pending_upload_cmds)
			cmds.push_back(p.cmd);
		m_pending_upload_cmds.clear();
		m_upload_failed_values.clear();
	}
	m_upload_closed_count.store(0, std::memory_order_release);
	m_upload_failed_count.store(0, std::memory_order_release);
	if (!cmds.empty())
		vkFreeCommandBuffers(device, upload_pool, u32(cmds.size()), cmds.data());

	//	Values reserved by the discarded batches never signal. Forget them (the device is
	//	idle, so the counter is final), or a later DrainUploads/WaitUploadCmd on
	//	upload_timeline_next, such as the texture registry's teardown, would wait forever.
	//	Resources stamped with a forgotten value are only force-freed at teardown.
	u64 completed = 0;
	if (VK_NULL_HANDLE != upload_timeline &&
	    VK_SUCCESS == vkGetSemaphoreCounterValue(device, upload_timeline, &completed))
	{
		upload_timeline_next.store(completed, std::memory_order_release);
		m_upload_submitted.store(completed, std::memory_order_release);
	}
}


void VK_HW::RegisterStaticBuffer(VkBuffer buffer, VmaAllocation alloc)
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	m_static_buffers[buffer] = alloc;
}

BOOL VK_HW::LargestDeviceLocalHeapBudget(u64& out_budget, u64& out_usage, u64* out_internal_slack)
{
	out_budget = 0;
	out_usage = 0;
	if (out_internal_slack)
		*out_internal_slack = 0;
	if (VK_NULL_HANDLE == vma_allocator)
		return FALSE;

	const u32 heap = device_local_heap_index;

	VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
	vmaGetHeapBudgets(vma_allocator, budgets);
	out_budget = budgets[heap].budget;
	out_usage = budgets[heap].usage;
	// budgets[heap].usage/.budget are VkPhysicalDeviceMemoryBudgetPropertiesEXT
	// heapUsage/heapBudget when VK_EXT_memory_budget is enabled (have_budget above).
	// VmaBudget::usage is only an implementation-dependent driver estimate, not "every
	// byte this process allocated" nor "bytes resident now". Do not conflate it with
	// `statistics.blockBytes`/`allocationBytes` below: those are VMA's own precise sums
	// and feed only out_internal_slack, never out_usage/out_budget.
	//
	// Not comparable with R4's DXGI CurrentUsage (dx10_dxdebug_query_video_memory):
	// different APIs with different accounting (DXGI is subject to OS cross-process
	// trim). Never sum or ratio the two.
	//
	// Driver paging is not observable: with VK_EXT_pageable_device_local_memory the
	// driver may back a device-local allocation with non-local storage under pressure,
	// and heapUsage need not reflect it. R5's own demotion to host memory
	// (vkResidency.cpp) is a separate, explicit mechanism.
	if (out_internal_slack)
	{
		const u64 blocks = budgets[heap].statistics.blockBytes;
		const u64 allocations = budgets[heap].statistics.allocationBytes;
		*out_internal_slack = (blocks > allocations) ? (blocks - allocations) : 0;
	}
	return TRUE;
}

BOOL VK_HW::DeviceLocalStreamingBudget(u64& out_target, u64& out_usage,
	                                   u64* out_raw_budget, u64* out_internal_slack,
	                                   u64* out_physical_target, VK_StreamingReserve* out_reserve,
	                                   u64* out_heap_size, float* out_budget_fraction,
	                                   u64* out_staging_current, u64* out_staging_peak)
{
	u64 raw_budget = 0;
	if (!LargestDeviceLocalHeapBudget(raw_budget, out_usage, out_internal_slack) || 0 == raw_budget)
	{
		out_target = 0;
		if (out_raw_budget)
			*out_raw_budget = 0;
		if (out_physical_target)
			*out_physical_target = 0;
		if (out_reserve)
			*out_reserve = VK_StreamingReserve();
		if (out_heap_size)
			*out_heap_size = 0;
		if (out_budget_fraction)
			*out_budget_fraction = 0.0f;
		if (out_staging_current)
			*out_staging_current = 0;
		if (out_staging_peak)
			*out_staging_peak = 0;
		return FALSE;
	}

	//	Ceiling: a fraction of the heap's PHYSICAL size - VkMemoryHeap::size,
	//	a fixed fact about the device - so it cannot itself oscillate with the
	//	driver's own live-budget re-reporting.
	const u64 heap_size = device_local_heap_size;
	//	CMD4 (xrRender_console.cpp) is the authority on the legal range;
	//	re-applied here so a config/CLI path that wrote the cvar directly
	//	cannot ask for a ceiling outside it.
	const float fraction = clampr(r__vk_streaming_budget, 0.10f, 1.00f);
	const u64 physical_target = u64(double(heap_size) * double(fraction));
	if (out_heap_size)
		*out_heap_size = heap_size;
	if (out_budget_fraction)
		*out_budget_fraction = fraction;
	if (out_physical_target)
		*out_physical_target = physical_target;

	//	Reserve: the same terms vkResidency.cpp's raw-headroom signal carves out of the
	//	driver's live budget, computed once so the target below and every caller read
	//	identical numbers (terms: see VK_StreamingReserve in vkHW.h). The stats and staging
	//	counters are guarded, so this is safe from a loader thread (HeapPressureSkip) and
	//	the render thread (residency tick).
	//
	//	rt_bytes is kept for the breakdown only and is never folded into total_bytes:
	//	render targets are created through this vma_allocator, so rt_live_bytes is already
	//	inside `usage` below; subtracting it again would squeeze the target below real
	//	headroom. Nothing gates render-target creation on this reserve, so such a term
	//	would protect nothing and only cost texture quality.
	VK_StreamingReserve reserve;
	u32 rt_live = 0, rt_retired = 0;
	u64 rt_live_bytes = 0, rt_retired_bytes = 0;
	RenderTargetsVK.Stats(rt_live, rt_live_bytes, rt_retired, rt_retired_bytes);
	reserve.rt_bytes = rt_live_bytes; // diagnostic only, see above - excluded from total_bytes below

	u32 bpp = 0;
	if (VK_NULL_HANDLE != swapchain && r5_vk_swapchain_format_bytes(swapchain_format, bpp))
	{
		const u64 pixels = u64(swapchain_extent.width) * u64(swapchain_extent.height);
		reserve.swapchain_bytes = pixels * u64(bpp) * u64(swapchain_images.size());
		reserve.swapchain_known = true;
	}

	const u64 staging_current = StagingCurrentBytes();
	const u64 staging_peak = StagingPeakBytes();
	if (out_staging_current)
		*out_staging_current = staging_current;
	if (out_staging_peak)
		*out_staging_peak = staging_peak;
	//	staging_growth_bytes is diagnostic only, like rt_bytes: staging buffers are
	//	VMA_MEMORY_USAGE_AUTO_PREFER_HOST (vkTexture.cpp, vkBufferUtils.cpp), system RAM
	//	outside the device-local heap this reserve is carved from, so it is never folded
	//	into total_bytes.
	reserve.staging_growth_bytes = (staging_peak > staging_current) ? (staging_peak - staging_current) : 0;
	reserve.safety_margin_bytes = k_streaming_safety_margin_bytes +
		(reserve.swapchain_known ? 0ull : k_streaming_swapchain_unknown_reserve_bytes);
	reserve.total_bytes = // rt_bytes and staging_growth_bytes deliberately excluded - see the comments above
		reserve.swapchain_bytes + reserve.safety_margin_bytes;
	if (out_reserve)
		*out_reserve = reserve;

	//	Default: live budget minus that reserve, i.e. what the driver will actually hand
	//	out now (a ~16 GB heap may report ~14.5 GB once the desktop compositor holds
	//	VRAM), not a fixed slice of physical size. Bounded above by the ceiling so it
	//	cannot chase a driver over-report up to 100% of physical VRAM.
	const u64 default_target = (raw_budget > reserve.total_bytes) ? (raw_budget - reserve.total_bytes) : 0;
	out_target = _min(default_target, physical_target);
	if (out_raw_budget)
		*out_raw_budget = raw_budget;
	return TRUE;
}

BOOL VK_HW::DeviceLocalBlockStats(u32& out_block_count, u32& out_alloc_count, u64& out_block_bytes, u64& out_alloc_bytes)
{
	out_block_count = 0;
	out_alloc_count = 0;
	out_block_bytes = 0;
	out_alloc_bytes = 0;
	if (VK_NULL_HANDLE == vma_allocator)
		return FALSE;

	VmaTotalStatistics tot{};
	vmaCalculateStatistics(vma_allocator, &tot);
	const VmaStatistics& s = tot.memoryHeap[device_local_heap_index].statistics;
	out_block_count = s.blockCount;
	out_alloc_count = s.allocationCount;
	out_block_bytes = s.blockBytes;
	out_alloc_bytes = s.allocationBytes;
	return TRUE;
}

VK_HW::ResetMemorySnapshot VK_HW::SnapshotResetMemory() const
{
	ResetMemorySnapshot out;

	// The current physical_device's largest DEVICE_LOCAL heap, selected fresh on every
	// call (not device_local_heap_index or its non-device-local fallback), so vma_valid
	// never mislabels a non-device-local heap and never carries a stale index across
	// device recreation. Normally the same heap LargestDeviceLocalHeapBudget/
	// DeviceLocalBlockStats select. One vmaGetHeapBudgets sample supplies budget, usage
	// and the block/allocation counts and bytes together.
	if (VK_NULL_HANDLE != vma_allocator && VK_NULL_HANDLE != physical_device)
	{
		VkPhysicalDeviceMemoryProperties props{};
		vkGetPhysicalDeviceMemoryProperties(physical_device, &props);
		u32 heap = u32(-1);
		u64 heap_size = 0;
		for (u32 h = 0; h < props.memoryHeapCount; ++h)
		{
			if ((props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
			    props.memoryHeaps[h].size > heap_size)
			{
				heap_size = props.memoryHeaps[h].size;
				heap = h;
			}
		}
		if (u32(-1) != heap)
		{
			VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
			vmaGetHeapBudgets(vma_allocator, budgets);
			out.vma_valid = TRUE;
			out.vma_heap = heap;
			out.vma_usage = budgets[heap].usage;
			out.vma_budget = budgets[heap].budget;
			out.vma_block_count = budgets[heap].statistics.blockCount;
			out.vma_allocation_count = budgets[heap].statistics.allocationCount;
			out.vma_block_bytes = budgets[heap].statistics.blockBytes;
			out.vma_allocation_bytes = budgets[heap].statistics.allocationBytes;
			out.vma_slack_bytes = (out.vma_block_bytes > out.vma_allocation_bytes)
				? (out.vma_block_bytes - out.vma_allocation_bytes) : 0;
		}
	}

	{
		xrCriticalSectionGuard guard(m_static_buffer_guard);
		out.static_retired_count = u32(m_retired_buffers.size());
		for (const RetiredBuffer& retired_buffer : m_retired_buffers)
		{
			auto it = m_static_buffers.find(retired_buffer.buffer);
			if (it != m_static_buffers.end())
			{
				VmaAllocationInfo info{};
				vmaGetAllocationInfo(vma_allocator, it->second, &info);
				out.static_retired_bytes += info.size;
			}
		}
		out.static_live_count = u32(m_static_buffers.size()) - out.static_retired_count;
		u64 total_bytes = 0;
		for (const auto& kv : m_static_buffers)
		{
			VmaAllocationInfo info{};
			vmaGetAllocationInfo(vma_allocator, kv.second, &info);
			total_bytes += info.size;
		}
		out.static_live_bytes = total_bytes - out.static_retired_bytes;
	}

	// Coverage matches StagingCurrentBytes/StagingPeakBytes: staging not
	// bracketed by NoteStagingAlloc/NoteStagingFree at its call sites is
	// not reflected here.
	{
		xrCriticalSectionGuard guard(m_staging_guard);
		out.staging_current_bytes = m_staging_bytes_current;
		out.staging_peak_bytes = m_staging_bytes_peak;
	}

	return out;
}

u32 VK_HW::HeapPressureSkip()
{
	u64 target = 0, usage = 0, raw_budget = 0, physical_target = 0;
	u64 heap_size = 0, staging_current = 0, staging_peak = 0;
	float budget_fraction = 0.0f;
	VK_StreamingReserve reserve;
	if (!DeviceLocalStreamingBudget(target, usage, &raw_budget, nullptr, &physical_target, &reserve,
	        &heap_size, &budget_fraction, &staging_current, &staging_peak) || 0 == raw_budget)
		return 0;

	//	RAW pressure only. This gate stops vmaCreateImage failing outright and dropping a
	//	texture to the 1x1 stand-in: emergency-OOM protection, not streaming policy.
	//	Feeding the lower PHYSICAL TARGET here would make the textures that load LAST
	//	permanently blurrier (load order deciding quality); the target belongs to the
	//	residency controller (vkResidency.cpp), which can move a texture both ways later.
	//
	//	The band must NOT be a fixed percentage of the raw budget: the controller parks
	//	raw usage at (raw_budget - reserve) / raw_budget, a high but normal fraction, so
	//	fixed 75/87/94% bands over the same budget would fire on that steady state and
	//	latch the gate, loading every later texture several mips short.
	//
	//	So the band is keyed on the RESERVE (still a raw, driver-derived signal, never the
	//	physical ceiling). `raw_free == reserve.total_bytes` means the controller is
	//	exactly on target (skip NOTHING). Only when raw_free falls BELOW the reserve is
	//	something eating the swapchain/safety margin, i.e. approaching allocation failure,
	//	and the bands measure how much of that margin is gone. Render-target bytes are not
	//	part of the margin (already inside `usage`/raw_free) and staging growth is host
	//	memory. raw_free is used rather than vkResidency's raw_headroom because that one
	//	is floored at zero and cannot express depth past the target.
	const u64 raw_free = (raw_budget > usage) ? (raw_budget - usage) : 0;
	const u64 reserve_total = reserve.total_bytes;
	const u64 consumed = (reserve_total > raw_free) ? (reserve_total - raw_free) : 0;
	const u32 consumed_percent = reserve_total ? u32((consumed * 100) / reserve_total) : 0;
	//	Logged only, so the raw signal stays visible next to the reserve signal the band
	//	uses.
	const u32 raw_percent = u32((usage * 100) / raw_budget);
	const u32 target_percent = target ? u32((usage * 100) / target) : 0;

	//	Latched band with downward hysteresis, in the reserve-consumed units of the entries
	//	below. The driver re-reports its budget frame to frame at constant usage, so a bare
	//	threshold would flap the load-time skip mid-level-load and bake load ORDER into
	//	texture quality. Raising the band is immediate (it is the OOM guard); dropping one
	//	needs consumption to fall k_release_margin points BELOW the threshold that raised it.
	//	TODO: the OOM-guard slack scales with the reserve. The top band (90% of
	//	reserve consumed, skip 4) engages at raw_free <= 10% of the reserve, so a
	//	smaller reserve means less absolute cushion against a burst of concurrent
	//	loader-thread admissions between two HeapPressureSkip calls. Not a proven
	//	regression. Option: raise the top band's entry percent (or add a fifth band)
	//	so the absolute MB trigger of the strongest skip does not shrink with the
	//	reserve.
	static const u32 k_band_entry[] = {0, 25, 50, 75, 90}; // band i is entered at consumed_percent >= entry[i]
	static const u32 k_band_skip[] = {0, 1, 2, 3, 4}; // bounded: controller can recover one-mip transitions
	constexpr LONG k_band_last = LONG(sizeof(k_band_skip) / sizeof(k_band_skip[0])) - 1;
	constexpr u32 k_release_margin = 8;

	//	One latched band shared by every textures_load_tasks worker. A relaxed atomic: the
	//	load and store are not one atomic step, so two racing loaders can move the band one
	//	step more or less for one texture, which the residency controller recovers.
	static std::atomic<LONG> s_band{0};
	LONG band = s_band.load(std::memory_order_relaxed);
	if (band < 0) band = 0;
	if (band > k_band_last) band = k_band_last;
	while (band < k_band_last && consumed_percent >= k_band_entry[band + 1])
		++band;
	while (band > 0 && consumed_percent + k_release_margin < k_band_entry[band])
		--band;
	s_band.store(band, std::memory_order_relaxed);
	const u32 skip = k_band_skip[band];

	//	Last REPORTED skip, so a band change is logged once rather than per DDS load.
	//	Atomic because several loader threads run this at once; -1 initial so the first
	//	call logs, including the skip-0 baseline.
	static std::atomic<LONG> s_reported_skip{-1};
	if (LONG(skip) != s_reported_skip.exchange(LONG(skip), std::memory_order_relaxed))
	{
		const ELogSeverity severity = skip ? ELogSeverity::Warning : ELogSeverity::Info;
		const ERendererLogVisibility visibility =
			skip ? ERendererLogVisibility::MainAndDedicated : ERendererLogVisibility::DedicatedOnly;
		RendererLog(ELogCategory::Memory, severity, visibility,
		      "VK textures: raw budget %u/%u MB (%u%% used) | reserve %u MB = swapchain %u%s + safety %u (staging-growth %u MB excluded - host memory; rt %u MB excluded - already in usage) "
		      "| raw free %u MB -> reserve consumed %u MB (%u%%) -> load-time top-mip skip %u (band %u/%u) "
		      "| physical ceiling %u MB, effective target %u MB%s (%u%% used) is the residency controller's signal, not this gate's",
		      u32(usage >> 20), u32(raw_budget >> 20), raw_percent,
		      u32(reserve_total >> 20), u32(reserve.swapchain_bytes >> 20),
		      reserve.swapchain_known ? "" : "(n/a)", u32(reserve.safety_margin_bytes >> 20), u32(reserve.staging_growth_bytes >> 20),
		      u32(reserve.rt_bytes >> 20),
		      u32(raw_free >> 20), u32(consumed >> 20), consumed_percent, skip, u32(band), u32(k_band_last),
		      u32(physical_target >> 20), u32(target >> 20),
		      target < physical_target ? " [live-budget-bound]" : " [ceiling-bound]", target_percent);

				//	Budget line, same gate as the "VK textures:" line above (first call and band
				//	transitions; with no new texture loads HeapPressureSkip is not called, so
				//	nothing more is emitted). It names which of {raw, ceiling, target} bounds
				//	current behaviour; see DeviceLocalStreamingBudget/HeapPressureSkip in vkHW.h
				//	(the skip gates on the raw budget; target is a soft policy signal for
				//	vkResidency.cpp only).
		const s64 target_headroom_bytes = s64(target) - s64(usage);
		const s32 target_headroom_mb = s32(target_headroom_bytes / (1ll << 20));
		const s32 target_over_mb = (target_headroom_mb < 0) ? -target_headroom_mb : 0;
				//	Reserve-adjusted, matching vkResidency.cpp's AutoPressureSnapshot::
				//	raw_headroom_bytes (same inputs, same floor at zero) so the two lanes never
				//	report different "raw headroom" numbers. Zero means consumed_percent hit
				//	100%: the swapchain/safety margin itself is being spent.
		const u64 raw_headroom = (raw_free > reserve_total) ? (raw_free - reserve_total) : 0;
		const char* bound_by =
			(0 == raw_headroom) ? "raw" : // reserve margin exhausted - vmaCreateImage failure is imminent, target is moot
			(target < physical_target) ? "target" : // live-budget default, not clipped by the fixed ceiling
			"ceiling"; // the r__vk_streaming_budget fraction of physical size clips the target below the live default
		RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		      "VK vram budget: heap=%u MB | raw=%u/%u MB (%u%%) | raw_headroom=%u MB | budget_fraction=%.2f | "
		      "ceiling=%u MB | target=%u MB (%u%% used) | target_headroom=%d MB | target_exceeded=%s %d MB | "
		      "bound_by=%s | reserve_total=%u MB (swapchain=%u MB%s + safety=%u MB; "
		      "staging_growth=%u MB [peak=%u MB current=%u MB] and rt=%u MB diagnostic-only, excluded from reserve_total) | "
		      "pressure_band=%u/%u | pressure_consumed_percent=%u%%",
		      u32(heap_size >> 20),
		      u32(usage >> 20), u32(raw_budget >> 20), raw_percent,
		      u32(raw_headroom >> 20),
		      double(budget_fraction),
		      u32(physical_target >> 20),
		      u32(target >> 20), target_percent,
		      target_headroom_mb,
		      target_headroom_mb < 0 ? "YES" : "NO", target_over_mb,
		      bound_by,
		      u32(reserve_total >> 20), u32(reserve.swapchain_bytes >> 20), reserve.swapchain_known ? "" : "(n/a)",
		      u32(reserve.safety_margin_bytes >> 20),
		      u32(reserve.staging_growth_bytes >> 20), u32(staging_peak >> 20), u32(staging_current >> 20),
		      u32(reserve.rt_bytes >> 20),
		      u32(band), u32(k_band_last),
		      consumed_percent);
	}
	return skip;
}

void VK_HW::LogMemoryTypes()
{
		//	One dump per level at most; the budget lives in the shared table (vkLog.h) and
		//	resets at level load, so a second-level failure still reports.
	if (!r5_report_once("VK memory types"))
		return;

	VkPhysicalDeviceMemoryProperties props{};
	vkGetPhysicalDeviceMemoryProperties(physical_device, &props);
	for (u32 i = 0; i < props.memoryTypeCount; ++i)
	{
		const VkMemoryPropertyFlags f = props.memoryTypes[i].propertyFlags;
		// Failure-only caller: main-visible so evidence survives without
		// the diagnostic gate and the modal fatal that follows the allocator refusal.
		RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			"VK memory type %u: heap %u%s%s%s%s", i, props.memoryTypes[i].heapIndex,
		    (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? " DEVICE_LOCAL" : "",
		    (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) ? " HOST_VISIBLE" : "",
		    (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? " HOST_COHERENT" : "",
		    (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) ? " HOST_CACHED" : "");
	}
}

void VK_HW::StaticBufferStats(u32& live, u32& retired, u64& bytes) const
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	retired = u32(m_retired_buffers.size());
	u64 retired_bytes = 0;
	for (const RetiredBuffer& retired_buffer : m_retired_buffers)
	{
		auto it = m_static_buffers.find(retired_buffer.buffer);
		if (it != m_static_buffers.end())
		{
			VmaAllocationInfo info{};
			vmaGetAllocationInfo(vma_allocator, it->second, &info);
			retired_bytes += info.size;
		}
	}
	live = u32(m_static_buffers.size()) - retired;
	bytes = 0;
	for (const auto& kv : m_static_buffers)
	{
		VmaAllocationInfo info{};
		vmaGetAllocationInfo(vma_allocator, kv.second, &info);
		bytes += info.size;
	}
	bytes -= retired_bytes;
}

void VK_HW::NoteStagingAlloc(u64 bytes)
{
	xrCriticalSectionGuard guard(m_staging_guard);
	m_staging_bytes_current += bytes;
	if (m_staging_bytes_current > m_staging_bytes_peak)
		m_staging_bytes_peak = m_staging_bytes_current;
}

void VK_HW::NoteStagingFree(u64 bytes)
{
	xrCriticalSectionGuard guard(m_staging_guard);
	m_staging_bytes_current -= bytes; // paired 1:1 with NoteStagingAlloc; see call sites
}

u64 VK_HW::StagingPeakBytes() const
{
	xrCriticalSectionGuard guard(m_staging_guard);
	return m_staging_bytes_peak;
}

BOOL VK_HW::FormatSupportsStorageImage(VkFormat format) const
{
	if (VK_NULL_HANDLE == physical_device || VK_FORMAT_UNDEFINED == format)
		return FALSE;
	VkFormatProperties fp{};
	vkGetPhysicalDeviceFormatProperties(physical_device, format, &fp);
	if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
		return FALSE;
	switch (format)
	{
	//	The core storage-image set (Vulkan spec, "Required Format Support"):
	//	usable without shaderStorageImageExtendedFormats.
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SNORM:
	case VK_FORMAT_R8G8B8A8_UINT:
	case VK_FORMAT_R8G8B8A8_SINT:
	case VK_FORMAT_R16G16B16A16_UINT:
	case VK_FORMAT_R16G16B16A16_SINT:
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R32_UINT:
	case VK_FORMAT_R32_SINT:
	case VK_FORMAT_R32_SFLOAT:
	case VK_FORMAT_R32G32_UINT:
	case VK_FORMAT_R32G32_SINT:
	case VK_FORMAT_R32G32_SFLOAT:
	case VK_FORMAT_R32G32B32A32_UINT:
	case VK_FORMAT_R32G32B32A32_SINT:
	case VK_FORMAT_R32G32B32A32_SFLOAT:
		return TRUE;
	default:
		return has_storage_ext_formats;
	}
}

u64 VK_HW::StagingCurrentBytes() const
{
	xrCriticalSectionGuard guard(m_staging_guard);
	return m_staging_bytes_current;
}

u64 VK_HW::StagingTakeAcquiredBytes()
{
	return m_staging_bytes_acquired.exchange(0, std::memory_order_relaxed);
}

void VK_HW::DestroyStaticBuffer(VkBuffer buffer)
{
	//	Retired, not freed: a model can die mid-level and its vertex buffer is
	//	still named by the command buffers of the frames in flight. Same
	//	deferral the texture registry does, against the same timeline.
	if (VK_NULL_HANDLE == buffer)
		return;
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	if (m_static_buffers.find(buffer) == m_static_buffers.end())
		return;
	if (!m_retired_buffer_set.insert(buffer).second)
		return;
	RetiredBuffer r;
	r.buffer = buffer;
		// timeline_next + 1, matching VK_TextureRegistry::Release: timeline_next is still the
		// last frame's already-submitted value until EndFrame's submit bumps it, and a
		// buffer freed mid-frame must survive until THIS frame's submit completes.
	r.timeline_value = FrameLoopVK.timeline_next + 1;
	r.upload_value = upload_timeline_next.load();
	m_retired_buffers.push_back(r);
}

void VK_HW::CollectStaticBuffers(BOOL force)
{
		//	A force collect frees without consulting any timeline, and the pending upload
		//	batch may still name these buffers (copy targets stamped but not yet submitted):
		//	submit it and wait it out BEFORE taking the buffer guard, so no upload lock is
		//	ever taken under m_static_buffer_guard. The level-unload sequence calls this
		//	first, which also drains the batch for the texture/render-target force collects
		//	after it.
	if (force)
		DrainUploads();
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	if (m_retired_buffers.empty())
		return;

	u64 completed = 0, upload_completed = 0;
	if (!force)
	{
		vkGetSemaphoreCounterValue(device, FrameLoopVK.timeline, &completed);
		vkGetSemaphoreCounterValue(device, upload_timeline, &upload_completed);
	}

	for (u32 i = 0; i < m_retired_buffers.size();)
	{
		if (force || (m_retired_buffers[i].timeline_value <= completed &&
		              m_retired_buffers[i].upload_value <= upload_completed))
		{
			auto it = m_static_buffers.find(m_retired_buffers[i].buffer);
			if (it != m_static_buffers.end())
			{
				vmaDestroyBuffer(vma_allocator, it->first, it->second);
				m_static_buffers.erase(it);
			}
			m_retired_buffer_set.erase(m_retired_buffers[i].buffer);
			m_retired_buffers[i] = m_retired_buffers.back();
			m_retired_buffers.pop_back();
		}
		else
			++i;
	}
}

void VK_HW::DestroyAllStaticBuffers()
{
	xrCriticalSectionGuard guard(m_static_buffer_guard);
	m_retired_buffers.clear();
	m_retired_buffer_set.clear();
	for (auto& kv : m_static_buffers)
		vmaDestroyBuffer(vma_allocator, kv.first, kv.second);
	m_static_buffers.clear();
}

//--------------------------------------------------------------------------------------------------------------
// Occlusion queries. Pool lifecycle is in CreateDevice/DestroyDevice; layout, threading
// and result-validity rules are documented at the declarations in vkHW.h. The
// Begin/End/Cancel primitives are called by the occlusion pass (CRenderTarget).

void VK_HW::OccqClearBookkeeping()
{
	for (u32 s = 0; s < R5_FRAMES_IN_FLIGHT; ++s)
	{
		occq_used[s] = 0;
		occq_submitted[s] = false;
		occq_epoch[s] = 0;
		occq_harvested[s] = false;
		for (u64& w : occq_invalid[s])
			w = 0;
	}
	occq_result_count = 0;
	occq_harvest_slot = R5_OCCQ_NONE;
	occq_result_epoch = 0;
	for (u32 s = 0; s < R5_FRAMES_IN_FLIGHT; ++s)
	{
		occq_reset_frame[s] = 0;
		occq_reset_cmd[s] = false;
	}
	occq_harvest_info = VK_OccqHarvestInfo{};
}

void VK_HW::OccqResetSlot(VkCommandBuffer cmd, u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT)
		return;
		//	Host bookkeeping and the GPU-side reset move together: from here the slot's use is
		//	fresh (no queries issued, not submitted, not harvested). Done outside any render
		//	scope (the caller is BeginFrame, before the frame target's lazy open) and
		//	unconditionally, so a mid-frame gate change cannot leave a slot with unreset
		//	queries.
	occq_used[slot] = 0;
	occq_submitted[slot] = false;
	occq_harvested[slot] = false;
	occq_epoch[slot] = FrameLoopVK.timeline_epoch.load(std::memory_order_acquire);
	for (u64& w : occq_invalid[slot])
		w = 0;
	//	Host reset when supported: BeginFrame already waited out the slot's
	//	previous submit and OccqCollectSlot already read its results, so nothing
	//	can still be using or need these queries
	//	(VUID-vkResetQueryPool-firstQuery-02741). Otherwise the GPU command is
	//	recorded.
	const bool host_reset = has_host_query_reset;
	occq_reset_frame[slot] = Device.dwFrame;
	occq_reset_cmd[slot] = !host_reset;
	if (host_reset)
		vkResetQueryPool(device, occq_pool, slot * R5_OCCQ_PER_SLOT, R5_OCCQ_PER_SLOT);
	else
		vkCmdResetQueryPool(cmd, occq_pool, slot * R5_OCCQ_PER_SLOT, R5_OCCQ_PER_SLOT);
}

u32 VK_HW::OccqBegin(VkCommandBuffer cmd)
{
	//	m_frame_valid: between a successful BeginFrame and its EndFrame, the one
	//	window in which frame_index names the slot `cmd` belongs to.
	if (VK_NULL_HANDLE == occq_pool || !FrameLoopVK.m_frame_valid)
		return R5_OCCQ_NONE;
	const u32 slot = FrameLoopVK.frame_index;
	const u32 idx = occq_used[slot];
	if (idx >= R5_OCCQ_PER_SLOT)
		return R5_OCCQ_NONE;
	//	Gated on the device feature: setting the bit without occlusionQueryPrecise
	//	is a VUID violation.
	const VkQueryControlFlags control = has_occlusion_query_precise ? VK_QUERY_CONTROL_PRECISE_BIT : 0;
	vkCmdBeginQuery(cmd, occq_pool, slot * R5_OCCQ_PER_SLOT + idx, control);
	occq_used[slot] = idx + 1;
	return idx;
}

void VK_HW::OccqEnd(VkCommandBuffer cmd, u32 idx)
{
	if (VK_NULL_HANDLE == occq_pool || R5_OCCQ_NONE == idx || !FrameLoopVK.m_frame_valid)
		return;
	const u32 slot = FrameLoopVK.frame_index;
	if (idx >= occq_used[slot])
		return; // never begun this use: ending it would be a VUID violation
	vkCmdEndQuery(cmd, occq_pool, slot * R5_OCCQ_PER_SLOT + idx);
}

void VK_HW::OccqCancel(u32 idx)
{
	if (VK_NULL_HANDLE == occq_pool || R5_OCCQ_NONE == idx || !FrameLoopVK.m_frame_valid)
		return;
	const u32 slot = FrameLoopVK.frame_index;
	if (idx >= occq_used[slot])
		return;
	occq_invalid[slot][idx >> 6] |= 1ull << (idx & 63);
}

void VK_HW::OccqNoteSubmitted(u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT)
		return;
	occq_submitted[slot] = true;
}

bool VK_HW::OccqSlotComplete(u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT || !occq_submitted[slot] ||
	    occq_epoch[slot] != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire) || VK_NULL_HANDLE == FrameLoopVK.timeline)
		return false;
	//	The same semaphore BeginFrame waits on, compared against the same
	//	per-slot value (Frame::timeline_value, stored by EndFrame next to
	//	OccqNoteSubmitted). A counter at or past it means that submit - reset,
	//	queries and all - has fully executed.
	u64 completed = 0;
	const VkResult res = vkGetSemaphoreCounterValue(device, FrameLoopVK.timeline, &completed);
	if (VK_ERROR_DEVICE_LOST == res)
		device_lost.fetch_add(1, std::memory_order_relaxed);
	if (VK_SUCCESS != res)
		return false;
	return completed >= FrameLoopVK.frames[slot].timeline_value;
}

void VK_HW::OccqCollectSlot(u32 slot)
{
	if (VK_NULL_HANDLE == occq_pool || slot >= R5_FRAMES_IN_FLIGHT)
		return;
		//	Idempotent per slot use: BeginFrame can return FALSE after its timeline wait
		//	(acquire OUT_OF_DATE) and be retried for the same slot before any reset is
		//	recorded; the pool range and counts are unchanged, so the retry keeps the cached
		//	entries.
	if (occq_harvested[slot] && occq_harvest_slot == slot)
		return;
	occq_harvested[slot] = true;
	occq_harvest_slot = slot;
	occq_result_epoch = FrameLoopVK.timeline_epoch.load(std::memory_order_acquire);
	occq_result_count = 0;
	memset(occq_raw_samples, 0, sizeof(occq_raw_samples));

	const u32 used = occq_used[slot];
	//	The READ use's reset provenance, before OccqResetSlot (later in BeginFrame)
	//	overwrites it for the new use. For the occlusion flip report only.
	occq_harvest_info = VK_OccqHarvestInfo{};
	occq_harvest_info.reset_frame = occq_reset_frame[slot];
	occq_harvest_info.reset_cmd = occq_reset_cmd[slot];
	occq_harvest_info.collect_frame = Device.dwFrame;
	occq_harvest_info.used = used;
	//	Epoch, submitted and the timeline counter all gate the read (see
	//	OccqSlotComplete): an un-submitted use (failed vkEndCommandBuffer) never
	//	executed its reset, so its range still holds the use before it, and an
	//	entry from before a frame-loop Create() describes a restarted timeline.
	if (0 == used || !OccqSlotComplete(slot))
		return;

	//	ONE call for the slot's `used` queries; {samples, availability} pairs.
	//	No WAIT_BIT: a CPU read must never block. VK_NOT_READY is legal (some
	//	query unavailable) and is handled per entry through the availability
	//	word.
	u64 data[R5_OCCQ_PER_SLOT * 2];
	const VkResult res = vkGetQueryPoolResults(
		device, occq_pool, slot * R5_OCCQ_PER_SLOT, used,
		sizeof(u64) * 2 * used, data, sizeof(u64) * 2,
		VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
	if (VK_ERROR_DEVICE_LOST == res)
		device_lost.fetch_add(1, std::memory_order_relaxed);
	const bool usable = (VK_SUCCESS == res || VK_NOT_READY == res); // anything else: all Invalid, fail open
	occq_harvest_info.read = true;
	occq_harvest_info.vk_result = s32(res);

	for (u32 i = 0; i < used; ++i)
	{
		EOccqResult r;
		if (!usable || (occq_invalid[slot][i >> 6] & (1ull << (i & 63))) || 0 == data[i * 2 + 1])
			r = EOccqResult::Invalid;
		else if (0 != data[i * 2])
			r = EOccqResult::Visible;
		else
			r = EOccqResult::Hidden;
		occq_result[i] = r;
		occq_raw_samples[i] = data[i * 2];
	}
	occq_result_count = used;
}

u32 VK_HW::OccqHarvest(u32 slot, EOccqResult* out, u32 n_max) const
{
	if (VK_NULL_HANDLE == occq_pool || nullptr == out || slot != occq_harvest_slot ||
	    occq_result_epoch != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire))
		return 0;
	const u32 n = _min(occq_result_count, n_max);
	for (u32 i = 0; i < n; ++i)
		out[i] = occq_result[i];
	return n;
}

u32 VK_HW::OccqRawSamples(u32 slot, u64* out, u32 n_max) const
{
	if (VK_NULL_HANDLE == occq_pool || nullptr == out || slot != occq_harvest_slot ||
	    occq_result_epoch != FrameLoopVK.timeline_epoch.load(std::memory_order_acquire))
		return 0;
	const u32 n = _min(occq_result_count, n_max);
	for (u32 i = 0; i < n; ++i)
		out[i] = occq_raw_samples[i];
	return n;
}
