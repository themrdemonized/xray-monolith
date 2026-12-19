// r5_corpus_shader.cpp - standard binder attach/verify for reflected tables and
// the direct corpus shader load. Contract in r5_corpus_shader.h.

#include "stdafx.h"
#include "r5_stubs.h"
#include "r5_stubs_internal.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "r5_create_shader.h"
#include "r5_corpus_shader.h"
#include "r5_rendertarget.h"
#include "r5_hdr10_screenshot.h" // r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra - HDR10 screenshots
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe quality/scale clamps
#include "r5_bus_buffers.h"
#include "r5_bus_readback.h"
#include "r5_bus_textures.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_bus_passes.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkVertexLayout.h"
#include "../xrRenderVK/vkConstantRing.h"
#include "../xrRenderVK/vkIndirectRing.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkPipeline.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_tasks_resume/_stop_and_wait
#include "../xrRenderVK/vkResidency.h" // r5_vk_residency_resume/_stop_and_wait/_tick
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRender/FVF.h"
// DEV: the one CResourceManager accessor the shared layer reaches through, so
// the standard-binder attach below consults the SAME per-renderer setup list
// CBlender_Compile::SetMapping walks.
#include "../xrRender/dxRenderDeviceRender.h"
#include "r5_debug_render.h"
#include "r5_output_grade.h"
#include "../xrRender/xrRender_console.h"
//	CDetailManager is a complete type here because the frame heartbeat reports
//	its live batch size and visible slot count.
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"

//////////////////////////////////////////////////////////////////////////
// Standard constant binders for a REFLECTED table. Contract in
// r5_corpus_shader.h.
//
// A table R5 builds from SPIR-V has never been through a blender pass, so every
// R_constant in it carries handler == nullptr and CBackend::set_Constants has
// nothing to call: the shader then reads whatever the previous draw left in the
// ring. Routing through CBlender_Compile::ApplyStandardMapping reuses the one
// name->handler registry the engine has - the static list plus DEV's
// per-renderer setup list - instead of R5 growing a second one.

// TRUE when the per-renderer setup list carries `name`. Only the -dxdebug
// invariant below needs this: the list is registered by CRender::create, which
// runs after device Create(), so a table reflected before then legitimately has
// no binder for anything on it yet.
static bool r5_binder_registered(LPCSTR name)
{
	if (!DEV)
		return false;
	for (const auto& cs : DEV->v_constant_setup)
		if (0 == xr_strcmp(cs.first.c_str(), name))
			return true;
	return false;
}

// -dxdebug invariant, declared in r5_corpus_shader.h: a reflected name the
// standard mapping owns must carry a handler by the time its table is complete.
// A null handler there is a silent defect on screen - stale camera-space
// matrices from m_inv_V, a wrong NDC map from screen_res, a collapsed
// view-space reconstruction from pos_decompression_params - so it is named at
// load time instead.
//
// m_inv_V and screen_res are in the static registry, so a reflected one is
// always required. pos_decompression_params comes from the per-renderer list and
// is only required once that list carries it.
//
// Deliberately NOT run from r5_attach_standard_binders: attaching happens once
// per STAGE, and a table whose stages are still arriving would report the same
// name again on every merge. The caller that knows a table is complete runs this
// exactly once.
u32 r5_verify_standard_binders(R_constant_table& table, LPCSTR who)
{
	if (!RenderDebug::Enabled())
		return 0;

	static const LPCSTR always_registered[] = {"m_inv_V", "screen_res"};
	u32 violations = 0;

	for (LPCSTR name : always_registered)
	{
		const R_constant* C = table.get(name);
		if (!C || C->handler)
			continue;
		++violations;
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! %s: reflected %s has no binder - it will read the previous draw's value", who, name);
	}

	const LPCSTR pos_decompress = "pos_decompression_params";
	const R_constant* C = table.get(pos_decompress);
	if (C && !C->handler)
	{
		if (r5_binder_registered(pos_decompress))
		{
			++violations;
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  ! %s: reflected %s has no binder - view-space position reconstruction will collapse",
			    who, pos_decompress);
		}
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "  ~ %s: %s reflected before its binder is registered", who, pos_decompress);
	}

	return violations;
}

void r5_attach_standard_binders(R_constant_table& table)
{
	CBlender_Compile::ApplyStandardMapping(table);
}

