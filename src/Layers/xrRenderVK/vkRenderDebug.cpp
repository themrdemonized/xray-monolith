// vkRenderDebug.cpp - R5's diagnostics plumbing that is not a log line:
//   * VK_EXT_debug_utils: object names, pass labels (VK_HW::SetObjectName /
//     LabelBegin / LabelEnd / LabelInsert). The extension is requested by
//     VK_HW::CreateInstance whenever RenderDebug::MarkersEnabled(), independent
//     of validation, so RenderDoc / Nsight see names and the pass hierarchy
//     without the validation layer's ~10x cost.
//   * GPU crash state: r5_log_gpu_state, the crash-handler hook, and the opt-in
//     (-gpu_breadcrumbs) breadcrumbs that say how far the GPU got.
//
// Everything on a hot path here is an inline test in vkHW.h that falls through
// to nothing when the feature is off; this file is only reached when it is on.

#include "stdafx.h"
#include "vkHW.h"
#include "vkLog.h"
#include "vkRenderTarget.h" // RenderScopeVK.PassName for the crash state
#include "../xrRenderVK/vkDebugGate.h"
#include "../../xrEngine/xr_ioconsole.h" // Console, to know whether the previous handler's owner is still alive

namespace
{
	//	Resolved once per instance, on the render thread, before any loader
	//	thread can name an object; read-only afterwards.
	struct DebugUtilsFns
	{
		PFN_vkSetDebugUtilsObjectNameEXT set_name = nullptr;
		PFN_vkCmdBeginDebugUtilsLabelEXT begin_label = nullptr;
		PFN_vkCmdEndDebugUtilsLabelEXT end_label = nullptr;
		PFN_vkCmdInsertDebugUtilsLabelEXT insert_label = nullptr;
	};
	DebugUtilsFns s_du;
}

void VK_HW::InitDebugUtils()
{
	s_du = DebugUtilsFns{};
	if (VK_NULL_HANDLE == instance)
	{
		ext_debug_utils = false;
		return;
	}
	s_du.set_name = (PFN_vkSetDebugUtilsObjectNameEXT)
		vkGetInstanceProcAddr(instance, "vkSetDebugUtilsObjectNameEXT");
	s_du.begin_label = (PFN_vkCmdBeginDebugUtilsLabelEXT)
		vkGetInstanceProcAddr(instance, "vkCmdBeginDebugUtilsLabelEXT");
	s_du.end_label = (PFN_vkCmdEndDebugUtilsLabelEXT)
		vkGetInstanceProcAddr(instance, "vkCmdEndDebugUtilsLabelEXT");
	s_du.insert_label = (PFN_vkCmdInsertDebugUtilsLabelEXT)
		vkGetInstanceProcAddr(instance, "vkCmdInsertDebugUtilsLabelEXT");
	//	All or nothing: a begin without its end is an unbalanced region, and the
	//	inline gates in vkHW.h test ext_debug_utils and RenderDebug::MarkersEnabled().
	if (!s_du.set_name || !s_du.begin_label || !s_du.end_label || !s_du.insert_label)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: VK_EXT_debug_utils enabled but an entry point did not resolve - labels and names off");
		s_du = DebugUtilsFns{};
		ext_debug_utils = false;
	}
}

void VK_HW::SetObjectName(VkObjectType type, uint64_t handle, const char* name)
{
	if (!LabelsActive() || !s_du.set_name || VK_NULL_HANDLE == device || !handle || !name)
		return;
	VkDebugUtilsObjectNameInfoEXT ni{VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT};
	ni.objectType = type;
	ni.objectHandle = handle;
	ni.pObjectName = name;
	s_du.set_name(device, &ni);
}

