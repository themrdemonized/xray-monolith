// Shader bus render targets on R5. Contract in r5_bus_targets.h.
//
// Mirrors dxRenderDeviceRender_bus.cpp (R4) target half, adapted to R5's target model:
//  - clear and history copy are transfers (VK_RenderTargets::ClearColor / CopyColor) recorded
//    with no rendering scope open, so each closes the open scope first (r5_rt_close_scope);
//  - a mip chain is rebuilt with VK_RenderTargets::GenerateMips, which needs the chain to be
//    dirty, i.e. a write to level 0 since the last generation (the registry tracks that);
//  - the CRT's own texture is the `$user$bus_<id>` alias, so nothing else points a shader at it.
// The `rgba8` target uses D3DFMT_A8B8G8R8 (R8G8B8A8): R5 maps D3DFMT_A8R8G8B8 to B8G8R8A8,
// and RGBA is the layout a later storage-image bind can rely on.

#include "stdafx.h"
#include "r5_bus_targets.h"
#include "r5_bus_buffers.h"
#include "r5_rt_ops.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"      // RenderTargetsVK, RenderScopeVK, FrameLoopVK
#include "../xrRenderVK/vkLog.h"
#include "../../xrEngine/shader_bus.h"

void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows);

namespace
{
// A script render target and its history copy.
struct bus_target_slot
{
	ShaderBus::target_spec spec;
	ref_rt cur;
	ref_rt prev;
	// created with storage usage because a compute pass of the owner writes it
	bool uav = false;
	u32 clears = 0;
	u32 copied_frame = u32(-1);
};

xr_vector<bus_target_slot> g_slots;
u32 g_serial = u32(-1);
u32 g_epoch = u32(-1);
u32 g_clear_serial = 0;

// The target formats in the order of ShaderBus::target_format_name and their texel bytes:
// rgba8 rgb10a2 r11g11b10f rg16f r16f r32f rgba16f rgba32f.
const struct
{
	D3DFORMAT format;
	u32 bytes;
} g_formats[ShaderBus::target_format_count] = {
	{D3DFMT_A8B8G8R8, 4},
	{D3DFMT_A2R10G10B10, 4},
	{D3DFMT_V16U16, 4},
	{D3DFMT_G16R16F, 4},
	{D3DFMT_R16F, 2},
	{D3DFMT_R32F, 4},
	{D3DFMT_A16B16G16R16F, 8},
	{D3DFMT_A32B32G32R32F, 16},
};

bus_target_slot* find_slot(const shared_str& id)
{
	for (bus_target_slot& s : g_slots)
		if (s.spec.id == id)
			return &s;
	return nullptr;
}

// Fills the target and its history with the clear value and moves its clear count. Every level
// takes the value, so a chain needs no generation before the first write.
void clear_slot(bus_target_slot& s)
{
	if (r5_rt_close_scope())
	{
		VkCommandBuffer cmd = FrameLoopVK.current().cmd;
		const float* rgba = &s.spec.clear.x;
		bool ok = s.cur && s.cur->pRT && RenderTargetsVK.ClearColor(cmd, (VkImageView)s.cur->pRT, rgba);
		if (s.prev && s.prev->pRT)
			ok = RenderTargetsVK.ClearColor(cmd, (VkImageView)s.prev->pRT, rgba) && ok;
		if (!ok)
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK shader bus: target '%s' could not be cleared, it holds undefined contents until its first write",
			    s.spec.id.c_str());
	}
	s.clears = ++g_clear_serial;
}
} // namespace

void r5_bus_targets_release()
{
	g_slots.clear();
	g_serial = u32(-1);
	g_epoch = u32(-1);
}

