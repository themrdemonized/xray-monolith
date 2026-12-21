// Post-UI gamma/brightness/contrast grading pass.
//
// R4 grades at scanout through the hardware ramp (IDXGIOutput::SetGammaControl), so everything the swapchain
// holds (scene, HUD, PDA, console, dialogs) is graded. R5 has no such ramp and evaluates the transfer function
// per pixel, so this pass must run after every UI/HUD/console/dialog draw has landed on the swapchain and
// before the frame is presented; a pass inside CRender::Render() could only grade the scene.
//
// Single application: this is the only place in the renderer that applies the transfer function. The menu
// compositor runs inside Render() and leaves ungraded pixels, which this pass grades once like any other.
//
// Offscreen (presentation-suppressed) frames skip the pass (see the guard in r5_output_grade_apply): an
// SVP/scope-camera frame never reaches the swapchain, so there is no display-bound pixel to grade. The
// pre-grade screenshot/PDA/SVP captures (r5_screenshot.cpp, r5_rendertarget.cpp) read the offscreen target
// directly and still run on such a frame.
//
// Sampling: the swapchain image has COLOR_ATTACHMENT | TRANSFER_DST | TRANSFER_SRC usage and no SAMPLED_BIT, so
// a fullscreen pass cannot sample it. The swapchain is copied (blitted when formats or extents differ) into a
// private scratch target, then the graded result is drawn from the scratch back onto the swapchain as an
// ordinary colour attachment, reopened with DONT_CARE because that draw writes every pixel.
//
// The fullscreen-VS source and the barrier wrapper come from r5_pass_util.h; the compile, blit and
// fixed-function state stay local to this pass.
//
// Lifecycle: the scratch target is sized to HWVK.swapchain_extent and destroyed and recreated whenever that
// extent stops matching, because name-keyed render-target creation returns the stale entry on a size mismatch;
// the per-frame size check is the only resize hook. The compiled shader/pipeline state makes no
// swapchain-format assumption and is created once, lazily, for the process's life. Both are torn down
// explicitly from r5_output_grade_shutdown() while HWVK.device is valid.

#include "stdafx.h"
#include "r5_output_grade.h"
#include "../xrRender/SH_RT.h"   // ref_rt / CRT
#include "../xrRender/SH_Atomic.h" // SVS
#include "../xrRender/Shader.h"  // STextureList
#include "../xrRender/tss_def.h" // SimulatorStates
#include "../xrRenderVK/vkShaderCompiler.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkRenderTarget.h" // RenderScopeVK/RenderTargetsVK, HWVK/FrameLoopVK via vkHW.h
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkLog.h"
#include "r5_create_shader.h" // r5_release_placed_vs (after vkHW.h: the traits header uses HWVK)
#include "r5_pass_util.h"

// Window mode (xrEngine xr_ioc_cmd.cpp): 0 windowed, 1 borderless, 2 fullscreen.
extern u32 g_screenmode;
// Windowed/borderless grading gate, defined in xrRender_console.cpp.
extern int r__vk_grade_windowed;

// R4's CGammaControl state (xr_effgamma.h), held as plain globals because R5 evaluates the transfer function
// in this pass instead of uploading a hardware ramp. Defined here next to the only reader; declared extern in
// r5_device_render.cpp, which owns the only writers (CRenderDeviceRenderR5::setGamma/setBrightness/setContrast).
//
// Defaults are CGammaControl's constructor values (gamma 1, brightness 1, contrast 1, balance white), so an
// install that never touches the video sliders is bit-identical to R4's neutral ramp and the identity fast-out
// in r5_output_grade_apply() skips the pass. Balance has no engine-side setter on either renderer
// (CGammaControl::Balance is unreached from IRenderDeviceRender), so neutral white is its permanent value; it
// is carried as state so the mounted constant keeps R4's shape.
float g_r5_display_gamma = 1.f;
float g_r5_display_brightness = 1.f;
float g_r5_display_contrast = 1.f;
Fvector g_r5_display_balance = {1.f, 1.f, 1.f};

