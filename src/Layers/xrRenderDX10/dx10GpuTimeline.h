#pragma once

#include "../xrRender/GpuTimeline.h"

// The D3D11 backend of the Performance window, a timestamp query pair around every PIX_EVENT scope
namespace gpu_timeline
{
void frame_start();
void frame_end();
u32 scope_begin(LPCWSTR name);
void scope_end(u32 scope);
}
