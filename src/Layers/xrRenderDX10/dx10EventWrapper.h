#pragma once

struct ID3DUserDefinedAnnotation;

// The Event Browser tints a region only on the D3DPERF path
enum dx10_marker_color : u32
{
    dx10_marker_frame = 0xff8a8f98,
    dx10_marker_gbuffer = 0xff4c8bf5,
    dx10_marker_lights = 0xfff5b74c,
    dx10_marker_combine = 0xff5fc27e,
    dx10_marker_post = 0xffb06fd6,
};

// Each scope is also a profiler zone of the same name
#define PIX_EVENT(Name) PROF_EVENT_AUX(#Name, PROF_CAT(Rendering)); dxPixEventWrapper pixEvent##Name(L#Name)
#define PIX_EVENT_C(Name, Color) PROF_EVENT_AUX(#Name, PROF_CAT(Rendering)); dxPixEventWrapper pixEvent##Name(L#Name, Color)

void dx10_annotate_frame();

// A named marker region without a C++ scope, for callers that cannot hold a
// dxPixEventWrapper (IRender_interface::ScopeBegin/ScopeEnd). dx10_event_end()
// must be called exactly when dx10_event_begin() returned true.
bool dx10_event_begin(LPCWSTR name);
void dx10_event_end();

class dxPixEventWrapper
{
    ID3DUserDefinedAnnotation* annotation;
    bool perf_event;
    u32 gpu_scope;
    u32 prof_scope;

public:
    dxPixEventWrapper(LPCWSTR wszName, u32 color = 0);
    ~dxPixEventWrapper();
};
