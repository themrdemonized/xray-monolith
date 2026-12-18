// vkCommonTypes.h : USE_VK counterpart of xrRenderDX10/DXCommonTypes.h.
//
// Shared xrRender code names API objects through the ID3D* / D3D_* aliases and
// never through a concrete API type. xrD3DDefs.h picks the set: D3D11 for R3/R4,
// D3D9 for R1/R2, this file for R5. Nothing else in the engine has to know which
// one it got.
//
// VK_DEFINE_NON_DISPATCHABLE_HANDLE(x) expands to `typedef struct x##_T *x;` on
// 64-bit, so aliasing the *pointee* makes the shared `ID3DVertexShader*` spelling
// resolve to VkShaderModule with no edit at the use site. The handles here are
// all non-dispatchable, hence the pointer-width assert.
//
// Add an alias when a shared file needs one. A name that no shared file mentions
// does not belong here - DXCommonTypes.h carries 500 lines because R4 grew into
// them one at a time.

#pragma once

#include <atomic>

// Forward declarations only, no <vulkan/vulkan.h>. This header is pulled in from
// stdafx.h ahead of everything else; including vulkan.h here would fix the
// platform surface at that point and strip VK_USE_PLATFORM_WIN32_KHR out of the
// later vkHW.h include. Pointer aliases need nothing but the struct tags.
struct VkShaderModule_T;
struct VkImageView_T;
struct VkImage_T;
struct VkBuffer_T;

static_assert(sizeof(void*) == 8,
    "vkCommonTypes aliases the non-dispatchable handle pointee; that identity holds on 64-bit only");

// --- shader objects ---------------------------------------------------------
// All six stages are one Vulkan type. The shared headers keep six distinct
// spellings because D3D11 has six distinct interfaces.
typedef VkShaderModule_T ID3DVertexShader;
typedef VkShaderModule_T ID3DPixelShader;
typedef VkShaderModule_T ID3DGeometryShader;
typedef VkShaderModule_T ID3D11HullShader;
typedef VkShaderModule_T ID3D11DomainShader;
typedef VkShaderModule_T ID3D11ComputeShader;

// --- render targets ---------------------------------------------------------
typedef VkImageView_T ID3DRenderTargetView;
typedef VkImageView_T ID3DDepthStencilView;
typedef VkImageView_T ID3DShaderResourceView;

// --- textures and buffers ---------------------------------------------------
// A D3D texture interface carries its own storage; a VkImage does not, so the
// allocation that backs one of these lives in the VK texture layer keyed by the
// handle. Shared code only ever stores and compares the handle.
typedef VkImage_T ID3DBaseTexture;
typedef VkImage_T ID3DResource;
typedef VkImage_T ID3DTexture1D;
typedef VkImage_T ID3DTexture2D;
typedef VkImage_T ID3DTexture3D;

// Buffers are the one family that cannot be the raw handle. The visual layer
// shares one level vertex buffer between every mesh cut from it and keeps it
// alive by COM refcount - `p_rm_Vertices->AddRef()` (FVisual.cpp) and
// `_RELEASE(p_rm_Vertices)` (FBasicVisual.cpp). A VkBuffer carries no
// refcount, and it is a driver handle, so a method call through it would
// dereference memory that is not ours. So the alias is a small object of our
// own that holds the handle and the count; every shared spelling then works
// unchanged, and R5 code reaches the handle through ->handle.
//
// AddRef/Release are defined in vkBufferUtils.cpp, which is also where the
// allocation behind a heap buffer is freed.
struct R5_Buffer
{
	VkBuffer_T* handle = nullptr; // == VkBuffer
	u32 size = 0;                 // bytes, for the memory statistics
	std::atomic<s32> refs{1};
	//	FALSE for the wrapper a dynamic stream embeds: that allocation belongs
	//	to VK_DynBuffer and dies with it, so a stray Release must not free it.
	bool heap = true;

	void AddRef();
	void Release();
};

