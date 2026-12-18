// Shader bus buffer lanes on R5. Contract in r5_bus_buffers.h.
//
// Mirrors dxRenderDeviceRender_bus.cpp (dev-mt) bus_buffers_update / bus_buffer_uav / bus_buffer_args,
// adapted to Vulkan:
//  - a lane's GPU copy is a VMA VkBuffer with texel views instead of a D3D buffer with an SRV and UAVs;
//  - there is no ClearUnorderedAccessView, a new buffer is zeroed with vkCmdFillBuffer, and the CPU rows
//    upload with vkCmdUpdateBuffer, both transfers recorded with no rendering scope open;
//  - a free retires against the frame timeline (the frames in flight still name the buffer), like the
//    render targets do;
//  - a shader reaches a buffer through the resolver registered with vk_set_texel_buffer_resolver, which
//    the descriptor binders call, so no CTexture holds a view.

#include "stdafx.h"
#include "r5_bus_buffers.h"
#include "r5_rt_ops.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkHW.h"               // HWVK, FrameLoopVK, VMA
#include "../xrRenderVK/vkDraw.h"             // VK_TexelBufferBinding, vk_set_texel_buffer_resolver
#include "../xrRenderVK/vkConstantTable.h"    // R5_VK_ELEM_*
#include "../xrRenderVK/vkLog.h"
#include "../../xrEngine/shader_bus.h"

void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows);

namespace
{
// STORAGE_TEXEL_BUFFER is added only for a lane a compute pass writes (buffer_gpu): the bit makes every
// view of the buffer need the storage texel feature of its format (VUID-VkBufferViewCreateInfo-buffer-00934),
// which r5_bus_buffers_gpu_supported checks and r5_bus_buffers_supported does not.
constexpr VkBufferUsageFlags k_buffer_usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
	VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
constexpr u32 k_row_bytes = 16;
// vkCmdUpdateBuffer takes at most 65536 bytes a call
constexpr u32 k_update_chunk = 65536;

// A buffer lane's GPU copy, its alias textures and the spec it was built for.
struct bus_buffer_slot
{
	ShaderBus::lane* lane = nullptr;
	// $user$busbuf_<id> or $user$busbufu_<id>, kept so the blender-bound CTexture and the lookup agree
	ref_texture alias;
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	// four wide, float or uint by kind
	VkBufferView view = VK_NULL_HANDLE;
	// R32_UINT, four elements a row, a uint lane only
	VkBufferView view_scalar = VK_NULL_HANDLE;
	// the spec the last build attempt used, so a refused spec is not retried every frame
	bool spec_valid = false;
	u32 spec_rows = 0;
	u8 spec_kind = 0;
	bool spec_gpu = false;
	bool spec_args = false;
	// of the live buffer
	bool gpu = false;
	bool args = false;
	u32 rows = 0;
	u8 kind = 0;
	// the lane's `changes` the CPU rows were last uploaded at
	u32 uploaded = 0;
	u32 creates = 0;
	// moves on every successful create, fingerprints the descriptor cache
	u64 token = 0;
	// created and not yet zeroed on the GPU: not bound until the fill is recorded
	bool needs_fill = false;
};

// What a free waits for: a buffer and its views, and the frame timeline value of the submit that
// last could name them.
struct retired_buffer
{
	VkBuffer buffer;
	VmaAllocation alloc;
	VkBufferView view;
	VkBufferView view_scalar;
	u64 epoch;
	u64 value;
};

xr_vector<bus_buffer_slot> g_slots;
xr_vector<retired_buffer> g_retired;
u64 g_next_token = 0;
bool g_resolver_registered = false;

VkPipelineStageFlags2 consumer_stages()
{
	return HWVK.UploadConsumerStages() | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
}

void buffer_barrier(VkCommandBuffer cmd, VkBuffer buffer, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
	VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.buffer = buffer;
	b.offset = 0;
	b.size = VK_WHOLE_SIZE;
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.bufferMemoryBarrierCount = 1;
	di.pBufferMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);
}

