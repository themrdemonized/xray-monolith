// r5_stubs.h : R5 engine-facing surface.
//
// The Vulkan device render (CRenderDeviceRenderR5), which owns the one
// CResourceManager (DEV resolves to it), plus the engine-facing interface
// objects the engine wires at startup (dxRenderFactory products, UI render,
// IDebugRender, CDUInterface) and the shader-option entry points declared
// below. The renderer itself is CRender, in r5.h.

#pragma once

#include <atomic>
#include "../../xrEngine/Render.h"
#include "../../Include/xrRender/UIRender.h"
#include "../../Include/xrRender/DebugRender.h"
#include "../../Include/xrRender/DrawUtils.h"
#include "../xrRender/dxRenderFactory.h"
#include "r5.h"

extern IRender_interface& RImplementationR5;
extern IUIRender& UIRenderImplR5;
extern IDebugRender& DebugRenderImplR5;
extern CDUInterface& DUImplR5;

void r5_fill_vid_mode_list();
void r5_free_vid_mode_list();
void r5_initconsole();

void r5_setup_shader_options();
// fills `defines` with the full R4 define set and `sh_name` with the variant id
void r5_build_shader_defines(xr_vector<std::pair<shared_str, shared_str>>& defines, string_path& sh_name);

// The thread CRenderDeviceRenderR5::Create ran on, which is the engine's main thread. Zero before
// the device exists.
extern std::atomic<DWORD> g_r5_engine_thread_id;