namespace
{
	// The grading transfer function and its constant packing (c_gamma: x = 1/(gamma+EPS), y = brightness/2,
	// z = contrast/2, w = MinConvertedValue; c_gamma_balance: rgb = per-channel balance, w = MaxConvertedValue)
	// must stay identical to R4's CGammaControl LUT generation (xr_effgamma.cpp, DX10/DX11 arm); this pass is its
	// only evaluator. R4 reads Min/MaxConvertedValue from IDXGIOutput::GetGammaControlCapabilities, which Vulkan
	// has no equivalent of, and GenLUT hardcodes G.Scale=1/G.Offset=0, so R4 only ever ships Min=0/Max=1. R5
	// carries the two values as constants rather than hardcoding the remap away.
	LPCSTR g_R5OutputGradePS =
		"Texture2D s_image;\n"
		"sampler smp_nofilter;\n"
		"cbuffer c_output_grade\n"
		"{\n"
		"    //  x = 1/(gamma+EPS), y = brightness/2, z = contrast/2, w = MinConvertedValue.\n"
		"    float4 c_gamma;\n"
		"    //  rgb = per-channel balance, R4's cBalance; w = MaxConvertedValue.\n"
		"    float4 c_gamma_balance;\n"
		"};\n"
		"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
		"//  R4's CGammaControl LUT math, DX10/DX11 arm.\n"
		"float3 r5_display_gamma(float3 img)\n"
		"{\n"
		"    float3 c = (c_gamma.z + 0.5) * pow(saturate(img), c_gamma.x) +\n"
		"               (c_gamma.y - 0.5) * 0.5 - c_gamma.z * 0.5 + 0.25;\n"
		"    c = c_gamma.w + c * (c_gamma_balance.w - c_gamma.w);\n"
		"    c *= c_gamma_balance.xyz;\n"
		"    return clamp(c, c_gamma.w, c_gamma_balance.w);\n"
		"}\n"
		"float4 main(VSOut i) : SV_Target\n"
		"{\n"
		"    return float4(r5_display_gamma(s_image.Sample(smp_nofilter, i.uv).rgb), 1.0);\n"
		"}\n";

	alignas(SVS) char g_vs_storage[sizeof(SVS)];
	SVS* g_vs = nullptr;
	VkShaderModule g_ps = VK_NULL_HANDLE;
	R_constant_table g_table;
	vkState* g_state = nullptr;
	u32 g_img_slot = 0;
	bool g_pipeline_tried = false, g_pipeline_ready = false;

	ref_rt g_rt_scratch;
	STextureList g_tex_list;

	// One-shot lazy compile: on any failure grading stays dropped for the process's life, not retried per frame.
	bool EnsurePipeline()
	{
		if (g_pipeline_tried)
			return g_pipeline_ready;
		g_pipeline_tried = true;

		if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: DXC unavailable, post-UI gamma/brightness/contrast grading will be dropped");
			return false;
		}

		xr_vector<std::pair<shared_str, shared_str>> defines; // neither stage has a single #ifdef