typedef R5_Buffer ID3DBuffer;
typedef R5_Buffer ID3DVertexBuffer;
typedef R5_Buffer ID3DIndexBuffer;

// Only the fields shared headers read (sh_texture.h). Grow it when a
// shared source file needs more, not ahead of one.
struct D3D_TEXTURE2D_DESC
{
	u32 Width = 0;
	u32 Height = 0;
	u32 MipLevels = 0;
	u32 ArraySize = 0;
};

// --- primitive topology -----------------------------------------------------
// Values match D3D11_PRIMITIVE_TOPOLOGY so a topology recorded by a blender is
// the same number on either backend; the converter to VkPrimitiveTopology lives
// with the PSO cache. Only the members shared code actually names are listed.
enum D3D_PRIMITIVE_TOPOLOGY
{
	D3D_PRIMITIVE_TOPOLOGY_UNDEFINED = 0,
	D3D_PRIMITIVE_TOPOLOGY_POINTLIST = 1,
	D3D_PRIMITIVE_TOPOLOGY_LINELIST = 2,
	D3D_PRIMITIVE_TOPOLOGY_LINESTRIP = 3,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST = 4,
	D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP = 5,
};

// --- comparison functions ---------------------------------------------------
// D3D11_COMPARISON_FUNC values. The blender recorder writes these into sampler
// state code (Blender_Recorder_R3.cpp XRDX10SAMP_COMPARISONFUNC) and
// vkSamplerCache decodes the same numbering, so they pass through unconverted.
enum D3D_COMPARISON_FUNC
{
	D3D_COMPARISON_NEVER = 1,
	D3D_COMPARISON_LESS = 2,
	D3D_COMPARISON_EQUAL = 3,
	D3D_COMPARISON_LESS_EQUAL = 4,
	D3D_COMPARISON_GREATER = 5,
	D3D_COMPARISON_NOT_EQUAL = 6,
	D3D_COMPARISON_GREATER_EQUAL = 7,
	D3D_COMPARISON_ALWAYS = 8,
};

// --- shader resource dimension and return type -------------------------------
// d3dcommon.h numbering. R_constant::dimension / return_type carry these on every
// backend (dx10r_constants.cpp stores ResDesc verbatim; vkConstantTable.cpp derives
// them from the SPIR-V binding), and shared code (Blender_Recorder_StandartBinding.cpp)
// tests them by name, so the names must exist here. d3dcommon.h is never included in a
// USE_VK translation unit (D3D_PRIMITIVE_TOPOLOGY above would already collide).
enum D3D_SRV_DIMENSION
{
	D3D_SRV_DIMENSION_UNKNOWN = 0,
	D3D_SRV_DIMENSION_BUFFER = 1,
	D3D_SRV_DIMENSION_TEXTURE1D = 2,
	D3D_SRV_DIMENSION_TEXTURE1DARRAY = 3,
	D3D_SRV_DIMENSION_TEXTURE2D = 4,
	D3D_SRV_DIMENSION_TEXTURE2DARRAY = 5,
	D3D_SRV_DIMENSION_TEXTURE2DMS = 6,
	D3D_SRV_DIMENSION_TEXTURE2DMSARRAY = 7,
	D3D_SRV_DIMENSION_TEXTURE3D = 8,
	D3D_SRV_DIMENSION_TEXTURECUBE = 9,
	D3D_SRV_DIMENSION_TEXTURECUBEARRAY = 10,
};

// D3D_RESOURCE_RETURN_TYPE: the element class of a typed texture or buffer. 0 is
// "none" (a structured buffer has no return type).
enum D3D_RESOURCE_RETURN_TYPE
{
	D3D_RETURN_TYPE_SINT = 3,
	D3D_RETURN_TYPE_UINT = 4,
	D3D_RETURN_TYPE_FLOAT = 5,
};

// --- state ------------------------------------------------------------------
// The pipeline-state bundle CBackend hands around. dx10State plays the same
// role for R3/R4 (DXCommonTypes.h); the VK definition arrives with the
// PSO cache.
class vkState;
typedef vkState ID3DState;
