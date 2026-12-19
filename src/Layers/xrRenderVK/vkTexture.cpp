// vkTexture.cpp : image storage, upload and lifetime. See vkTexture.h.

#include "stdafx.h"
#include "../xrRenderVK/vkDebugGate.h"
#include "vkTexture.h"
#include "vkRenderTarget.h"
#include "vkSamplerCache.h"
#include "vkLog.h"

// Content-sniffed PNG payloads use Windows Imaging Component directly from
// the MO2-owned memory buffer; no extracted/converted files are ever written.
#include <wincodec.h>
#include <new>
#include <atomic>
#include <algorithm>
#include <cstring>
#pragma comment(lib, "windowscodecs.lib")

VK_TextureRegistry TexturesVK;

// Uploads run from the texture-load task pool as well as the main thread.
// Everything an upload touches is externally synchronized: the command POOL
// (allocate, begin, record, free - not just submit) and the queue. Guarding
// only the submit is a real race (the validation layer reports THREADING ERROR
// on VkCommandPool).
//
// Copies are recorded into ONE shared batch command buffer, submitted once per
// batch (HWVK's upload-batch API, vkHW.h). The pool (and so the recording) is
// serialized by HWVK's upload-batch guard, which AllocateUploadCmd takes and
// SubmitUploadCmdAsync/SubmitUploadCmd release as one span - NOT by
// HWVK.queue_guard, which a flush takes only for the vkQueueSubmit2 itself
// (the queue is still externally synchronized: on hardware without a
// dedicated transfer family it IS the graphics queue, shared with the buffer
// uploads and the frame loop; unsynchronized use is a THREADING ERROR on
// VkQueue).
//
// Every one-shot upload in this file (Upload, UploadPayload,
// TransitionToShaderRead, CreateStorageFallback) takes its staging from
// HWVK's persistent staging ring (StagingAcquire, BEFORE the upload span - it
// may wait on the GPU) and submits through AllocateUploadCmd/
// SubmitUploadCmdAsync. There is no host wait at all, so nothing holds a lock
// across a GPU wait: the images are consumed by later graphics-queue
// submissions (the batch is flushed at every frame boundary before any draw
// that could read the image is submitted), which the upload's final barrier
// (destination scope HWVK.UploadConsumerStages()) orders after the copy, and
// the staging bytes / batch command buffer recycle once the upload timeline
// passes the batch's value. The command-pool external-synchronization rule
// above still holds - allocate, record and submit are one held span.
// DemoteMips follows the same span (AllocateUploadCmd ... SubmitUploadCmdAsync)
// and likewise never waits; see its own comments for the old image's lifetime.

static u32 r5_texel_size(VkFormat f)
{
	switch (f)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
	//	The sun jitter texture (r5_sun_jitter_ensure) uploads
	//	R8G8B8A8_SNORM - same 4 bytes/texel as the UNORM/SRGB pairs.
	case VK_FORMAT_R8G8B8A8_SNORM:
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB:
		return 4;
	case VK_FORMAT_R8_UNORM:
		return 1;
	case VK_FORMAT_R8G8_UNORM:
	case VK_FORMAT_R8G8_SNORM:
	case VK_FORMAT_R5G6B5_UNORM_PACK16:
	case VK_FORMAT_B5G6R5_UNORM_PACK16:
	case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
	case VK_FORMAT_R16_UNORM:
	case VK_FORMAT_R16_SFLOAT:
		return 2;
	case VK_FORMAT_R16G16_UNORM:
	case VK_FORMAT_R16G16_SFLOAT:
	case VK_FORMAT_R32_SFLOAT:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
		return 4;
	case VK_FORMAT_R16G16B16A16_UNORM:
	case VK_FORMAT_R16G16B16A16_SNORM:
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_R32G32_SFLOAT:
		return 8;
	case VK_FORMAT_R32G32B32A32_SFLOAT:
		return 16;
	default:
		return 0;
	}
}

// 0 for non-block formats.
static u32 r5_block_size(VkFormat f)
{
	switch (f)
	{
	case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
	case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
	case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
	case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
	case VK_FORMAT_BC4_UNORM_BLOCK:
	case VK_FORMAT_BC4_SNORM_BLOCK:
		return 8;
	case VK_FORMAT_BC2_UNORM_BLOCK:
	case VK_FORMAT_BC2_SRGB_BLOCK:
	case VK_FORMAT_BC3_UNORM_BLOCK:
	case VK_FORMAT_BC3_SRGB_BLOCK:
	case VK_FORMAT_BC5_UNORM_BLOCK:
	case VK_FORMAT_BC5_SNORM_BLOCK:
	case VK_FORMAT_BC6H_UFLOAT_BLOCK:
	case VK_FORMAT_BC6H_SFLOAT_BLOCK:
	case VK_FORMAT_BC7_UNORM_BLOCK:
	case VK_FORMAT_BC7_SRGB_BLOCK:
		return 16;
	default:
		return 0;
	}
}

// bytes one mip level occupies, tightly packed
static size_t r5_mip_bytes(VkFormat f, u32 w, u32 h)
{
	const u64 max = u64(-1);
	auto mul = [max](u64 a, u64 b, u64& out) {
		if (b && a > max / b)
			return false;
		out = a * b;
		return true;
	};
	u64 width = w, height = h, bytes = 0, blocks_w = 0, blocks_h = 0;
	if (const u32 block = r5_block_size(f))
	{
		if (width > max - 3 || height > max - 3)
			return SIZE_MAX;
		blocks_w = (width + 3) / 4;
		blocks_h = (height + 3) / 4;
		if (!mul(blocks_w, blocks_h, bytes) || !mul(bytes, block, bytes))
			return SIZE_MAX;
	}
	else if (!mul(width, height, bytes) || !mul(bytes, r5_texel_size(f), bytes))
		return SIZE_MAX;
	return size_t(bytes);
}

// Checked per-mip byte total for a candidate image shape - halves width/
// height/depth each level, source-format texel/block math only (no
// tiling/alignment/allocator padding), saturating to u64(-1) on overflow
// rather than wrapping. Shared by r5_create_image's own dedicated-
// allocation threshold decision (below) and CreateFromDDS's pre-create
// target-admission candidate estimate (this file's own vkTexture.h
// contract comment on CreateFromDDS has the full rationale for why that
// estimate is analytic rather than a real vkGetDeviceImageMemoryRequirements
// query) - one formula, not two independently-drifting copies.
static u64 r5_estimated_image_bytes(VkFormat format, u32 width, u32 height, u32 depth, u32 layers, u32 samples, u32 mips)
{
	const u64 max = u64(-1);
	auto mul = [max](u64 a, u64 b, u64& out) {
		if (b && a > max / b)
			return false;
		out = a * b;
		return true;
	};
	u64 estimated_bytes = 0;
	u64 layers_samples = 0;
	if (!mul(layers, samples, layers_samples))
		return max;
	u32 mip_width = width, mip_height = height, mip_depth = depth;
	for (u32 mip = 0; mip < mips; ++mip)
	{
		u64 level_bytes = r5_mip_bytes(format, mip_width, mip_height);
		if (level_bytes == SIZE_MAX || !mul(level_bytes, mip_depth, level_bytes) || !mul(level_bytes, layers_samples, level_bytes) || estimated_bytes > max - level_bytes)
			return max;
		estimated_bytes += level_bytes;
		mip_width = mip_width > 1 ? mip_width >> 1 : 1;
		mip_height = mip_height > 1 ? mip_height >> 1 : 1;
		mip_depth = mip_depth > 1 ? mip_depth >> 1 : 1;
	}
	return estimated_bytes;
}

// ---------------------------------------------------------------------------
// Image allocation with the WDDM-parity fallback.
//
// D3D11 never fails a texture create on VRAM pressure: WDDM virtualizes
// device memory and pages it behind the driver, which is the only reason
// GAMMA at texture_lod 0 (~13 GB of texture content) runs on a 16 GB card
// under DX11/DXVK. Vulkan reports the heap budget honestly and fails the
// allocation instead. So on failure the create is retried host-preferred:
// resident in system RAM, sampled over the bus. Slower, never wrong. If the
// driver refuses optimal-tiling images in host memory (memoryTypeBits is the
// driver's call), the retry fails too and the caller falls back to the 1x1
// stand-in exactly as before.
// ---------------------------------------------------------------------------
// Atomic: r5_create_image runs on texture-load worker threads
// (textures_load_tasks may run several loads concurrently), while
// DemotedStats() is read from the render thread (r5_vk_residency_tick's
// alloc-attribution log, vkResidency.cpp) - plain u32/u64 read/write
// across that thread boundary would be a data race. Relaxed ordering is
// enough: these are independent monotonic counters, never used to
// synchronize access to anything else.
static std::atomic<u32> s_demoted_images{0};
static std::atomic<u64> s_demoted_image_bytes{0};

// Relative priority for VK_EXT_memory_priority (VmaAllocationCreateInfo::
// priority - vk_mem_alloc.h says it "is used only when
// VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT flag was used ... and this
// allocation ends up as dedicated or is explicitly forced as dedicated ...
// Otherwise, it has the priority of a memory block where it is placed and
// this variable is ignored"; the propagation itself is in vk_mem_alloc.h,
// chaining VkMemoryPriorityAllocateInfoEXT only on that
// dedicated path). A SHARED block's own fixed priority - always 0.5, set
// once at pool creation - is what every non-dedicated
// suballocation actually gets, regardless of what is written here.
//
// TIERS (float, and why):
//  - Streamed (0.5, VMA's own default): ordinary demand-streamed scene
//    content from CreateFromDDS/Create - the overwhelming majority of
//    images this registry creates. Left at the neutral default: nothing
//    at creation time knows more about a streamed texture's importance
//    than the residency controller that will size-rank it later, and
//    nudging every one of them would just move the neutral point, not
//    add signal.
//  - PressureRecovered (0.6): DemoteMips' own output only - a texture the
//    residency controller (manual or automatic) has just shrunk. It has
//    already paid this session's one quality cost; pushing it to system
//    memory on top of that adds a bandwidth/latency penalty to an asset
//    that is already the worst-looking version of itself in the scene.
//    Only slightly above Streamed, not Utility: under sustained pressure
//    there can be thousands of these, and giving all of them near-Critical
//    priority would flatten the exact signal the driver needs to
//    discriminate anything. NOTE: DemoteMips always SHRINKS a texture, so
//    its candidate's estimated_bytes is by construction smaller than the
//    image it replaces - the one tier this file most wants to protect is
//    therefore also the tier structurally LEAST likely to ever cross
//    k_dedicated_texture_bytes and actually receive this value.
//  - Utility (0.75): this file's own procedural/UI surfaces - Create2D's
//    call sites are jitter/tonemap LUTs sampled every frame, AO jitter
//    packs and the ImGui font atlas (r5_stubs.cpp's $user$imgui_font),
//    all of which draws read every frame the same way they read a render
//    target. Higher than a streamed texture because losing one breaks an
//    always-on effect or all UI text, not one wall's worth of resolution.
//  - Critical (1.0): the six 1x1 fallback stand-ins - CreateStorageFallback's
//    storage-image/cube/3d trio plus Init()'s own sampled "$fallback$"/
//    "$fallback_cube$"/"$fallback_3d$" trio (Create2D/Create, exact-name
//    matched - see r5_create2d_tier) - the ONLY tier this function also
//    forces VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT for regardless of
//    size (see prefer_dedicated below). Losing one of these is not
//    degraded quality, it is a wrong Vulkan bind on every draw that
//    touches an unbound slot. All six are created exactly once, only from
//    Init(), so forcing dedicated here is bounded and cheap (6 extra
//    allocations for the process lifetime).
//    Utility is deliberately NOT forced the same way: its public callers
//    include gifPlayer's one-texture-per-decoded-GIF-frame loop and an AO
//    jitter generator, neither with a proven call-count bound - forcing an
//    unverifiable-count tier dedicated is exactly the allocation-count risk
//    k_dedicated_texture_bytes below exists to avoid elsewhere in this file.
static float r5_priority_for_tier(VK_TextureRegistry::ETexturePriority tier)
{
	switch (tier)
	{
	case VK_TextureRegistry::ETexturePriority::Critical:          return 1.0f;
	case VK_TextureRegistry::ETexturePriority::Utility:           return 0.75f;
	case VK_TextureRegistry::ETexturePriority::PressureRecovered: return 0.6f;
	case VK_TextureRegistry::ETexturePriority::Streamed:
	default:                                                      return 0.5f;
	}
}

//	Debug names for a freshly created image and its view (RenderDoc / Nsight,
//	validation messages). HWVK.SetObjectName is a no-op unless markers are on, so
//	the suffix formatting below is guarded the same way. Name each object once,
//	right after creation.
static void r5_name_image(VkImage image, VkImageView view, LPCSTR debug_name)
{
	if (!debug_name || !RenderDebug::MarkersEnabled())
		return;
	HWVK.SetObjectName(VK_OBJECT_TYPE_IMAGE, (u64)image, debug_name);
	if (view != VK_NULL_HANDLE)
	{
		string256 view_name;
		xr_sprintf(view_name, sizeof(view_name), "%s [view]", debug_name);
		HWVK.SetObjectName(VK_OBJECT_TYPE_IMAGE_VIEW, (u64)view, view_name);
	}
}

