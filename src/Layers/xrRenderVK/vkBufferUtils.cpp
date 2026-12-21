// vkBufferUtils.cpp : static vertex and index buffers.
//
// R5's half of the dx10BufferUtils namespace (see that header for why the name is shared). These are
// the buffers everything with real geometry needs (level meshes, models through FVisual/FSkinned,
// detail grass), as opposed to the per-frame dynamic streams in vkDStreams.
//
// Device-local memory with a staging upload, not host-visible: the content is written once at load and
// read by the GPU every frame for the life of the level. VMA picks the heap; the staging slice recycles
// once the upload timeline passes its batch.

#include "stdafx.h"
#include "vkHW.h"
#include "vkTexture.h"
#include "vkLog.h"
#include "vkStreamline.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "../xrRenderDX10/dx10BufferUtils.h"
#include <atomic>

namespace
{
// One-shot upload on the graphics queue, sharing HWVK.upload_pool with the texture uploads. The copy is
// recorded into the shared upload batch command buffer under HWVK's upload-batch guard, which
// AllocateUploadCmd takes and SubmitUploadCmdAsync releases (vkHW.h); a VkCommandPool is externally
// synchronized for recording too. queue_guard is not held: it is taken only, briefly, when a closed
// batch is submitted (threading rule as in vkTexture.cpp).
//
// The copy goes through HWVK's persistent staging ring (StagingAcquire / AllocateUploadCmd /
// SubmitUploadCmdAsync; ring implementation at the bottom of this file) and joins a batch submitted once
// per 64 copies / 16 MiB / frame boundary / wait, not once per buffer. Nothing waits on the GPU here:
// the buffer is consumed by later submissions on the same graphics queue, ordered after the copy by the
// barrier recorded below, and the batch is flushed before any frame that could read it is submitted.

// buffers that landed in system memory after the device heap filled
std::atomic<u32> s_demoted{0};
std::atomic<u64> s_demoted_bytes{0};

HRESULT r5_create_static_buffer(R5_Buffer** out, const void* data, u32 size, VkBufferUsageFlags usage)
{
	if (!out || 0 == size)
		return E_FAIL;
	*out = nullptr;

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = size;
	bci.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

	VmaAllocationCreateInfo aci{};
	//	AUTO_PREFER_DEVICE, not plain AUTO: plain AUTO only has to satisfy the usage, and on AMD the
	//	DEVICE_LOCAL|HOST_VISIBLE types qualify. With resizable BAR the whole VRAM heap is host-visible,
	//	so PREFER_DEVICE keeps the placement deliberate; host memory is the explicit fallback below.
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
	//	Not VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT: AUTO without host access already picks
	//	device-local, and a dedicated VkDeviceMemory per buffer would exhaust maxMemoryAllocationCount
	//	(drivers cap it around 4096) on a modpack with thousands of models, each with a vertex and an
	//	index buffer. Sub-allocating from VMA's blocks is the point of using VMA.
	aci.flags = 0;

	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	VkResult res = vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &alloc, nullptr);
	if (VK_SUCCESS != res)
	{
		//	Device heap exhausted. D3D11 survives oversubscription because WDDM pages device memory
		//	behind the driver; Vulkan reports the budget and fails. Reproduce the D3D behaviour
		//	explicitly by placing the buffer in system memory. Every Vulkan memory type supports buffers,
		//	so this fails only when the machine is out of RAM too. The GPU reads it over the bus: slower,
		//	never wrong.
		VmaAllocationCreateInfo host{};
		host.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
		const VkResult host_res = vmaCreateBuffer(HWVK.vma_allocator, &bci, &host, &buffer, &alloc, nullptr);
		if (VK_SUCCESS == host_res)
		{
			const u32 demoted = ++s_demoted;
			const u64 demoted_bytes = (s_demoted_bytes += size);
			if (demoted <= 8 || 0 == (demoted & 255))
				RendererLog(ELogCategory::Memory, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
				    "VK buffers: device heap full (VkResult %d), %u B in system memory (%u demoted, %u MB)",
				    int(res), size, demoted, u32(demoted_bytes >> 20));
			res = VK_SUCCESS;
		}
		else
		{
			//	Both placements refused: name the layer that refused. VMA retries every memory type
			//	compatible with the resource, so a host-preferred failure means either the driver would not
			//	create the VkBuffer at all (address space or kernel commit; no memory-type choice fixes
			//	that) or memoryTypeBits never offered a host type. The bare-create probe separates the two.
			static std::atomic<bool> once{false};
			if (!once.exchange(true))
			{
				VkBuffer probe = VK_NULL_HANDLE;
				const VkResult probe_res = vkCreateBuffer(HWVK.device, &bci, nullptr, &probe);
				u32 type_bits = 0;
				if (VK_SUCCESS == probe_res)
				{
					VkMemoryRequirements mr{};
					vkGetBufferMemoryRequirements(HWVK.device, probe, &mr);
					type_bits = mr.memoryTypeBits;
					vkDestroyBuffer(HWVK.device, probe, nullptr);
				}
				RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK buffers: refused both placements - device %d, host %d, "
				    "bare vkCreateBuffer %d, memoryTypeBits %08X",
				    int(res), int(host_res), int(probe_res), type_bits);
				HWVK.LogMemoryTypes();
			}
		}
	}
	if (VK_SUCCESS != res)
	{
		//	The VkResult distinguishes OUT_OF_DEVICE_MEMORY from TOO_MANY_OBJECTS, which need different
		//	fixes.
		RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK buffers: allocation failed (%u B, VkResult %d)", size, int(res));

		//	Once per run, dump what the allocator holds: the heap budget against the registry split says
		//	whether a failure is retention or genuine capacity. MainAndDedicated because this runs only
		//	after a fatal allocation failure, and a DedicatedOnly record is dropped unless -dxdebug or
		//	-vkdebug is set, before R_CHK opens its modal.
		static std::atomic<bool> reported{false};
		if (!reported.exchange(true))
		{
			VkPhysicalDeviceMemoryProperties props{};
			vkGetPhysicalDeviceMemoryProperties(HWVK.physical_device, &props);
			VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
			vmaGetHeapBudgets(HWVK.vma_allocator, budgets);
			for (u32 h = 0; h < props.memoryHeapCount; ++h)
			{
				RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				    "VK budget: heap %u%s - usage %u MB / budget %u MB, "
				    "VMA blocks %u (%u MB), allocations %u (%u MB)",
				    h, (props.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? " [device-local]" : "",
				    u32(budgets[h].usage / (1024 * 1024)), u32(budgets[h].budget / (1024 * 1024)),
				    budgets[h].statistics.blockCount, u32(budgets[h].statistics.blockBytes / (1024 * 1024)),
				    budgets[h].statistics.allocationCount, u32(budgets[h].statistics.allocationBytes / (1024 * 1024)));
			}
			u32 blive = 0, bret = 0, tlive = 0, tret = 0;
			u64 bbytes = 0, tbytes = 0;
			HWVK.StaticBufferStats(blive, bret, bbytes);
			TexturesVK.Stats(tlive, tret, tbytes);
			RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK budget: static buffers %u live + %u retired, %u MB; "
			    "textures %u live + %u retired, %u MB",
			    blive, bret, u32(bbytes / (1024 * 1024)),
			    tlive, tret, u32(tbytes / (1024 * 1024)));
			u32 di = 0;
			u64 db = 0;
			TexturesVK.DemotedStats(di, db);
			const u32 demoted_now = s_demoted.load();
			if (demoted_now || di)
				RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				    "VK budget: demoted to system memory - %u buffers %u MB, %u textures %u MB",
				    demoted_now, u32(s_demoted_bytes.load() >> 20), di, u32(db >> 20));
		}
		return E_FAIL;
	}

	HWVK.RegisterStaticBuffer(buffer, alloc);

	R5_Buffer* wrapper = xr_new<R5_Buffer>();
	wrapper->handle = buffer;
	wrapper->size = size;

	//	A null source is legal (the level loader creates then fills some buffers) and leaves the
	//	contents undefined, as in D3D.
	if (!data)
	{
		*out = wrapper;
		return S_OK;
	}

	//	Staging comes from the persistent ring (see StagingAcquire), reserved before the upload span
	//	opens because it may block on the GPU. Its memory is PREFER_HOST rather than AUTO: with
	//	resizable BAR the whole device heap is host-visible, so AUTO lands staging in VRAM and fails
	//	there while system RAM sits empty.
	VK_HW::StagingSlice slice;
	if (!HWVK.StagingAcquire(size, slice))
	{
		RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK buffers: staging allocation failed (%u B)", size);
		//	The destination buffer and its wrapper are already live; bailing without freeing them would
		//	leak both.
		HWVK.DestroyStaticBuffer(buffer);
		xr_delete(wrapper);
		return E_FAIL;
	}
	memcpy(slice.mapped, data, size);
	HWVK.StagingFlush(slice);

	HRESULT hr = S_OK;
	{
		//	Allocate, record and submit are one upload-batch span: AllocateUploadCmd takes the batch guard
		//	that serializes recording into the shared command buffer and SubmitUploadCmdAsync releases it.
		VK_UploadBatchScope span;
		if (!span.valid())
		{
			RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK buffers: upload command buffer unavailable (%u B)", size);
			HWVK.StagingAbandon(slice);
			hr = E_FAIL;
		}
		else
		{
			VkBufferCopy region{};
			region.srcOffset = slice.offset;
			region.size = size;
			vkCmdCopyBuffer(span.cmd(), slice.buffer, buffer, 1, &region);

			//	The copy's visibility to the vertex-input stage (the only reader: usage is VERTEX/INDEX
			//	only) is one end-of-batch barrier the batch records for every geometry copy in it (see
			//	VK_HW::NoteUploadedGeometryBuffer). Its destination scope orders every later submission on
			//	this queue after the copy.
			HWVK.NoteUploadedGeometryBuffer();

			//	Owns the span and slice from here on, success or failure.
			if (!span.SubmitAsync(&slice))
			{
				RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK buffers: upload submit failed (%u B)", size);
				hr = E_FAIL;
			}
		}
	}

	if (SUCCEEDED(hr))
		*out = wrapper;
	else
	{
		HWVK.DestroyStaticBuffer(buffer);
		xr_delete(wrapper);
	}
	return hr;
}
} // namespace

