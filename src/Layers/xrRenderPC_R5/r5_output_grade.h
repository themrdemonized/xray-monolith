// Post-UI gamma/brightness/contrast grading pass: the whole swapchain
// image, scene plus UI, is graded once after every draw has landed.

#pragma once

// Called once per frame from CRenderDeviceRenderR5::End() (r5_stubs.cpp),
// after every UI/HUD/console/dialog draw has landed on the swapchain and
// before FrameLoopVK.EndFrame() closes the frame. No-op when gamma/
// brightness/contrast are all identity (R4's hardware ramp is also a no-op
// then) or when this frame never reached a valid BeginFrame.
void r5_output_grade_apply();

// Explicit device-lifetime teardown - the scratch render target and the
// compiled shader/pipeline state this pass lazily creates on first use.
// Called from CRenderDeviceRenderR5::OnDeviceDestroy (r5_stubs.cpp), while
// HWVK.device is still alive: unlike D3D's COM refcounting, nothing frees a
// Vulkan object on its own.
void r5_output_grade_shutdown();