static VkResult r5_create_image(const VkImageCreateInfo& ici, LPCSTR debug_name,
    VkImage* image, VmaAllocation* alloc,
    VK_TextureRegistry::ETexturePriority tier)
{
	if (image)
		*image = VK_NULL_HANDLE;
	if (alloc)
		*alloc = nullptr;
	if (!HWVK.vma_allocator)
		return VK_ERROR_INITIALIZATION_FAILED;
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	// Large texture images must return committed VkDeviceMemory when a
	// residency demotion replaces them. Shared VMA blocks stay committed
	// until their last mixed allocation dies, so per-texture demotion only
	// turns usage into trapped slack. Dedicated allocations cross that
	// ownership boundary cleanly; every replacement also comes through here.
	static const u64 k_dedicated_texture_bytes = []()
	{
		VkPhysicalDeviceProperties props{};
		VkPhysicalDeviceMemoryProperties memory{};
		vkGetPhysicalDeviceProperties(HWVK.physical_device, &props);
		vkGetPhysicalDeviceMemoryProperties(HWVK.physical_device, &memory);
		u64 heap_bytes = 0;
		for (u32 heap = 0; heap < memory.memoryHeapCount; ++heap)
			if ((memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
				memory.memoryHeaps[heap].size > heap_bytes)
				heap_bytes = memory.memoryHeaps[heap].size;

		// Reserve half the driver's allocation-count limit for shared VMA
		// blocks, buffers, render targets and replacement overlap. The 8 MiB
		// floor keeps a 16 GiB heap below 2048 dedicated texture allocations
		// even on the Vulkan minimum 4096-allocation implementation.
		const u64 dedicated_limit = props.limits.maxMemoryAllocationCount > 1 ?
			u64(props.limits.maxMemoryAllocationCount) / 2 : 1;
		const u64 count_safe_threshold = heap_bytes / dedicated_limit +
			((heap_bytes % dedicated_limit) ? 1 : 0);
		constexpr u64 floor_threshold = 8ull << 20;
		const u64 threshold = count_safe_threshold > floor_threshold ? count_safe_threshold : floor_threshold;
		RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		      "VK textures: dedicated allocation threshold %u MB | physical heap %u MB | max allocations %u",
		      u32(threshold >> 20), u32(heap_bytes >> 20), props.limits.maxMemoryAllocationCount);
		return threshold;
	}();
	const u64 estimated_bytes = r5_estimated_image_bytes(ici.format, ici.extent.width, ici.extent.height,
	                                                      ici.extent.depth, ici.arrayLayers, ici.samples, ici.mipLevels);
	// Guarded on the extension so a driver without it gets the exact
	// literal 0.5f this function always wrote before tiers existed - VMA
	// already ignores the field once VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT
	// is unset on the allocator (vk_mem_alloc.h:460-465, only set when
	// HWVK.ext_memory_priority is TRUE, vkHW.cpp:984), but this guard makes
	// that guarantee provable from this file alone.
	aci.priority = HWVK.ext_memory_priority ? r5_priority_for_tier(tier) : 0.5f;
	// Critical is the six 1x1 fallback stand-ins' tier alone (see
	// r5_priority_for_tier's comment for the full list) and is forced
	// dedicated whenever the extension is on, so its priority is never
	// silently absorbed into a shared block; without the extension this OR
	// clause is false for every tier, so allocation strategy - not just
	// the ignored priority float - is also byte-identical to before tiers
	// existed. Every other tier keeps the original byte-size-only rule,
	// unchanged and unconditional.
	const bool prefer_dedicated = estimated_bytes >= k_dedicated_texture_bytes ||
		(HWVK.ext_memory_priority && VK_TextureRegistry::ETexturePriority::Critical == tier);
	if (prefer_dedicated)
		aci.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	// Driver raw-budget guard; soft streaming target stays separate.
	if (VK_TextureRegistry::ETexturePriority::Critical != tier)
		aci.flags |= VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
	VkResult res = vmaCreateImage(HWVK.vma_allocator, &ici, &aci, image, alloc, nullptr);
	if (VK_SUCCESS == res)
		return res;

	// A forced dedicated allocation bypasses VMA's shared-block fallback.
	// Retry device-local suballocation before interpreting the failure as
	// true heap exhaustion and considering host memory.
	if (prefer_dedicated)
	{
		aci.flags &= ~VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
		res = vmaCreateImage(HWVK.vma_allocator, &ici, &aci, image, alloc, nullptr);
		if (VK_SUCCESS == res)
			return res;
	}

	// The budget bit refuses an allocation that would pass the driver's
	// reported budget, but that figure is an estimate and the OS can page
	// other device-local memory out to make room. Utility surfaces (UI text,
	// procedural masks) are small and drawn every frame, so retry them in
	// device-local memory without the guard before the host fallback, which
	// would pin them in system memory or, for OPTIMAL tiling, find no host
	// type at all. Streamed content keeps the guard: its failure is
	// recoverable (the RAM payload is kept and retried) and the guard is what
	// stops a burst of streaming from squeezing out everything else.
	if (VK_ERROR_OUT_OF_DEVICE_MEMORY == res && VK_TextureRegistry::ETexturePriority::Utility == tier)
	{
		aci.flags &= ~VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
		aci.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
		res = vmaCreateImage(HWVK.vma_allocator, &ici, &aci, image, alloc, nullptr);
		if (VK_SUCCESS == res)
			return res;
	}

	VmaAllocationCreateInfo host{};
	host.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	VmaAllocationInfo ai{};
	const VkResult host_res = vmaCreateImage(HWVK.vma_allocator, &ici, &host, image, alloc, &ai);
	if (VK_SUCCESS != host_res)
	{
		//	Both placements refused by the allocator: the ONE failure mode
		//	that speaks to memory capacity rather than to a bad asset, and it
		//	is what a r__vk_pressure_skip=0 run must be judged on. `res` (the
		//	device-local attempt above) is the diagnostically important
		//	VkResult - it is the call VK_EXT_pageable_device_local_memory is
		//	supposed to rescue, and OUT_OF_DEVICE_MEMORY there versus
		//	anything else is the whole question that experiment asks.
		//	`host_res` is expected-and-uninformative on its own (see the next
		//	comment) but logged too, so neither VkResult is a guess.
		//	Expected on desktop drivers: an OPTIMAL-tiling image usually
		//	reports only DEVICE_LOCAL types in memoryTypeBits, so there is no
		//	host type to fall back to and the image is simply lost. The
		//	caller leaves CTexture::pSurface null (vkSH_Texture.cpp's Load
		//	tail) and the descriptor path resolves null through
		//	FallbackViewFor - TRANSPARENT BLACK, not a 1x1 stand-in.
		//	Logged once with the evidence, because it is the reason the
		//	pressure policy in HeapPressureSkip has to prevent the situation
		//	rather than recover from it. That premise is now suspect: see
		//	r__vk_pressure_skip.
		//	Interlocked, not a plain static bool: r5_create_image runs on the
		//	textures_load_tasks workers, several at once, so a bare flag can
		//	let two threads both pass the test and double-log - or interleave
		//	the probe below. This line is an instrument for the
		//	r__vk_pressure_skip=0 experiment, so it has to be exactly-once.
		//	Same idiom as every other one-shot in this layer
		//	(vkPipeline.cpp's s_reported_*).
		static volatile LONG s_reported_refused_both = 0;
		if (0 == ::InterlockedExchange(&s_reported_refused_both, 1))
		{
			VkImage probe = VK_NULL_HANDLE;
			const VkResult probe_res = vkCreateImage(HWVK.device, &ici, nullptr, &probe);
			u32 type_bits = 0;
			if (VK_SUCCESS == probe_res)
			{
				VkMemoryRequirements mr{};
				vkGetImageMemoryRequirements(HWVK.device, probe, &mr);
				type_bits = mr.memoryTypeBits;
				vkDestroyImage(HWVK.device, probe, nullptr);
			}
			RendererLog(ELogCategory::Memory, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK textures: refused both placements - device %d, host %d, "
			    "bare vkCreateImage %d, memoryTypeBits %08X",
			    int(res), int(host_res), int(probe_res), type_bits);
			HWVK.LogMemoryTypes();
		}
		return res; // report the original failure; the retry added nothing
	}
	++s_demoted_images;
	s_demoted_image_bytes += ai.size;
	if (s_demoted_images <= 8 || 0 == (s_demoted_images.load() & 127))
	RendererLog(ELogCategory::Memory, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
		"VK textures: device heap full (VkResult %d), '%s' placed in system memory (%u demoted, %llu MB)",
		int(res), debug_name, s_demoted_images.load(), (unsigned long long)(s_demoted_image_bytes.load() >> 20));
	return VK_SUCCESS;
}

void VK_TextureRegistry::DemotedStats(u32& images, u64& bytes) const
{
	images = s_demoted_images;
	bytes = s_demoted_image_bytes;
}

//	One colour-aspect image barrier, single layer by default, mips
//	[base_mip, base_mip + mips). Returned by value so callers can batch several
//	into one vkCmdPipelineBarrier2.
static VkImageMemoryBarrier2 r5_make_image_barrier2(VkImage image, u32 base_mip, u32 mips,
                                                    VkImageLayout from, VkImageLayout to,
                                                    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                                    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
                                                    u32 layers = 1)
{
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, base_mip, mips, 0, layers};
	return b;
}

static void r5_image_barrier2(VkCommandBuffer cmd, VkImage image, u32 mips,
                              VkImageLayout from, VkImageLayout to,
                              VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                              VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
                              u32 layers = 1)
{
	VkImageMemoryBarrier2 b = r5_make_image_barrier2(image, 0, mips, from, to, src_stage, src_access,
	                                                 dst_stage, dst_access, layers);
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);
}

BOOL VK_TextureRegistry::Init()
{
	// The unbound-SRV stand-in: 1x1 transparent black, what D3D11 returns for
	// a slot nothing was bound to.
	const u32 black = 0;
	const void* mip0 = &black;
	m_fallback_image = Create2D("$fallback$", 1, 1, VK_FORMAT_R8G8B8A8_UNORM, 1, &mip0);
	if (VK_NULL_HANDLE == m_fallback_image)
		return FALSE;
	{
		xrCriticalSectionGuard guard(m_guard);
		m_fallback_view = m_records[m_fallback_image].view;
		m_fallback_alloc = m_records[m_fallback_image].alloc;
	}

	// The same stand-in as a cube, for slots the sky shaders declare as
	// TextureCube and leave unbound (s_env0/s_env1 on every frame with no
	// environment phase). Vulkan matches the view type against the shader's
	// OpTypeImage Dim, so the flat one is a draw-time error there.
	{
		Desc cd;
		cd.width = cd.height = 1;
		cd.mips = 1;
		cd.layers = 6;
		cd.cube = TRUE;
		cd.format = VK_FORMAT_R8G8B8A8_UNORM;
		const u32 faces[6] = {0, 0, 0, 0, 0, 0};
		m_fallback_cube = Create("$fallback_cube$", cd, faces, sizeof(faces), ETexturePriority::Critical);
		if (VK_NULL_HANDLE == m_fallback_cube)
			return FALSE;
		xrCriticalSectionGuard guard(m_guard);
		m_fallback_cube_view = m_records[m_fallback_cube].view;
		m_fallback_cube_alloc = m_records[m_fallback_cube].alloc;
	}

	// And as a volume, for Texture3D declarations left unbound (the rain
	// splash volume when its asset is absent). Same Dim-match rule: a 3D
	// sampler needs a 3D view or the draw is a validation error.
	{
		Desc vd;
		vd.width = vd.height = 1;
		vd.mips = 1;
		vd.depth = 2;
		vd.format = VK_FORMAT_R8G8B8A8_UNORM;
		const u32 texels[2] = {0, 0};
		m_fallback_3d = Create("$fallback_3d$", vd, texels, sizeof(texels), ETexturePriority::Critical);
		if (VK_NULL_HANDLE == m_fallback_3d)
			return FALSE;
		xrCriticalSectionGuard guard(m_guard);
		m_fallback_3d_view = m_records[m_fallback_3d].view;
		m_fallback_3d_alloc = m_records[m_fallback_3d].alloc;
	}

	// STORAGE_IMAGE-only stand-ins for an unbound compute UAV slot (see
	// FallbackViewForStorage). R8G8B8A8_UNORM storage-image support is in
	// Vulkan's core-mandatory format set, but this layer checks and logs
	// every format assumption rather than trusting the spec table blind -
	// same idiom as the rt_ssao R16_SFLOAT probe in vkHW.cpp.
	VkFormatProperties storage_fmt{};
	vkGetPhysicalDeviceFormatProperties(HWVK.physical_device, VK_FORMAT_R8G8B8A8_UNORM, &storage_fmt);
	if (!(storage_fmt.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: R8G8B8A8_UNORM has no STORAGE_IMAGE support - cannot build the "
		    "unbound-UAV stand-in, device does not meet the core-mandatory format table");
		return FALSE;
	}
	if (!CreateStorageFallback("$fallback_storage$", VK_IMAGE_TYPE_2D, 1, FALSE,
	                          m_fallback_storage_image, m_fallback_storage_alloc, m_fallback_storage_view))
		return FALSE;
	if (!CreateStorageFallback("$fallback_storage_cube$", VK_IMAGE_TYPE_2D, 6, TRUE,
	                          m_fallback_storage_cube, m_fallback_storage_cube_alloc, m_fallback_storage_cube_view))
		return FALSE;
	if (!CreateStorageFallback("$fallback_storage_3d$", VK_IMAGE_TYPE_3D, 2, FALSE,
	                          m_fallback_storage_3d, m_fallback_storage_3d_alloc, m_fallback_storage_3d_view))
		return FALSE;

	// Default sampler for slots the blender left untouched. Trilinear wrap is
	// what CSimulatorTSS defaults amount to on the D3D paths.
	VK_SamplerDesc sd;
	sd.filter = 0x15; // MIN_MAG_MIP_LINEAR
	sd.addressU = sd.addressV = sd.addressW = 1; // WRAP
	m_fallback_sampler = SamplerCacheVK.GetOrCreate(sd);

	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK textures: registry ready (fallback image + sampler)");
	return VK_NULL_HANDLE != m_fallback_sampler;
}

// Backs FallbackViewForStorage. Clears to zero then transitions straight to
// GENERAL and leaves it there permanently - nothing ever samples this image,
// so unlike every other Record there is no shader-read resting layout to
// come back to. layers means arrayLayers for a 2D/cube image, depth for a
// 3D one (TYPE_3D images always have exactly one array layer).
BOOL VK_TextureRegistry::CreateStorageFallback(LPCSTR debug_name, VkImageType type, u32 layers, BOOL cube,
                                               VkImage& out_image, VmaAllocation& out_alloc,
                                               VkImageView& out_view)
{
	const u32 array_layers = (VK_IMAGE_TYPE_3D == type) ? 1 : layers;
	const u32 depth = (VK_IMAGE_TYPE_3D == type) ? layers : 1;

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = type;
	ici.format = VK_FORMAT_R8G8B8A8_UNORM;
	ici.extent = {1, 1, depth};
	ici.mipLevels = 1;
	ici.arrayLayers = array_layers;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (cube)
		ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

	if (VK_SUCCESS != r5_create_image(ici, debug_name, &out_image, &out_alloc, VK_TextureRegistry::ETexturePriority::Critical))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: vmaCreateImage failed for '%s' (storage fallback)", debug_name);
		return FALSE;
	}

	VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = out_image;
	vci.viewType = (VK_IMAGE_TYPE_3D == type) ? VK_IMAGE_VIEW_TYPE_3D
	             : cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
	vci.format = VK_FORMAT_R8G8B8A8_UNORM;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, array_layers};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &vci, nullptr, &out_view))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: vkCreateImageView failed for '%s' (storage fallback)", debug_name);
		vmaDestroyImage(HWVK.vma_allocator, out_image, out_alloc);
		out_image = VK_NULL_HANDLE;
		return FALSE;
	}
	r5_name_image(out_image, out_view, debug_name);

	// One-shot clear + transition on the shared upload pool, submitted with no
	// host wait (see the file banner). The final barrier's destination scope
	// is every shader stage, not just compute: with no wait, that scope alone
	// orders whichever stage first binds this as a storage image after the
	// clear.
	BOOL ok = TRUE;
	{
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (!HWVK.AllocateUploadCmd(cmd))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: upload command buffer unavailable for '%s' (storage fallback)", debug_name);
			ok = FALSE;
		}
		else
		{
			r5_image_barrier2(cmd, out_image, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			                  VK_PIPELINE_STAGE_2_NONE, 0,
			                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, array_layers);

			const VkClearColorValue clear{};
			const VkImageSubresourceRange clear_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, array_layers};
			vkCmdClearColorImage(cmd, out_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &clear_range);

			r5_image_barrier2(cmd, out_image, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
			                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
			                  HWVK.UploadConsumerStages(),
			                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, array_layers);

			if (!HWVK.SubmitUploadCmdAsync(cmd, nullptr))
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: storage-fallback clear submit failed for '%s'", debug_name);
				ok = FALSE;
			}
		}
	}

	if (!ok)
	{
		vkDestroyImageView(HWVK.device, out_view, nullptr);
		vmaDestroyImage(HWVK.vma_allocator, out_image, out_alloc);
		out_view = VK_NULL_HANDLE;
		out_image = VK_NULL_HANDLE;
	}
	return ok;
}

// Create2D's callers span two very different populations: a small, fixed
// set of session-lifetime procedural/UI/fallback surfaces this file can
// name exactly (this registry's own unbound-SRV stand-in, jitter/tonemap
// LUTs, the ImGui font atlas), and gifPlayer's one-texture-per-decoded-
// frame loop, whose count is however many frames THAT GIF happens to have -
// unbounded and unverifiable from here. Exact-name match (not substring,
// not "every Create2D caller") is the only signal available at this call
// site that cannot misclassify the second population as the first - same
// idiom as r5_texture_content_skip's reduce_lod_texture_list lookup
// (vkSH_Texture.cpp), just literal instead of substring. Anything not on
// this list (gif frames included) gets Streamed - i.e. exactly the single
// uniform 0.5f every Create2D image had before tiers existed.
static VK_TextureRegistry::ETexturePriority r5_create2d_tier(LPCSTR name)
{
	// "$fallback$" - Init()'s unbound-SRV 1x1 stand-in, the sampled analog
	// of CreateStorageFallback's storage-image fallbacks and, unlike those,
	// the one every ordinary unbound 2D slot in the renderer resolves to.
	// Same Critical reasoning, same one-call-from-Init() bound.
	if (0 == std::strcmp(name, "$fallback$"))
		return VK_TextureRegistry::ETexturePriority::Critical;

	static const LPCSTR k_utility_names[] =
	{
		"$tonemap_fallback",   // dxEnvironmentRender.cpp
		"$user$r5_white",      // r5_rendertarget.cpp
		"$user$r5_black",      // r5_rendertarget.cpp
		"$user$fluid_jitter",  // r5_fluid.cpp
		"$user$sun_jitter_0",  // r5_rendertarget.cpp
		"$user$ssfx_jitter_0", // r5_rendertarget.cpp (SSFX)
		"$user$imgui_font",    // r5_stubs.cpp
	};
	for (LPCSTR candidate : k_utility_names)
		if (0 == std::strcmp(name, candidate))
			return VK_TextureRegistry::ETexturePriority::Utility;
	return VK_TextureRegistry::ETexturePriority::Streamed;
}

VkImage VK_TextureRegistry::Create2D(LPCSTR debug_name, u32 width, u32 height, VkFormat format,
                                     u32 mip_count, const void* const* mips_data)
{
	const u32 texel = r5_texel_size(format);
	if (0 == texel || 0 == width || 0 == height || 0 == mip_count)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: bad create for '%s' (%ux%u fmt %u)", debug_name, width, height, format);
		return VK_NULL_HANDLE;
	}

	Record rec;
	rec.name = debug_name;
	rec.format = format;
	rec.width = width;
	rec.height = height;
	rec.mips = mip_count;

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent = {width, height, 1};
	ici.mipLevels = mip_count;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	const ETexturePriority tier = r5_create2d_tier(debug_name);
	if (VK_SUCCESS != r5_create_image(ici, debug_name, &rec.image, &rec.alloc, tier))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: vmaCreateImage failed for '%s' (%ux%u)", debug_name, width, height);
		return VK_NULL_HANDLE;
	}

	VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = rec.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = format;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mip_count, 0, 1};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &vci, nullptr, &rec.view))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: vkCreateImageView failed for '%s'", debug_name);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		return VK_NULL_HANDLE;
	}
	r5_name_image(rec.image, rec.view, debug_name);

	if (mips_data && !Upload(rec, mips_data))
	{
		FreeRecord(rec);
		return VK_NULL_HANDLE;
	}

	xrCriticalSectionGuard guard(m_guard);
	m_records[rec.image] = rec;
	return rec.image;
}