bool VK_HW::LabelBeginImpl(VkCommandBuffer cmd, const char* name)
{
	if (!s_du.begin_label || !s_du.end_label || !name || VK_NULL_HANDLE == cmd)
		return false;
	VkDebugUtilsLabelEXT li{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
	li.pLabelName = name;
	s_du.begin_label(cmd, &li);
	return true;
}

void VK_HW::LabelEndImpl(VkCommandBuffer cmd)
{
	if (s_du.end_label && VK_NULL_HANDLE != cmd)
		s_du.end_label(cmd);
}

void VK_HW::LabelInsertImpl(VkCommandBuffer cmd, const char* name)
{
	if (!s_du.insert_label || !name || VK_NULL_HANDLE == cmd)
		return;
	VkDebugUtilsLabelEXT li{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
	li.pLabelName = name;
	s_du.insert_label(cmd, &li);
}

//--------------------------------------------------------------------------------------------------------------
// GPU breadcrumbs (-gpu_breadcrumbs). See EGpuBreadcrumbs in vkHW.h.

namespace
{
	//	Entries per frame slot. A frame records on the order of a hundred
	//	passes; the ring keeps the most recent 128, which is all a hang report
	//	needs (the last point reached), and the monotonic marker value says
	//	which entry is newest regardless of wrap.
	constexpr u32 k_bc_ring = 128;

	struct BreadcrumbState
	{
		PFN_vkCmdSetCheckpointNV set_checkpoint = nullptr;
		PFN_vkGetQueueCheckpointDataNV get_checkpoints = nullptr;
		PFN_vkCmdWriteBufferMarkerAMD write_marker = nullptr;
		VkBuffer buffer = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		//	GPU-written, host-coherent: read with plain loads, so reporting from a
		//	crash handler touches no driver and no lock.
		volatile u32* mapped = nullptr;
		//	Host-side: how many breadcrumbs this slot recorded this use, and the
		//	name of each (ring-indexed). Render thread writes, the crash report
		//	reads; stale reads only blur the report, never fault.
		u32 seq[R5_FRAMES_IN_FLIGHT] = {};
		const char* names[R5_FRAMES_IN_FLIGHT][k_bc_ring] = {};
	};
	BreadcrumbState s_bc;

	const char* BreadcrumbModeName(EGpuBreadcrumbs m)
	{
		return EGpuBreadcrumbs::NvCheckpoint == m ? "VK_NV_device_diagnostic_checkpoints"
		     : EGpuBreadcrumbs::AmdMarker == m    ? "VK_AMD_buffer_marker"
		                                          : "off";
	}
}

void VK_HW::InitBreadcrumbs()
{
	s_bc = BreadcrumbState{};
	if (EGpuBreadcrumbs::Off == breadcrumb_mode)
		return;

	if (EGpuBreadcrumbs::NvCheckpoint == breadcrumb_mode)
	{
		s_bc.set_checkpoint = (PFN_vkCmdSetCheckpointNV)vkGetDeviceProcAddr(device, "vkCmdSetCheckpointNV");
		s_bc.get_checkpoints = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr(device, "vkGetQueueCheckpointDataNV");
		if (!s_bc.set_checkpoint || !s_bc.get_checkpoints)
			breadcrumb_mode = EGpuBreadcrumbs::Off;
	}
	else
	{
		s_bc.write_marker = (PFN_vkCmdWriteBufferMarkerAMD)vkGetDeviceProcAddr(device, "vkCmdWriteBufferMarkerAMD");
		bool ok = s_bc.write_marker != nullptr;
		if (ok)
		{
			VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
			bci.size = sizeof(u32) * R5_FRAMES_IN_FLIGHT * k_bc_ring;
			bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
			bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
			VmaAllocationCreateInfo vaci{};
			vaci.usage = VMA_MEMORY_USAGE_AUTO;
			vaci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
			//	Coherent, so neither the host reset nor the crash-time read needs
			//	a flush/invalidate.
			vaci.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
			VmaAllocationInfo vai{};
			ok = VK_SUCCESS == vmaCreateBuffer(vma_allocator, &bci, &vaci, &s_bc.buffer, &s_bc.alloc, &vai) &&
			     vai.pMappedData != nullptr;
			if (ok)
			{
				s_bc.mapped = (volatile u32*)vai.pMappedData;
				SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(s_bc.buffer)), "gpu breadcrumbs");
				for (u32 i = 0; i < R5_FRAMES_IN_FLIGHT * k_bc_ring; ++i)
					s_bc.mapped[i] = 0;
			}
			else if (VK_NULL_HANDLE != s_bc.buffer)
			{
				vmaDestroyBuffer(vma_allocator, s_bc.buffer, s_bc.alloc);
				s_bc.buffer = VK_NULL_HANDLE;
				s_bc.alloc = VK_NULL_HANDLE;
			}
		}
		if (!ok)
			breadcrumb_mode = EGpuBreadcrumbs::Off;
	}

	if (EGpuBreadcrumbs::Off == breadcrumb_mode)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: -gpu_breadcrumbs requested but the breadcrumb entry points/buffer could not be set up - off");
		return;
	}
	RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		"VK: GPU breadcrumbs ACTIVE via %s (-gpu_breadcrumbs) - one marker per render pass; "
		"timings are not representative, do not quote perf from this run.",
		BreadcrumbModeName(breadcrumb_mode));
}