// Every earlier reader and writer of the buffer against a transfer write into it: the draws and
// dispatches of this and the frames in flight, an indirect args read, an earlier copy.
void barrier_consumers_to_transfer(VkCommandBuffer cmd, VkBuffer buffer)
{
	buffer_barrier(cmd, buffer, consumer_stages(),
	               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
	                   VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
	               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
}

void barrier_transfer_to_transfer(VkCommandBuffer cmd, VkBuffer buffer)
{
	buffer_barrier(cmd, buffer, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
}

// The transfer writes against every consumer: shader reads and writes of every stage the device has,
// a readback copy, and the indirect args read of a dispatch.
void barrier_transfer_to_consumers(VkCommandBuffer cmd, VkBuffer buffer)
{
	buffer_barrier(cmd, buffer, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, consumer_stages(),
	               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
	                   VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}

void free_retired(retired_buffer& r)
{
	if (VK_NULL_HANDLE != r.view_scalar)
		vkDestroyBufferView(HWVK.device, r.view_scalar, nullptr);
	if (VK_NULL_HANDLE != r.view)
		vkDestroyBufferView(HWVK.device, r.view, nullptr);
	if (VK_NULL_HANDLE != r.buffer)
		vmaDestroyBuffer(HWVK.vma_allocator, r.buffer, r.alloc);
}

// Frees what the frame timeline has passed. force frees everything, only legal with the device idle.
// An entry of an earlier timeline epoch is free: the frame loop is only rebuilt with the device idle.
void collect(bool force)
{
	if (g_retired.empty())
		return;
	u64 completed = 0;
	const bool have_timeline = VK_NULL_HANDLE != FrameLoopVK.timeline;
	if (!force && have_timeline)
		vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
	for (u32 i = 0; i < g_retired.size();)
	{
		retired_buffer& r = g_retired[i];
		const bool free_now = force || (have_timeline && (r.epoch != FrameLoopVK.timeline_epoch || r.value <= completed));
		if (free_now)
		{
			free_retired(r);
			r = g_retired.back();
			g_retired.pop_back();
		}
		else
			++i;
	}
}

// Moves the slot's buffer and views to the retire list. The free waits for this frame's submit (the
// recording frame may already name the buffer), the same rule DestroyStaticBuffer uses.
void retire(bus_buffer_slot& s)
{
	if (VK_NULL_HANDLE != s.buffer || VK_NULL_HANDLE != s.view || VK_NULL_HANDLE != s.view_scalar)
	{
		retired_buffer r;
		r.buffer = s.buffer;
		r.alloc = s.alloc;
		r.view = s.view;
		r.view_scalar = s.view_scalar;
		r.epoch = FrameLoopVK.timeline_epoch;
		r.value = FrameLoopVK.timeline_next + 1;
		g_retired.push_back(r);
	}
	s.buffer = VK_NULL_HANDLE;
	s.alloc = VK_NULL_HANDLE;
	s.view = VK_NULL_HANDLE;
	s.view_scalar = VK_NULL_HANDLE;
	s.rows = 0;
	s.needs_fill = false;
}

void log_refusal(const ShaderBus::lane* l, const char* why)
{
	RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
	    "VK shader bus: lane '%s' buffer of %u rows could not be created, %s", l->id.c_str(), l->buffer_bound, why);
}

// Creates the lane's buffer and views for the slot's current spec. False leaves the slot unbuilt.
bool create_buffer(bus_buffer_slot& s, const ShaderBus::lane* l)
{
	if (!r5_bus_buffers_supported())
	{
		log_refusal(l, "the device lacks texel buffer support");
		return false;
	}
	if (l->buffer_gpu && !r5_bus_buffers_gpu_supported())
	{
		log_refusal(l, "the device lacks storage texel buffer support for compute passes");
		return false;
	}
	const bool uint_rows = l->buffer_kind == ShaderBus::kind_uint;
	const u32 rows = l->buffer_bound;
	const u32 limit = HWVK.physical_device_props.limits.maxTexelBufferElements;
	if (rows > limit)
	{
		log_refusal(l, "more rows than maxTexelBufferElements");
		return false;
	}

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = VkDeviceSize(rows) * k_row_bytes;
	bci.usage = k_buffer_usage | (l->buffer_gpu ? VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT : 0) |
	            (l->buffer_args ? VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT : 0);
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &alloc, nullptr))
	{
		log_refusal(l, "the allocation failed");
		return false;
	}

	VkBufferViewCreateInfo vci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
	vci.buffer = buffer;
	vci.format = uint_rows ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32G32B32A32_SFLOAT;
	vci.offset = 0;
	vci.range = VK_WHOLE_SIZE;
	VkBufferView view = VK_NULL_HANDLE;
	VkBufferView view_scalar = VK_NULL_HANDLE;
	const char* view_failure = "a texel buffer view could not be created";
	bool ok = VK_SUCCESS == vkCreateBufferView(HWVK.device, &vci, nullptr, &view);
	if (ok && uint_rows && l->buffer_gpu)
	{
		// the one-uint-an-element view of RWBuffer<uint>, four elements a row: only a compute pass
		// writes through it, so only a gpu lane has it
		if (u64(rows) * 4 > limit)
		{
			view_failure = "four elements a row exceed maxTexelBufferElements";
			ok = false;
		}
		else
		{
			vci.format = VK_FORMAT_R32_UINT;
			ok = VK_SUCCESS == vkCreateBufferView(HWVK.device, &vci, nullptr, &view_scalar);
		}
	}
	if (!ok)
	{
		if (VK_NULL_HANDLE != view_scalar)
			vkDestroyBufferView(HWVK.device, view_scalar, nullptr);
		if (VK_NULL_HANDLE != view)
			vkDestroyBufferView(HWVK.device, view, nullptr);
		vmaDestroyBuffer(HWVK.vma_allocator, buffer, alloc);
		log_refusal(l, view_failure);
		return false;
	}

	string128 name;
	xr_sprintf(name, "bus buffer %s", l->id.c_str());
	HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(buffer)), name);

	s.buffer = buffer;
	s.alloc = alloc;
	s.view = view;
	s.view_scalar = view_scalar;
	s.rows = rows;
	s.kind = l->buffer_kind;
	s.gpu = l->buffer_gpu;
	s.args = l->buffer_args;
	s.needs_fill = true;
	// forces the first CPU upload of a lane no compute pass writes
	s.uploaded = l->changes - 1;
	s.token = ++g_next_token;
	++s.creates;
	return true;
}