//	The engine takes and drops these from several threads (a model built on a loader thread while the
//	render thread drops the last mesh of another), so the count is interlocked.
void R5_Buffer::AddRef()
{
	++refs;
}

void R5_Buffer::Release()
{
	const s32 left = --refs;
	if (left > 0)
		return;

	//	An over-release is otherwise silent and catastrophic: the wrapper is ours, so the second Release
	//	runs `_InterlockedDecrement` on heap memory that xr_delete already freed, a use-after-free write
	//	that surfaces later as STATUS_HEAP_CORRUPTION from an unrelated allocation. Report and stop
	//	instead of freeing twice. This cannot catch a block already reused (the decrement corrupted it
	//	before this check), but it names the caller in the common case.
	if (left < 0)
	{
		RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK buffers: over-release wrapper %p VkBuffer %p size %u refs %d -> %d",
		    (void*)this, (void*)handle, size, left + 1, left);
		if (IsDebuggerPresent())
			__debugbreak();
		return;
	}

	//	Normal frees are not logged: a teardown drops over ten thousand buffers.

	//	Not ours: the wrapper a dynamic stream embeds shares the stream's
	//	lifetime and its allocation is freed by VK_DynBuffer::Destroy.
	if (!heap)
		return;
	if (handle)
		HWVK.DestroyStaticBuffer(handle);
	R5_Buffer* self = this;
	xr_delete(self);
}

