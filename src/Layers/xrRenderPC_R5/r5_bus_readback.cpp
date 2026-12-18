// Shader bus readbacks on R5. Contract in r5_bus_readback.h.
//
// Mirrors dxRenderDeviceRender_bus.cpp (dev-mt) bus_readback_*: the ring, its slots, the capture order
// and the decode and reduce rules are the same; the staging resource and the map are a VMA host buffer
// and a timeline value.
//
// A slot lives: free -> recorded (the copy is in this frame's command buffer) -> in flight (the frame
// was submitted, `value` is the timeline value it signals) -> decoded and free. A frame that never
// reached the GPU frees its recorded slots at commit. A free slot that must go away while a copy may
// still name its buffer (a reshape, a reset) retires the buffer to the frame timeline instead of
// destroying it, like r5_bus_buffers does.

#include "stdafx.h"
#include "r5_bus_readback.h"
#include "r5_bus_buffers.h"
#include "r5_bus_targets.h"
#include "r5_rt_ops.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkHW.h"               // HWVK, FrameLoopVK, VMA
#include "../xrRenderVK/vkRenderTarget.h"     // RenderTargetsVK, RenderScopeVK
#include "../xrRenderVK/vkLog.h"
#include "../../xrEngine/shader_bus.h"

namespace
{
// One host copy of a lane's block and the frame, level and request it was taken for.
struct readback_slot
{
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	// persistently mapped, valid while buffer is
	const u8* mapped = nullptr;
	// holds a copy: recorded this frame or in flight
	bool busy = false;
	// recorded on the frame being built, not yet stamped by commit
	bool recorded = false;
	u32 frame = 0;
	u32 level_epoch = 0;
	u32 generation = 0;
	// the timeline value and epoch of the submit that carries the copy, set by commit
	u64 value = 0;
	u64 timeline_epoch = 0;
};

enum ring_kind : u8
{
	kind_none = 0,
	kind_image = 1,
	kind_rows = 2
};

// The copies in flight for one lane, all in the shape of the last copy.
struct readback_ring
{
	ShaderBus::lane* lane = nullptr;
	readback_slot slots[ShaderBus::readback_ring];
	u8 kind = kind_none;
	VkFormat format = VK_FORMAT_UNDEFINED;
	u32 w = 0;
	u32 h = 0;
	bool warned = false;
};

// A buffer waiting for the timeline to pass the last submit that could name it.
struct retired_buffer
{
	VkBuffer buffer;
	VmaAllocation alloc;
	u64 epoch;
	u64 value;
};

xr_vector<readback_ring> g_rings;
xr_vector<retired_buffer> g_retired;

void land(ShaderBus::lane* l, u8 state, u32 frame)
{
	ShaderBus::lane_readback& r = *l->readback;
	if (state != ShaderBus::readback_ok)
		r.landed.clear();
	r.landed_state = state;
	r.landed_frame = frame;
	r.landed_new = true;
}

void free_retired(retired_buffer& r)
{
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
		if (force || (have_timeline && (r.epoch != FrameLoopVK.timeline_epoch || r.value <= completed)))
		{
			free_retired(r);
			r = g_retired.back();
			g_retired.pop_back();
		}
		else
			++i;
	}
}

// Moves the slot's buffer to the retire list. The free waits for this frame's submit (the recording
// frame may already name the buffer), the rule r5_bus_buffers uses.
void retire(readback_slot& s)
{
	if (VK_NULL_HANDLE != s.buffer)
	{
		retired_buffer r;
		r.buffer = s.buffer;
		r.alloc = s.alloc;
		r.epoch = FrameLoopVK.timeline_epoch;
		r.value = FrameLoopVK.timeline_next + 1;
		g_retired.push_back(r);
	}
	s = readback_slot();
}

void retire_ring(readback_ring& ring)
{
	for (u32 k = 0; k < ShaderBus::readback_ring; ++k)
		retire(ring.slots[k]);
}