BOOL VK_TextureRegistry::Upload(Record& rec, const void* const* mips_data)
{
	const u32 texel = r5_texel_size(rec.format);

	// Total size and per-mip offsets, tightly packed.
	VkDeviceSize total = 0;
	VkDeviceSize offsets[16];
	u32 w = rec.width, h = rec.height;
	for (u32 m = 0; m < rec.mips && m < 16; ++m)
	{
		offsets[m] = total;
		total += VkDeviceSize(w) * h * texel;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}

	//	Staging comes from HWVK's persistent ring, reserved before the upload
	//	span opens (the reservation may wait for the GPU). PREFER_HOST memory:
	//	with resizable BAR the whole device heap is host-visible, so plain AUTO
	//	can land staging in VRAM and die when it is full (seen live: staging
	//	failures with 39 GB of system RAM free). A transfer source wants system
	//	memory anyway.
	VK_HW::StagingSlice slice;
	if (!HWVK.StagingAcquire(total, slice))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: staging allocation failed (%llu B)", total);
		return FALSE;
	}

	w = rec.width;
	h = rec.height;
	for (u32 m = 0; m < rec.mips && m < 16; ++m)
	{
		memcpy((u8*)slice.mapped + offsets[m], mips_data[m], size_t(w) * h * texel);
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	// VMA's AUTO staging memory may be non-coherent on some devices; flushing a
	// coherent heap is a no-op, so flush unconditionally.
	HWVK.StagingFlush(slice);

	BOOL ok = TRUE;
	{
		//	Allocate, record and submit are ONE upload-batch span - see the
		//	file header comment above and the batched API comment (vkHW.h):
		//	recording into the shared batch command buffer is serialized by the
		//	batch guard AllocateUploadCmd takes and SubmitUploadCmdAsync
		//	releases, with no queue_guard held.
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (!HWVK.AllocateUploadCmd(cmd))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: upload command buffer unavailable");
			HWVK.StagingAbandon(slice);
			ok = FALSE;
		}
		else
		{
			r5_image_barrier2(cmd, rec.image, rec.mips,
			                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			                  VK_PIPELINE_STAGE_2_NONE, 0,
			                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

			w = rec.width;
			h = rec.height;
			for (u32 m = 0; m < rec.mips && m < 16; ++m)
			{
				VkBufferImageCopy region{};
				region.bufferOffset = slice.offset + offsets[m];
				region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, 0, 1};
				region.imageExtent = {w, h, 1};
				vkCmdCopyBufferToImage(cmd, slice.buffer, rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
				w = w > 1 ? w >> 1 : 1;
				h = h > 1 ? h >> 1 : 1;
			}

			//	Shader-readable rest layout, with the copy made visible to
			//	every stage that can consume the image. Nothing waits on this
			//	submit, so this barrier's destination scope is the whole
			//	ordering guarantee for later graphics-queue work.
			r5_image_barrier2(cmd, rec.image, rec.mips,
			                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
			                  HWVK.UploadConsumerStages(),
			                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);

			//	Owns cmd and slice from here on, success or failure.
			if (!HWVK.SubmitUploadCmdAsync(cmd, &slice))
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: upload submit failed");
				ok = FALSE;
			}
		}
	}
	return ok;
}

VkImage VK_TextureRegistry::Create(LPCSTR debug_name, const Desc& desc, const void* payload, size_t payload_size,
                                   ETexturePriority priority_tier)
{
	if (0 == desc.width || 0 == desc.height || 0 == desc.mips || 0 == desc.layers ||
		(0 == r5_texel_size(desc.format) && 0 == r5_block_size(desc.format)))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: bad create for '%s' (%ux%u x%u fmt %u)",
		    debug_name, desc.width, desc.height, desc.layers, desc.format);
		return VK_NULL_HANDLE;
	}

	Record rec;
	rec.name = debug_name;
	rec.format = desc.format;
	rec.width = desc.width;
	rec.height = desc.height;
	rec.mips = desc.mips;
	rec.layers = desc.layers;
	rec.depth = desc.depth;

	//	A cube DDS with arraySize > 1 carries 6 * arraySize layers and needs a
	//	CUBE_ARRAY view; a CUBE view over more than 6 layers is invalid. The
	//	array view type is only legal with the imageCubeArray device feature.
	if (desc.cube && (desc.layers < 6 || 0 != desc.layers % 6))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: cube '%s' has %u layers, which is not a multiple of 6", debug_name, desc.layers);
		return VK_NULL_HANDLE;
	}
	const bool cube_array = desc.cube && desc.layers > 6;
	if (cube_array && !HWVK.has_image_cube_array)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: cube array '%s' (%u layers) needs imageCubeArray, which this device lacks",
		    debug_name, desc.layers);
		return VK_NULL_HANDLE;
	}

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = desc.depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
	ici.format = desc.format;
	ici.extent = {desc.width, desc.height, desc.depth};
	ici.mipLevels = desc.mips;
	ici.arrayLayers = desc.layers;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	// TRANSFER_SRC_BIT: DemoteMips (below) reads a live texture's
	// surviving mips via vkCmdCopyImage, which requires the SOURCE image to
	// have been created with this bit - retrofitting it after creation is
	// not possible. Every image this function produces may later become a
	// demotion source, so the bit is unconditional here rather than plumbed
	// through Desc as an opt-in.
	ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (desc.cube)
		ici.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

	if (VK_SUCCESS != r5_create_image(ici, debug_name, &rec.image, &rec.alloc, priority_tier))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: vmaCreateImage failed for '%s' (%ux%u x%u)",
		    debug_name, desc.width, desc.height, desc.layers);
		return VK_NULL_HANDLE;
	}

	VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = rec.image;
	vci.viewType = desc.cube ? (cube_array ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
		: (desc.depth > 1 ? VK_IMAGE_VIEW_TYPE_3D
		: (desc.layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D));
	rec.view_type = vci.viewType;
	rec.swizzle = desc.swizzle;
	vci.format = desc.format;
	vci.components = rec.swizzle;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, desc.mips, 0, desc.layers};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &vci, nullptr, &rec.view))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: vkCreateImageView failed for '%s'", debug_name);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		return VK_NULL_HANDLE;
	}
	r5_name_image(rec.image, rec.view, debug_name);

	//	A payload-less image is still a bindable texture: video surfaces exist
	//	for a frame or more before the first decoded frame arrives, and the
	//	descriptor naming one has to name a legal layout. UploadPayload leaves
	//	the image shader-readable; without a payload nothing would, and the
	//	image would sit at UNDEFINED until its first upload - a draw-time error
	//	on every frame in between.
	if (!payload)
		TransitionToShaderRead(rec);

	if (payload && !UploadPayload(rec, payload, payload_size))
	{
		FreeRecord(rec);
		return VK_NULL_HANDLE;
	}

	xrCriticalSectionGuard guard(m_guard);
	m_records[rec.image] = rec;
	return rec.image;
}

// Puts a freshly created image into the shader-read resting layout with no
// contents. Same one-shot pool and upload span the uploads use; submitted
// without a host wait (see the file banner).
void VK_TextureRegistry::TransitionToShaderRead(Record& rec)
{
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	if (!HWVK.AllocateUploadCmd(cmd))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: upload command buffer unavailable - shader-read transition skipped");
		return;
	}

	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
	b.srcAccessMask = 0;
	//	Rest layout, visible to the stages that sample it.
	b.dstStageMask = HWVK.UploadConsumerStages();
	b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = rec.image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, rec.mips, 0, rec.layers};

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);

	if (!HWVK.SubmitUploadCmdAsync(cmd, nullptr))
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: shader-read transition submit failed");
}

// One staging buffer holding the payload verbatim; one copy region per
// (layer, mip). DDS and this function agree on the layout - layer-major,
// mips descending, tight block packing - so the payload uploads untouched.
BOOL VK_TextureRegistry::UploadPayload(Record& rec, const void* payload, size_t payload_size)
{
	size_t total = 0;
	for (u32 l = 0; l < rec.layers; ++l)
	{
		u32 w = rec.width, h = rec.height, d = rec.depth;
		for (u32 m = 0; m < rec.mips; ++m)
		{
			total += r5_mip_bytes(rec.format, w, h) * d;
			w = w > 1 ? w >> 1 : 1;
			h = h > 1 ? h >> 1 : 1;
			d = d > 1 ? d >> 1 : 1;
		}
	}
	if (total > payload_size)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: payload is %u B, subresources need %u B", u32(payload_size), u32(total));
		return FALSE;
	}

	//	Staging comes from HWVK's persistent ring (see Upload's note), reserved
	//	BEFORE the upload span opens because the reservation may wait for the GPU.
	VK_HW::StagingSlice slice;
	if (!HWVK.StagingAcquire(total, slice))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: staging allocation failed (%u B)", u32(total));
		return FALSE;
	}
	memcpy(slice.mapped, payload, total);
	HWVK.StagingFlush(slice);

	//	One copy region per (layer, mip), built before the lock is taken.
	xr_vector<VkBufferImageCopy> regions;
	regions.reserve(size_t(rec.layers) * rec.mips);
	size_t offset = 0;
	for (u32 l = 0; l < rec.layers; ++l)
	{
		u32 w = rec.width, h = rec.height, d = rec.depth;
		for (u32 m = 0; m < rec.mips; ++m)
		{
			VkBufferImageCopy region{};
			region.bufferOffset = slice.offset + offset;
			region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, l, 1};
			region.imageExtent = {w, h, d};
			regions.push_back(region);
			offset += r5_mip_bytes(rec.format, w, h) * d;
			w = w > 1 ? w >> 1 : 1;
			h = h > 1 ? h >> 1 : 1;
			d = d > 1 ? d >> 1 : 1;
		}
	}

	//	Allocate, record and submit are ONE upload-batch span - see the note at
	//	the top of the file. Nothing waits, so nothing ends it early.
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	if (!HWVK.AllocateUploadCmd(cmd))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: upload command buffer unavailable");
		HWVK.StagingAbandon(slice);
		return FALSE;
	}

	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
	b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = rec.image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, rec.mips, 0, rec.layers};
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);

	vkCmdCopyBufferToImage(cmd, slice.buffer, rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                       u32(regions.size()), regions.data());

	//	Rest layout, made visible to every stage that can consume the image.
	//	Nothing waits on this submit, so this destination scope is the whole
	//	ordering guarantee for later graphics-queue work.
	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b.dstStageMask = HWVK.UploadConsumerStages();
	b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &di);

	//	Owns cmd and slice from here on, success or failure.
	if (!HWVK.SubmitUploadCmdAsync(cmd, &slice))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: upload submit failed");
		return FALSE;
	}
	return TRUE;
}

// ---------------------------------------------------------------------------
// DDS. Structures per the file-format spec; only the fields the loader reads.
// ---------------------------------------------------------------------------
#pragma pack(push, 1)
struct DDS_PIXELFORMAT
{
	u32 size, flags, fourCC, rgbBitCount;
	u32 rMask, gMask, bMask, aMask;
};

struct DDS_HEADER
{
	u32 size, flags, height, width, pitchOrLinearSize, depth, mipMapCount;
	u32 reserved1[11];
	DDS_PIXELFORMAT ddspf;
	u32 caps, caps2, caps3, caps4, reserved2;
};

struct DDS_HEADER_DXT10
{
	u32 dxgiFormat, resourceDimension, miscFlag, arraySize, miscFlags2;
};
#pragma pack(pop)

enum
{
	DDS_MAGIC = 0x20534444,       // 'DDS '
	DDPF_FOURCC = 0x4,
	DDPF_RGB = 0x40,
	DDPF_ALPHAPIXELS = 0x1,
	DDPF_ALPHA = 0x2,
	DDPF_LUMINANCE = 0x20000,
	DDSCAPS2_CUBEMAP = 0x200,
	DDSCAPS2_CUBEMAP_ALLFACES = 0xFC00,
};

#define R5_FOURCC(a,b,c,d) (u32(a) | (u32(b) << 8) | (u32(c) << 16) | (u32(d) << 24))

// The DXGI codes the r3 texture set and its mods actually ship, plus the
// typeless and X8/A8/16-bit-packed families. Values are DXGI_FORMAT's; no D3D
// header needed for a number. Typeless codes map to their UNORM sibling; the
// 32-bit and BC6H typeless families have none and stay unsupported. 85, 86 and
// 115 store as R8G8B8A8_UNORM and are expanded on the CPU (see CreateFromDDS).
static VkFormat r5_dxgi_to_vk(u32 dxgi)
{
	switch (dxgi)
	{
	case 28: return VK_FORMAT_R8G8B8A8_UNORM;
	case 29: return VK_FORMAT_R8G8B8A8_SRGB;
	case 87: return VK_FORMAT_B8G8R8A8_UNORM;
	case 91: return VK_FORMAT_B8G8R8A8_SRGB;
	case 10: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case 2: return VK_FORMAT_R32G32B32A32_SFLOAT;
	case 61: return VK_FORMAT_R8_UNORM;
	case 49: return VK_FORMAT_R8G8_UNORM;
	case 56: return VK_FORMAT_R16_UNORM;
	case 71: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
	case 72: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
	case 74: return VK_FORMAT_BC2_UNORM_BLOCK;
	case 75: return VK_FORMAT_BC2_SRGB_BLOCK;
	case 77: return VK_FORMAT_BC3_UNORM_BLOCK;
	case 78: return VK_FORMAT_BC3_SRGB_BLOCK;
	case 80: return VK_FORMAT_BC4_UNORM_BLOCK;
	case 81: return VK_FORMAT_BC4_SNORM_BLOCK;
	case 83: return VK_FORMAT_BC5_UNORM_BLOCK;
	case 84: return VK_FORMAT_BC5_SNORM_BLOCK;
	case 95: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
	case 96: return VK_FORMAT_BC6H_SFLOAT_BLOCK;
	case 98: return VK_FORMAT_BC7_UNORM_BLOCK;
	case 99: return VK_FORMAT_BC7_SRGB_BLOCK;
	case 9: return VK_FORMAT_R16G16B16A16_UNORM; // typeless
	case 11: return VK_FORMAT_R16G16B16A16_UNORM;
	case 13: return VK_FORMAT_R16G16B16A16_SNORM;
	case 23: return VK_FORMAT_A2B10G10R10_UNORM_PACK32; // typeless
	case 24: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	case 26: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
	case 27: return VK_FORMAT_R8G8B8A8_UNORM; // typeless
	case 31: return VK_FORMAT_R8G8B8A8_SNORM;
	case 33: return VK_FORMAT_R16G16_UNORM; // typeless
	case 34: return VK_FORMAT_R16G16_SFLOAT;
	case 35: return VK_FORMAT_R16G16_UNORM;
	case 41: return VK_FORMAT_R32_SFLOAT;
	case 48: return VK_FORMAT_R8G8_UNORM; // typeless
	case 51: return VK_FORMAT_R8G8_SNORM;
	case 53: return VK_FORMAT_R16_UNORM; // typeless
	case 54: return VK_FORMAT_R16_SFLOAT;
	case 60: return VK_FORMAT_R8_UNORM; // typeless
	case 65: return VK_FORMAT_R8_UNORM; // A8: alpha via r5_dxgi_swizzle
	case 70: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK; // typeless
	case 73: return VK_FORMAT_BC2_UNORM_BLOCK; // typeless
	case 76: return VK_FORMAT_BC3_UNORM_BLOCK; // typeless
	case 79: return VK_FORMAT_BC4_UNORM_BLOCK; // typeless
	case 82: return VK_FORMAT_BC5_UNORM_BLOCK; // typeless
	case 85: return VK_FORMAT_R8G8B8A8_UNORM; // B5G6R5: CPU-expanded
	case 86: return VK_FORMAT_R8G8B8A8_UNORM; // B5G5R5A1: CPU-expanded
	case 88: return VK_FORMAT_B8G8R8A8_UNORM; // B8G8R8X8: X via r5_dxgi_swizzle
	case 90: return VK_FORMAT_B8G8R8A8_UNORM; // typeless
	case 92: return VK_FORMAT_B8G8R8A8_UNORM; // typeless X8
	case 93: return VK_FORMAT_B8G8R8A8_SRGB; // B8G8R8X8_SRGB
	case 97: return VK_FORMAT_BC7_UNORM_BLOCK; // typeless
	case 115: return VK_FORMAT_R8G8B8A8_UNORM; // B4G4R4A4: CPU-expanded
	default: return VK_FORMAT_UNDEFINED;
	}
}