namespace dx10BufferUtils
{
HRESULT CreateVertexBuffer(ID3DVertexBuffer** ppBuffer, const void* pData, UINT DataSize, bool /*bImmutable*/)
{
	//	bImmutable is ignored: every static buffer here is device-local and written once through
	//	staging. A caller that must rewrite one needs the dynamic streams.
	return r5_create_static_buffer(ppBuffer, pData, DataSize, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
}

HRESULT CreateIndexBuffer(ID3DIndexBuffer** ppBuffer, const void* pData, UINT DataSize, bool /*bImmutable*/)
{
	return r5_create_static_buffer(ppBuffer, pData, DataSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
}
} // namespace dx10BufferUtils

// ---------------------------------------------------------------------------
// Persistent staging ring: the implementation of VK_HW::StagingAcquire (contract in vkHW.h), kept here
// because static buffers and texture uploads are its consumers and this file owns the one-shot upload
// idiom.
//
// A chunk is a large persistently mapped HOST|SEQUENTIAL_WRITE buffer, bump-allocated. It is rewound
// only when nothing reserved from it is unsubmitted (`pending == 0`) and the upload timeline has reached
// the highest value of any submit that read it (`last_value <= completed`). A request larger than a
// chunk gets a one-off `transient` chunk of exactly its size, destroyed under the same condition.
// ---------------------------------------------------------------------------
struct VK_HW::StagingChunk
{
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	u8* mapped = nullptr;
	VkDeviceSize capacity = 0;
	VkDeviceSize head = 0;   // next free byte
	u32 pending = 0;         // slices acquired and neither committed nor abandoned
	u64 last_value = 0;      // highest upload_timeline value of a submit that read this chunk
	bool transient = false;  // dedicated to one oversized request

	bool Idle(u64 completed) const { return 0 == pending && last_value <= completed; }
};

namespace
{
constexpr VkDeviceSize k_staging_chunk_bytes = VkDeviceSize(64) << 20;
//	Non-transient chunks only: 4 x 64 MB of pinned host memory is the ring's cap beyond a one-off
//	oversized request. With all four in flight an acquire waits for the oldest to drain.
constexpr u32 k_staging_max_chunks = 4;
//	Bound on StagingAcquire's wait for any further progress of the upload timeline.
constexpr u64 k_staging_progress_wait_ns = 1000ull * 1000ull;
LONG s_staging_stalls = 0;
}

VK_HW::StagingChunk* VK_HW::CreateStagingChunk(VkDeviceSize capacity, bool transient)
{
	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = capacity;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci{};
	//	PREFER_HOST + sequential-write + persistently mapped: a transfer source wants system memory (see
	//	r5_create_static_buffer on AUTO landing staging in a resizable-BAR VRAM heap) and the CPU only
	//	writes it.
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	VmaAllocationInfo ai{};
	if (VK_SUCCESS != vmaCreateBuffer(vma_allocator, &bci, &aci, &buffer, &alloc, &ai) || !ai.pMappedData)
	{
		if (VK_NULL_HANDLE != buffer)
			vmaDestroyBuffer(vma_allocator, buffer, alloc);
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK staging ring: %s chunk allocation failed (%llu MB)", transient ? "oversized" : "ring",
		    (unsigned long long)(capacity >> 20));
		return nullptr;
	}

	StagingChunk* chunk = xr_new<StagingChunk>();
	chunk->buffer = buffer;
	chunk->alloc = alloc;
	chunk->mapped = static_cast<u8*>(ai.pMappedData);
	HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(buffer)), transient ? "staging oversized chunk" : "staging ring chunk");
	chunk->capacity = capacity;
	chunk->transient = transient;
	// The ring's footprint is its chunk capacity (persistent), not per-upload bytes.
	NoteStagingAlloc(u64(capacity));
	RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK staging ring: %s chunk created, %llu MB (%u in ring)", transient ? "oversized one-off" : "ring",
	    (unsigned long long)(capacity >> 20), u32(m_staging_chunks.size()) + 1);
	return chunk;
}

