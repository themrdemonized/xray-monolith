#pragma once

class CBackend;

// GPU timestamps of every PIX_EVENT scope, drawn as a timeline in an ImGui window beside the device's frame stats
namespace gpu_timeline
{
    constexpr u32 no_scope = u32(-1);

    void frame_start();
    void frame_end();
    void frame_presented();
    // The render thread can place a boundary inside a pending command list before submission.
    u32 scope_begin(LPCWSTR name, CBackend* pending = nullptr);
    void scope_end(u32 scope, CBackend* pending = nullptr);

    // Opens the window, on the overview, cpu or gpu tab when one is given
    void open(LPCSTR tab);
    void toggle_freeze();
    void request_log();
    void destroy();
}