// View swizzle a DXGI code needs on top of its storage format. A8 is alpha
// only and samples as (0,0,0,a); the X8 family samples its unused channel as 1,
// as the legacy pf path does through r5_ddspf_swizzle.
static VkComponentMapping r5_dxgi_swizzle(u32 dxgi)
{
	VkComponentMapping m{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
	                     VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
	switch (dxgi)
	{
	case 65:
		m.r = m.g = m.b = VK_COMPONENT_SWIZZLE_ZERO;
		m.a = VK_COMPONENT_SWIZZLE_R;
		break;
	case 88:
	case 92:
	case 93:
		m.a = VK_COMPONENT_SWIZZLE_ONE;
		break;
	}
	return m;
}

// Component remap for the alpha-carrying formats Vulkan has no direct match
// for. Identity for everything else.
// P7 compatibility signatures are deliberately exact: broadening either one
// would make an arbitrary malformed 16-bit DDS look loadable.
static bool r5_ddspf_is_r5g6b5(const DDS_PIXELFORMAT& pf)
{
	return (pf.flags & DDPF_RGB) && 16 == pf.rgbBitCount &&
		0xF800 == pf.rMask && 0x07E0 == pf.gMask && 0x001F == pf.bMask && 0 == pf.aMask;
}

static bool r5_ddspf_is_repeated_la8(const DDS_PIXELFORMAT& pf)
{
	return (pf.flags & DDPF_RGB) && (pf.flags & DDPF_ALPHAPIXELS) && 16 == pf.rgbBitCount &&
		0x00FF == pf.rMask && 0x00FF == pf.gMask && 0x00FF == pf.bMask && 0xFF00 == pf.aMask;
}

// R4 loads A1R5G5B5, X1R5G5B5, A4R4G4B4 and X4R4G4B4 the same as it loads
// R5G6B5; r5_ddspf_to_vk has no Vulkan format for any of the four, so they
// are expanded on the CPU to R8G8B8A8_UNORM (see r5_expand_legacy16). Kept as
// its own classifier, matching r5_ddspf_is_r5g6b5 above; the masks are exact
// so an arbitrary malformed 16-bit DDS is still rejected.
enum class R5Legacy16 : u8 { A1R5G5B5, X1R5G5B5, A4R4G4B4, X4R4G4B4 };

static bool r5_ddspf_legacy16_kind(const DDS_PIXELFORMAT& pf, R5Legacy16& kind)
{
	if (!(pf.flags & DDPF_RGB) || 16 != pf.rgbBitCount)
		return false;
	if (0x7C00 == pf.rMask && 0x03E0 == pf.gMask && 0x001F == pf.bMask)
	{
		if (0x8000 == pf.aMask) { kind = R5Legacy16::A1R5G5B5; return true; }
		if (0 == pf.aMask) { kind = R5Legacy16::X1R5G5B5; return true; }
		return false;
	}
	if (0x0F00 == pf.rMask && 0x00F0 == pf.gMask && 0x000F == pf.bMask)
	{
		if (0xF000 == pf.aMask) { kind = R5Legacy16::A4R4G4B4; return true; }
		if (0 == pf.aMask) { kind = R5Legacy16::X4R4G4B4; return true; }
	}
	return false;
}

static bool r5_png_signature(const void* data, size_t bytes)
{
	static const u8 signature[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
	return data && bytes >= sizeof(signature) && 0 == memcmp(data, signature, sizeof(signature));
}

static bool r5_checked_mul_size(size_t a, size_t b, size_t& out)
{
	if (a && b > SIZE_MAX / a)
		return false;
	out = a * b;
	return true;
}

// The engine builds with C++ exceptions off and its xr_vector allocator hands
// back nullptr on exhaustion instead of throwing std::bad_alloc, so a
// try/catch around resize() can never fire - a failed allocation would be
// written through. Probe the allocation first (a reserve-only block: the
// engine's own allocation call minus the zero fill, so no page is touched) and
// only then let the vector allocate. FALSE = the caller reports and fails.
static bool r5_try_resize(xr_vector<u8>& v, size_t n)
{
	if (n)
	{
		void* probe = _aligned_malloc(n, 16);
		if (!probe)
			return false;
		_aligned_free(probe);
	}
	v.resize(n);
	return true;
}

static bool r5_tight_rgba_bytes(u32 width, u32 height, size_t& stride, size_t& bytes)
{
	return width && height && r5_checked_mul_size(size_t(width), 4, stride) &&
		r5_checked_mul_size(stride, height, bytes);
}

// DirectXTex's B5G6R5 -> RGBA8 expansion is a packed little-endian RGBA
// value. Store its bytes explicitly below so the payload is identical on all
// host endiannesses instead of depending on a uint32_t store.
static constexpr u32 r5_expand_r5g6b5(u16 value)
{
	return ((u32(value & 0xF800) >> 8) | (u32(value & 0xE000) >> 13)) |
		((u32(value & 0x07E0) << 5) | (u32(value & 0x0600) >> 1)) |
		((u32(value & 0x001F) << 19) | (u32(value & 0x001C) << 14)) | 0xFF000000;
}
static_assert(0xFF0000FF == r5_expand_r5g6b5(0xF800), "R5G6B5 red endpoint");
static_assert(0xFF00FF00 == r5_expand_r5g6b5(0x07E0), "R5G6B5 green endpoint");
static_assert(0xFFFF0000 == r5_expand_r5g6b5(0x001F), "R5G6B5 blue endpoint");
static_assert(0xFF7B7D7B == r5_expand_r5g6b5(0x7BEF), "R5G6B5 non-endpoint");

// Legacy 16-bit RGB(A) -> packed little-endian RGBA8 (R in the low byte, like
// r5_expand_r5g6b5). Channel widening replicates the top bits so full-scale
// stays full-scale: 5 -> 8 is (c << 3) | (c >> 2), 4 -> 8 is (c << 4) | c.
// 1-bit alpha is 0x00/0xFF; the X variants force alpha to 0xFF.
static constexpr u32 r5_widen5(u32 c5) { return (c5 << 3) | (c5 >> 2); }
static constexpr u32 r5_widen4(u32 c4) { return (c4 << 4) | c4; }
static constexpr u32 r5_pack_rgba8(u32 r, u32 g, u32 b, u32 a) { return r | (g << 8) | (b << 16) | (a << 24); }
static constexpr u32 r5_expand_legacy16(R5Legacy16 kind, u16 v)
{
	return (R5Legacy16::A1R5G5B5 == kind || R5Legacy16::X1R5G5B5 == kind) ?
		r5_pack_rgba8(r5_widen5((v >> 10) & 0x1F), r5_widen5((v >> 5) & 0x1F), r5_widen5(v & 0x1F),
			(R5Legacy16::X1R5G5B5 == kind || (v & 0x8000)) ? 0xFFu : 0x00u) :
		r5_pack_rgba8(r5_widen4((v >> 8) & 0xF), r5_widen4((v >> 4) & 0xF), r5_widen4(v & 0xF),
			R5Legacy16::X4R4G4B4 == kind ? 0xFFu : r5_widen4((v >> 12) & 0xF));
}
// Known pixel patterns for all four masks. These are compile-time checks: the
// reflection selftest harness (r5_stubs.cpp) is not part of this file.
static_assert(0xFF0000FF == r5_expand_legacy16(R5Legacy16::A1R5G5B5, 0xFC00), "A1R5G5B5 opaque red");
static_assert(0x0000FF00 == r5_expand_legacy16(R5Legacy16::A1R5G5B5, 0x03E0), "A1R5G5B5 transparent green");
static_assert(0xFFFF0000 == r5_expand_legacy16(R5Legacy16::X1R5G5B5, 0x001F), "X1R5G5B5 blue, alpha forced");
static_assert(0x007BFFF7 == r5_expand_legacy16(R5Legacy16::A1R5G5B5, 0x7BEF), "A1R5G5B5 non-endpoint, alpha 0");
static_assert(0xFF080808 == r5_expand_legacy16(R5Legacy16::X1R5G5B5, 0x0421), "X1R5G5B5 non-endpoint (c5=1)");
static_assert(0x00FFFFFF == r5_expand_legacy16(R5Legacy16::A4R4G4B4, 0x0FFF), "A4R4G4B4 transparent white");
static_assert(0x88112233 == r5_expand_legacy16(R5Legacy16::A4R4G4B4, 0x8321), "A4R4G4B4 non-endpoint");
static_assert(0xFF0000FF == r5_expand_legacy16(R5Legacy16::X4R4G4B4, 0x0F00), "X4R4G4B4 red, alpha forced");
static_assert(0xFF112233 == r5_expand_legacy16(R5Legacy16::X4R4G4B4, 0x0321), "X4R4G4B4 mid values, alpha forced");

static bool r5_r5g6b5_native_supported()
{
	VkFormatProperties props{};
	vkGetPhysicalDeviceFormatProperties(HWVK.physical_device, VK_FORMAT_R5G6B5_UNORM_PACK16, &props);
	if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
		return false;

	VkImageFormatProperties image_props{};
	return VK_SUCCESS == vkGetPhysicalDeviceImageFormatProperties(
		HWVK.physical_device, VK_FORMAT_R5G6B5_UNORM_PACK16, VK_IMAGE_TYPE_2D,
		VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
		VK_IMAGE_USAGE_TRANSFER_DST_BIT, 0, &image_props);
}

struct R5DecodedTexture
{
	VK_TextureRegistry::Desc desc;
	const u8* payload = nullptr;
	size_t payload_size = 0;
	xr_vector<u8> owned_bytes;
	u32 original_mips = 0;
	u32 skipped_mips = 0;
};

static BOOL r5_decode_png(LPCSTR debug_name, const void* png, size_t png_size, R5DecodedTexture& out)
{
	out = R5DecodedTexture{};
	if (png_size > UINT_MAX)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: PNG unsupported conversion for '%s': input exceeds WIC memory-stream limit", debug_name);
		return false;
	}

	const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	const bool uninitialize_com = com_hr == S_OK || com_hr == S_FALSE;
	if (FAILED(com_hr) && RPC_E_CHANGED_MODE != com_hr)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: PNG %s for '%s': CoInitializeEx %08X",
			E_OUTOFMEMORY == com_hr ? "memory/allocation failure" : "parser/decode failure", debug_name, u32(com_hr));
		return false;
	}

	IWICImagingFactory* factory = nullptr;
	IWICStream* stream = nullptr;
	IWICBitmapDecoder* decoder = nullptr;
	IWICBitmapFrameDecode* frame = nullptr;
	IWICFormatConverter* converter = nullptr;
	auto release = [&]()
	{
		if (converter) converter->Release();
		if (frame) frame->Release();
		if (decoder) decoder->Release();
		if (stream) stream->Release();
		if (factory) factory->Release();
		if (uninitialize_com) CoUninitialize();
	};
	auto fail = [&](LPCSTR reason, HRESULT hr) -> bool
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: PNG %s for '%s': %s (%08X)",
			E_OUTOFMEMORY == hr ? "memory/allocation failure" : "parser/decode failure", debug_name, reason, u32(hr));
		release();
		return false;
	};

	HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
		__uuidof(IWICImagingFactory), reinterpret_cast<void**>(&factory));
	if (FAILED(hr)) return fail("WIC factory", hr);
	hr = factory->CreateStream(&stream);
	if (FAILED(hr)) return fail("WIC stream", hr);
	hr = stream->InitializeFromMemory(const_cast<BYTE*>(static_cast<const BYTE*>(png)), UINT(png_size));
	if (FAILED(hr)) return fail("WIC stream memory initialization", hr);
	hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
	if (FAILED(hr)) return fail("WIC decoder", hr);
	hr = decoder->GetFrame(0, &frame);
	if (FAILED(hr)) return fail("WIC frame", hr);
	hr = factory->CreateFormatConverter(&converter);
	if (FAILED(hr)) return fail("WIC format converter", hr);

	GUID source_format{};
	hr = frame->GetPixelFormat(&source_format);
	if (FAILED(hr)) return fail("WIC source format", hr);
	BOOL can_convert = FALSE;
	hr = converter->CanConvert(source_format, GUID_WICPixelFormat32bppRGBA, &can_convert);
	if (FAILED(hr)) return fail("WIC format capability", hr);
	if (!can_convert)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: PNG unsupported conversion for '%s': source cannot become RGBA8", debug_name);
		release();
		return false;
	}
	hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom);
	if (FAILED(hr)) return fail("WIC RGBA8 conversion", hr);

	UINT width = 0, height = 0;
	hr = converter->GetSize(&width, &height);
	if (FAILED(hr)) return fail("WIC dimensions", hr);
	size_t stride = 0, pixel_bytes = 0;
	if (!r5_tight_rgba_bytes(width, height, stride, pixel_bytes) || stride > UINT_MAX || pixel_bytes > UINT_MAX)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: PNG unsupported conversion for '%s': %ux%u RGBA8 exceeds tight staging bounds", debug_name, width, height);
		release();
		return false;
	}

	xr_vector<u8> pixels;
	if (!r5_try_resize(pixels, pixel_bytes))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: PNG memory/allocation failure for '%s': %u B decode buffer", debug_name, u32(pixel_bytes));
		release();
		return false;
	}
	hr = converter->CopyPixels(nullptr, UINT(stride), UINT(pixel_bytes), pixels.data());
	if (FAILED(hr)) return fail("WIC pixel decode", hr);

	VK_TextureRegistry::Desc desc;
	desc.width = width;
	desc.height = height;
	desc.mips = 1; // R4 copies D3DX's PNG IMG.MipLevels; PNG supplies one level.
	// R4 parity (PA-12): D3DX11CreateTextureFromMemory is called without
	// D3DX11_FILTER_SRGB_IN, so R4 loads PNGs as R8G8B8A8_UNORM. Keep UNORM
	// (no inferred sRGB/gamma transform); only flip on a proven A/B mismatch.
	desc.format = VK_FORMAT_R8G8B8A8_UNORM;
	out.desc = desc;
	out.owned_bytes.swap(pixels);
	out.payload = out.owned_bytes.data();
	out.payload_size = out.owned_bytes.size();
	out.original_mips = 1;
	release();
	return TRUE;
}

static VkComponentMapping r5_ddspf_swizzle(const DDS_PIXELFORMAT& pf)
{
	VkComponentMapping m{VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
	                     VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};

	//	A8: alpha only. Vulkan core has no A8 (VK_FORMAT_A8_UNORM_KHR needs
	//	maintenance5), so the bytes go in as R8 and the view presents them as
	//	(0,0,0,R). R4's D3DX11 loader maps a legacy 8-bit DDPF_ALPHA file to
	//	DXGI_FORMAT_A8_UNORM, which samples exactly that; it is also what the
	//	DX10-header A8 path (r5_dxgi_swizzle) already produces.
	if ((pf.flags & DDPF_ALPHA) && !(pf.flags & DDPF_RGB) && 8 == pf.rgbBitCount)
	{
		m.r = m.g = m.b = VK_COMPONENT_SWIZZLE_ZERO;
		m.a = VK_COMPONENT_SWIZZLE_R;
		return m;
	}

	//	A8L8: luminance in R, alpha in G once stored as R8G8.
	if ((pf.flags & DDPF_LUMINANCE) && (pf.flags & DDPF_ALPHAPIXELS) && 16 == pf.rgbBitCount)
	{
		m.r = m.g = m.b = VK_COMPONENT_SWIZZLE_R;
		m.a = VK_COMPONENT_SWIZZLE_G;
		return m;
	}

	//	Some legacy sun masks spell A8L8 as repeated RGB masks rather than
	//	DDPF_LUMINANCE. Their bytes remain exactly (L,A) in R8G8; only this
	//	narrow signature receives the D3D luminance-alpha view swizzle.
	if (r5_ddspf_is_repeated_la8(pf))
	{
		m.r = m.g = m.b = VK_COMPONENT_SWIZZLE_R;
		m.a = VK_COMPONENT_SWIZZLE_G;
		return m;
	}

	//	L8 alone: replicate luminance across rgb, opaque alpha. D3D9 sampled
	//	L8 as (L,L,L,1); a bare R8 would read (L,0,0,1).
	if ((pf.flags & DDPF_LUMINANCE) && !(pf.flags & DDPF_ALPHAPIXELS) && 8 == pf.rgbBitCount)
	{
		m.r = m.g = m.b = VK_COMPONENT_SWIZZLE_R;
		m.a = VK_COMPONENT_SWIZZLE_ONE;
		return m;
	}

	//	D3D samples the unused X channel of X8R8G8B8/X8B8G8R8 as 1. The
	//	payload byte must not leak through the BGRA/RGBA Vulkan storage view.
	if ((pf.flags & DDPF_RGB) && !(pf.flags & DDPF_ALPHAPIXELS) && 32 == pf.rgbBitCount)
	{
		m.a = VK_COMPONENT_SWIZZLE_ONE;
		return m;
	}
	return m;
}

static VkFormat r5_ddspf_to_vk(const DDS_PIXELFORMAT& pf)
{
	if (pf.flags & DDPF_FOURCC)
	{
		switch (pf.fourCC)
		{
		case R5_FOURCC('D','X','T','1'): return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
		case R5_FOURCC('D','X','T','2'):
		case R5_FOURCC('D','X','T','3'): return VK_FORMAT_BC2_UNORM_BLOCK;
		case R5_FOURCC('D','X','T','4'):
		case R5_FOURCC('D','X','T','5'): return VK_FORMAT_BC3_UNORM_BLOCK;
		case R5_FOURCC('A','T','I','1'):
		case R5_FOURCC('B','C','4','U'): return VK_FORMAT_BC4_UNORM_BLOCK;
		case R5_FOURCC('A','T','I','2'):
		case R5_FOURCC('B','C','5','U'): return VK_FORMAT_BC5_UNORM_BLOCK;
		case R5_FOURCC('B','C','4','S'): return VK_FORMAT_BC4_SNORM_BLOCK;
		case R5_FOURCC('B','C','5','S'): return VK_FORMAT_BC5_SNORM_BLOCK;
		case 36: return VK_FORMAT_R16G16B16A16_UNORM; // D3DFMT_A16B16G16R16
		case 110: return VK_FORMAT_R16G16B16A16_SNORM; // D3DFMT_Q16W16V16U16
		case 111: return VK_FORMAT_R16_SFLOAT; // D3DFMT_R16F
		case 112: return VK_FORMAT_R16G16_SFLOAT; // D3DFMT_G16R16F
		case 113: return VK_FORMAT_R16G16B16A16_SFLOAT; // D3DFMT_A16B16G16R16F
		case 114: return VK_FORMAT_R32_SFLOAT; // D3DFMT_R32F
		case 115: return VK_FORMAT_R32G32_SFLOAT; // D3DFMT_G32R32F
		case 116: return VK_FORMAT_R32G32B32A32_SFLOAT; // D3DFMT_A32B32G32R32F
		default: return VK_FORMAT_UNDEFINED;
		}
	}
	if (pf.flags & DDPF_RGB)
	{
		if (32 == pf.rgbBitCount)
		{
			// A8R8G8B8 / X8R8G8B8 both store BGRA bytes; the view swizzle
			// above forces X8's unused channel to D3D's sampled value of 1.
			if (0x00FF0000 == pf.rMask && 0x0000FF00 == pf.gMask && 0x000000FF == pf.bMask)
				return VK_FORMAT_B8G8R8A8_UNORM;
			if (0x000000FF == pf.rMask && 0x0000FF00 == pf.gMask && 0x00FF0000 == pf.bMask)
				return VK_FORMAT_R8G8B8A8_UNORM;
		}
	}
	//	Alpha-only and luminance-alpha go in as R8 / R8G8; the view swizzle
	//	(r5_ddspf_swizzle) is what makes them read the way D3D presented them.
	if ((pf.flags & DDPF_ALPHA) && !(pf.flags & DDPF_RGB) && 8 == pf.rgbBitCount)
		return VK_FORMAT_R8_UNORM;
	if ((pf.flags & DDPF_LUMINANCE) && (pf.flags & DDPF_ALPHAPIXELS) && 16 == pf.rgbBitCount)
		return VK_FORMAT_R8G8_UNORM;
	// Malformed legacy sun masks encode the same two bytes as A8L8 but
	// declare three identical RGB masks. Keep the narrow layout byte-for-byte.
	if (r5_ddspf_is_repeated_la8(pf))
		return VK_FORMAT_R8G8_UNORM;
	if ((pf.flags & DDPF_LUMINANCE) && 8 == pf.rgbBitCount)
		return VK_FORMAT_R8_UNORM;
	//	16-bit RGB(A) still unmapped; the loader logs the masks so an unknown
	//	one names itself instead of turning into an invisible texture.
	return VK_FORMAT_UNDEFINED;
}

