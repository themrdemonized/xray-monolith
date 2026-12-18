// vkSH_RT.cpp : CRT under USE_VK. Counterpart of dx10SH_RT.cpp.
//
// The image and view live in VK_RenderTargets; CRT holds the handles the
// shared layer passes around (pRT / pZRT are ID3D*View, i.e. VkImageView) and
// the ref_texture that lets a finished target be sampled by a later pass.

#include "stdafx.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "vkRenderTarget.h"
#include "vkTexture.h"
#include "vkLog.h"

// ---------------------------------------------------------------------------
// D3DFORMAT to VkFormat, covering what R4 asks its targets for
// (dx10TextureUtils.cpp is the DXGI equivalent of this table).
//
// Depth: D24S8 maps to D32_SFLOAT_S8_UINT rather than the literal D24:
// AMD and Intel do not expose D24_UNORM_S8_UINT as a
// depth-stencil attachment at all, and one format everywhere beats matching
// NVIDIA's DX11 precision on some machines and silently not on others.
//
// Shadow maps are the exception: D3DFMT_D32F_LOCKABLE is the request token
// for a depth-ONLY shadow target and maps to D32_SFLOAT (4 B/texel instead of
// the combined format's 8). Nothing reads a shadow map's stencil - the
// sampled view is depth-only and no shadow pass tests stencil - so the S8
// plane was pure VRAM and bandwidth. The scene depth targets keep the
// combined format (the light-mask stencil pre-pass and the 3DSS depth
// snapshot need it); they ask for D24S8, never this token.
// ---------------------------------------------------------------------------

//	D32_SFLOAT is only usable for a shadow map if it can be rendered to,
//	sampled, and linearly filtered (the comparison-sampler PCF taps are
//	filtered lookups). Vulkan does not mandate D32_SFLOAT itself, so ask the
//	device; anything short of all three falls back to the combined format the
//	rest of the renderer already verified (HWVK.depth_stencil_format), which
//	keeps shadows working at the old cost rather than not at all.
static VkFormat r5_shadow_depth_format()
{
	constexpr VkFormatFeatureFlags k_need = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
	VkFormatProperties fp{};
	vkGetPhysicalDeviceFormatProperties(HWVK.physical_device, VK_FORMAT_D32_SFLOAT, &fp);
	if (k_need == (fp.optimalTilingFeatures & k_need))
		return VK_FORMAT_D32_SFLOAT;

	static volatile LONG s_reported = 0;
	if (0 == ::InterlockedExchange(&s_reported, 1))
		RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
		    "VK RT: D32_SFLOAT lacks attachment+sampled+filter_linear here (features 0x%X), shadow maps fall back to format %u",
		    u32(fp.optimalTilingFeatures), u32(HWVK.depth_stencil_format));
	return HWVK.depth_stencil_format;
}

static VkFormat r5_d3dfmt_to_vk(D3DFORMAT f, BOOL& out_depth, BOOL& out_shadow)
{
	out_depth = FALSE;
	out_shadow = FALSE;
	switch (u32(f))
	{
	case D3DFMT_A8R8G8B8:
	case D3DFMT_X8R8G8B8: return VK_FORMAT_B8G8R8A8_UNORM;
	case D3DFMT_A8B8G8R8: return VK_FORMAT_R8G8B8A8_UNORM;
	case D3DFMT_L8: return VK_FORMAT_R8_UNORM;
	case D3DFMT_G16R16: return VK_FORMAT_R16G16_UNORM;
	case D3DFMT_A16B16G16R16: return VK_FORMAT_R16G16B16A16_UNORM;
	case D3DFMT_G16R16F: return VK_FORMAT_R16G16_SFLOAT;
	case D3DFMT_A16B16G16R16F: return VK_FORMAT_R16G16B16A16_SFLOAT;
	case D3DFMT_R16F: return VK_FORMAT_R16_SFLOAT;
	case D3DFMT_R32F: return VK_FORMAT_R32_SFLOAT;
	case D3DFMT_A32B32G32R32F: return VK_FORMAT_R32G32B32A32_SFLOAT;
	//	D3D9's A2R10G10B10 token is a hack for DXGI R10G10B10A2_UNORM on the DX11
	//	path (r4_rendertarget.cpp), whose red channel is the LOW bits - that is
	//	Vulkan's A2B10G10R10 spelling. The A2R10G10B10 Vulkan format is not
	//	guaranteed to be renderable.
	case D3DFMT_A2R10G10B10: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
	//	Same story as dx10TextureUtils.cpp: V16U16 is the "11-11-10 HDR" token
	//	(DXGI R11G11B10_FLOAT), not a 16-bit snorm pair.
	case D3DFMT_V16U16: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
	case D3DFMT_V8U8: return VK_FORMAT_R8G8_SNORM;
	case D3DFMT_Q8W8V8U8: return VK_FORMAT_R8G8B8A8_SNORM;

	case D3DFMT_D24S8:
	case D3DFMT_D24X8:
	case D3DFMT_D32:
		out_depth = TRUE;
		return HWVK.depth_stencil_format;
	case D3DFMT_D32F_LOCKABLE:
		out_depth = TRUE;
		out_shadow = TRUE;
		return r5_shadow_depth_format();
	case D3DFMT_D16:
	case D3DFMT_D16_LOCKABLE:
		out_depth = TRUE;
		return VK_FORMAT_D16_UNORM;
	default:
		return VK_FORMAT_UNDEFINED;
	}
}

