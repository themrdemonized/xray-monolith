// Shader bus texture lanes on R5. Contract in r5_bus_textures.h.
//
// Mirrors dxRenderDeviceRender.cpp's bus_textures_update (dev-mt), adapted to
// R5's texture ownership: a CTexture surface is a refcounted VkImage for file
// textures (TexturesVK) and a borrowed, unrefcounted handle for render targets
// (RenderTargetsVK; AddRef/Release on it are no-ops). surface_set() takes the
// alias's own reference on a file texture's image, so an alias keeps an image
// alive until it is re-pointed, which is why the per-frame pass re-points it.

#include "stdafx.h"
#include "r5_bus_textures.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkSH_Texture.h"       // MarkUsedThisFrame, r5_texture_admit_reload_if_due
#include "../../xrEngine/shader_bus.h"

// The $user$ name of a bus lane's texture or target, or of its float or uint buffer
// view. Shared with CBlender_Compile::SetMapping, which names the alias it binds.
void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows)
{
	xr_sprintf(out, size, !buffer ? "$user$bus_%s" : uint_rows ? "$user$busbufu_%s" : "$user$busbuf_%s", id);
}

namespace
{
// A lane's `$user$bus_<id>` alias and the texture it shows. `applied` is the
// surface the alias currently holds and `target_view_token` the target's
// vk_view_token() when it was applied, so the per-frame pass touches the alias
// (a seqlock view-cache invalidation and a descriptor rebuild) only on change.
// The token matters because a render target that is destroyed and recreated can
// get the same VkImage handle value back: the handle compares equal, but the
// recreate went through the target's surface_set(), which moved its token, and
// the alias's cached VkImageView is for the destroyed image.
struct bus_texture_slot
{
	ref_texture alias;
	ref_texture target;
	ID3DBaseTexture* applied = nullptr;
	u32 target_view_token = 0;
};

xr_vector<bus_texture_slot> g_bus_texture_slots;
u32 g_bus_texture_serial = 0;
} // namespace

void r5_bus_textures_release()
{
	for (bus_texture_slot& slot : g_bus_texture_slots)
	{
		slot.alias->surface_set(nullptr);
		slot.applied = nullptr;
	}
}

void r5_bus_textures_destroy()
{
	r5_bus_textures_release();
	g_bus_texture_slots.clear();
	g_bus_texture_serial = 0;
}

void r5_bus_textures_update()
{
	const u32 serial = ShaderBus::texture_serial();
	if (serial != g_bus_texture_serial)
	{
		g_bus_texture_serial = serial;

		// The old slots keep their targets loaded until the new slots hold them.
		xr_vector<bus_texture_slot> old_slots;
		old_slots.swap(g_bus_texture_slots);

		shared_str id, name;
		for (u32 i = 0; ShaderBus::texture_get(i, id, name); ++i)
		{
			if (!name.size())
				continue;

			bus_texture_slot slot;
			// create() registers a new file texture and admits its load; an existing
			// texture is returned as is, an evicted one is handled by the per-frame pass.
			slot.target.create(name.c_str());
			if (!slot.target._get())
				continue;

			string256 alias;
			bus_alias(alias, sizeof(alias), id.c_str(), false, false);
			slot.alias.create(alias);
			if (!slot.alias._get())
				continue;
			g_bus_texture_slots.push_back(slot);
		}

		// An alias a new slot shares is re-applied below (its `applied` starts null).
		for (bus_texture_slot& slot : old_slots)
			slot.alias->surface_set(nullptr);
	}

	for (bus_texture_slot& slot : g_bus_texture_slots)
	{
		CTexture* const target = slot.target._get();
		// Nothing binds the target itself (the alias does), so its use is stamped
		// here to keep residency and EvictStalledTextures off it.
		MarkUsedThisFrame(target);

		// A texture residency or the stalled-texture sweep already dropped has no
		// bind to reload it; queue the reload here. $user$ targets have no file.
		if (!target->flags.bUser && !target->flags.bLoaded && !target->flags.bLoading)
			r5_texture_admit_reload_if_due(target);

		// The bind accessor, not surface_get(): it takes no reference and never
		// decodes on this thread (an evicted payload is re-read asynchronously).
		// The borrow is safe because this runs on the render thread right after
		// r5_vk_residency_tick, where residency publishes replacement surfaces, and
		// surface_set takes the alias's own reference before anything can release it.
		// The token is read first: a surface write landing after it leaves the
		// stored token stale, so the next frame re-applies rather than missing it.
		const u32 token = target->vk_view_token();
		ID3DBaseTexture* const surface = target->surface_get_for_bind();
		if (surface != slot.applied || token != slot.target_view_token)
		{
			slot.alias->surface_set(surface);
			slot.applied = surface;
			slot.target_view_token = token;
		}
	}
}