const bus_buffer_slot* find_slot(const shared_str& id)
{
	for (const bus_buffer_slot& s : g_slots)
		if (s.lane->id.equal(id))
			return &s;
	return nullptr;
}

// A slot the shaders can bind: built, zeroed on the GPU.
bool slot_ready(const bus_buffer_slot* s)
{
	return s && VK_NULL_HANDLE != s->buffer && s->rows && !s->needs_fill;
}

// The resolver the descriptor binders call, see vkDraw.h.
bool bus_buffer_resolve(LPCSTR alias_name, LPCSTR hlsl_name, VkDescriptorType type, u32 elem, u32 components,
                        VK_TexelBufferBinding& out)
{
	LPCSTR id = nullptr;
	if (alias_name)
	{
		// the names bus_alias builds, the busbufu_ one first, the other is its prefix
		if (0 == strncmp(alias_name, "$user$busbufu_", 14))
			id = alias_name + 14;
		else if (0 == strncmp(alias_name, "$user$busbuf_", 13))
			id = alias_name + 13;
	}
	if (!id && hlsl_name && 0 == strncmp(hlsl_name, "bus_", 4))
		id = hlsl_name + 4;
	if (!id || !*id)
		return false;

	const bus_buffer_slot* s = nullptr;
	for (const bus_buffer_slot& c : g_slots)
		if (0 == xr_strcmp(c.lane->id.c_str(), id))
		{
			s = &c;
			break;
		}
	if (!slot_ready(s))
		return false;

	// the declaration's element class must match the lane's kind: Buffer<float4> reads a float
	// lane, Buffer<uint4> a uint lane, nothing reads an int lane
	const bool uint_lane = s->kind == ShaderBus::kind_uint;
	if (elem != (uint_lane ? u32(R5_VK_ELEM_UINT) : u32(R5_VK_ELEM_FLOAT)))
		return false;

	// a lane no compute pass writes has no storage texel usage, so no storage view
	if (VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == type && !s->gpu)
		return false;

	VkBufferView view = s->view;
	if (VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == type && 1 == components)
	{
		// RWBuffer<uint>: one uint an element, only the uint lane has the view
		view = uint_lane ? s->view_scalar : VK_NULL_HANDLE;
	}
	else if (VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER != type && VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER != type)
		return false;
	if (VK_NULL_HANDLE == view)
		return false;

	out.view = view;
	out.buffer = s->buffer;
	out.token = s->token;
	return true;
}
} // namespace