CRT::CRT()
{
	pSurface = nullptr;
	pRT = nullptr;
	pZRT = nullptr;
	dwWidth = 0;
	dwHeight = 0;
	fmt = D3DFMT_UNKNOWN;
	m_sample_count = 1;
	m_use_uav = false;
	m_mip_chain = false;
	_order = CPU::GetCLK();
}

CRT::~CRT()
{
	destroy();

	// unregister; null until R5 owns a resource manager (see vkSH_Texture.cpp)
	if (DEV)
		DEV->_DeleteRT(this);
}

//	SSS24 and the shader bus ask for a mip chain through the sample count
//	(dx10SH_RT.cpp): this sentinel means "one sample, full chain".
static constexpr u32 k_mip_chain_request = u32(-1);

//	RenderTargetsVK.Create clamps a request to the chain the extent allows.
static constexpr u32 k_full_mip_chain = 32;

void CRT::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, bool useUAV, bool mips)
{
	if (pRT || pZRT)
		return;

	R_ASSERT(HWVK.device && Name && Name[0] && w && h);
	_order = CPU::GetCLK();

	if (k_mip_chain_request == SampleCount)
	{
		SampleCount = 1;
		mips = true;
	}

	dwWidth = w;
	dwHeight = h;
	fmt = f;
	//	Remembered for reset_end(). The image itself is still single-sampled:
	//	MSAA targets are a later milestone, so SampleCount is carried, not used.
	//	Like D3D11, only a single-sample target gets a chain.
	m_sample_count = SampleCount;
	m_use_uav = useUAV;
	m_mip_chain = mips && SampleCount <= 1;

	BOOL is_depth = FALSE;
	BOOL is_shadow = FALSE;
	const VkFormat vkfmt = r5_d3dfmt_to_vk(f, is_depth, is_shadow);
	if (VK_FORMAT_UNDEFINED == vkfmt)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK RT: '%s' has unmapped D3DFORMAT %d", Name, int(f));
		return;
	}

	VkImageView view = RenderTargetsVK.Create(Name, w, h, vkfmt, is_depth, useUAV, VK_SAMPLE_COUNT_1_BIT, is_shadow,
		m_mip_chain ? k_full_mip_chain : 1);
	if (VK_NULL_HANDLE == view)
		return;

	//	Depth targets travel as ID3DDepthStencilView (pZRT), colour ones as
	//	ID3DRenderTargetView (pRT); both alias VkImageView, and the split is
	//	what u_setrt's signature expects.
	if (is_depth)
		pZRT = (ID3DDepthStencilView*)view;
	else
		pRT = (ID3DRenderTargetView*)view;

	//	A target is also a texture: the deferred phases sample the G-buffer
	//	back by name. The CTexture holds the image so surface_get/desc work,
	//	and the registry hands out the same view for the descriptor push.
	pTexture.create(Name);
	if (pTexture)
		pTexture->surface_set((ID3DBaseTexture*)RenderTargetsVK.ImageOf(view));
}

void CRT::destroy()
{
	if (pTexture)
	{
		pTexture->surface_set(nullptr);
		pTexture.destroy();
	}
	if (pRT)
	{
		RenderTargetsVK.Destroy((VkImageView)pRT);
		pRT = nullptr;
	}
	if (pZRT)
	{
		RenderTargetsVK.Destroy((VkImageView)pZRT);
		pZRT = nullptr;
	}
	pSurface = nullptr;
}

void CRT::reset_begin()
{
	destroy();
}

void CRT::reset_end()
{
	create(*cName, dwWidth, dwHeight, fmt, m_sample_count, m_use_uav, m_mip_chain);
}

void resptrcode_crt::create(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, bool useUAV, bool mips)
{
	_set(DEV->_CreateRT(Name, w, h, f, SampleCount, useUAV, mips));
}
