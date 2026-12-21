// Post-UI gamma/brightness/contrast grading: the whole swapchain image (scene plus UI) is graded once
// per frame, after every draw has landed.

#pragma once

// Called once per frame from CRenderDeviceRenderR5::End(), after every UI/HUD/console/dialog draw and before
// FrameLoopVK.EndFrame() closes the frame. No-op when gamma/brightness/contrast are all identity (R4's hardware
// ramp is also a no-op then) or when the frame never reached a valid BeginFrame.
void r5_output_grade_apply();

// Destroys the scratch render target and the lazily built shader/pipeline state. Called from
// CRenderDeviceRenderR5::OnDeviceDestroy while HWVK.device is still alive: Vulkan objects are not freed
// by anything else.
void r5_output_grade_shutdown();
