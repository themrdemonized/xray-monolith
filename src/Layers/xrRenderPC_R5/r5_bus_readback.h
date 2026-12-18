// Shader bus readbacks on R5 (ShaderBus::set_readback / set_readback_rows): an async, timeline fenced
// ring of host copies of a block of a render target, the back buffer or rows of a buffer lane.
// Counterpart of dxRenderDeviceRender_bus.cpp's bus_readback_capture / bus_readback_poll /
// bus_readback_release on dev-mt, with the staging textures and DO_NOT_WAIT maps replaced by:
//   - per lane a ring of ShaderBus::readback_ring persistently mapped host visible VkBuffers (VMA);
//   - copies recorded on the frame's command buffer (vkCmdCopyImageToBuffer, or vkCmdCopyBuffer for
//     buffer rows) and stamped, once the frame has been submitted, with the frame timeline value and
//     epoch they signal;
//   - a non-blocking poll (vkGetSemaphoreCounterValue) that decodes the oldest copy the timeline has
//     passed, never a wait, so a readback costs the render thread no stall.
//
// What the lane reads, as in the DX11 renderers:
//   light       rt_Accumulator before the 'lighting' pass slot (r5_scene.cpp, next to r5_bus_phase)
//   scene       rt_scene after the 'scene' pass slot
//   backbuffer  the frame's colour image after the UI, before the output grade (r5_device_render.cpp End)
//   target      the script target's current image, history the previous frame's copy, and
//   buffer      rows of a buffer lane, all three with the back buffer at the end of the frame
// A block is centred on the texel under (x, y), clamped inside the image, and decoded to Fvector4
// (R, G, B, A in this order): R8G8B8A8, B8G8R8A8 (the swapchain, swizzled), A2B10G10R10, R16F, RG16F,
// RGBA16F, R32F, RGBA32F and B10G11R11 (the bus's r11g11b10f). reduce none keeps every texel, mean, min
// and max fold the block per channel (refused for the raw bits of a uint buffer lane). A format or a
// multisampled source the decode does not cover lands as 'refused'. Capture is off on SVP frames.
//
// Everything runs on the render thread. Nothing here is thread safe.
#pragma once

class CRT;

// Records the copy of every armed lane's block that reads `source` (ShaderBus::readback_*) onto the
// frame's command buffer, closing the rendering scope first (the caller re-stages its bindings, as
// after r5_rt_close_scope). `rt` is the engine target of the light and scene sources and is ignored
// by the others. The backbuffer call (from CRenderDeviceRenderR5::End, after the UI, before
// r5_output_grade_apply) also takes the target, history and buffer lanes. A no-op with no lane armed
// on the source, with no frame being recorded and on an SVP frame.
void r5_bus_readback_capture(u32 source, CRT* rt);

// Right after FrameLoopVK.EndFrame(): stamps the copies this frame recorded with the timeline value
// and epoch of its submit, or drops them when the frame never reached the GPU.
void r5_bus_readback_commit(BOOL submitted);

// Once per frame from CRenderDeviceRenderR5::Begin(): frees retired buffers the timeline has passed,
// drops the copies of a disarmed lane, a rebound request (ShaderBus generation), an earlier level or
// an earlier timeline epoch, and decodes, reduces and publishes (bus_readback_land) the copies the GPU
// has finished, oldest first, without waiting on one.
void r5_bus_readback_poll();

// Retires every ring so no host buffer outlives a reset: the copies in flight are dropped and every
// armed lane is told 'none'. Retired buffers are freed when the frame timeline passes them, or at
// once for a timeline of an earlier epoch (a full frame loop rebuild waits the device idle first).
void r5_bus_readback_release();

// r5_bus_readback_release and then frees everything now. Device teardown, with the device idle.
void r5_bus_readback_destroy();