void VK_HW::ShutdownBreadcrumbs()
{
	if (VK_NULL_HANDLE != s_bc.buffer && vma_allocator)
		vmaDestroyBuffer(vma_allocator, s_bc.buffer, s_bc.alloc);
	s_bc = BreadcrumbState{};
	breadcrumb_mode = EGpuBreadcrumbs::Off;
}

void VK_HW::BreadcrumbImpl(VkCommandBuffer cmd, const char* name)
{
	if (!name || VK_NULL_HANDLE == cmd)
		return;
	if (EGpuBreadcrumbs::NvCheckpoint == breadcrumb_mode)
	{
		//	The marker is the literal's address; ReportBreadcrumbs prints it back.
		s_bc.set_checkpoint(cmd, name);
		return;
	}
	if (!FrameLoopVK.m_frame_valid)
		return; // frame_index names the slot `cmd` belongs to only inside a frame
	const u32 slot = FrameLoopVK.frame_index;
	const u32 k = s_bc.seq[slot]++;
	const u32 idx = k % k_bc_ring;
	s_bc.names[slot][idx] = name;
	//	BOTTOM_OF_PIPE: written once every command recorded before this point has
	//	finished. Marker k+1 therefore says "everything before breadcrumb k is
	//	done" - the work recorded after breadcrumb k is where a hang lives.
	s_bc.write_marker(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_bc.buffer,
	                  VkDeviceSize(sizeof(u32)) * (slot * k_bc_ring + idx), k + 1);
}

void VK_HW::BreadcrumbResetSlotImpl(u32 slot)
{
	if (slot >= R5_FRAMES_IN_FLIGHT || !s_bc.mapped)
		return;
	//	The slot's previous submit completed (BeginFrame's timeline wait), so
	//	the GPU is no longer writing its range.
	s_bc.seq[slot] = 0;
	for (u32 i = 0; i < k_bc_ring; ++i)
	{
		s_bc.mapped[slot * k_bc_ring + i] = 0;
		s_bc.names[slot][i] = nullptr;
	}
}

void VK_HW::ReportBreadcrumbs(bool query_driver)
{
	if (EGpuBreadcrumbs::NvCheckpoint == breadcrumb_mode)
	{
		if (!query_driver || !s_bc.get_checkpoints || VK_NULL_HANDLE == queue_graphics)
		{
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK breadcrumbs: NV checkpoints are read back through the queue and only on a "
				"VK_ERROR_DEVICE_LOST path (r5_wsi_fatal); not queried from here");
			return;
		}
		u32 n = 0;
		s_bc.get_checkpoints(queue_graphics, &n, nullptr);
		VkCheckpointDataNV data[16];
		if (n > 16)
			n = 16;
		for (u32 i = 0; i < n; ++i)
		{
			data[i] = VkCheckpointDataNV{};
			data[i].sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
		}
		s_bc.get_checkpoints(queue_graphics, &n, data);
		if (0 == n)
			RendererLog(ELogCategory::Device, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK breadcrumbs: the driver returned no checkpoint data");
		for (u32 i = 0; i < n; ++i)
		{
			const char* const nm = (const char*)data[i].pCheckpointMarker;
			RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK breadcrumbs: NV checkpoint %u/%u stage 0x%X reached '%s'",
				i + 1, n, u32(data[i].stage), nm ? nm : "?");
		}
		return;
	}
	if (EGpuBreadcrumbs::AmdMarker != breadcrumb_mode || !s_bc.mapped)
		return;

	for (u32 slot = 0; slot < R5_FRAMES_IN_FLIGHT; ++slot)
	{
		const u32 recorded = s_bc.seq[slot];
		if (!recorded)
			continue;
		u32 best = 0;
		for (u32 i = 0; i < k_bc_ring; ++i)
		{
			const u32 v = s_bc.mapped[slot * k_bc_ring + i];
			if (v > best)
				best = v;
		}
		if (!best)
		{
			RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"VK breadcrumbs: slot %u recorded %u, no marker was reached - the GPU never got past "
				"the start of this slot's work", slot, recorded);
			continue;
		}
		//	Marker `best` = "everything before breadcrumb best-1 finished"; the
		//	names ring is valid for it only while that entry has not been
		//	overwritten by a wrap.
		const u32 reached = best - 1;
		const bool name_valid = (recorded - reached) <= k_bc_ring;
		const char* const reached_name = name_valid ? s_bc.names[slot][reached % k_bc_ring] : nullptr;
		const char* const next_name = (best < recorded && (recorded - best) <= k_bc_ring)
			? s_bc.names[slot][best % k_bc_ring] : nullptr;
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK breadcrumbs: slot %u recorded %u, last marker reached before '%s' (#%u); the following "
			"point recorded was '%s' - the fault is in the work recorded after the first",
			slot, recorded, reached_name ? reached_name : "n/a (ring wrapped)", reached,
			next_name ? next_name : "n/a");
	}
}

