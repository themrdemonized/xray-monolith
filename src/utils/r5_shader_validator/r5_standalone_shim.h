// r5_standalone_shim.h : prelude for vkShaderShim.cpp when it is compiled into
// the offline shader validator (R5_STANDALONE_VALIDATOR) instead of the engine.
// Reached through this directory's stdafx.h.
//
// vkShaderShim.cpp needs exactly what stdafx.h gives it in the engine: a few
// string/vector aliases, LPCSTR/UINT/LONG from the Windows headers, the u32
// typedef, the g_vkdebug switch and Msg(). Nothing here touches xrCore,
// xrRender or Vulkan.

#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

typedef std::string xr_string;

template <typename T>
using xr_vector = std::vector<T>;

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

// Defined by the validator (r5_shader_validator.cpp). Non-zero makes the shim
// log every rule it applies, as the diagnostic gate does in the engine.
extern BOOL g_vkdebug;

// Defined by the validator: thread-safe, prefixed with the shader being worked
// on when one is known.
void Msg(const char* format, ...);

// The validator's half of vkShaderShim.h's logging seam: the engine routes the
// same macros to RendererLog / RenderDebug::Enabled(). Severity picks the
// console mark the engine's main log would have printed; visibility has no
// meaning here (there is one stream).
#define VK_SHIM_MARK_Info    "* "
#define VK_SHIM_MARK_Warning "~ "
#define VK_SHIM_MARK_Error   "! "
#define VK_SHIM_VERBOSE() (g_vkdebug != 0)
#define VK_SHIM_LOG(sev, vis, fmt, ...) Msg(VK_SHIM_MARK_##sev fmt, __VA_ARGS__)