// the lane's ring, added on its first copy
readback_ring* ring_of(ShaderBus::lane* l)
{
	for (readback_ring& r : g_rings)
		if (r.lane == l)
			return &r;
	g_rings.push_back(readback_ring());
	g_rings.back().lane = l;
	return &g_rings.back();
}

// a slot of the ring with no copy in flight, null while every slot holds one
readback_slot* take(readback_ring& ring)
{
	for (u32 k = 0; k < ShaderBus::readback_ring; ++k)
		if (!ring.slots[k].busy)
			return &ring.slots[k];
	return nullptr;
}

void refuse(readback_ring& ring, const char* why)
{
	if (!ring.warned)
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK shader bus: lane '%s' readback refused, %s", ring.lane->id.c_str(), why);
	ring.warned = true;
	land(ring.lane, ShaderBus::readback_refused, Device.dwFrame);
}

// Texel bytes of a format the decode covers, 0 for any other.
u32 texel_bytes(VkFormat f)
{
	switch (f)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
	case VK_FORMAT_R16G16_SFLOAT:
	case VK_FORMAT_R32_SFLOAT:
		return 4;
	case VK_FORMAT_R16_SFLOAT:
		return 2;
	case VK_FORMAT_R16G16B16A16_SFLOAT:
		return 8;
	case VK_FORMAT_R32G32B32A32_SFLOAT:
		return 16;
	default:
		return 0;
	}
}

// Takes the slot's buffer if it has none: host visible, cached and persistently mapped.
bool ensure_buffer(readback_slot& s, const readback_ring& ring, VkDeviceSize bytes)
{
	if (VK_NULL_HANDLE != s.buffer)
		return true;
	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = bytes;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	VmaAllocationInfo ai{};
	if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &alloc, &ai))
		return false;
	if (!ai.pMappedData)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, buffer, alloc);
		return false;
	}
	string128 name;
	xr_sprintf(name, "bus readback %s", ring.lane->id.c_str());
	HWVK.SetObjectName(VK_OBJECT_TYPE_BUFFER, u64(uintptr_t(buffer)), name);
	s.buffer = buffer;
	s.alloc = alloc;
	s.mapped = static_cast<const u8*>(ai.pMappedData);
	return true;
}

// The host read of the copy waits for it: the copy's transfer write against the host.
void barrier_transfer_to_host(VkCommandBuffer cmd, VkBuffer buffer)
{
	VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
	b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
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

// marks the slot recorded for this frame, level and request
void sent(readback_slot& slot, const ShaderBus::lane_readback& r)
{
	slot.frame = Device.dwFrame;
	slot.level_epoch = ShaderBus::level_epoch();
	slot.generation = r.generation;
	slot.busy = true;
	slot.recorded = true;
	slot.value = 0;
	slot.timeline_epoch = 0;
}

// Shapes the ring for the next copy and returns its free slot with a buffer of `bytes`, null while
// every slot holds a copy or the buffer cannot be had.
readback_slot* prepare(readback_ring& ring, u8 kind, VkFormat format, u32 w, u32 h, VkDeviceSize bytes)
{
	if (ring.kind != kind || ring.format != format || ring.w != w || ring.h != h)
	{
		retire_ring(ring);
		ring.kind = kind;
		ring.format = format;
		ring.w = w;
		ring.h = h;
	}
	readback_slot* slot = take(ring);
	if (!slot)
		return nullptr;
	if (!ensure_buffer(*slot, ring, bytes))
	{
		if (!ring.warned)
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK shader bus: lane '%s' readback buffer of %u bytes could not be created", ring.lane->id.c_str(),
			    u32(bytes));
		ring.warned = true;
		return nullptr;
	}
	return slot;
}