BOOL VK_HW::StagingAcquire(VkDeviceSize bytes, StagingSlice& out)
{
	out = StagingSlice();

	//	One alignment for every slice: copy-offset alignment (a multiple of every texel/block size
	//	copied here) and the non-coherent atom, so a flush of one slice never reaches a neighbour.
	const VkPhysicalDeviceLimits& lim = physical_device_props.limits;
	VkDeviceSize align = 16;
	if (lim.optimalBufferCopyOffsetAlignment > align)
		align = lim.optimalBufferCopyOffsetAlignment;
	if (lim.nonCoherentAtomSize > align)
		align = lim.nonCoherentAtomSize;
	const VkDeviceSize need = ((bytes ? bytes : 1) + align - 1) & ~(align - 1);

	for (;;)
	{
		u64 wait_value = 0;
		{
			xrCriticalSectionGuard guard(m_staging_ring_guard);

			u64 completed = 0;
			vkGetSemaphoreCounterValue(device, upload_timeline, &completed);

			auto take = [&](StagingChunk* c)
			{
				out.buffer = c->buffer;
				out.offset = c->head;
				out.size = bytes;
				out.mapped = c->mapped + c->head;
				out.chunk = c;
				c->head += need;
				++c->pending;
				// StagingAbandon does not subtract: it only runs on a failed submit setup, and
				// subtracting after the per-frame drain could wrap the unsigned counter.
				m_staging_bytes_acquired.fetch_add(u64(bytes), std::memory_order_relaxed);
			};

			//	Finished one-off chunks go first so their memory is back before anything below asks for
			//	more.
			for (u32 i = 0; i < m_staging_chunks.size();)
			{
				StagingChunk* c = m_staging_chunks[i];
				if (c->transient && c->Idle(completed))
				{
					NoteStagingFree(u64(c->capacity));
					vmaDestroyBuffer(vma_allocator, c->buffer, c->alloc);
					xr_delete(c);
					m_staging_chunks.erase(m_staging_chunks.begin() + i);
				}
				else
					++i;
			}

			// 1. room left in the current chunk
			if (m_staging_current && m_staging_current->head + need <= m_staging_current->capacity)
			{
				take(m_staging_current);
				return TRUE;
			}
			// 2. a drained chunk to rewind and reuse
			u32 ring_chunks = 0;
			for (StagingChunk* c : m_staging_chunks)
			{
				if (c->transient)
					continue;
				++ring_chunks;
				if (c->Idle(completed) && need <= c->capacity)
				{
					c->head = 0;
					m_staging_current = c;
					take(c);
					return TRUE;
				}
			}
			// 3. a request too big for any ring chunk gets its own
			if (need > k_staging_chunk_bytes)
			{
				if (StagingChunk* c = CreateStagingChunk(need, true))
				{
					m_staging_chunks.push_back(c);
					take(c);
					return TRUE;
				}
				return FALSE;
			}
			// 4. grow the ring
			if (ring_chunks < k_staging_max_chunks)
			{
				if (StagingChunk* c = CreateStagingChunk(k_staging_chunk_bytes, false))
				{
					m_staging_chunks.push_back(c);
					m_staging_current = c;
					take(c);
					return TRUE;
				}
			}
			// 5. full (or the grow failed): wait for the chunk whose last submit finishes first. Chunks
			//    with unsubmitted slices cannot be waited on (their owners submit without needing this
			//    thread), so those are re-polled.
			for (StagingChunk* c : m_staging_chunks)
				if (!c->transient && 0 == c->pending && (0 == wait_value || c->last_value < wait_value))
					wait_value = c->last_value;
			if (0 == wait_value && 0 == ring_chunks)
			{
				//	No chunk exists and none could be created at ring size: last resort, a one-off chunk of
				//	exactly this request.
				if (StagingChunk* c = CreateStagingChunk(need, true))
				{
					m_staging_chunks.push_back(c);
					take(c);
					return TRUE;
				}
				return FALSE;
			}
		}

		//	Outside every lock: this wait is the ring's backpressure.
		const LONG stalls = _InterlockedIncrement(&s_staging_stalls);
		if (stalls <= 4 || 0 == (stalls & 255))
			RendererLog(ELogCategory::Synchronization, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK staging ring: full, waiting on upload value %llu (stall %ld)", (unsigned long long)wait_value, stalls);
		if (wait_value)
		{
			//	Flushes the pending upload batch first if the chunk's last reader has not been submitted,
			//	then vkWaitSemaphores.
			if (!WaitUploadCmd(wait_value))
			{
				//	A batch that failed to submit is still signalled (signal-only submit) and its staging
				//	was never read by the GPU, so the chunk is free: only a wait that did not reach the
				//	value (device lost) fails the acquire.
				u64 reached = 0;
				if (!UploadValueFailed(wait_value) ||
				    VK_SUCCESS != vkGetSemaphoreCounterValue(device, upload_timeline, &reached) ||
				    reached < wait_value)
					return FALSE;
			}
		}
		else
		{
			PROF_EVENT("VK::StagingAcquireWait", PROF_CAT(Wait));
			//	Every ring chunk has a slice acquired but not yet joined to a batch. Their owners finish
			//	without needing this thread, but there is no timeline value to wait for until they do:
			//	wait for any further progress of the upload timeline in a 1 ms slice, then re-run the whole
			//	acquire (a batch signalling meanwhile wakes this early). Device loss ends it.
			FlushUploadBatch();
			u64 completed = 0;
			vkGetSemaphoreCounterValue(device, upload_timeline, &completed);
			const u64 progress = completed + 1;
			VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
			wi.semaphoreCount = 1;
			wi.pSemaphores = &upload_timeline;
			wi.pValues = &progress;
			const VkResult wres = vkWaitSemaphores(device, &wi, k_staging_progress_wait_ns);
			if (VK_SUCCESS != wres && VK_TIMEOUT != wres)
			{
				if (VK_ERROR_DEVICE_LOST == wres)
					device_lost.fetch_add(1, std::memory_order_relaxed);
				RendererLog(ELogCategory::Synchronization, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK staging ring: upload timeline wait failed (%d)", int(wres));
				return FALSE;
			}
			if (m_upload_dead.load(std::memory_order_acquire))
				return FALSE;
		}
	}
}

void VK_HW::StagingFlush(const StagingSlice& slice)
{
	if (slice.chunk)
		vmaFlushAllocation(vma_allocator, slice.chunk->alloc, slice.offset, slice.size);
}

void VK_HW::StagingAbandon(StagingSlice& slice)
{
	if (!slice.chunk)
		return;
	{
		xrCriticalSectionGuard guard(m_staging_ring_guard);
		--slice.chunk->pending;
	}
	slice = StagingSlice();
}

void VK_HW::StagingCommit(StagingSlice& slice, u64 value)
{
	if (!slice.chunk)
		return;
	{
		xrCriticalSectionGuard guard(m_staging_ring_guard);
		--slice.chunk->pending;
		if (value > slice.chunk->last_value)
			slice.chunk->last_value = value;
	}
	slice = StagingSlice();
}

void VK_HW::DestroyStagingRing()
{
	if (VK_NULL_HANDLE == device)
		return;
	//	Teardown only: proves every asynchronous upload finished before its command buffers and staging
	//	memory are freed. An open or queued upload batch is discarded, not flushed (see
	//	DiscardUploadBatches): the resources it names may already be destroyed and nothing can sample a
	//	copy during teardown. So this is not WaitIdle(), whose drain would flush the batch. queue_guard
	//	still keeps a late submit from another thread off the queue during the wait.
	{
		xrCriticalSectionGuard queue_lock(queue_guard);
		WsiVK.DeviceWaitIdle(device);
	}
	DiscardUploadBatches();

	xrCriticalSectionGuard guard(m_staging_ring_guard);
	for (StagingChunk* c : m_staging_chunks)
	{
		NoteStagingFree(u64(c->capacity));
		if (vma_allocator)
			vmaDestroyBuffer(vma_allocator, c->buffer, c->alloc);
		xr_delete(c);
	}
	m_staging_chunks.clear();
	m_staging_current = nullptr;
}