		void* vs_spv = nullptr;
		u32 vs_size = 0;
		xr_string errors;
		HRESULT hr = ShaderCompilerVK.Compile("r5_output_grade_vs", r5_fullscreen_vs_hlsl,
		                                      u32(xr_strlen(r5_fullscreen_vs_hlsl)), "main", "vs_5_0",
		                                      defines, &vs_spv, &vs_size, &errors);
		if (FAILED(hr) || !vs_spv)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: vs compile failed: %s", errors.empty() ? "?" : errors.c_str());
			return false;
		}
		VK_StageReflection vs_stage;
		//	Owned here until g_vs adopts it on success: every early return below destroys it through
		//		HWVK.DestroyShaderModule.
		UniqueVkShaderModule vs_module(HWVK.CreateShaderModule(vs_spv, vs_size, "r5_output_grade_vs"));
		R_constant_table vs_table_discard; // the VS reads nothing but SV_VertexID - no cbuffer to keep
		const bool vs_ok = vs_module &&
		                   vs_table_discard.parse_vk(vs_spv, vs_size, RC_dest_vertex, &vs_stage);
		xr_free(vs_spv);
		if (!vs_ok)
		{
			//	Grading is dropped for the life of the process; vs_module's destructor releases the refused module.
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: vs reflection refused");
			return false;
		}

		void* ps_spv = nullptr;
		u32 ps_size = 0;
		errors.clear();
		hr = ShaderCompilerVK.Compile("r5_output_grade_ps", g_R5OutputGradePS,
		                              u32(xr_strlen(g_R5OutputGradePS)), "main", "ps_5_0",
		                              defines, &ps_spv, &ps_size, &errors);
		if (FAILED(hr) || !ps_spv)
		{
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: ps compile failed: %s", errors.empty() ? "?" : errors.c_str());
			return false;
		}
		VK_StageReflection ps_stage;
		g_ps = HWVK.CreateShaderModule(ps_spv, ps_size, "r5_output_grade_ps");
		const bool ps_ok = g_ps != VK_NULL_HANDLE &&
		                   g_table.parse_vk(ps_spv, ps_size, RC_dest_pixel, &ps_stage);
		xr_free(ps_spv);
		if (!ps_ok)
		{
			//	g_ps must not stay published for r5_output_grade_apply's readiness check; the VS is released by
			//			vs_module's destructor (g_vs has not adopted it yet).
			if (g_ps != VK_NULL_HANDLE)
			{
				HWVK.DestroyShaderModule(g_ps);
				g_ps = VK_NULL_HANDLE;
			}
			g_table.clear();
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: ps reflection refused");
			return false;
		}

		const R_constant* c_smp = g_table.get("smp_nofilter");
		const R_constant* c_img = g_table.get("s_image");
		if (!c_smp || !c_img)
		{
			//	vs_module and g_ps are both unpublished on this path: g_ps would otherwise survive with
			//			g_pipeline_ready == false until shutdown.
			HWVK.DestroyShaderModule(g_ps);
			g_ps = VK_NULL_HANDLE;
			g_table.clear();
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: sampler/texture missing from reflection");
			return false;
		}
		g_img_slot = u32(c_img->samp.index);

		// Fixed-function tail: no depth/stencil, no cull, no blend (the pass overwrites every pixel it touches).
		// smp_nofilter is POINT/CLAMP because the scratch target and the swapchain have the same extent.
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		const u32 smp_slot = u32(c_smp->samp.index);
		code.set_SAMP(smp_slot, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		code.set_SAMP(smp_slot, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
		code.set_SAMP(smp_slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(smp_slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(smp_slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		g_state = vkState::Create(code);
		if (!g_state)
		{
			//	vs_module is released by its destructor; drop the pixel module too so a failed create publishes nothing.
			HWVK.DestroyShaderModule(g_ps);
			g_ps = VK_NULL_HANDLE;
			g_table.clear();
			RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: state creation failed");
			return false;
		}

		// Placement-new into static storage, never registered with the resource manager: `unmanaged` makes ~SVS
		// skip DEV->_DeleteVS, and r5_output_grade_shutdown destroys it explicitly.
		g_vs = new (g_vs_storage) SVS();
		g_vs->unmanaged = true;
		g_vs->vs = (ID3DVertexShader*)vs_module.release();
		g_vs->signature = std::move(vs_stage.inputs);
		g_vs->set_name("r5_output_grade_vs");

		g_pipeline_ready = true;
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "VK output grade: pipeline ready");
		return true;
	}
} // namespace

void r5_output_grade_apply()
{
	if (!FrameLoopVK.m_frame_valid)
		return;

	//	Presentation-only: an offscreen (SVP/scope-camera-suppressed) frame never reaches the swapchain, so there
	//	is no scanned-out pixel to grade (see the file header).
	if (FrameLoopVK.m_offscreen_active)
		return;

	//	HDR10 swapchain (A2B10G10R10 + ST.2084): the pixels already carry PQ codes, written by postprocess.ps and
	//	the HUD shaders through HDR10_ToDisplay_*. This pass emulates R4's SetGammaControl ramp (an SDR display-gamma
	//	curve); a pow/scale on PQ code values is not a gamma correction and would corrupt them. Keyed on the
	//	negotiated swapchain (never the raw cvar). It also keeps the 8-bit scratch off the HDR path: with this
	//	early-out the converting blit between the B8G8R8A8 scratch and a 10-bit swapchain is unreachable.
	if (HWVK.hdr10_active())
		return;

	//	Window-mode gate. R4 grades through IDXGIOutput::SetGammaControl, which DXGI honours only in fullscreen,
	//	so windowed and borderless frames are ungraded on DX11. r__vk_grade_windowed 0 (default) reproduces that:
	//	the pass is skipped, leaving the swapchain as rendered, which is what the identity grade would produce. 1
	//	restores grading in windowed/borderless. Fullscreen is always graded.
	if (2 != g_screenmode && 0 == r__vk_grade_windowed)
		return;

	// Identity short-circuit: R4's hardware ramp is a no-op at these values too, and balance has no setter
	// anywhere in the engine, so it needs no check. Skips the blit and the draw rather than copy the swapchain
	// onto itself.
	if (1.f == g_r5_display_gamma && 1.f == g_r5_display_brightness && 1.f == g_r5_display_contrast)
		return;

	if (!EnsurePipeline())
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	const VkImageView active_view = FrameLoopVK.ActiveColorView();
	VkImage swap = FrameLoopVK.ActiveColorImage();
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == swap)
		return;

	const VkExtent2D active_extent = RenderTargetsVK.ExtentOf(active_view);
	const u32 w = active_extent.width, h = active_extent.height;
	if (0 == w || 0 == h)
		return;

	// Destroy+recreate on a size mismatch: name-keyed render-target creation alone returns the stale entry.
	if (!g_rt_scratch || !g_rt_scratch->pRT || g_rt_scratch->dwWidth != w || g_rt_scratch->dwHeight != h)
	{
		g_rt_scratch.destroy();
		//	The $user$ prefix is load-bearing: the texture loader skips the disk path only for $user$/"$null" names;
		//		any other name reaches the file loader, fails, and CTexture substitutes its not-existing-texture stand-in,
		//		which this pass would paint over the swapchain on every graded frame.
		g_rt_scratch.create("$user$output_grade_scratch", w, h, D3DFMT_A8R8G8B8);
		if (!g_rt_scratch || !g_rt_scratch->pRT)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated, "VK output grade: scratch target unavailable, post-UI gamma grading dropped this frame");
			return;
		}
	}
	VkImage scratch = RenderTargetsVK.ImageOf((VkImageView)g_rt_scratch->pRT);
	if (VK_NULL_HANDLE == scratch)
		return;

	//	Nothing may have drawn this frame, in which case the deferred frame clear is still pending and the
	//		swapchain image is undefined: open it (taking the clear) and close it before it is read. No-op otherwise.
	FrameLoopVK.OpenPendingFrameScope();
	RenderScopeVK.End(cmd);

	// Swapchain as source, scratch as destination with UNDEFINED in and SHADER_READ_ONLY out: the scratch's prior
	// content is irrelevant, this copy overwrites every texel that is graded.
	//
	// The scratch barrier keeps the swapchain side's source stages (not NONE): the scratch was sampled by the
	// previous frame's grade draw, so UNDEFINED -> TRANSFER_DST is a write-after-read against that fragment read
	// and needs the execution dependency; the image's first-use transition is an asynchronous upload
	// (VK_RenderTargets::InitialTransition), so no frame can claim "no prior access" either.
	const r5_transfer_side swap_side{swap, w, h,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		// READ | WRITE, not WRITE alone: SetFrameTarget below reopens with LOAD and no vkCmdBeginRendering runs on
		// this image in between, so the reopen's read of the still-ungraded backbuffer must be visible to this
		// barrier.
		VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
	// Same format and extent (the normal case: the scratch is B8G8R8A8_UNORM at the swapchain's extent, and the
	// SDR swapchain pick is that format): a plain texel copy. Anything else keeps the converting blit.
	const bool use_copy = RenderTargetsVK.FormatOf((VkImageView)g_rt_scratch->pRT) == HWVK.swapchain_format &&
	                      HWVK.swapchain_extent.width == w && HWVK.swapchain_extent.height == h;
	r5_pass_transfer(cmd, swap_side,
		{scratch, w, h, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		 swap_side.stage_before, swap_side.stage_after, 0, VK_ACCESS_2_SHADER_READ_BIT},
		use_copy);

	// Reopen with no clear and, when provable, DONT_CARE: the fullscreen triangle overwrites every pixel (no
	// blend, no depth/stencil attachment, an opaque pixel body with no discard, a full-target viewport since the
	// checks here refuse a live viewport override). A live scissor would clip the draw and leave the rest
	// undefined, so it keeps LOAD. SetFrameTarget consumes the latch, so it cannot leak.
	if (!RCache.m_scissor_enabled)
	{
		const Fvector2& vp_override = RCache.get_ViewportSizeOverride();
		if (!(vp_override.x > 0.f && vp_override.y > 0.f))
			FrameLoopVK.DiscardNextOpen();
	}
	RenderScopeVK.SetFrameTarget(cmd, active_view, active_extent, 0.f, 0.f, 0.f, FALSE);

	if (g_tex_list.empty())
		g_tex_list.push_back(std::make_pair(g_img_slot, g_rt_scratch->pTexture));
	else
		g_tex_list[0].second = g_rt_scratch->pTexture;

	RCache.set_States(g_state);
	RCache.set_VS(g_vs);
	RCache.set_PS((ID3DPixelShader*)g_ps, "r5_output_grade_ps");
	RCache.set_Constants(&g_table);
	RCache.set_Textures(&g_tex_list);
	// EPS is xrCore's 1e-5 constant, the same guard R4's gamma divide uses. Min/MaxConvertedValue are the DXGI
	// standard-SDR range and the only one R4's GenLUT exercises (see the shader comment above); R5 has no DXGI
	// object to query.
	const float kMinConvertedValue = 0.f, kMaxConvertedValue = 1.f;
	RCache.set_c("c_gamma", 1.f / (g_r5_display_gamma + EPS),
	             g_r5_display_brightness * 0.5f, g_r5_display_contrast * 0.5f, kMinConvertedValue);
	RCache.set_c("c_gamma_balance", g_r5_display_balance.x, g_r5_display_balance.y,
	             g_r5_display_balance.z, kMaxConvertedValue);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 1);

	// Left open on purpose: the caller's EndFrame() closes the open rendering scope on cmd and submits/presents,
	// the contract every other fullscreen pass here relies on.
}

void r5_output_grade_shutdown()
{
	//	g_vs is placement-constructed and never destructed, so the helper releases its module and member
	//		allocations by hand.
	r5_release_placed_vs(g_vs);
	if (g_ps)
	{
		HWVK.DestroyShaderModule(g_ps);
		g_ps = VK_NULL_HANDLE;
	}
	g_table.clear();
	//	Released after both modules above are gone: the pipeline cache keys on module uids, so every entry naming
	//		this state was purged with them and a later vkState at the same address cannot match one. RCache was
	//		invalidated by the caller.
	if (g_state)
	{
		g_state->Release();
		g_state = nullptr;
	}
	g_tex_list.clear();
	g_rt_scratch.destroy();
	g_pipeline_tried = false;
	g_pipeline_ready = false;
}
