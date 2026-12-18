#pragma once
//	Upscaling policy for R5: which mode is in force, the two frame sizes, and the route to the adapter that
//	does the work. The frame code and the console go through this header and never name a vendor SDK.
//
//	Two sizes, as on R4:
//	  render size  Device.Real_Width/Height    what the scene is drawn at
//	  output size  Device.Target_Width/Height  what the post chain, the HUD and the UI are drawn at
//	They are equal while no upscaler is active. The mode is ps_ssfx_upscaler (a Device.Upscalers value).
//	Changing the mode (off, FSR or DLSS, in any direction) or the quality preset takes a vid_restart, because
//	the render targets are built for it. Between the console change and that restart the mode and the targets
//	disagree, so the frame code asks CRenderTarget::upscaling() and only target creation asks the mode.

struct VK_UpscaleFrame;

//	A mode is selected. Decides how the next CRenderTarget is built.
bool r5_upscaler_active();

//	This device can run `mode` (a Device.Upscalers value). NONE is always available.
bool r5_upscaler_available(u32 mode);

//	What keeps the renderer from building the upscaler's targets on this install, or null. Only meaningful
//	after CRender::create. The console asks it before a mode change, so no restart is spent on a mode the
//	targets would refuse.
LPCSTR r5_upscaler_blocker();

//	Called whenever the device size is set: publishes the output size, lets the engine work out the render
//	size for the mode and preset, and turns the mode off when the device cannot run it.
void r5_upscaler_settle_sizes(u32 output_width, u32 output_height);

//	Turns the mode off and makes the render size equal the output size. For conditions only the renderer
//	knows, such as an install without the SSS shaders the upscaled frame depends on.
void r5_upscaler_refuse(LPCSTR reason);

//	The sampler LOD bias in force: R4's log2(render / output) - 1 while an upscaler is active and
//	ssfx_upscaler_automipmap is on, r__tf_mipbias otherwise.
float r5_upscaler_mip_bias();

//	Hands r5_upscaler_mip_bias() to the sampler cache. Samplers pick it up on the next draw.
void r5_upscaler_apply_mip_bias();

//	Runs the active mode's adapter. False means the output image was not written.
bool r5_upscaler_dispatch(const VK_UpscaleFrame& frame);

//	The render targets are about to be rebuilt on a live device (vid_restart, swapchain recreate): drops
//	the adapters' per-size state and keeps their libraries loaded. Call with the GPU idle.
void r5_upscaler_on_reset();

//	Frees everything the adapters hold, libraries included. Call before the device is destroyed.
void r5_upscaler_release();

//	Device.dwWidth/dwHeight name the size of the phase being drawn, as on R4: the output size outside the
//	scene and after the resolve, the render size in between. Quads, screen_res and the scissor rescale all
//	read them, so every path out of CRender::Render must leave the output size in place.
void r5_frame_size_use_render();
void r5_frame_size_use_output();

//	Render size for one block of an output-size phase (R4 draws its blur and bloom pyramids this way).
struct R5RenderSizeScope
{
	R5RenderSizeScope() { r5_frame_size_use_render(); }
	~R5RenderSizeScope() { r5_frame_size_use_output(); }
	R5RenderSizeScope(const R5RenderSizeScope&) = delete;
	R5RenderSizeScope& operator=(const R5RenderSizeScope&) = delete;
};

//	Console side. The commands are R4's; these are the questions they ask the renderer.
bool r5_upscaler_device_ready();        //	a device exists, so a mode change can apply now
void r5_upscaler_dlss_preset_changed(); //	ssfx_dlss_preset