// The block of a w x h image the lane reads: centred on the texel under x, y, inside the image.
void block_of(const ShaderBus::lane_readback& r, u32 width, u32 height, u32& left, u32& top, u32& w, u32& h)
{
	w = _min(u32(r.w), width);
	h = _min(u32(r.h), height);
	left = u32(clampr(int(r.x * float(width)) - int(w / 2), 0, int(width - w)));
	top = u32(clampr(int(r.y * float(height)) - int(h / 2), 0, int(height - h)));
}

// Copies the lane's block of a render target through the registry.
void copy_target(ShaderBus::lane* l, CRT* rt)
{
	const ShaderBus::lane_readback& r = *l->readback;
	readback_ring* ring = ring_of(l);
	if (!rt || !rt->pRT)
		return;
	const VkImageView view = (VkImageView)rt->pRT;
	const VkFormat format = RenderTargetsVK.FormatOf(view);
	const u32 bytes = texel_bytes(format);
	if (!bytes)
	{
		refuse(*ring, "the source is multisampled or in an unsupported format");
		return;
	}
	const VkExtent2D ext = RenderTargetsVK.ExtentOf(view);
	u32 left, top, w, h;
	block_of(r, ext.width, ext.height, left, top, w, h);

	readback_slot* slot = prepare(*ring, kind_image, format, w, h, VkDeviceSize(w) * h * bytes);
	if (!slot)
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	switch (RenderTargetsVK.CopyColorToBuffer(cmd, view, slot->buffer, left, top, w, h))
	{
	case VK_RenderTargets::BufferCopy::Recorded:
		barrier_transfer_to_host(cmd, slot->buffer);
		sent(*slot, r);
		break;
	case VK_RenderTargets::BufferCopy::Refused:
		refuse(*ring, "the source is multisampled or in an unsupported format");
		break;
	default:
		break;
	}
}

// Copies the lane's block of the frame's colour image, in COLOR_ATTACHMENT_OPTIMAL where
// r5_screenshot_mirror_update_one also finds and leaves it at the end of the frame.
void copy_backbuffer(ShaderBus::lane* l, VkImage image)
{
	const ShaderBus::lane_readback& r = *l->readback;
	readback_ring* ring = ring_of(l);
	const VkFormat format = HWVK.swapchain_format;
	const u32 bytes = texel_bytes(format);
	if (!bytes)
	{
		refuse(*ring, "the back buffer is in an unsupported format");
		return;
	}
	const VkExtent2D ext = HWVK.swapchain_extent;
	u32 left, top, w, h;
	block_of(r, ext.width, ext.height, left, top, w, h);

	readback_slot* slot = prepare(*ring, kind_image, format, w, h, VkDeviceSize(w) * h * bytes);
	if (!slot)
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);

	VkBufferImageCopy region{};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageOffset = {s32(left), s32(top), 0};
	region.imageExtent = {w, h, 1};
	vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot->buffer, 1, &region);

	// back where every later stage of End() (the grade, then the present barrier) expects it; the copy
	// only read the image
	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = 0;
	b.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &di);

	barrier_transfer_to_host(cmd, slot->buffer);
	sent(*slot, r);
}

// Copies the rows a lane reads from a buffer lane.
void copy_rows(ShaderBus::lane* l)
{
	const ShaderBus::lane_readback& r = *l->readback;
	u32 rows = 0;
	u8 kind = 0;
	if (!r5_bus_buffer_info(r.source_id, rows, kind) || r.first >= rows)
		return;
	const u32 count = _min(u32(r.count), rows - r.first);

	readback_ring* ring = ring_of(l);
	if (kind == ShaderBus::kind_uint && r.reduce != ShaderBus::reduce_none)
	{
		refuse(*ring, "a reduce of uint rows");
		return;
	}

	readback_slot* slot = prepare(*ring, kind_rows, VK_FORMAT_UNDEFINED, count, 1, VkDeviceSize(count) * 16);
	if (!slot)
		return;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (!r5_bus_buffer_copy_rows(cmd, r.source_id, r.first, count, slot->buffer))
		return;
	barrier_transfer_to_host(cmd, slot->buffer);
	sent(*slot, r);
}