// ---------------------------------------------------------------------------
// Bounded pre-create admission for R5's soft device-local streaming target
// (VK_HW::DeviceLocalStreamingBudget) - CreateFromDDS's own declaration
// (vkTexture.h) carries the full contract; this is its supporting state,
// file-local like every other allocation-tracking static above.
// ---------------------------------------------------------------------------
static xrCriticalSection s_target_admission_guard;
// Bytes reserved by in-flight normal loads that passed admission but have
// not yet finished (or failed) their Create() attempt - folded into every
// later snapshot's remaining-headroom computation so two workers admitted
// back-to-back can never spend the same headroom twice. Touched only under
// s_target_admission_guard; released via VK_TargetReservation's destructor
// on every CreateFromDDS return path (success, failure, or an exception
// unwinding through it).
static u64 s_target_reserved_bytes = 0;
static u64 s_target_peak_reserved_bytes = 0; // session high-water mark, same guard

// Load-time admission telemetry - bounded, DedicatedOnly, no dxdebug gate
// of its own (DedicatedOnly records print only under -dxdebug, and a shipping
// run must not write a 5 s heartbeat to the main log). One
// aggregate line at most every 5s; every admission decision already holds
// the guard, avoiding a second counter synchronization path.
static u32 s_admit_device_total = 0;
static u32 s_admit_forced_total = 0; // admitted although the shrunk candidate still exceeded target headroom
static u32 s_admit_skip_hist[3] = {}; // extra mips admission itself added beyond the caller's own skip_mips request: [0]=+0 [1]=+1 [2]=+2
static u32 s_admit_overrun_total = 0; // snapshots where usage+reservations already met/exceeded the target before this candidate
static u32 s_admit_last_report_ms = 0;
// Admission may shed at most this many mips beyond the caller's request; a
// candidate that still does not fit is admitted anyway and the residency
// controller's over-target demotion brings usage back, so a load is never
// refused for target pressure - only VMA's raw-budget guard refuses.
static const u32 k_admit_max_extra_skip = 2;

// RAII: a granted reservation is released exactly once, under
// s_target_admission_guard, on every CreateFromDDS return path - whichever
// of Create()'s device-local attempt, its own internal host demotion, or
// outright failure follows, this image's charge against the shared target
// never outlives that one attempt.
class VK_TargetReservation
{
public:
	VK_TargetReservation() = default;
	explicit VK_TargetReservation(u64 bytes) : m_bytes(bytes) {}
	VK_TargetReservation(const VK_TargetReservation&) = delete;
	VK_TargetReservation& operator=(const VK_TargetReservation&) = delete;
	// User-declared destructor suppresses the implicit move members - one
	// of each, explicit, so the admission block below can default-construct
	// an empty holder and reassign it once the candidate is chosen without
	// ever double-releasing the bytes a copy would.
	VK_TargetReservation(VK_TargetReservation&& other) noexcept : m_bytes(other.m_bytes) { other.m_bytes = 0; }
	VK_TargetReservation& operator=(VK_TargetReservation&& other) noexcept
	{
		if (this != &other)
		{
			Release();
			m_bytes = other.m_bytes;
			other.m_bytes = 0;
		}
		return *this;
	}
	~VK_TargetReservation() { Release(); }
	void Release()
	{
		if (0 == m_bytes)
			return;
		xrCriticalSectionGuard guard(s_target_admission_guard);
		s_target_reserved_bytes -= m_bytes;
		m_bytes = 0;
	}
private:
	u64 m_bytes = 0;
};

// Flushes the counters above to one throttled line. Admission decisions
// update their counters while holding s_target_admission_guard; this helper
// only snapshots and resets them after that short decision section.
static void r5_flush_admission_telemetry()
{
	xrCriticalSectionGuard admission_guard(s_target_admission_guard);
	if (!RenderDebug::Throttled(s_admit_last_report_ms, 5000))
		return;
	const u32 device_n = s_admit_device_total, forced_n = s_admit_forced_total;
	const u32 overrun = s_admit_overrun_total;
	const u32 skip0 = s_admit_skip_hist[0], skip1 = s_admit_skip_hist[1], skip2 = s_admit_skip_hist[2];
	const u64 peak = s_target_peak_reserved_bytes;
	s_admit_device_total = 0;
	s_admit_forced_total = 0;
	s_admit_overrun_total = 0;
	s_admit_skip_hist[0] = 0;
	s_admit_skip_hist[1] = 0;
	s_admit_skip_hist[2] = 0;
	if (!device_n)
		return;
	RendererLog(ELogCategory::Memory, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"VK textures: admission device=%u forced=%u overrun=%u skip=[%u,%u,%u] peak=%llu MB",
		device_n, forced_n, overrun, skip0, skip1, skip2, (unsigned long long)(peak >> 20));
}

static BOOL r5_decode_dds(LPCSTR debug_name, const void* dds, size_t dds_size, u32 skip_mips, R5DecodedTexture& out)
{
	out = R5DecodedTexture{};
	if (!dds || dds_size < 4 + sizeof(DDS_HEADER) || *(const u32*)dds != DDS_MAGIC)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: DDS parser failure for '%s': bad magic or truncated header", debug_name);
		return FALSE;
	}

	const DDS_HEADER* h = (const DDS_HEADER*)((const u8*)dds + 4);
	const u8* payload = (const u8*)dds + 4 + sizeof(DDS_HEADER);
	size_t payload_size = dds_size - 4 - sizeof(DDS_HEADER);

	VK_TextureRegistry::Desc desc;
	desc.width = h->width;
	desc.height = h->height;
	desc.mips = h->mipMapCount ? h->mipMapCount : 1;
	// Captured before either skip mechanism below mutates desc.mips - the
	// DDS-declared top level out_effective_skip (vkTexture.h contract)
	// measures every skip FROM.
	const u32 top_level_mips = desc.mips;
	// A u32 dimension cannot express more than 32 halving levels. This also
	// bounds all subsequent source/target mip walks before they touch bytes.
	if (!desc.width || !desc.height || desc.mips > 32)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: DDS parser failure for '%s': invalid %ux%u, %u mips", debug_name,
			desc.width, desc.height, desc.mips);
		return FALSE;
	}

	enum class EExpand { None, RGB24, R5G6B5, Legacy16 };
	EExpand expansion = EExpand::None;
	R5Legacy16 legacy16 = R5Legacy16::A1R5G5B5; // meaningful only when expansion == Legacy16

	if ((h->ddspf.flags & DDPF_FOURCC) && R5_FOURCC('D','X','1','0') == h->ddspf.fourCC)
	{
		if (payload_size < sizeof(DDS_HEADER_DXT10))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: DDS parser failure for '%s': truncated DX10 header", debug_name);
			return FALSE;
		}
		const DDS_HEADER_DXT10* h10 = (const DDS_HEADER_DXT10*)payload;
		payload += sizeof(DDS_HEADER_DXT10);
		payload_size -= sizeof(DDS_HEADER_DXT10);
		desc.format = r5_dxgi_to_vk(h10->dxgiFormat);
		desc.swizzle = r5_dxgi_swizzle(h10->dxgiFormat);
		//	The 16-bit packed layouts are expanded on the CPU unconditionally:
		//	no optional VkFormat is relied on. Their bit order is the same as the
		//	legacy pf masks (B5G5R5A1 is A1R5G5B5, B4G4R4A4 is A4R4G4B4), so the
		//	existing expanders read them directly.
		switch (h10->dxgiFormat)
		{
		case 85: expansion = EExpand::R5G6B5; break;
		case 86: expansion = EExpand::Legacy16; legacy16 = R5Legacy16::A1R5G5B5; break;
		case 115: expansion = EExpand::Legacy16; legacy16 = R5Legacy16::A4R4G4B4; break;
		default: break;
		}
		desc.layers = h10->arraySize ? h10->arraySize : 1;
		if ((h10->miscFlag & 0x4 /*RESOURCE_MISC_TEXTURECUBE*/) && desc.layers > 0xFFFFFFFFu / 6u)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK textures: DDS cube array '%s' declares %u cubes, more than fit in a 32-bit layer count", debug_name, desc.layers);
			return FALSE;
		}
		if (h10->miscFlag & 0x4 /*RESOURCE_MISC_TEXTURECUBE*/)
		{
			desc.cube = TRUE;
			desc.layers *= 6;
		}
		if (VK_FORMAT_UNDEFINED == desc.format)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: DDS unsupported conversion for '%s': DXGI format %u", debug_name, h10->dxgiFormat);
			return FALSE;
		}
	}
	else
	{
		const bool r5g6b5 = r5_ddspf_is_r5g6b5(h->ddspf);
		desc.format = r5_ddspf_to_vk(h->ddspf);
		desc.swizzle = r5_ddspf_swizzle(h->ddspf);
		// R8G8B8 has no sampled desktop Vulkan format, so retain the existing
		// lossless byte expansion. R5G6B5 stays native if the device accepts
		// sampled+transfer images; only an unsupported native format expands.
		if (r5g6b5)
		{
			if (r5_r5g6b5_native_supported())
				desc.format = VK_FORMAT_R5G6B5_UNORM_PACK16;
			else
			{
				desc.format = VK_FORMAT_R8G8B8A8_UNORM;
				expansion = EExpand::R5G6B5;
			}
		}
		else if (VK_FORMAT_UNDEFINED == desc.format &&
			(h->ddspf.flags & DDPF_RGB) && 24 == h->ddspf.rgbBitCount &&
			0x00FF0000 == h->ddspf.rMask && 0x0000FF00 == h->ddspf.gMask && 0x000000FF == h->ddspf.bMask)
		{
			desc.format = VK_FORMAT_B8G8R8A8_UNORM;
			expansion = EExpand::RGB24;
		}
		else if (VK_FORMAT_UNDEFINED == desc.format && r5_ddspf_legacy16_kind(h->ddspf, legacy16))
		{
			desc.format = VK_FORMAT_R8G8B8A8_UNORM;
			expansion = EExpand::Legacy16;
		}
		if (h->caps2 & DDSCAPS2_CUBEMAP)
		{
			if ((h->caps2 & DDSCAPS2_CUBEMAP_ALLFACES) != DDSCAPS2_CUBEMAP_ALLFACES)
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: DDS parser failure for '%s': partial cubemap", debug_name);
				return FALSE;
			}
			desc.cube = TRUE;
			desc.layers = 6;
		}
		if (VK_FORMAT_UNDEFINED == desc.format)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK textures: DDS unsupported conversion for '%s': fourCC %08X / masks %08X %08X %08X %08X", debug_name,
				h->ddspf.fourCC, h->ddspf.rMask, h->ddspf.gMask, h->ddspf.bMask, h->ddspf.aMask);
			return FALSE;
		}
	}

	if ((h->flags & 0x00800000u /*DDSD_DEPTH*/) && h->depth > 1)
	{
		if (desc.cube || desc.layers > 1)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: DDS unsupported conversion for '%s': volume plus layers", debug_name);
			return FALSE;
		}
		desc.depth = h->depth;
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK textures: volume '%s' %ux%ux%u, %u mips, fmt %u", debug_name,
			desc.width, desc.height, desc.depth, desc.mips, u32(desc.format));
	}

	auto source_mip_bytes = [&](u32 width, u32 height, u32 depth, size_t& bytes) -> bool
	{
		const size_t source_texel_bytes = expansion == EExpand::None ? r5_texel_size(desc.format) :
			expansion == EExpand::RGB24 ? 3 : 2;
		if (source_texel_bytes)
		{
			size_t area = 0, volume = 0;
			return r5_checked_mul_size(width, height, area) &&
				r5_checked_mul_size(area, depth, volume) && r5_checked_mul_size(volume, source_texel_bytes, bytes);
		}
		const size_t per_slice = r5_mip_bytes(desc.format, width, height);
		return r5_checked_mul_size(per_slice, depth, bytes);
	};

	// texture_lod / explicit residency skip: consume source bytes before any
	// conversion, retain at least one mip, and refuse a truncated skipped level.
	if (skip_mips && desc.mips > 1 && 1 == desc.layers && !desc.cube && 1 == desc.depth)
	{
		u32 skip = skip_mips < desc.mips ? skip_mips : desc.mips - 1;
		while (skip--)
		{
			size_t top = 0;
			if (!source_mip_bytes(desc.width, desc.height, 1, top) || top > payload_size)
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
					"VK textures: DDS parser failure for '%s': truncated/overflowed mip skip", debug_name);
				return FALSE;
			}
			payload += top;
			payload_size -= top;
			desc.width = desc.width > 1 ? desc.width >> 1 : 1;
			desc.height = desc.height > 1 ? desc.height >> 1 : 1;
			--desc.mips;
		}
	}

	xr_vector<u8> expanded;
	size_t converted_target_bytes = 0;
	if (expansion != EExpand::None)
	{
		const size_t source_texel_bytes = expansion == EExpand::RGB24 ? 3 : 2;
		size_t converted_source_bytes = 0;
		for (u32 layer = 0; layer < desc.layers; ++layer)
		{
			u32 width = desc.width, height = desc.height, depth = desc.depth;
			for (u32 mip = 0; mip < desc.mips; ++mip)
			{
				size_t area = 0, volume = 0, source_level = 0, target_level = 0;
				if (!r5_checked_mul_size(width, height, area) || !r5_checked_mul_size(area, depth, volume) ||
					!r5_checked_mul_size(volume, source_texel_bytes, source_level) ||
					!r5_checked_mul_size(volume, 4, target_level) ||
					converted_source_bytes > SIZE_MAX - source_level || converted_target_bytes > SIZE_MAX - target_level)
				{
					RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"VK textures: DDS unsupported conversion for '%s': mip byte arithmetic overflow", debug_name);
					return FALSE;
				}
				converted_source_bytes += source_level;
				converted_target_bytes += target_level;
				width = width > 1 ? width >> 1 : 1;
				height = height > 1 ? height >> 1 : 1;
				depth = depth > 1 ? depth >> 1 : 1;
			}
		}
		if (converted_source_bytes > payload_size)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK textures: DDS parser failure for '%s': %u B payload, %u B required", debug_name,
				u32(payload_size), u32(converted_source_bytes));
			return FALSE;
		}
		if (converted_target_bytes > UINT_MAX)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK textures: DDS unsupported conversion for '%s': target exceeds 32-bit texture accounting", debug_name);
			return FALSE;
		}
		if (!r5_try_resize(expanded, converted_target_bytes))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK textures: DDS memory/allocation failure for '%s': %u B conversion buffer", debug_name, u32(converted_target_bytes));
			return FALSE;
		}

		const u8* source = payload;
		u8* target = expanded.data();
		if (expansion == EExpand::RGB24)
		{
			for (size_t texel = 0; texel < converted_source_bytes / 3; ++texel, source += 3, target += 4)
			{
				target[0] = source[0];
				target[1] = source[1];
				target[2] = source[2];
				target[3] = 0xFF;
			}
		}
		else
		{
			for (size_t texel = 0; texel < converted_source_bytes / 2; ++texel, source += 2, target += 4)
			{
				const u16 value = u16(source[0]) | (u16(source[1]) << 8);
				const u32 rgba = expansion == EExpand::Legacy16 ?
					r5_expand_legacy16(legacy16, value) : r5_expand_r5g6b5(value);
				target[0] = u8(rgba);
				target[1] = u8(rgba >> 8);
				target[2] = u8(rgba >> 16);
				target[3] = u8(rgba >> 24);
			}
		}
		payload = expanded.data();
		payload_size = expanded.size();
	}

	const u64 image_bytes = r5_estimated_image_bytes(desc.format, desc.width, desc.height,
		desc.depth, desc.layers, 1, desc.mips);
	if (image_bytes > SIZE_MAX)
		return FALSE;
	out.desc = desc;
	out.original_mips = top_level_mips;
	out.skipped_mips = top_level_mips - desc.mips;
	if (!expanded.empty())
	{
		out.owned_bytes.swap(expanded);
		out.payload = out.owned_bytes.data();
		out.payload_size = out.owned_bytes.size();
	}
	else
	{
		if (image_bytes > payload_size)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK textures: DDS parser failure for '%s': %u B payload, %u B required", debug_name,
				u32(payload_size), u32(image_bytes));
			return FALSE;
		}
		out.payload = payload;
		out.payload_size = size_t(image_bytes);
	}
	return TRUE;
}
BOOL VK_TextureRegistry::PrepareFromDDS(LPCSTR debug_name, const void* dds, size_t dds_size,
	u32 skip_mips, VK_TexturePayload& out)
{
	out = VK_TexturePayload{};
	R5DecodedTexture decoded;
	const BOOL ok = r5_png_signature(dds, dds_size)
		? r5_decode_png(debug_name, dds, dds_size, decoded)
		: r5_decode_dds(debug_name, dds, dds_size, skip_mips, decoded);
	if (!ok || !decoded.payload || !decoded.payload_size)
		return FALSE;

	out.desc = decoded.desc;
	out.original_mips = decoded.original_mips;
	out.skipped_mips = decoded.skipped_mips;
	if (!decoded.owned_bytes.empty())
		out.bytes.swap(decoded.owned_bytes);
	else if (r5_try_resize(out.bytes, decoded.payload_size))
		std::memcpy(out.bytes.data(), decoded.payload, decoded.payload_size);
	else
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK textures: CPU payload allocation failed for '%s' (%u B)", debug_name, u32(decoded.payload_size));
		out = VK_TexturePayload{};
		return FALSE;
	}
	return TRUE;
}

