//	r5_latency.cpp - r5_latency.h: the engine's latency hooks, forwarded to the Streamline calls in vkStreamline.h.

#include "stdafx.h"
#include "r5_latency.h"
#include "../xrRender/xrRender_console.h"
#include "../xrRenderVK/vkStreamline.h"

namespace
{
LPCSTR reflex_mode_name(VK_ReflexMode mode)
{
	switch (mode)
	{
	case VK_ReflexMode::On: return "ON";
	case VK_ReflexMode::Boost: return "ON+BOOST";
	default: return "OFF";
	}
}

//	CCC_NvReflex::apply and SLWrapper::SL_Reflex_Init, which both set the mode the console variable holds.
//	The ssfx_reflex token ids are VK_ReflexMode's values.
void apply_reflex_mode(u32 token)
{
	const VK_ReflexMode mode = VK_ReflexMode(token);
	if (!vk_reflex_set_mode(mode))
	{
		Msg("! NV Streamline : Unable to set the Reflex option.");
		return;
	}
	Msg("- NV Streamline : Reflex set to [ %s ].", reflex_mode_name(mode));
}
} // namespace

void r5_latency_frame_begin()
{
	vk_sl_frame_begin();
}

void r5_latency_sleep()
{
	vk_sl_sleep();
}

void r5_latency_marker(u32 pcl_marker)
{
	vk_sl_marker(pcl_marker);
}

bool r5_latency_is_ping_message(u32 message)
{
	return vk_sl_is_ping_message(message);
}

//	Reflex belongs to NVIDIA Streamline, so it exists only where Streamline is active.
void r5_latency_set_reflex(u32 mode)
{
	ps_ssfx_reflex = int(mode);
	if (HWVK.device == VK_NULL_HANDLE)
		return;

	if (!vk_reflex_available())
	{
		Msg("! NV Streamline : Reflex isn't available.");
		return;
	}
	apply_reflex_mode(mode);
}

void r5_latency_device_created()
{
	if (vk_reflex_available())
		apply_reflex_mode(u32(ps_ssfx_reflex));
}