//--------------------------------------------------------------------------------------------------------------
// VK_EXT_device_fault. The fault report is read once, after VK_ERROR_DEVICE_LOST, from r5_wsi_fatal. It calls the
// driver, so the unhandled-exception crash handler never uses it.

namespace
{
	PFN_vkGetDeviceFaultInfoEXT s_get_device_fault_info = nullptr;

	//	Records the report prints per kind. The report runs inside a fatal, so
	//	its storage is fixed-size on the stack; a device that has more records
	//	than this still reports the first ones and the true counts.
	constexpr u32 k_fault_records = 64;

	const char* DeviceFaultAddressTypeName(VkDeviceFaultAddressTypeEXT t)
	{
		switch (t)
		{
		case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT: return "none";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT: return "read of an invalid address";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT: return "write to an invalid address";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT: return "execute from an invalid address";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT: return "instruction pointer (unknown validity)";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT: return "instruction pointer (invalid)";
		case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT: return "instruction pointer (faulting instruction)";
		default: return "unrecognised";
		}
	}
}

void VK_HW::InitDeviceFault()
{
	s_get_device_fault_info = nullptr;
	if (!ext_device_fault)
		return;
	s_get_device_fault_info = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(device, "vkGetDeviceFaultInfoEXT");
	if (!s_get_device_fault_info)
	{
		ext_device_fault = FALSE;
		ext_device_fault_vendor_binary = FALSE;
		RendererLog(ELogCategory::Device, ELogSeverity::Warning, ERendererLogVisibility::DedicatedOnly,
			"VK: VK_EXT_device_fault enabled but vkGetDeviceFaultInfoEXT did not resolve - fault report off");
	}
}

void VK_HW::ShutdownDeviceFault()
{
	s_get_device_fault_info = nullptr;
}

void VK_HW::ReportDeviceFault()
{
	if (!ext_device_fault || !s_get_device_fault_info || VK_NULL_HANDLE == device)
		return;

	VkDeviceFaultCountsEXT counts{VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
	VkResult res = s_get_device_fault_info(device, &counts, nullptr);
	if (VK_SUCCESS != res && VK_INCOMPLETE != res)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK device fault: vkGetDeviceFaultInfoEXT (counts) returned VkResult %d - no fault report", int(res));
		return;
	}
	const u32 reported_addresses = counts.addressInfoCount;
	const u32 reported_vendors = counts.vendorInfoCount;
	const u64 reported_binary = u64(counts.vendorBinarySize);
	counts.addressInfoCount = _min(counts.addressInfoCount, k_fault_records);
	counts.vendorInfoCount = _min(counts.vendorInfoCount, k_fault_records);
	//	The vendor binary is never fetched (pVendorBinaryData stays null), so
	//	its size is zero for this call; the reported size is only logged.
	counts.vendorBinarySize = 0;

	VkDeviceFaultAddressInfoEXT addresses[k_fault_records] = {};
	VkDeviceFaultVendorInfoEXT vendors[k_fault_records] = {};
	VkDeviceFaultInfoEXT info{VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT};
	info.pAddressInfos = counts.addressInfoCount ? addresses : nullptr;
	info.pVendorInfos = counts.vendorInfoCount ? vendors : nullptr;
	info.pVendorBinaryData = nullptr;
	res = s_get_device_fault_info(device, &counts, &info);
	if (VK_SUCCESS != res && VK_INCOMPLETE != res)
	{
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK device fault: vkGetDeviceFaultInfoEXT (records) returned VkResult %d - no fault report", int(res));
		return;
	}

	RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"VK device fault: '%.*s' (address records %u, vendor records %u, vendor binary %llu bytes "
		"- reported only, not fetched)",
		int(strnlen(info.description, VK_MAX_DESCRIPTION_SIZE)), info.description,
		reported_addresses, reported_vendors, (unsigned long long)reported_binary);
	const u32 na = _min(counts.addressInfoCount, k_fault_records);
	for (u32 i = 0; i < na; ++i)
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK device fault: address %u/%u %s (type %d) at 0x%016llX, precision 0x%llX",
			i + 1, reported_addresses, DeviceFaultAddressTypeName(addresses[i].addressType),
			int(addresses[i].addressType), (unsigned long long)addresses[i].reportedAddress,
			(unsigned long long)addresses[i].addressPrecision);
	const u32 nv = _min(counts.vendorInfoCount, k_fault_records);
	for (u32 i = 0; i < nv; ++i)
		RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK device fault: vendor record %u/%u '%.*s' code 0x%016llX data 0x%016llX",
			i + 1, reported_vendors, int(strnlen(vendors[i].description, VK_MAX_DESCRIPTION_SIZE)),
			vendors[i].description, (unsigned long long)vendors[i].vendorFaultCode,
			(unsigned long long)vendors[i].vendorFaultData);
}