static VkImage r5_create_prepared(VK_TextureRegistry& registry, LPCSTR debug_name,
	const VK_TextureRegistry::Desc& source_desc, const u8* source_bytes, size_t source_size,
	u32 skipped_mips, u32& out_mem_usage, u32 extra_skip, bool bypass_target_admission,
	u32* out_effective_skip)
{
	out_mem_usage = 0;
	if (out_effective_skip)
		*out_effective_skip = 0;
	if (!source_desc.width || !source_desc.height || !source_desc.mips || 0 == source_size)
		return VK_NULL_HANDLE;

	VK_TextureRegistry::Desc desc = source_desc;
	const u8* upload = source_bytes;
	size_t upload_size = source_size;
	u32 pressure_skip = 0;
	u32 admission_extra = 0;
	const bool shrinkable = desc.mips > 1 && 1 == desc.layers && !desc.cube && 1 == desc.depth;
	const u32 requested_skip = shrinkable ? (extra_skip < desc.mips - 1 ? extra_skip : desc.mips - 1) : 0;
	auto drop_level = [&](u32* counter) -> bool
	{
		const size_t level = r5_mip_bytes(desc.format, desc.width, desc.height);
		size_t level_bytes = 0;
		if (level == SIZE_MAX || !r5_checked_mul_size(level, desc.depth, level_bytes) || level_bytes > upload_size)
			return false;
		upload += level_bytes;
		upload_size -= level_bytes;
		desc.width = desc.width > 1 ? desc.width >> 1 : 1;
		desc.height = desc.height > 1 ? desc.height >> 1 : 1;
		desc.depth = desc.depth > 1 ? desc.depth >> 1 : 1;
		--desc.mips;
		++*counter;
		return true;
	};
	while (pressure_skip < requested_skip && drop_level(&pressure_skip))
		{}

	VK_TargetReservation reservation;
	if (!bypass_target_admission)
	{
		xrCriticalSectionGuard admission_guard(s_target_admission_guard);
		u64 budget_target = 0, budget_usage = 0;
		if (HWVK.DeviceLocalStreamingBudget(budget_target, budget_usage))
		{
			const bool committed_overflow = budget_usage > u64(-1) - s_target_reserved_bytes;
			const u64 committed = committed_overflow ? u64(-1) : budget_usage + s_target_reserved_bytes;
			if (committed >= budget_target)
				++s_admit_overrun_total;
			const u64 headroom = committed < budget_target ? budget_target - committed : 0;
			u64 candidate_bytes = r5_estimated_image_bytes(desc.format, desc.width, desc.height,
				desc.depth, desc.layers, 1, desc.mips);
			while (candidate_bytes > headroom && shrinkable && desc.mips > 1 && admission_extra < k_admit_max_extra_skip)
			{
				if (!drop_level(&admission_extra))
					break;
				candidate_bytes = r5_estimated_image_bytes(desc.format, desc.width, desc.height,
					desc.depth, desc.layers, 1, desc.mips);
			}
			if (candidate_bytes > headroom)
				++s_admit_forced_total;
			if (candidate_bytes <= u64(-1) - s_target_reserved_bytes)
			{
				s_target_reserved_bytes += candidate_bytes;
				if (s_target_reserved_bytes > s_target_peak_reserved_bytes)
					s_target_peak_reserved_bytes = s_target_reserved_bytes;
				reservation = VK_TargetReservation(candidate_bytes);
			}
			++s_admit_device_total;
			++s_admit_skip_hist[admission_extra < 2 ? admission_extra : 2];
		}
	}

	const u64 image_bytes = r5_estimated_image_bytes(desc.format, desc.width, desc.height,
		desc.depth, desc.layers, 1, desc.mips);
	if (out_effective_skip)
		*out_effective_skip = skipped_mips + pressure_skip + admission_extra;
	if (image_bytes > u32(-1) || image_bytes > upload_size)
		return VK_NULL_HANDLE;
	const VkImage image = registry.Create(debug_name, desc, upload, upload_size);
	if (image)
		out_mem_usage = u32(image_bytes);
	if (!bypass_target_admission)
		r5_flush_admission_telemetry();
	if (out_effective_skip)
		*out_effective_skip = skipped_mips + pressure_skip + admission_extra;
	return image;
}

VkImage VK_TextureRegistry::CreatePrepared(LPCSTR debug_name, const VK_TexturePayload& payload,
	u32& out_mem_usage, u32 extra_skip, bool bypass_target_admission, u32* out_effective_skip)
{
	return r5_create_prepared(*this, debug_name, payload.desc, payload.bytes.data(), payload.bytes.size(),
		payload.skipped_mips, out_mem_usage, extra_skip, bypass_target_admission, out_effective_skip);
}

VkImage VK_TextureRegistry::CreateFromDDS(LPCSTR debug_name, const void* dds, size_t dds_size,
	u32& out_mem_usage, u32 skip_mips, bool bypass_target_admission, u32* out_effective_skip)
{
	out_mem_usage = 0;
	if (out_effective_skip)
		*out_effective_skip = 0;
	R5DecodedTexture decoded;
	const BOOL ok = r5_png_signature(dds, dds_size)
		? r5_decode_png(debug_name, dds, dds_size, decoded)
		: r5_decode_dds(debug_name, dds, dds_size, skip_mips, decoded);
	if (!ok || !decoded.payload || !decoded.payload_size)
		return VK_NULL_HANDLE;
	return r5_create_prepared(*this, debug_name, decoded.desc, decoded.payload, decoded.payload_size,
		decoded.skipped_mips, out_mem_usage, 0, bypass_target_admission, out_effective_skip);
}

// Header-only peek, no image creation - see the declaration
// (vkTexture.h) for the contract. It shares CreateFromDDS's PNG signature
// decision, then duplicates only the DDS magic/header-length check against the
// same DDS_HEADER type; format/layer/cube/volume decoding is never repeated.
u32 VK_TextureRegistry::PeekDDSMips(const void* dds, size_t dds_size, u32* out_width, u32* out_height)
{
	// D3DX reports the active PNG payloads as one level. Keeping that answer at
	// the same parser boundary makes normal loads and explicit reopen/promote
	// agree without a second filesystem or image decoder path.
	if (r5_png_signature(dds, dds_size))
		return 1;
	if (!dds || dds_size < 4 + sizeof(DDS_HEADER) || *(const u32*)dds != DDS_MAGIC)
		return 0;
	const DDS_HEADER* h = (const DDS_HEADER*)((const u8*)dds + 4);
	// Two more reads off the SAME header this function already validated and
	// dereferences - not a second parser, and deliberately not a format
	// decode: that lives in CreateFromDDS's pixel-format/DX10 branch and is
	// never duplicated (see this function's declaration comment).
	if (out_width)
		*out_width = h->width;
	if (out_height)
		*out_height = h->height;
	return h->mipMapCount ? h->mipMapCount : 1;
}

// ---------------------------------------------------------------------------
// Video textures
// ---------------------------------------------------------------------------
// One more slice than frames in flight. Frame N's copy is recorded in frame
// N+1 and is only known finished when frame N+3 begins (it waits for the
// frame R5_FRAMES_IN_FLIGHT back), so the slice it read must stay untouched
// until then. A per-copy cursor, not frame_index, selects the slice, because
// frame_index repeats every R5_FRAMES_IN_FLIGHT frames.
static constexpr u32 k_video_staging_slices = R5_FRAMES_IN_FLIGHT + 1;

VkImage VK_TextureRegistry::CreateVideo(LPCSTR debug_name, u32 width, u32 height)
{
	//	R8G8B8A8, and the reason is worth stating because the obvious choice is
	//	wrong. DecompressFrame's shader path packs 255<<24 | y<<16 | u<<8 | v,
	//	which on a little-endian host is the byte sequence [v, u, y, 255].
	//	yuv2rgb.ps reads Y from .z, U from .y and V from .x - so it wants
	//	.r=V, .g=U, .b=Y, which is exactly R8G8B8A8 over those bytes.
	//
	//	D3D9 asks for A8R8G8B8 (genuinely BGRA), but DX10/11 remaps that to
	//	DXGI_FORMAT_R8G8B8A8_UNORM (dx10TextureUtils.cpp, marked "Not
	//	available"), and the shader was written against the remapped result.
	//	Picking BGRA here swaps V and Y: green survives, everything else does
	//	not.
	Desc desc;
	desc.width = width;
	desc.height = height;
	desc.format = VK_FORMAT_R8G8B8A8_UNORM;

	VkImage image = Create(debug_name, desc, nullptr, 0);
	if (VK_NULL_HANDLE == image)
		return VK_NULL_HANDLE;

	xrCriticalSectionGuard guard(m_guard);
	Record& rec = m_records[image];
	rec.is_video = TRUE;
	rec.slice_bytes = width * height * 4;

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = VkDeviceSize(rec.slice_bytes) * k_video_staging_slices;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST; // see Upload's staging note
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VmaAllocationInfo ai{};
	if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &rec.staging, &rec.staging_alloc, &ai))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK textures: video staging failed for '%s' (%u B)", debug_name, u32(bci.size));
		rec.is_video = FALSE;
		return image; // image is still valid, it just will not animate
	}
	rec.staging_mapped = (u8*)ai.pMappedData;
	if (debug_name && RenderDebug::MarkersEnabled())
	{
		string256 staging_name;
		xr_sprintf(staging_name, sizeof(staging_name), "%s [video staging]", debug_name);
		HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, (u64)rec.staging, staging_name);
	}

	// Checked and logged, not gated: FlushVideoUploads flushes the dirty
	// slice unconditionally below (same call-it-anyway idiom Upload's own
	// staging buffer uses), so a non-coherent heap costs a log line here,
	// not a correctness gap.
	VkMemoryPropertyFlags staging_props = 0;
	vmaGetAllocationMemoryProperties(HWVK.vma_allocator, rec.staging_alloc, &staging_props);
	if (!(staging_props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK textures: video '%s' staging is not HOST_COHERENT - flushing every dirty slice", debug_name);

	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK textures: video '%s' %ux%u, %u KB staging",
	    debug_name, width, height, u32(bci.size / 1024));
	return image;
}

void* VK_TextureRegistry::VideoSlice(VkImage image, u32& out_row_pixels)
{
	out_row_pixels = 0;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end() || !it->second.is_video || !it->second.staging_mapped)
		return nullptr;
	Record& rec = it->second;
	out_row_pixels = rec.width;
	return rec.staging_mapped + size_t(rec.write_slice) * rec.slice_bytes;
}

void VK_TextureRegistry::MarkVideoDirty(VkImage image)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end() || !it->second.is_video)
		return;
	// Only queue on the false->true edge, so marking the same video twice in
	// a frame (both vkSH_Texture.cpp call sites are live) does not grow the
	// queue past one entry per surface.
	if (!it->second.dirty)
		m_video_dirty.push_back(image);
	it->second.dirty = TRUE;
}

void VK_TextureRegistry::FlushVideoUploads(VkCommandBuffer cmd)
{
	xrCriticalSectionGuard guard(m_guard);

	for (VkImage image : m_video_dirty)
	{
		auto found = m_records.find(image);
		// A video can be destroyed between MarkVideoDirty and here; Release
		// moves it to m_retired (or it is simply gone), so skip it.
		if (found == m_records.end())
			continue;
		Record& rec = found->second;
		if (!rec.is_video || !rec.dirty)
			continue;
		rec.dirty = FALSE;

		VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
		b.srcStageMask = HWVK.UploadConsumerStages();
		b.srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
		b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		b.oldLayout = rec.layout;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		b.image = rec.image;
		b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
		di.imageMemoryBarrierCount = 1;
		di.pImageMemoryBarriers = &b;
		vkCmdPipelineBarrier2(cmd, &di);

		// The decoder wrote this slice through VideoSlice()'s mapped pointer,
		// on a CPU thread this class does not control. AUTO_PREFER_HOST
		// staging may be non-coherent on some devices; flushing a coherent
		// heap is a no-op, so this flushes unconditionally - same idiom
		// Upload()'s own staging buffer uses.
		vmaFlushAllocation(HWVK.vma_allocator, rec.staging_alloc,
		                   VkDeviceSize(rec.write_slice) * rec.slice_bytes, rec.slice_bytes);

		VkBufferImageCopy region{};
		region.bufferOffset = VkDeviceSize(rec.write_slice) * rec.slice_bytes;
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.imageExtent = {rec.width, rec.height, 1};
		vkCmdCopyBufferToImage(cmd, rec.staging, rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

		b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		b.dstStageMask = HWVK.UploadConsumerStages();
		b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		vkCmdPipelineBarrier2(cmd, &di);

		rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

		// The copy just recorded reads this slice until its frame completes,
		// and BeginFrame only waits for the frame R5_FRAMES_IN_FLIGHT back. The
		// decoder therefore moves on to the next slice, and a slice is
		// rewritten only after k_video_staging_slices - 1 further copies, by
		// which time the frame that recorded it has been waited on.
		rec.write_slice = (rec.write_slice + 1) % k_video_staging_slices;
	}

	m_video_dirty.clear();
}

u64 VK_TextureRegistry::RecordBytes(const Record& rec)
{
	u64 bytes = 0;
	u32 w = rec.width, h = rec.height;
	//	A volume's depth halves per mip like width/height (UploadPayload's own
	//	layout walk does the same); 2D records carry depth 1.
	u32 d = rec.depth ? rec.depth : 1;
	for (u32 m = 0; m < rec.mips; ++m)
	{
		bytes += u64(r5_mip_bytes(rec.format, w, h)) * rec.layers * d;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
		d = d > 1 ? d >> 1 : 1;
	}
	return bytes;
}

void VK_TextureRegistry::Stats(u32& live, u32& retired, u64& bytes)
{
	xrCriticalSectionGuard guard(m_guard);
	live = u32(m_records.size());
	retired = u32(m_retired.size());
	bytes = 0;
	for (const auto& kv : m_records)
		bytes += RecordBytes(kv.second);
}

u64 VK_TextureRegistry::RetiredBytes()
{
	xrCriticalSectionGuard guard(m_guard);
	u64 bytes = 0;
	for (const Retired& retired : m_retired)
		bytes += RecordBytes(retired.rec);
	return bytes;
}

u64 VK_TextureRegistry::MarkCandidate(VkImage image)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end())
		return 0;
	it->second.is_residency_candidate = TRUE;
	return RecordBytes(it->second);
}

void VK_TextureRegistry::ClearCandidate(VkImage image)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it != m_records.end())
		it->second.is_residency_candidate = FALSE;
}

void VK_TextureRegistry::CandidateStats(u32& images, u64& bytes)
{
	xrCriticalSectionGuard guard(m_guard);
	images = 0;
	bytes = 0;
	for (const auto& kv : m_records)
	{
		const Record& rec = kv.second;
		if (rec.is_residency_candidate)
		{
			++images;
			bytes += RecordBytes(rec);
		}
	}
}

// Attribution snapshot for the reset-memory record. See the declaration
// (vkTexture.h) for the candidate-is-a-subset-of-live contract. One
// m_guard scope folds Stats()/RetiredBytes()/CandidateStats() above into
// a single lock and a single m_records walk, using their same RecordBytes()
// estimate.
VK_TextureRegistry::MemorySnapshot VK_TextureRegistry::SnapshotMemory()
{
	MemorySnapshot snap;
	xrCriticalSectionGuard guard(m_guard);
	snap.live_count = u32(m_records.size());
	for (const auto& kv : m_records)
	{
		const Record& rec = kv.second;
		const u64 bytes = RecordBytes(rec);
		snap.live_bytes += bytes;
		if (rec.is_residency_candidate)
		{
			++snap.candidate_count;
			snap.candidate_bytes += bytes;
		}
	}

	snap.retired_count = u32(m_retired.size());
	for (const Retired& r : m_retired)
		snap.retired_bytes += RecordBytes(r.rec);
	return snap;
}