// an unsigned float of five exponent bits and m mantissa bits
float small_float(u32 v, u32 m)
{
	const u32 e = v >> m;
	const u32 f = v & ((1u << m) - 1);
	if (e == 0)
		return float(f) / float(1u << (14 + m));
	const u32 bits = (e == 31 ? 255u << 23 : (e + 112) << 23) | (f << (23 - m));
	float out;
	CopyMemory(&out, &bits, sizeof(out));
	return out;
}

float half_to_float(u16 h)
{
	const u32 sign = u32(h & 0x8000u) << 16;
	int e = (h >> 10) & 31;
	u32 m = h & 1023u;
	u32 bits;
	if (e == 0)
	{
		if (m == 0)
			bits = sign;
		else
		{
			// a subnormal half is m * 2^-24, normal as a float
			e = 1;
			while (!(m & 1024u))
			{
				m <<= 1;
				--e;
			}
			m &= 1023u;
			bits = sign | (u32(e + 112) << 23) | (m << 13);
		}
	}
	else if (e == 31)
		bits = sign | 0x7F800000u | (m << 13);
	else
		bits = sign | (u32(e + 112) << 23) | (m << 13);
	float out;
	CopyMemory(&out, &bits, sizeof(out));
	return out;
}

// Decodes w texels of one row, R, G, B, A in dst. VK_FORMAT_UNDEFINED is a row of a buffer lane: four
// 32 bit values, floats or the raw bits of a uint lane, copied as they are.
void decode_row(VkFormat format, const u8* src, u32 w, Fvector4* dst)
{
	switch (format)
	{
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SRGB:
		for (u32 x = 0; x < w; ++x)
			dst[x].set(src[x * 4] / 255.f, src[x * 4 + 1] / 255.f, src[x * 4 + 2] / 255.f, src[x * 4 + 3] / 255.f);
		break;
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_SRGB:
		// stored blue first: the swapchain and the rgba-by-name targets read as R, G, B, A all the same
		for (u32 x = 0; x < w; ++x)
			dst[x].set(src[x * 4 + 2] / 255.f, src[x * 4 + 1] / 255.f, src[x * 4] / 255.f, src[x * 4 + 3] / 255.f);
		break;
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
		for (u32 x = 0; x < w; ++x)
		{
			u32 v;
			CopyMemory(&v, src + x * 4, 4);
			dst[x].set(float(v & 1023) / 1023.f, float((v >> 10) & 1023) / 1023.f, float((v >> 20) & 1023) / 1023.f,
			           float(v >> 30) / 3.f);
		}
		break;
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
		for (u32 x = 0; x < w; ++x)
		{
			u32 v;
			CopyMemory(&v, src + x * 4, 4);
			dst[x].set(small_float(v & 2047, 6), small_float((v >> 11) & 2047, 6), small_float(v >> 22, 5), 1.f);
		}
		break;
	case VK_FORMAT_R32G32B32A32_SFLOAT:
	case VK_FORMAT_UNDEFINED:
		CopyMemory(dst, src, w * 16);
		break;
	case VK_FORMAT_R32_SFLOAT:
		for (u32 x = 0; x < w; ++x)
		{
			float v;
			CopyMemory(&v, src + x * 4, 4);
			dst[x].set(v, 0.f, 0.f, 1.f);
		}
		break;
	case VK_FORMAT_R16_SFLOAT:
	case VK_FORMAT_R16G16_SFLOAT:
	{
		const u32 n = format == VK_FORMAT_R16G16_SFLOAT ? 2 : 1;
		for (u32 x = 0; x < w; ++x)
		{
			u16 v[2] = {0, 0};
			CopyMemory(v, src + x * n * 2, n * 2);
			dst[x].set(half_to_float(v[0]), n == 2 ? half_to_float(v[1]) : 0.f, 0.f, 1.f);
		}
		break;
	}
	default: // VK_FORMAT_R16G16B16A16_SFLOAT
		for (u32 x = 0; x < w; ++x)
		{
			u16 v[4];
			CopyMemory(v, src + x * 8, 8);
			dst[x].set(half_to_float(v[0]), half_to_float(v[1]), half_to_float(v[2]), half_to_float(v[3]));
		}
		break;
	}
}