bool r5_bus_buffers_supported()
{
	return HWVK.has_bus_texel_srv != FALSE;
}

bool r5_bus_buffers_gpu_supported()
{
	return HWVK.has_bus_texel_srv && HWVK.has_bus_texel_uav && HWVK.has_bus_texel_atomic;
}

void r5_bus_buffers_update()
{
	collect(false);
	if (!g_resolver_registered)
	{
		vk_set_texel_buffer_resolver(&bus_buffer_resolve);
		g_resolver_registered = true;
	}

	const xr_vector<ShaderBus::lane*>& lanes = ShaderBus::buffers();
	if (lanes.empty())
		return;

	// the scope closes once, and only when a fill or an upload needs the command buffer
	bool scope_tried = false;
	VkCommandBuffer cmd = VK_NULL_HANDLE;

	for (ShaderBus::lane* l : lanes)
	{
		bus_buffer_slot* slot = nullptr;
		for (bus_buffer_slot& s : g_slots)
			if (s.lane == l)
			{
				slot = &s;
				break;
			}
		if (!slot)
		{
			g_slots.push_back(bus_buffer_slot());
			slot = &g_slots.back();
			slot->lane = l;
		}

		const bool same_spec = slot->spec_valid && slot->spec_rows == l->buffer_bound && slot->spec_kind == l->buffer_kind &&
			slot->spec_gpu == l->buffer_gpu && slot->spec_args == l->buffer_args;
		if (!same_spec)
		{
			retire(*slot);
			slot->spec_valid = true;
			slot->spec_rows = l->buffer_bound;
			slot->spec_kind = l->buffer_kind;
			slot->spec_gpu = l->buffer_gpu;
			slot->spec_args = l->buffer_args;

			// the alias name follows the kind, the old alias is dropped with the assignment
			string_path alias;
			bus_alias(alias, sizeof(alias), l->id.c_str(), true, l->buffer_kind == ShaderBus::kind_uint);
			slot->alias.create(alias);

			if (l->buffer_bound)
				create_buffer(*slot, l);
		}

		if (!slot->buffer)
			continue;

		// rows of the lane a compute pass does not write go up whenever it changed, the rest of the
		// buffer holds zero bits
		const u32 upload_rows = (!slot->gpu && slot->uploaded != l->changes && !l->rows_bound.empty())
			? std::min(u32(l->rows_bound.size()), u32(l->buffer_bound))
			: 0;
		if (!slot->needs_fill && !upload_rows)
			continue;

		if (!scope_tried)
		{
			scope_tried = true;
			if (r5_rt_close_scope())
				cmd = FrameLoopVK.current().cmd;
		}
		// no frame is being recorded: the buffer stays unbound and the work waits for the next frame
		if (VK_NULL_HANDLE == cmd)
			continue;

		// a buffer that exists already may be read by frames in flight
		if (!slot->needs_fill)
			barrier_consumers_to_transfer(cmd, slot->buffer);

		bool filled = false;
		if (slot->needs_fill && upload_rows < slot->rows)
		{
			vkCmdFillBuffer(cmd, slot->buffer, 0, VK_WHOLE_SIZE, 0);
			filled = true;
		}
		if (filled && upload_rows)
			barrier_transfer_to_transfer(cmd, slot->buffer);
		if (upload_rows)
		{
			const u8* src = reinterpret_cast<const u8*>(&l->rows_bound[0]);
			const u64 total = u64(upload_rows) * k_row_bytes;
			for (u64 at = 0; at < total; at += k_update_chunk)
			{
				const u64 size = std::min<u64>(total - at, k_update_chunk);
				vkCmdUpdateBuffer(cmd, slot->buffer, at, size, src + at);
			}
			slot->uploaded = l->changes;
		}
		slot->needs_fill = false;
		barrier_transfer_to_consumers(cmd, slot->buffer);
	}
}