VkImageView VK_TextureRegistry::FallbackViewFor(u16 vk_dim) const
{
	//	No 3D stand-in: nothing in the r3 corpus declares a Texture3D that a
	//	pass then leaves unbound, so one would be storage with no reader.
	if (R_constant::VK_DIM_CUBE == vk_dim && m_fallback_cube_view)
		return m_fallback_cube_view;
	if (R_constant::VK_DIM_3D == vk_dim && m_fallback_3d_view)
		return m_fallback_3d_view;
	return m_fallback_view;
}

VkImageView VK_TextureRegistry::FallbackViewForStorage(u16 vk_dim) const
{
	if (R_constant::VK_DIM_CUBE == vk_dim && m_fallback_storage_cube_view)
		return m_fallback_storage_cube_view;
	if (R_constant::VK_DIM_3D == vk_dim && m_fallback_storage_3d_view)
		return m_fallback_storage_3d_view;
	return m_fallback_storage_view;
}

// Moves a registry storage volume between its GENERAL compute-write/read
// layout and SHADER_READ_ONLY_OPTIMAL for the graphics draw path (which
// hardcodes that layout for every SAMPLED_IMAGE it pushes - see the
// PrepareDrawVK find_texture lambda in vkDraw.cpp). No-op for a null image,
// an image already at the target layout, or a record that is not
// is_storage - the last case covers every image from Create()/
// CreateFromDDS()/CreateVideo()/Create2D(), so calling this on an ordinary
// loaded texture is a caller bug, not a race, exactly like
// VK_RenderTargets::TransitionForCompute's "not one of ours" contract for
// the render-target half of the same UAV-binding split.
void VK_TextureRegistry::TransitionForCompute(VkCommandBuffer cmd, VkImage image, BOOL writing)
{
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	if (0 == AppendTransitionForCompute(image, writing, &b))
		return;

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);
}

u32 VK_TextureRegistry::AppendTransitionForCompute(VkImage image, BOOL writing, VkImageMemoryBarrier2* out)
{
	if (VK_NULL_HANDLE == image)
		return 0;

	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end() || !it->second.is_storage)
		return 0;

	Record& rec = it->second;
	const VkImageLayout want = writing ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	if (rec.storage_layout == want)
		return 0;

	//	Every stage that can sample a volume: the upload consumer set (vertex,
	//	geometry, tessellation when enabled, fragment, compute, transfer).
	const VkPipelineStageFlags2 consumers = HWVK.UploadConsumerStages();
	VkPipelineStageFlags2 src_stage, dst_stage;
	VkAccessFlags2 src_access, dst_access;
	if (writing)
	{
		//	Source stages MUST mirror the read-direction barrier's
		//	destination stages below (FRAGMENT | VERTEX | COMPUTE): a fluid
		//	volume sampled by a vertex shader (terrain/water displacement -
		//	the expected consumer shape) and then recycled for a compute
		//	write needs the execution dependency against that vertex-stage
		//	read too. Fragment-only here was copied from VK_RenderTargets::
		//	TransitionForCompute, where every registry image is
		//	fragment-only-sampled by convention - an assumption that does
		//	not hold for simulation volumes.
		//	COMPUTE is added on top (r5_fluid is the first real consumer):
		//	a chained compute solver's intermediate scratch volumes are
		//	read back ONLY by later compute dispatches, never by the
		//	graphics pipeline mid-chain - omitting COMPUTE_SHADER here left
		//	a write-after-read hazard the barrier's execution dependency
		//	did not cover (VK_RenderTargets::TransitionForCompute carries
		//	the same COMPUTE stage in both directions now).
		src_stage = consumers;
		src_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
		dst_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		dst_access = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
	}
	else
	{
		//	Destination stages: same COMPUTE addition, symmetric reason -
		//	the very next consumer of a just-written scratch volume in this
		//	solver is virtually always another compute dispatch, not a
		//	fragment/vertex stage.
		src_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		src_access = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
		dst_stage = consumers;
		dst_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
	}

	VkImageMemoryBarrier2& b = out[0];
	b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.oldLayout = rec.storage_layout;
	b.newLayout = want;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = rec.image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

	rec.storage_layout = want;
	return 1;
}

VkImageView VK_TextureRegistry::View(VkImage image)
{
	if (VK_NULL_HANDLE == image)
		return m_fallback_view;
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(image);
		if (it != m_records.end())
			return it->second.view;
	}
	//	Render targets are textures to the shader but they are not in this
	//	registry - CRT allocates through VK_RenderTargets and hands the image to
	//	a CTexture. Without this the whole G-buffer resolved to the unbound-slot
	//	fallback, so every deferred read returned transparent black no matter
	//	what the pass had written into it.
	if (VkImageView rt = RenderTargetsVK.SampledViewOf(image))
		return rt;
	//	Neither a registry texture nor a render target, yet something bound it.
	//	The flat stand-in is transparent black, so the draw stays legal and
	//	silently contributes nothing - the failure mode that looks like a
	//	renderer bug and is really a freed image still referenced by a CTexture.
	if (!m_probe_unregistered)
	{
		m_probe_unregistered = TRUE;
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: bound image %p is in neither the registry nor the "
		    "target pool - it reads as transparent black",
		    (void*)image);
	}
	return m_fallback_view;
}

// A view-dimension fault, as the registry or the target pool sees it. The
// caller-side half of the record (pass, stage, reflected constant, local slot)
// arrives separately as VK_ViewSlot, because only the draw path knows it.
struct R5ViewDimFault
{
	LPCSTR asset = nullptr; // logical name of the bound texture
	LPCSTR shape = nullptr; // actual shape, as the owner of the image knows it
	VkImage image = VK_NULL_HANDLE;
	u16 wanted_dim = 0;
	VkImageViewType actual = VK_IMAGE_VIEW_TYPE_2D;
};

// Deduped per distinct (image, stage, slot, reflected name) and hard-capped:
// one asset reaching two different slots is two separate content faults with
// two different fixes, so keying on the image alone would hide the second. A
// mismatching asset stays bound every frame it draws, hence the dedup; the cap
// is what keeps a corpus that mismatches everywhere from turning this into
// per-draw spam. Fixed storage, so there is no growth to bound separately.
enum { k_dim_mismatch_max = 64 };
static u64 s_dim_mismatch_keys[k_dim_mismatch_max];
static u32 s_dim_mismatch_count = 0;
static BOOL s_dim_mismatch_capped = FALSE;

static BOOL r5_dim_mismatch_once(VkImage image, const VK_ViewSlot* who)
{
	//	FNV-1a over the identifying quadruple. A collision costs one suppressed
	//	report, which is why the fields it mixes are the ones that distinguish
	//	two genuinely different faults rather than two spellings of one.
	u64 key = 1469598103934665603ull;
	auto mix = [&key](u64 v) { key = (key ^ v) * 1099511628211ull; };
	mix(u64(uintptr_t(image)));
	if (who)
	{
		mix((u64(who->stage) << 32) | who->slot);
		for (LPCSTR p = who->resource; p && *p; ++p)
			mix(u64(u8(*p)));
	}

	for (u32 i = 0; i < s_dim_mismatch_count; ++i)
		if (s_dim_mismatch_keys[i] == key)
			return FALSE;

	if (s_dim_mismatch_count >= k_dim_mismatch_max)
	{
		if (s_dim_mismatch_capped)
			return FALSE;
		s_dim_mismatch_capped = TRUE;
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK textures: view-dim mismatch reporting capped after %u distinct slots - further "
		    "mismatches are silent",
		    u32(k_dim_mismatch_max));
		return FALSE;
	}

	s_dim_mismatch_keys[s_dim_mismatch_count++] = key;
	return TRUE;
}

static void r5_report_view_dim_mismatch(const R5ViewDimFault& fault, const VK_ViewSlot* who)
{
	if (!r5_dim_mismatch_once(fault.image, who))
		return;

	LPCSTR want_name = (R_constant::VK_DIM_CUBE == fault.wanted_dim) ? "TextureCube"
		: (R_constant::VK_DIM_3D == fault.wanted_dim) ? "Texture3D" : "Texture2D";
	LPCSTR have_name = (VK_IMAGE_VIEW_TYPE_CUBE == fault.actual) ? "cube"
		: (VK_IMAGE_VIEW_TYPE_CUBE_ARRAY == fault.actual) ? "cube array"
		: (VK_IMAGE_VIEW_TYPE_3D == fault.actual) ? "volume" : "flat 2D";

	//	Slot attribution, or the honest absence of it for an internal caller
	//	that resolved a view without a shader declaration behind it.
	string256 slot;
	if (who)
		xr_sprintf(slot, "pass '%s' | %s stage | shader '%s' | resource '%s' t%u | list bound '%s'",
		    who->pass ? who->pass : "?", r5_view_stage_name(who->stage),
		    who->shader ? who->shader : "?", who->resource ? who->resource : "?", who->slot,
		    who->texture ? who->texture : "<none>");
	else
		xr_strcpy(slot, "no slot attribution");

	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
	    "VK textures: view-dim mismatch | %s | declares %s | bound '%s' image %p | actual %s %s - "
	    "substituting the %s stand-in instead of a draw-time "
	    "VUID-vkCmdDrawIndexed-viewType-07752 (the bound asset needs re-authoring as a real %s, or "
	    "the blender must stop binding it into that slot)",
	    slot, want_name, fault.asset ? fault.asset : "<unnamed>", (void*)fault.image, have_name,
	    fault.shape ? fault.shape : "shape unavailable", want_name, want_name);
}

//	A 2D slot takes 2D and 2D_ARRAY views. A cube (plain or array) or a volume
//	bound to one is a content fault, the same kind a Cube/3D slot reports.
static bool r5_is_2d_slot_fault(VkImageViewType t)
{
	return VK_IMAGE_VIEW_TYPE_CUBE == t || VK_IMAGE_VIEW_TYPE_CUBE_ARRAY == t ||
	       VK_IMAGE_VIEW_TYPE_3D == t;
}

VkImageView VK_TextureRegistry::ViewFor(VkImage image, u16 vk_dim, const VK_ViewSlot* who,
                                        VkImageViewType* out_type)
{
	if (out_type)
		*out_type = VK_IMAGE_VIEW_TYPE_MAX_ENUM;

	//	2D is the overwhelmingly common case. 2D and 2D_ARRAY are answered as
	//	they always were; a cube or volume is replaced by the 2D stand-in and
	//	reported, never handed to a 2D slot where Vulkan rejects it at draw
	//	(VUID-vkCmdDrawIndexed-viewType-07752). The record probe runs on every
	//	call (it is the one View() makes anyway); out_type only decides whether
	//	the type is handed back to a caller that caches it.
	if (R_constant::VK_DIM_2D == vk_dim)
	{
		if (VK_NULL_HANDLE == image)
			return View(image);
		{
			xrCriticalSectionGuard guard(m_guard);
			auto it = m_records.find(image);
			if (it != m_records.end())
			{
				const Record& rec = it->second;
				if (r5_is_2d_slot_fault(rec.view_type))
				{
					string128 shape;
					xr_sprintf(shape, "%ux%ux%u, %u mips, %u layers", rec.width, rec.height, rec.depth,
					    rec.mips, rec.layers);

					R5ViewDimFault fault;
					fault.asset = rec.name.c_str();
					fault.shape = shape;
					fault.image = image;
					fault.wanted_dim = vk_dim;
					fault.actual = rec.view_type;
					r5_report_view_dim_mismatch(fault, who);
					return FallbackViewFor(vk_dim);
				}
				if (out_type)
					*out_type = rec.view_type;
				return rec.view;
			}
		}

		const VkImageViewType have = RenderTargetsVK.SampledViewTypeOf(image);
		const VkImageView v = View(image);
		//	An unknown image comes back as the flat stand-in with no type.
		if (VK_IMAGE_VIEW_TYPE_MAX_ENUM == have || v == m_fallback_view)
			return v;
		if (r5_is_2d_slot_fault(have))
		{
			//	Same render-target identity as the Cube/3D branch below.
			const VkExtent2D ext = RenderTargetsVK.ExtentOf(RenderTargetsVK.SampledViewOf(image));
			string128 shape;
			xr_sprintf(shape, "%ux%u target", ext.width, ext.height);

			R5ViewDimFault fault;
			fault.asset = "<render target>";
			fault.shape = shape;
			fault.image = image;
			fault.wanted_dim = vk_dim;
			fault.actual = have;
			r5_report_view_dim_mismatch(fault, who);
			return FallbackViewFor(vk_dim);
		}
		if (out_type)
			*out_type = have;
		return v;
	}

	if (VK_NULL_HANDLE == image)
		return FallbackViewFor(vk_dim);

	const VkImageViewType want =
	    (R_constant::VK_DIM_CUBE == vk_dim) ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_3D;

	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(image);
		if (it != m_records.end())
		{
			const Record& rec = it->second;
			if (rec.view_type == want)
			{
				if (out_type)
					*out_type = want;
				return rec.view;
			}

			string128 shape;
			xr_sprintf(shape, "%ux%ux%u, %u mips, %u layers", rec.width, rec.height, rec.depth,
			    rec.mips, rec.layers);

			R5ViewDimFault fault;
			fault.asset = rec.name.c_str();
			fault.shape = shape;
			fault.image = image;
			fault.wanted_dim = vk_dim;
			fault.actual = rec.view_type;
			r5_report_view_dim_mismatch(fault, who);
			return FallbackViewFor(vk_dim);
		}
	}

	//	A render target satisfies a Cube/3D slot only if its own sampled view
	//	IS that type: VK_RenderTargets::Create builds a 2D view, and Create3D
	//	builds a genuine VK_IMAGE_VIEW_TYPE_3D one over the volume it renders
	//	into through a separate layered attachment view. Asking the registry
	//	that owns the target keeps the two files from disagreeing about which
	//	targets can back a Texture3D.
	const VkImageViewType have = RenderTargetsVK.SampledViewTypeOf(image);
	if (VK_IMAGE_VIEW_TYPE_MAX_ENUM != have)
	{
		if (have == want)
		{
			if (out_type)
				*out_type = want;
			return RenderTargetsVK.SampledViewOf(image);
		}

		//	No logical name to give: this registry did not create the image and
		//	the target pool is not keyed by name, so the pool plus the extent it
		//	was created at is the identity the operator has. Mip and layer
		//	counts are deliberately absent rather than guessed at 1 - the pool
		//	answers neither by image.
		const VkExtent2D ext = RenderTargetsVK.ExtentOf(RenderTargetsVK.SampledViewOf(image));
		string128 shape;
		xr_sprintf(shape, "%ux%u target", ext.width, ext.height);

		R5ViewDimFault fault;
		fault.asset = "<render target>";
		fault.shape = shape;
		fault.image = image;
		fault.wanted_dim = vk_dim;
		fault.actual = have;
		r5_report_view_dim_mismatch(fault, who);
		return FallbackViewFor(vk_dim);
	}

	//	Neither a registry texture nor a render target - unknown handle.
	//	View()'s one-shot "neither registry nor target pool" probe still
	//	fires here for its logging side effect; the flat 2D stand-in it
	//	returns is not an answer for a Cube/3D slot, so the return value is
	//	discarded in favour of the dim-correct fallback.
	View(image);
	return FallbackViewFor(vk_dim);
}

BOOL VK_TextureRegistry::DescOf(VkImage image, u32& width, u32& height, u32& mips)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end())
		return FALSE;
	width = it->second.width;
	height = it->second.height;
	mips = it->second.mips;
	return TRUE;
}

BOOL VK_TextureRegistry::Shape(VkImage image, u32& width, u32& height, u32& mips, u32& layers, u32& depth,
                               u32* out_format)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end())
		return FALSE;
	width = it->second.width;
	height = it->second.height;
	mips = it->second.mips;
	layers = it->second.layers;
	depth = it->second.depth;
	if (out_format)
		*out_format = u32(it->second.format);
	return TRUE;
}

// Provenance record - see the declaration (vkTexture.h) for the contract,
// including why neither of these adds a lock of its own.
void VK_TextureRegistry::SetSourceProvenance(VkImage image, ESourceProvenance p)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it != m_records.end())
		it->second.provenance = p;
}

VK_TextureRegistry::ESourceProvenance VK_TextureRegistry::SourceProvenance(VkImage image)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	return it == m_records.end() ? ESourceProvenance::Unknown : it->second.provenance;
}

// Residency controller support - see the declaration (vkTexture.h) for the
// full contract.
u64 VK_TextureRegistry::ImageBytes(VkImage image)
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end())
		return 0;
	return RecordBytes(it->second);
}

// Residency controller support - see the declaration (vkTexture.h) for the
// full contract. Same per-mip formula RecordBytes uses, but summed only
// over the surviving range [additional_skip, mips) - the exact shape
// DemoteMips(image, additional_skip, ...) would carve out, never the
// full [0, mips) range ImageBytes/RecordBytes sum.
u64 VK_TextureRegistry::EstimateDemotedBytes(VkImage image, u32 additional_skip)
{
	SScanSnapshot snap;
	snap.image = image;
	SnapshotForScan(&snap, 1);
	return EstimateDemotedBytesOf(snap, additional_skip);
}

