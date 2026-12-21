//	r5_upscaler.cpp - the upscaling policy declared in r5_upscaler.h: which mode is in force, the two frame
//	sizes, the sampler LOD bias that goes with them, and the route to the adapter that does the work.
//	The device sizes and the console variables it reads are the engine's and the shared console's, the same
//	ones R4 uses (xrEngine/device.h, xrRender/xrRender_console.cpp).

#include "stdafx.h"
#include "r5_upscaler.h"
#include "../xrRender/xrRender_console.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkStreamline.h"
#include "../xrRenderVK/vkUpscaler.h"

namespace
{
LPCSTR mode_name(u32 mode)
{
	switch (mode)
	{
	case Device.Upscalers::FSR: return "FSR";
	case Device.Upscalers::DLSS: return "DLSS";
	default: return "NONE";
	}
}

//	Device_CalcUpscaling leaves Current_RenderScale alone when the mode is off.
void make_render_size_equal_output()
{
	Device.Real_Width = Device.Target_Width;
	Device.Real_Height = Device.Target_Height;
	Device.Current_RenderScale = 1.0f;
}

//	The same inputs R4's SLWrapper::Update_DLSSOptions reads. The HDR state comes from the swapchain: this runs
//	before CRender::reset_end refreshes o.dx11_hdr10. The quality token ids are VK_DlssQuality's values.
VK_DlssOptions current_dlss_options()
{
	VK_DlssOptions options;
	options.quality = VK_DlssQuality(ps_r_upscaler_qual_token);
	options.preset = ps_r_dlsspreset_token;
	options.output_size = {Device.Target_Width, Device.Target_Height};
	options.hdr = HWVK.hdr10_active();
	return options;
}

//	Sent whenever DLSS can run, whichever mode is selected, as R4 does, so DLSS always holds the current options.
void send_dlss_options()
{
	if (r5_upscaler_device_ready() && vk_dlss_available())
		vk_dlss_set_options(current_dlss_options());
}
} // namespace

bool r5_upscaler_active()
{
	return ps_ssfx_upscaler != Device.Upscalers::NONE;
}

//	One case per adapter.
bool r5_upscaler_available(u32 mode)
{
	switch (mode)
	{
	case Device.Upscalers::NONE: return true;
	case Device.Upscalers::FSR: return vk_fsr_available();
	case Device.Upscalers::DLSS: return vk_dlss_available();
	default: return false;
	}
}

//	The same condition r5_refuse_upscaler_without_sss applies when targets are built (r5.cpp).
LPCSTR r5_upscaler_blocker()
{
	if (!RImplementation.o.ssfx_core)
		return "the SSS shaders are not installed (o.ssfx_core is 0), so there are no motion vectors and no SSS post path";
	return nullptr;
}

void r5_upscaler_settle_sizes(u32 output_width, u32 output_height)
{
	Device.Target_Width = output_width;
	Device.Target_Height = output_height;
	Device.Device_CalcUpscaling();

	if (!r5_upscaler_active())
		make_render_size_equal_output();
	else if (r5_upscaler_device_ready() && !r5_upscaler_available(u32(ps_ssfx_upscaler)))
	{
		string128 reason;
		xr_sprintf(reason, sizeof(reason), "%s isn't available on this device", mode_name(u32(ps_ssfx_upscaler)));
		r5_upscaler_refuse(reason);
	}

	r5_upscaler_apply_mip_bias();
	send_dlss_options();
}

//	ps_r_upscaler_token keeps what the user typed, as on R4, so user.ltx still carries the request.
void r5_upscaler_refuse(LPCSTR reason)
{
	ps_ssfx_upscaler = Device.Upscalers::NONE;
	make_render_size_equal_output();
	Msg("! UPSCALING : %s. Rendering at the output size.", reason);
	r5_upscaler_apply_mip_bias();
}

//	dx10SamplerStateCache::SetMipLODBias: the DLSS/FSR programming guide's bias replaces r__tf_mipbias
//	for as long as an upscaler is active, even at a render scale of 1.0.
float r5_upscaler_mip_bias()
{
	//	user.ltx runs r__tf_mipbias before the device exists, when both sizes are still zero and the ratio
	//	has no value. r5_upscaler_settle_sizes applies the bias again once they are known.
	const bool sizes_settled = Device.Target_Width != 0 && Device.Real_Width != 0;
	if (sizes_settled && r5_upscaler_active() && ps_ssfx_upscaler_automipmap)
		return log2f(float(Device.Real_Width) / float(Device.Target_Width)) - 1.0f;
	return ps_r__tf_Mipbias;
}

void r5_upscaler_apply_mip_bias()
{
	const float bias = r5_upscaler_mip_bias();
	if (SamplerCacheVK.SetMipLodBias(bias))
		Msg("* VK: sampler mip bias %g; applied to every live sampler state at the next frame's Begin", bias);
}

bool r5_upscaler_dispatch(const VK_UpscaleFrame& frame)
{
	switch (ps_ssfx_upscaler)
	{
	case Device.Upscalers::FSR: return vk_fsr_dispatch(frame);
	case Device.Upscalers::DLSS: return vk_dlss_dispatch(frame);
	default: return false;
	}
}

//	Both adapters keep per-size state: FSR a context, DLSS the resources of its viewport. Neither can be
//	reused for new render targets, and both are freed with the GPU idle. A dispatch after this rebuilds them
//	from the options the next settle sends.
void r5_upscaler_on_reset()
{
	vk_fsr_release_context();
	vk_dlss_release_resources();
}

//	Streamline belongs to the device and is shut down with it (vk_sl_shutdown), so only FSR is released here:
//	its context and its library.
void r5_upscaler_release()
{
	vk_fsr_release();
}

void r5_frame_size_use_render()
{
	Device.dwWidth = Device.Real_Width;
	Device.dwHeight = Device.Real_Height;
}

void r5_frame_size_use_output()
{
	Device.dwWidth = Device.Target_Width;
	Device.dwHeight = Device.Target_Height;
}

bool r5_upscaler_device_ready()
{
	return HWVK.device != VK_NULL_HANDLE;
}

//	ssfx_dlss_preset selects a DLSS model preset. It reaches DLSS through the options.
void r5_upscaler_dlss_preset_changed()
{
	send_dlss_options();
}
