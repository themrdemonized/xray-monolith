// stdafx.h : R5 (Vulkan) renderer precompiled header: the engine base, the
// shared xrRender headers R5 compiles against, the Vulkan device layer and the
// R5 engine-facing surface (r5_stubs.h).

#pragma once

#pragma warning(disable:4995)
#include "../../xrEngine/stdafx.h"
#pragma warning(default:4995)

#include <algorithm>
#include <iterator>

// Maps the shared ID3D* / D3D_* spellings onto Vulkan handles. Must precede any
// shared xrRender header.
#include "../xrRender/xrD3DDefs.h"

// Same order R4's stdafx.h uses: the device layer, then Shader.h (which
// brings the resource types R_Backend.h names but does not include), then the
// backend and its out-of-line method definitions.
#include "../xrRender/r_constants.h"
#include "../xrRender/SH_Atomic.h"
#include "../xrRender/Shader.h"
#include "../xrRender/R_Backend.h"
#include "../xrRender/R_Backend_Runtime.h"

// g_dedicated_server, which the shared backend tests before touching the device
#include "../../xrEngine/IGame_Persistent.h"

// The blender/resource-manager surface, same set R4's stdafx.h provides:
// the concrete Blender_*.cpp files name IBlender, the CLSIDs, the console
// flags and the SE_R2_* element indexes without including any of it
// themselves.
#include "../xrRender/ResourceManager.h"
#include "../../xrEngine/vis_common.h"
#include "../../xrEngine/render.h"
#include "../../xrEngine/igame_level.h"
#include "../xrRender/blenders/Blender.h"
#include "../xrRender/blenders/Blender_CLSID.h"
#include "../xrRender/xrRender_console.h"
// r2-era constants (SE_R2_*, JITTER, named $user$ textures) the blenders and
// recorders reference; API-free, so borrowed from R4's layer rather than
// duplicated.
#include "../xrRenderPC_R4/r2_types.h"
// CModelPool, which the console dump commands name through RImplementation.
// psystem.h first for the PS:: names its interface mentions (R4 stdafx.h).
#include "../../xrParticles/psystem.h"
#include "../xrRender/PSLibrary.h"
#include "../xrRender/ModelPool.h"
// IRender_DetailModel, which the shared rain and thunderbolt renderers name without including it.
#include "../xrRender/IRenderDetailModel.h"

#define		R_R1	1
#define		R_R2	2
#define		R_R3	3
#define		R_R4	4
#define		R_R5	5
#define		RENDER	R_R5

#include "../xrRenderVK/vkHW.h"

// RImplementation (options holder) + the R5 engine-facing surface. Last so it
// can rely on everything above; shared blender/resource files reach
// RImplementation.o through this.
#include "../xrRenderPC_R5/r5_stubs.h"