void r5_bus_targets_update()
{
	const u32 serial = ShaderBus::targets_serial();
	const u32 epoch = ShaderBus::level_epoch();
	if (serial == g_serial && epoch == g_epoch)
		return;

	const bool level_changed = epoch != g_epoch;
	g_serial = serial;
	g_epoch = epoch;

	xr_vector<ShaderBus::target_spec> specs;
	xr_vector<ShaderBus::pass_spec> passes;
	ShaderBus::targets_copy(specs, passes);

	// Slots left in the old list when it goes out of scope are destroyed.
	xr_vector<bus_target_slot> old_slots;
	old_slots.swap(g_slots);

	for (const ShaderBus::target_spec& t : specs)
	{
		ShaderBus::gpu_status status = {};
		if (t.released)
		{
			status.state = ShaderBus::gpu_released;
			ShaderBus::set_gpu_status(t.id, status);
			continue;
		}

		u32 w = t.width, h = t.height;
		ShaderBus::target_extent(t.size, w, h);

		bus_target_slot* old = nullptr;
		for (bus_target_slot& o : old_slots)
			if (!old && o.spec.id == t.id)
				old = &o;

		// A compute writer of the same owner needs the target as a UAV, a disabled one still counts
		// (dxRenderDeviceRender_bus.cpp). A change of the answer recreates the target: the usage
		// flag is fixed at image creation.
		bool uav = false;
		for (const ShaderBus::pass_spec& p : passes)
			if (!p.released && p.cs.size() && p.owner == t.owner)
				for (u32 o = 0; o < p.output_count; ++o)
					uav = uav || p.outputs[o] == t.id;

		if (old && old->spec.generation == t.generation && old->cur && old->cur->dwWidth == w &&
		    old->cur->dwHeight == h && old->uav == uav)
		{
			g_slots.push_back(*old);
			g_slots.back().spec = t;
			if (level_changed)
				clear_slot(g_slots.back());
		}
		else
		{
			// The old surfaces go first so the names are free for the new size.
			if (old)
			{
				old->cur.destroy();
				old->prev.destroy();
			}

			bus_target_slot s;
			s.spec = t;
			s.uav = uav;
			const D3DFORMAT format = g_formats[t.format].format;
			string_path name;
			bus_alias(name, sizeof(name), t.id.c_str(), false, false);
			// An unsupported storage format fails here (RenderTargetsVK.Create), which reaches
			// the failed branch below instead of an image no storage descriptor may name.
			s.cur.create(name, w, h, format, 1, uav, t.mips);
			if (t.history)
			{
				xr_strcat(name, ShaderBus::history_suffix);
				s.prev.create(name, w, h, format, 1, false, t.mips);
			}
			if (!s.cur || !s.cur->pRT || (t.history && (!s.prev || !s.prev->pRT)))
			{
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK shader bus: target '%s' could not be created (%ux%u, format %s)", t.id.c_str(), w, h,
				    ShaderBus::target_format_name(t.format));
				status.state = ShaderBus::gpu_failed;
				status.reason = uav ? "the renderer could not create the target for a compute pass, its format has no storage-image support"
				                    : "the renderer could not create the target";
				ShaderBus::set_gpu_status(t.id, status);
				continue;
			}
			// A bus compute pass samples any target as an input (and the history copy of its own), so the
			// shader-read barrier must reach the compute stage too.
			RenderTargetsVK.AddReadStages((VkImageView)s.cur->pRT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
			if (t.history)
				RenderTargetsVK.AddReadStages((VkImageView)s.prev->pRT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
			clear_slot(s);
			g_slots.push_back(s);
		}

		status.state = ShaderBus::gpu_ready;
		status.width = w;
		status.height = h;
		status.bytes = ShaderBus::target_texels(w, h, t.mips) * g_formats[t.format].bytes * (t.history ? 2 : 1);
		ShaderBus::set_gpu_status(t.id, status);
	}
}

CRT* r5_bus_target_rt(const shared_str& id, bool prev)
{
	bus_target_slot* s = find_slot(id);
	return s ? (prev ? s->prev._get() : s->cur._get()) : nullptr;
}

void r5_bus_target_rotate(const shared_str& id)
{
	bus_target_slot* s = find_slot(id);
	if (!s || !s->cur || !s->prev || !s->cur->pRT || !s->prev->pRT)
		return;
	if (s->copied_frame == Device.dwFrame || Device.m_SecondViewport.IsSVPFrame())
		return;
	if (!r5_rt_close_scope())
		return;

	if (RenderTargetsVK.CopyColor(FrameLoopVK.current().cmd, (VkImageView)s->cur->pRT, (VkImageView)s->prev->pRT))
	{
		s->copied_frame = Device.dwFrame;
		// The copy writes level 0 only; a chain on the history follows from it.
		if (s->spec.mips)
			r5_rt_mips(s->prev._get());
	}
}

u32 r5_bus_target_clears(const shared_str& id)
{
	const bus_target_slot* s = find_slot(id);
	// a buffer lane id has no target slot, its create count restarts a pass' counters the same way
	return s ? s->clears : r5_bus_buffer_creates(id);
}
