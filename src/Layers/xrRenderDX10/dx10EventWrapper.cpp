#include "stdafx.h"
#pragma hdrstop
#include "dx10EventWrapper.h"
#include "dx10GpuTimeline.h"
#include "dx10GpuProfiler.h"
#include "../xrRender/HW.h"
#include "../../xrEngine/renderdoc_integration.h"

namespace
{
    typedef int(WINAPI* pfn_perf_begin_event)(DWORD color, LPCWSTR name);
    typedef int(WINAPI* pfn_perf_end_event)(void);
    typedef DWORD(WINAPI* pfn_perf_get_status)(void);

    struct dx10_perf_markers
    {
        pfn_perf_begin_event begin;
        pfn_perf_end_event end;
        pfn_perf_get_status status;

        dx10_perf_markers() : begin(nullptr), end(nullptr), status(nullptr)
        {
            // RenderDoc hooks d3d9 by module name so the system copy is the right one
            const HMODULE d3d9 = LoadLibraryExW(L"d3d9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!d3d9)
                return;

            begin = reinterpret_cast<pfn_perf_begin_event>(GetProcAddress(d3d9, "D3DPERF_BeginEvent"));
            end = reinterpret_cast<pfn_perf_end_event>(GetProcAddress(d3d9, "D3DPERF_EndEvent"));
            status = reinterpret_cast<pfn_perf_get_status>(GetProcAddress(d3d9, "D3DPERF_GetStatus"));
        }

        bool hooked() const { return begin && end && status && status() != 0; }
    };

    const dx10_perf_markers& dx10_perf()
    {
        static const dx10_perf_markers markers;
        return markers;
    }

    enum dx10_marker_sink
    {
        dx10_sink_none,
        dx10_sink_annotation,
        dx10_sink_perf,
    };

    dx10_marker_sink dx10_sink(ID3DUserDefinedAnnotation* annotation)
    {
        static thread_local ID3DUserDefinedAnnotation* cached_annotation = nullptr;
        static thread_local u32 cached_frame = u32(-1);
        static thread_local dx10_marker_sink cached_sink = dx10_sink_none;

        if (cached_annotation != annotation || cached_frame != Device.dwFrame)
        {
            cached_annotation = annotation;
            cached_frame = Device.dwFrame;

            // RenderDoc leaves the annotation status clear until a capture starts
            const bool listening = renderdoc_api_live() || annotation->GetStatus() != FALSE;

            cached_sink = dx10_sink_none;
            if (listening)
                cached_sink = dx10_perf().hooked() ? dx10_sink_perf : dx10_sink_annotation;
        }

        return cached_sink;
    }
}

dxPixEventWrapper::dxPixEventWrapper(LPCWSTR wszName, u32 color) : annotation(nullptr), perf_event(false),
    gpu_scope(ps_r__gpu_timeline ? gpu_timeline::scope_begin(wszName) : gpu_timeline::no_scope),
    prof_scope(dx10GpuProfiler::BeginScope(wszName, color))
{
    ID3DUserDefinedAnnotation* const listener = HW.pAnnotation;
    if (!listener)
        return;

    const dx10_marker_sink sink = dx10_sink(listener);
    if (sink == dx10_sink_none)
        return;

    if (color && sink == dx10_sink_perf && dx10_perf().begin(color, wszName) >= 0)
    {
        perf_event = true;
        return;
    }

    if (listener->BeginEvent(wszName) >= 0)
        annotation = listener;
}

bool dx10_event_begin(LPCWSTR name)
{
    ID3DUserDefinedAnnotation* const listener = HW.pAnnotation;
    if (!listener || dx10_sink(listener) == dx10_sink_none)
        return false;

    return listener->BeginEvent(name) >= 0;
}

void dx10_event_end()
{
    if (HW.pAnnotation)
        HW.pAnnotation->EndEvent();
}

dxPixEventWrapper::~dxPixEventWrapper()
{
    if (perf_event)
        dx10_perf().end();
    else if (annotation)
        annotation->EndEvent();

    dx10GpuProfiler::EndScope(prof_scope);

    if (gpu_scope != gpu_timeline::no_scope)
        gpu_timeline::scope_end(gpu_scope);
}

extern Fvector4 ps_dev_param_1;
extern Fvector4 ps_dev_param_2;
extern Fvector4 ps_dev_param_3;
extern Fvector4 ps_dev_param_4;
extern Fvector4 ps_dev_param_5;
extern Fvector4 ps_dev_param_6;
extern Fvector4 ps_dev_param_7;
extern Fvector4 ps_dev_param_8;

void dx10_annotate_frame()
{
    if (!renderdoc_api_live())
        return;

    const Fvector4 shader_params[] = {ps_dev_param_1, ps_dev_param_2, ps_dev_param_3, ps_dev_param_4,
        ps_dev_param_5, ps_dev_param_6, ps_dev_param_7, ps_dev_param_8};

    renderdoc_annotate_frame(shader_params, u32(std::size(shader_params)));
}
