#pragma once

#include "../../xrCore/profiler.h"

struct ID3D11Device;
struct ID3D11DeviceContext;

// GPU zones for the CPU profiler, a timestamp scope per PIX_EVENT or RENDER_SCOPE on the immediate context.
// No Tracy header is included here: the D3D11 backend lives in dx10GpuProfiler.cpp alone, and
// without XR_PROFILER_ENABLED every call below compiles away.
namespace dx10GpuProfiler
{
constexpr u32 no_scope = u32(-1);

#if XR_PROFILER_ENABLED

// Creates the profiler's D3D11 context for the immediate context, replacing a previous one. Call from the render thread.
void Init(ID3D11Device* device, ID3D11DeviceContext* context);
// Closes open scopes and destroys the context, before the immediate context is released
void Destroy();
// Reads back finished timestamps, once per frame ahead of Present
void Collect();
// Opens a named GPU zone, no_scope when none was opened (not connected, off the render thread, too deep).
// Zones nest, and every handle but no_scope must reach EndScope.
u32 BeginScope(LPCWSTR name, u32 color = 0);
// Closes the zone a BeginScope returned, and any inner zone still open
void EndScope(u32 scope);

#else

inline void Init(ID3D11Device*, ID3D11DeviceContext*) {}
inline void Destroy() {}
inline void Collect() {}
inline u32 BeginScope(LPCWSTR, u32 = 0) { return no_scope; }
inline void EndScope(u32) {}

#endif
} // namespace dx10GpuProfiler

// Profiler-only GPU sub-zone for the Tracy timeline. The names have twins in the R5 renderer
// (R5_GPU_SUBZONE in vkGpuProfiler.h) so one script pairs the two; dx10GpuProfiler is the same API
// PIX_EVENT's zones go through. Declare it in the block it measures (RAII); the macro is gone without
// XR_PROFILER_ENABLED.
#if XR_PROFILER_ENABLED
struct R4GpuSubZone
{
    u32 scope;
    explicit R4GpuSubZone(LPCWSTR name) : scope(dx10GpuProfiler::BeginScope(name)) {}
    ~R4GpuSubZone() { dx10GpuProfiler::EndScope(scope); }
    R4GpuSubZone(const R4GpuSubZone&) = delete;
    R4GpuSubZone& operator=(const R4GpuSubZone&) = delete;
};
#define R4_GPU_SUBZONE_CAT2(a, b) a##b
#define R4_GPU_SUBZONE_CAT(a, b) R4_GPU_SUBZONE_CAT2(a, b)
#define R4_GPU_SUBZONE(Name) R4GpuSubZone R4_GPU_SUBZONE_CAT(r4_gpu_subzone_, __COUNTER__)(L##Name)
#else
#define R4_GPU_SUBZONE(Name) ((void)0)
#endif