//--------------------------------------------------------------------------------------------------------------
// GPU/frame state for fatal paths

void r5_log_gpu_state(LPCSTR why, bool query_driver)
{
	const LPCSTR pass = RenderScopeVK.PassName();
	const u64 submitted = FrameLoopVK.timeline_next.load(std::memory_order_relaxed);
	string64 completed_text = "n/a (host state only)";
	if (query_driver && VK_NULL_HANDLE != HWVK.device && VK_NULL_HANDLE != FrameLoopVK.timeline)
	{
		u64 completed = 0;
		const VkResult res = vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
		if (VK_SUCCESS == res)
			xr_sprintf(completed_text, sizeof(completed_text), "%llu", (unsigned long long)completed);
		else
			xr_sprintf(completed_text, sizeof(completed_text), "n/a (VkResult %d)", int(res));
	}
	RendererLog(ELogCategory::Device, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"VK gpu state (%s): active pass '%s' frame_slot %u frame_valid %d submitted_timeline %llu "
		"completed_timeline %s device_lost %u surface_lost %u",
		why ? why : "?", pass ? pass : "none", FrameLoopVK.frame_index, int(FrameLoopVK.m_frame_valid),
		(unsigned long long)submitted, completed_text,
		HWVK.device_lost.load(std::memory_order_relaxed), HWVK.surface_lost.load(std::memory_order_relaxed));
}

//--------------------------------------------------------------------------------------------------------------
// Crash handler

//	xrDebug has one crash-handler slot, and the console already uses it. This
//	handler takes the slot, writes its own record and then calls whatever held
//	it: the previous handler runs scripts and may fault, and the GPU state
//	must already be in the log by then. It runs on every fatal path, possibly
//	inside a driver call or with engine locks held by the crashing thread, so
//	it reads only host state: RenderDebug::OnCrash (bounded try-lock, no
//	allocation of its own), the atomics behind r5_log_gpu_state, and
//	host-coherent memory. No vk* call, no xrCriticalSection. The logger
//	itself is the same one the unhandled-exception filter already uses
//	(immediate mode).
static std::atomic<crashhandler*> s_previous_crash_handler{ nullptr };
static std::atomic<bool> s_in_crash_handler{ false };

static void r5_crash_handler()
{
	//	A fault inside this handler reaches the unhandled-exception filter, which
	//	calls the slot again. The flag stays set on that path.
	if (s_in_crash_handler.exchange(true))
		return;
	//	A crash before a device exists says nothing GPU-side worth a record.
	if (VK_NULL_HANDLE != HWVK.device)
	{
		RenderDebug::OnCrash(HWVK.device_lost.load(std::memory_order_relaxed),
			HWVK.surface_lost.load(std::memory_order_relaxed));
		r5_log_gpu_state("crash handler", false);
		HWVK.ReportBreadcrumbs(false);
	}
	if (crashhandler* const previous = s_previous_crash_handler.load())
		previous();
	s_in_crash_handler.store(false);
}

void r5_crash_handler_install()
{
	if (Debug.get_crashhandler() == &r5_crash_handler)
		return;
	s_previous_crash_handler.store(Debug.get_crashhandler());
	Debug.set_crashhandler(&r5_crash_handler);
}

void r5_crash_handler_remove()
{
	crashhandler* const previous = s_previous_crash_handler.exchange(nullptr);
	//	Another owner may have taken the slot since: leave it alone then. The previous owner is the console,
	//	which is destroyed before the device on shutdown; its handler is not handed back once it is gone.
	if (Debug.get_crashhandler() == &r5_crash_handler)
		Debug.set_crashhandler(Console ? previous : nullptr);
}