u64 VK_TextureRegistry::EstimateDemotedBytesOf(const SScanSnapshot& rec, u32 additional_skip)
{
	if (!rec.found)
		return 0;
	if (0 == additional_skip || additional_skip >= rec.mips)
		return 0; // 0 skip is not a demotion; >= mips would drop the whole chain

	u32 w = rec.width, h = rec.height;
	for (u32 m = 0; m < additional_skip; ++m)
	{
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	u64 bytes = 0;
	for (u32 m = additional_skip; m < rec.mips; ++m)
	{
		bytes += u64(r5_mip_bytes(rec.format, w, h)) * rec.layers;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	return bytes;
}

// One m_guard acquisition for a whole batch - see SScanSnapshot's declaration
// (vkTexture.h). Per entry this copies exactly what Shape() (width/height/
// mips/layers/depth/format) and ImageBytes() (RecordBytes) read, so a scan
// working off the snapshot sees the same values a per-call lookup would.
void VK_TextureRegistry::SnapshotForScan(SScanSnapshot* entries, u32 count)
{
	xrCriticalSectionGuard guard(m_guard);
	for (u32 i = 0; i < count; ++i)
	{
		SScanSnapshot& e = entries[i];
		auto it = m_records.find(e.image);
		if (it == m_records.end())
		{
			e.found = FALSE;
			e.bytes = 0;
			continue;
		}
		const Record& rec = it->second;
		e.found = TRUE;
		e.format = rec.format;
		e.width = rec.width;
		e.height = rec.height;
		e.mips = rec.mips;
		e.layers = rec.layers;
		e.depth = rec.depth;
		e.bytes = RecordBytes(rec);
	}
}

// Residency census support - see the declaration (vkTexture.h) for the
// full contract. Same per-mip formula EstimateDemotedBytes uses, but first
// reconstructs level-0 dimensions from the record's CURRENT top mip
// (`current_skip`) before walking back down to `from_skip` - so, unlike
// EstimateDemotedBytes, this can estimate GROWTH (from_skip < current_skip)
// as well as further demotion, for the census's "what would the corpus cost
// at its wanted skip" question (r5_vk_residency_auto_scan, vkResidency.cpp).
u64 VK_TextureRegistry::EstimateBytesAtSkip(VkImage image, u32 current_skip, u32 from_skip, u32 original_mips)
{
	SScanSnapshot snap;
	snap.image = image;
	SnapshotForScan(&snap, 1);
	return EstimateBytesAtSkipOf(snap, current_skip, from_skip, original_mips);
}

u64 VK_TextureRegistry::EstimateBytesAtSkipOf(const SScanSnapshot& rec, u32 current_skip, u32 from_skip, u32 original_mips)
{
	if (!rec.found)
		return 0;
	if (0 == original_mips || from_skip >= original_mips)
		return 0;

	u32 w0 = rec.width, h0 = rec.height;
	for (u32 m = 0; m < current_skip; ++m)
	{
		w0 = w0 > (u32(-1) >> 1) ? u32(-1) : w0 << 1;
		h0 = h0 > (u32(-1) >> 1) ? u32(-1) : h0 << 1;
	}
	u32 w = w0, h = h0;
	for (u32 m = 0; m < from_skip; ++m)
	{
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	u64 bytes = 0;
	for (u32 m = from_skip; m < original_mips; ++m)
	{
		bytes += u64(r5_mip_bytes(rec.format, w, h)) * rec.layers;
		w = w > 1 ? w >> 1 : 1;
		h = h > 1 ? h >> 1 : 1;
	}
	return bytes;
}

// Manual demotion - see the declaration (vkTexture.h) for the full
// contract. Mirrors Upload()'s asynchronous allocate/record/submit span
// (see this file's header comment), but reads FROM an existing image via
// vkCmdCopyImage instead of a staging buffer.
VkImage VK_TextureRegistry::DemoteMips(VkImage old_image, u32 drop_mips, LPCSTR debug_name)
{
	if (VK_NULL_HANDLE == old_image || 0 == drop_mips)
		return VK_NULL_HANDLE;

	// Pin old_image for the whole operation: find + AddRef atomically under
	// m_guard, so a concurrent Release() (Unload, or another completion
	// publishing over it) cannot retire it between this lookup and the GPU
	// copy below reading it. Released again, unconditionally, right before
	// this function returns.
	Record old_rec;
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(old_image);
		if (it == m_records.end())
			return VK_NULL_HANDLE; // already retired/unknown - reported by the caller as a plain failure
		old_rec = it->second;
		++it->second.refs;
	}

	if (old_rec.layers != 1 || old_rec.depth != 1 || old_rec.mips <= drop_mips ||
	    (0 == r5_texel_size(old_rec.format) && 0 == r5_block_size(old_rec.format)))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK residency: '%s' cannot demote (layers %u depth %u mips %u drop %u)",
		    debug_name, old_rec.layers, old_rec.depth, old_rec.mips, drop_mips);
		Release(old_image);
		return VK_NULL_HANDLE;
	}

	Record rec;
	//	The demoted image is the same logical asset, so it inherits the record's
	//	name (a refcount bump) rather than re-docking the caller's string.
	rec.name = old_rec.name;
	//	Record is rebuilt field by field below rather than copied from
	//	old_rec, so ANY field added to Record must be carried over here too
	//	or a demoted mip level silently loses it.
	rec.provenance = old_rec.provenance;
	rec.swizzle = old_rec.swizzle;
	rec.format = old_rec.format;
	rec.mips = old_rec.mips - drop_mips;
	rec.layers = 1;
	rec.depth = 1;
	{
		u32 w = old_rec.width, h = old_rec.height;
		for (u32 i = 0; i < drop_mips; ++i)
		{
			w = w > 1 ? w >> 1 : 1;
			h = h > 1 ? h >> 1 : 1;
		}
		rec.width = w;
		rec.height = h;
	}

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = rec.format;
	ici.extent = {rec.width, rec.height, 1};
	ici.mipLevels = rec.mips;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	if (VK_SUCCESS != r5_create_image(ici, debug_name, &rec.image, &rec.alloc, VK_TextureRegistry::ETexturePriority::PressureRecovered))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK residency: vmaCreateImage failed for '%s' demote candidate (%ux%u, %u mips)",
		    debug_name, rec.width, rec.height, rec.mips);
		Release(old_image);
		return VK_NULL_HANDLE;
	}

	VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = rec.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = rec.format;
	vci.components = rec.swizzle;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, rec.mips, 0, 1};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &vci, nullptr, &rec.view))
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK residency: vkCreateImageView failed for '%s' demote candidate", debug_name);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		Release(old_image);
		return VK_NULL_HANDLE;
	}
	r5_name_image(rec.image, rec.view, debug_name);

	BOOL ok = TRUE;
	//	TRUE once commands naming rec.image have been recorded into the shared
	//	upload batch: from then on the GPU may execute them, so a failure must
	//	retire rec.image against the timelines instead of destroying it inline.
	BOOL recorded = FALSE;
	{
		// Allocate + record + submit are ONE upload-batch span, same contract
		// as Upload()/AllocateUploadCmd's own header comment (vkHW.h). The
		// asynchronous variant, like Upload(): the copy joins the open batch,
		// which is submitted at the next frame boundary (or when full) before
		// the frame submit that could sample the candidate, and nothing here
		// host-waits. The old image's later free is what must wait for the
		// copy that reads it - Release() below retires it against
		// upload_timeline_next, which already names this batch's value.
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		if (!HWVK.AllocateUploadCmd(cmd))
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK residency: upload command buffer unavailable for '%s'", debug_name);
			ok = FALSE;
		}
		else
		{
			recorded = TRUE;
			const VkPipelineStageFlags2 consumers = HWVK.UploadConsumerStages();

			// One barrier call for both images' entry into the copy:
			//  [0] new candidate: UNDEFINED -> TRANSFER_DST_OPTIMAL, full range.
			//  [1] old_image's SURVIVING mip range only [drop_mips, old.mips):
			//      SHADER_READ_ONLY_OPTIMAL -> TRANSFER_SRC_OPTIMAL. The source
			//      scope is every stage that can sample an image (the upload
			//      consumer set) for the sampled reads a prior-submitted frame
			//      may still have in flight against it - correct without a
			//      semaphore because this barrier and the one that restores
			//      the layout below share ONE submission, and Vulkan's
			//      cross-submission barrier guarantee makes that submission's
			//      ordering meaningful against every OTHER submission (earlier
			//      or later) on this same queue (see the DemoteMips
			//      declaration).
			VkImageMemoryBarrier2 pre[2];
			pre[0] = r5_make_image_barrier2(rec.image, 0, rec.mips,
			                                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			                                VK_PIPELINE_STAGE_2_NONE, 0,
			                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
			pre[1] = r5_make_image_barrier2(old_rec.image, drop_mips, rec.mips,
			                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			                                consumers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT,
			                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
			VkDependencyInfo di1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
			di1.imageMemoryBarrierCount = 2;
			di1.pImageMemoryBarriers = pre;
			vkCmdPipelineBarrier2(cmd, &di1);

			xr_vector<VkImageCopy> regions;
			regions.reserve(rec.mips);
			u32 w = rec.width, h = rec.height;
			for (u32 n = 0; n < rec.mips; ++n)
			{
				VkImageCopy region{};
				region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, drop_mips + n, 0, 1};
				region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, n, 0, 1};
				region.extent = {w, h, 1};
				regions.push_back(region);
				w = w > 1 ? w >> 1 : 1;
				h = h > 1 ? h >> 1 : 1;
			}
			vkCmdCopyImage(cmd, old_rec.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			              rec.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			              u32(regions.size()), regions.data());

			// Both images' exit from the copy in one barrier call:
			//  [0] old_image's surviving range back to its resting layout. The
			//      dst scope is what makes the restore visible to every LATER
			//      submission on this queue (frame draws included) - same
			//      cross-submission guarantee noted above.
			//  [1] new candidate: TRANSFER_DST_OPTIMAL -> SHADER_READ_ONLY_OPTIMAL.
			VkImageMemoryBarrier2 post[2];
			post[0] = r5_make_image_barrier2(old_rec.image, drop_mips, rec.mips,
			                                 VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
			                                 consumers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
			post[1] = r5_make_image_barrier2(rec.image, 0, rec.mips,
			                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			                                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
			                                 consumers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
			VkDependencyInfo di2{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
			di2.imageMemoryBarrierCount = 2;
			di2.pImageMemoryBarriers = post;
			vkCmdPipelineBarrier2(cmd, &di2);

			//	Owns cmd from here on, success or failure.
			if (!HWVK.SubmitUploadCmdAsync(cmd, nullptr))
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK residency: demote submit failed for '%s'", debug_name);
				ok = FALSE;
			}
		}
	}

	// Drop the pin taken above, success or failure - old_image is exactly
	// as sampleable now as it was before this call either way. Deliberately
	// AFTER the batch above reserved its timeline value: if this was the last
	// reference (a concurrent Unload dropped the others), the retire it
	// triggers samples upload_timeline_next, which then names this batch, so
	// the old image is not freed under the copy that reads it.
	Release(old_image);

	if (!ok)
	{
		if (!recorded)
		{
			// The GPU never saw rec.image.
			FreeRecord(rec);
			return VK_NULL_HANDLE;
		}
		// The batch may still execute (or already did) commands that write
		// rec.image: register it and drop its one reference so it retires
		// against the frame AND upload timelines like any released image,
		// rather than being destroyed inline.
		{
			xrCriticalSectionGuard guard(m_guard);
			m_records[rec.image] = rec;
		}
		Release(rec.image);
		return VK_NULL_HANDLE;
	}

	xrCriticalSectionGuard guard(m_guard);
	m_records[rec.image] = rec;
	return rec.image;
}

void VK_TextureRegistry::AddRef(VkImage image)
{
	if (VK_NULL_HANDLE == image)
		return;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it != m_records.end())
		++it->second.refs;
}

void VK_TextureRegistry::Release(VkImage image)
{
	if (VK_NULL_HANDLE == image)
		return;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(image);
	if (it == m_records.end())
		return;
	if (--it->second.refs > 0)
		return;

	// A queued frame may still sample this image, so it retires against the
	// timeline instead of dying here.
	//
	// timeline_next + 1, NOT timeline_next by itself.
	// timeline_next only advances to the value a frame's own submit will
	// signal AFTER that submit actually happens, at the tail of
	// VK_FrameLoop::EndFrame (vkHW.cpp) - until then it still holds the
	// LAST frame's already-submitted completion value. A Release() called
	// mid-frame (EnsureFontResources' ImGui atlas rebuild, r5_stubs.cpp,
	// runs before ImGui::NewFrame - i.e. mid the CURRENT, still-recording
	// frame) that keyed to timeline_next itself would let CollectGarbage()
	// free the image the instant that OLDER, unrelated submission
	// completes - which can happen before the CURRENTLY-open frame's own
	// CB, already holding draws against the old atlas from earlier this
	// same frame, has even been submitted. Keying to the value THIS
	// frame's own submit will signal instead defers the free until that
	// submit has actually completed, exactly like the render-target
	// retirement above (VK_RenderTargets::Destroy(), vkRenderTarget.cpp)
	// this mirrors.
	Retired r;
	r.rec = it->second;
	r.timeline_value = FrameLoopVK.timeline_next + 1;
	// The image's own upload (asynchronous, no host wait) was submitted at or
	// before this value; the free must also wait for the upload timeline to
	// reach it, not only for the frame timeline.
	r.upload_value = HWVK.upload_timeline_next.load();
	m_retired.push_back(r);
	m_records.erase(it);

	// A retiring video's handle may still be sitting in the dirty queue;
	// drop it so FlushVideoUploads never dereferences a retired record.
	if (r.rec.is_video)
	{
		auto dirty_it = std::find(m_video_dirty.begin(), m_video_dirty.end(), image);
		if (dirty_it != m_video_dirty.end())
			m_video_dirty.erase(dirty_it);
	}
}

void VK_TextureRegistry::CollectGarbage(BOOL force)
{
	//	A force collect frees without consulting any timeline; the pending upload
	//	batch may still copy into these images. Submit and wait it out BEFORE
	//	taking m_guard (no upload lock is ever taken under it).
	if (force)
		HWVK.DrainUploads();
	xrCriticalSectionGuard guard(m_guard);
	if (m_retired.empty())
		return;

	u64 completed = 0, upload_completed = 0;
	if (!force)
	{
		vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
		vkGetSemaphoreCounterValue(HWVK.device, HWVK.upload_timeline, &upload_completed);
	}

	for (u32 i = 0; i < m_retired.size();)
	{
		if (force || (m_retired[i].timeline_value <= completed && m_retired[i].upload_value <= upload_completed))
		{
			FreeRecord(m_retired[i].rec);
			m_retired[i] = m_retired.back();
			m_retired.pop_back();
		}
		else
			++i;
	}
}

void VK_TextureRegistry::FreeRecord(Record& rec)
{
	if (rec.staging)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, rec.staging, rec.staging_alloc);
		rec.staging = VK_NULL_HANDLE;
		rec.staging_alloc = VK_NULL_HANDLE;
		rec.staging_mapped = nullptr;
	}
	if (rec.view)
		vkDestroyImageView(HWVK.device, rec.view, nullptr);
	if (rec.image)
	{
		//	An image uploaded and then dropped before the next BeginFrame would
		//	leave its acquire naming freed memory, so withdraw it first. Every
		//	image destruction funnels through here.
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
	}
	rec = Record();
	rec.refs = 0;
}

void VK_TextureRegistry::Destroy()
{
	//	Teardown frees every record regardless of timeline values: no upload
	//	batch may still be unsubmitted against them (DrainUploads is a no-op once
	//	the device is gone or DestroyStagingRing has discarded the batch).
	HWVK.DrainUploads();
	xrCriticalSectionGuard guard(m_guard);

	// Teardown runs after the frame loop's device-idle wait, so everything is
	// safe to free regardless of timeline values.
	for (Retired& r : m_retired)
		FreeRecord(r.rec);
	m_retired.clear();

	for (auto& kv : m_records)
		FreeRecord(kv.second);
	m_records.clear();
	m_video_dirty.clear();
	m_fallback_image = VK_NULL_HANDLE;
	m_fallback_view = VK_NULL_HANDLE;
	// m_fallback_sampler is owned by SamplerCacheVK

	// Not in m_records - CreateStorageFallback never inserts there - so these
	// need their own teardown.
	auto free_storage_fallback = [](VkImage& image, VmaAllocation& alloc, VkImageView& view)
	{
		if (view)
			vkDestroyImageView(HWVK.device, view, nullptr);
		if (image)
			vmaDestroyImage(HWVK.vma_allocator, image, alloc);
		image = VK_NULL_HANDLE;
		alloc = VK_NULL_HANDLE;
		view = VK_NULL_HANDLE;
	};
	free_storage_fallback(m_fallback_storage_image, m_fallback_storage_alloc, m_fallback_storage_view);
	free_storage_fallback(m_fallback_storage_cube, m_fallback_storage_cube_alloc, m_fallback_storage_cube_view);
	free_storage_fallback(m_fallback_storage_3d, m_fallback_storage_3d_alloc, m_fallback_storage_3d_view);
}