//////////////////////////////////////////////////////////////////////////
// SPIR-V for one already-opened corpus source. Declared in r5_corpus_shader.h.
//
// Warm path, as CRender::shader_compile: the include-closure manifest names
// the cached .spv for this (source, name, defines, entry, profile) without
// the DXC preprocess, so a first use after a restart does not stall on it.
// A miss, a stale include or an unreadable .spv falls through to Prepare.
bool r5_corpus_acquire_spv(LPCSTR name, LPCSTR target, IReader* file,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           void*& out_spv, u32& out_size, xr_string& out_error)
{
	out_spv = nullptr;
	out_size = 0;
	out_error.clear();

	xr_string cacheKey;
	u64 fastKey = 0;
	if (VK_ShaderCache::LookupPrepared(name, (LPCSTR)file->pointer(), file->length(), "main", target,
	                                   defines, fastKey, cacheKey))
		out_spv = VK_ShaderCache::Load(cacheKey.c_str(), out_size);
	if (out_spv)
		return true;

	xr_string prepared, prepErrors;
	VK_IncludeClosure closure;
	const HRESULT hr_prep = ShaderCompilerVK.Prepare(name, (LPCSTR)file->pointer(), file->length(),
	                                                 "main", target, defines, prepared, &prepErrors, &closure);
	if (FAILED(hr_prep))
	{
		out_error = prepErrors.empty() ? "compile failed" : prepErrors;
		return false;
	}

	cacheKey.clear();
	VK_ShaderCache::ComputeKey(prepared.c_str(), (UINT)prepared.size(), "main", target, defines, cacheKey);
	out_spv = VK_ShaderCache::Load(cacheKey.c_str(), out_size);
	if (!out_spv)
	{
		xr_string errors;
		const HRESULT hr = ShaderCompilerVK.CompilePrepared(name, prepared.c_str(), (UINT)prepared.size(),
		                                                    "main", target, &out_spv, &out_size, &errors);
		if (FAILED(hr) || !out_spv)
		{
			out_spv = nullptr;
			out_size = 0;
			out_error = errors.empty() ? "compile failed" : errors;
			return false;
		}
		VK_ShaderCache::Store(cacheKey.c_str(), out_spv, out_size);
	}

	//	The .spv for cacheKey is on disk now, so the next start can skip Prepare.
	//	Written here because nothing else flushes a record made outside
	//	shader_compile before the process ends.
	VK_ShaderCache::RecordPrepared(fastKey, cacheKey, closure);
	VK_ShaderCache::FlushManifest();
	return true;
}

//////////////////////////////////////////////////////////////////////////
// The one compile path for a DEPLOYED corpus shader - r3\<name><ext> off
// $game_shaders$, i.e. whatever body the VFS/overlay order resolves to -
// handing back the module plus its reflection, merged into `table`.
// Declared in r5_corpus_shader.h; contract documented there.
//
// Deliberately not routed through create_shader_vk: that fills an SVS/SPS
// owned by a CResourceManager shader map, and the callers here (the -dxdebug
// self-test, the corpus passes) hold caller-owned VkShaderModules instead.
// On every failure return `out_module` is VK_NULL_HANDLE: a module this call
// created but could not reflect is destroyed here, never handed back.
bool r5_corpus_shader_load(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           VkShaderModule& out_module, R_constant_table& table,
                           VK_StageReflection& out_stage)
{
	out_module = VK_NULL_HANDLE;
	string_path rel, full;
	xr_strcpy(rel, "r3\\");
	xr_strcat(rel, name);
	if (!FS.exist(full, "$game_shaders$", rel, ext))
	{
		//	Direct corpus loads fail closed. R4's ResourceManager fallback
		//	remains separate: its stub_default replacement is only safe for
		//	the resource-manager's expected interface, while this loader's
		//	reflection feeds a caller-owned vertex layout and pipeline. A
		//	generic stub can have incompatible varyings, so substituting it
		//	would turn a missing source into a malformed/partial pipeline.
		VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "  - %s%s not in this install (direct corpus load refused)", name, ext);
		return false;
	}

	IReader* file = FS.r_open(full);
	if (!file)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: source could not be opened (direct corpus load refused)", name, ext);
		return false;
	}

	void* spv = nullptr;
	u32 spvSize = 0;
	xr_string acquireError;
	const bool have_spv = r5_corpus_acquire_spv(name, target, file, defines, spv, spvSize, acquireError);
	FS.r_close(file);
	if (!have_spv)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: %s", name, ext, acquireError.c_str());
		return false;
	}

	out_module = HWVK.CreateShaderModule(spv, spvSize, name);
	const bool ok = (VK_NULL_HANDLE != out_module) && !!table.parse_vk(spv, spvSize, stage, &out_stage);
	if (!ok && VK_NULL_HANDLE != out_module)
	{
		HWVK.DestroyShaderModule(out_module);
		out_module = VK_NULL_HANDLE;
	}
	if (ok)
	{
		//	Every name this stage just merged in - and every name an earlier
		//	stage merged into the same table - gets the handler R4 attaches
		//	before publishing a constant table. Re-run per stage rather than
		//	once per pass because a merge only reaches names already present:
		//	re-applying is idempotent, so the names an earlier stage bound keep
		//	the handler they already have.
		r5_attach_standard_binders(table);
	}
	else
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: module or reflection", name, ext);
	}

	xr_free(spv);
	return ok;
}