// folds the block of texels to one, per channel
void reduce_block(u8 reduce, xr_vector<Fvector4>& out)
{
	Fvector4 acc = out[0];
	for (u32 t = 1; t < out.size(); ++t)
		for (u32 c = 0; c < 4; ++c)
		{
			float& a = (&acc.x)[c];
			const float v = (&out[t].x)[c];
			switch (reduce)
			{
			case ShaderBus::reduce_mean: a += v; break;
			case ShaderBus::reduce_min: a = _min(a, v); break;
			case ShaderBus::reduce_max: a = _max(a, v); break;
			}
		}
	if (reduce == ShaderBus::reduce_mean)
		acc.div(float(out.size()));
	out.resize(1);
	out[0] = acc;
}

// copies the block of every armed lane reading this source
void capture_lane(ShaderBus::lane* l, VkImage backbuffer, CRT* rt)
{
	switch (l->readback->source)
	{
	case ShaderBus::readback_backbuffer:
		if (VK_NULL_HANDLE != backbuffer)
			copy_backbuffer(l, backbuffer);
		break;
	case ShaderBus::readback_buffer:
		copy_rows(l);
		break;
	case ShaderBus::readback_target:
	case ShaderBus::readback_history:
		copy_target(l, r5_bus_target_rt(l->readback->source_id, l->readback->source == ShaderBus::readback_history));
		break;
	default:
		copy_target(l, rt);
		break;
	}
}
} // namespace

void r5_bus_readback_capture(u32 source, CRT* rt)
{
	const xr_vector<ShaderBus::lane*>& lanes = ShaderBus::readbacks();
	if (lanes.empty())
		return;
	// Same latch BeginFrame used to pick the frame's target (suppress_present in
	// r5_device_render.cpp): a suppressed frame's colour image is the scope view, and its
	// layout is not the presented swapchain's.
	if (FrameLoopVK.m_offscreen_active || Device.m_SecondViewport.IsSVPFrame() || Device.m_SecondViewport.isCamReady)
		return;

	// the engine sources, and with the back buffer the ones that read after the frame's last pass
	const bool final_pass = source == ShaderBus::readback_backbuffer;
	bool wanted = false;
	for (ShaderBus::lane* l : lanes)
	{
		const u32 s = l->readback->source;
		wanted |= s == source ||
			(final_pass && (s == ShaderBus::readback_buffer || s == ShaderBus::readback_target || s == ShaderBus::readback_history));
	}
	if (!wanted || !FrameLoopVK.m_frame_valid)
		return;

	VkImage backbuffer = VK_NULL_HANDLE;
	if (final_pass)
	{
		// the frame's clear is deferred until the first scope open on the frame view: take it now if
		// nothing has drawn, so the image holds defined contents before it is copied
		FrameLoopVK.OpenPendingFrameScope();
		backbuffer = FrameLoopVK.ActiveColorImage();
	}
	if (!r5_rt_close_scope())
		return;

	// the engine source first, as DX does, then at the end of the frame the targets, history and rows
	for (ShaderBus::lane* l : lanes)
	{
		const u32 s = l->readback->source;
		if (s == source)
			capture_lane(l, backbuffer, rt);
	}
	if (!final_pass)
		return;
	for (ShaderBus::lane* l : lanes)
	{
		const u32 s = l->readback->source;
		if (s == ShaderBus::readback_buffer || s == ShaderBus::readback_target || s == ShaderBus::readback_history)
			capture_lane(l, VK_NULL_HANDLE, nullptr);
	}
}