void r5_bus_buffers_release()
{
	for (bus_buffer_slot& s : g_slots)
	{
		retire(s);
		s.spec_valid = false;
	}
	collect(false);
}

void r5_bus_buffers_destroy()
{
	r5_bus_buffers_release();
	collect(true);
	g_retired.clear();
	g_slots.clear();
	if (g_resolver_registered)
	{
		vk_set_texel_buffer_resolver(nullptr);
		g_resolver_registered = false;
	}
}

bool r5_bus_buffer_uav(const shared_str& id, bool scalar, u32& rows)
{
	const bus_buffer_slot* s = find_slot(id);
	if (!slot_ready(s) || !s->gpu || (scalar ? VK_NULL_HANDLE == s->view_scalar : VK_NULL_HANDLE == s->view))
		return false;
	rows = s->rows;
	return true;
}

VkBuffer r5_bus_buffer_args(const shared_str& id, const shared_str& owner, u32 row)
{
	const bus_buffer_slot* s = find_slot(id);
	if (!slot_ready(s))
		return VK_NULL_HANDLE;
	return s->args && row < s->rows && s->kind == ShaderBus::kind_uint && s->lane->owner.equal(owner) ? s->buffer
	                                                                                                  : VK_NULL_HANDLE;
}

u32 r5_bus_buffer_creates(const shared_str& id)
{
	const bus_buffer_slot* s = find_slot(id);
	return s ? s->creates : 0;
}

bool r5_bus_buffer_info(const shared_str& id, u32& rows, u8& kind)
{
	const bus_buffer_slot* s = find_slot(id);
	if (!slot_ready(s))
		return false;
	rows = s->rows;
	kind = s->kind;
	return true;
}

bool r5_bus_buffer_copy_rows(VkCommandBuffer cmd, const shared_str& id, u32 first, u32 count, VkBuffer dst)
{
	const bus_buffer_slot* s = find_slot(id);
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == dst || !slot_ready(s) || !count || first >= s->rows ||
	    count > s->rows - first)
		return false;

	// every earlier write of the buffer (compute passes of this and the frames in flight, a fill or an
	// upload) against the transfer read
	buffer_barrier(cmd, s->buffer, consumer_stages() | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
	               VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
	               VK_ACCESS_2_TRANSFER_READ_BIT);

	VkBufferCopy region{};
	region.srcOffset = VkDeviceSize(first) * k_row_bytes;
	region.dstOffset = 0;
	region.size = VkDeviceSize(count) * k_row_bytes;
	vkCmdCopyBuffer(cmd, s->buffer, dst, 1, &region);

	// the read finishes before any later write or read of the buffer starts; no data moves, so the
	// source access is the transfer read alone
	buffer_barrier(cmd, s->buffer, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, consumer_stages(),
	               VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
	                   VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
	return true;
}