void r5_bus_readback_commit(BOOL submitted)
{
	for (readback_ring& ring : g_rings)
		for (u32 k = 0; k < ShaderBus::readback_ring; ++k)
		{
			readback_slot& s = ring.slots[k];
			if (!s.recorded)
				continue;
			s.recorded = false;
			if (submitted)
			{
				// timeline_next is this submit's signal value once EndFrame has run
				s.value = FrameLoopVK.timeline_next;
				s.timeline_epoch = FrameLoopVK.timeline_epoch;
			}
			else
				s.busy = false;
		}
}

void r5_bus_readback_poll()
{
	collect(false);
	if (g_rings.empty())
		return;

	// Begin() runs before this frame records anything: a slot still marked recorded belongs to a frame
	// whose End() never reached the commit, and no submit will ever carry its copy
	for (readback_ring& ring : g_rings)
		for (u32 k = 0; k < ShaderBus::readback_ring; ++k)
			if (ring.slots[k].recorded)
			{
				ring.slots[k].recorded = false;
				ring.slots[k].busy = false;
			}

	u64 completed = 0;
	bool queried = VK_NULL_HANDLE != FrameLoopVK.timeline &&
		VK_SUCCESS == vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);

	for (u32 i = 0; i < g_rings.size();)
	{
		readback_ring& ring = g_rings[i];
		ShaderBus::lane_readback& r = *ring.lane->readback;
		if (r.source == ShaderBus::readback_off)
		{
			r.landed_inflight = 0;
			retire_ring(ring);
			g_rings.erase(g_rings.begin() + i);
			continue;
		}
		++i;

		for (;;)
		{
			readback_slot* slot = nullptr;
			for (u32 k = 0; k < ShaderBus::readback_ring; ++k)
				if (ring.slots[k].busy && !ring.slots[k].recorded && (!slot || ring.slots[k].frame < slot->frame))
					slot = &ring.slots[k];
			if (!slot)
				break;

			if (slot->level_epoch != ShaderBus::level_epoch() || slot->generation != r.generation ||
			    slot->timeline_epoch != FrameLoopVK.timeline_epoch)
			{
				slot->busy = false;
				continue;
			}
			// a timeline that cannot be read (device lost): the copy it was to fence is lost, and a lost
			// copy keeps the last result
			if (!queried)
			{
				slot->busy = false;
				land(ring.lane, ShaderBus::readback_lost, slot->frame);
				continue;
			}
			if (slot->value > completed)
				break;

			vmaInvalidateAllocation(HWVK.vma_allocator, slot->alloc, 0, VK_WHOLE_SIZE);
			xr_vector<Fvector4>& out = r.landed;
			out.resize(ring.w * ring.h);
			for (u32 y = 0; y < ring.h; ++y)
			{
				const u32 row_bytes = ring.kind == kind_rows ? 16 : texel_bytes(ring.format);
				decode_row(ring.format, slot->mapped + size_t(y) * ring.w * row_bytes, ring.w, &out[y * ring.w]);
			}
			slot->busy = false;
			if (r.reduce != ShaderBus::reduce_none)
				reduce_block(r.reduce, out);
			land(ring.lane, ShaderBus::readback_ok, slot->frame);
		}

		u8 busy = 0;
		for (u32 k = 0; k < ShaderBus::readback_ring; ++k)
			busy += ring.slots[k].busy ? 1 : 0;
		r.landed_inflight = busy;
	}
}

void r5_bus_readback_release()
{
	for (readback_ring& ring : g_rings)
	{
		retire_ring(ring);
		land(ring.lane, ShaderBus::readback_none, 0);
		ring.lane->readback->landed_inflight = 0;
	}
	g_rings.clear();
	collect(false);
}

void r5_bus_readback_destroy()
{
	r5_bus_readback_release();
	collect(true);
	g_retired.clear();
}
