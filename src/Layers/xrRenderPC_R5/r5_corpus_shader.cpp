// r5_corpus_shader.cpp - standard binder attach/verify for reflected tables and
// the direct corpus shader load. Contract in r5_corpus_shader.h.

#include "stdafx.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "r5_corpus_shader.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderVK/vkDebugGate.h" // RenderDebug::Enabled
#include "../xrRenderVK/vkConstantTable.h"
// DEV: the standard-binder attach below consults the same per-renderer setup list
// CBlender_Compile::SetMapping walks.
#include "../xrRender/dxRenderDeviceRender.h"

//////////////////////////////////////////////////////////////////////////
// Standard constant binders for a REFLECTED table. Contract in r5_corpus_shader.h.
//
// A table built from SPIR-V has never been through a blender pass, so every R_constant in
// it has handler == nullptr and CBackend::set_Constants has nothing to call. Routing
// through CBlender_Compile::ApplyStandardMapping reuses the engine's one name->handler
// registry (the static list plus DEV's per-renderer setup list) instead of growing a second.

// TRUE when the per-renderer setup list carries `name`. The list is registered by
// CRender::create, which runs after device Create(), so a table reflected before then
// legitimately has no binder for anything on it yet.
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

// RenderDebug::Enabled() invariant, declared in r5_corpus_shader.h: a reflected name the
// standard mapping owns must carry a handler by the time its table is complete. A null
// handler is a silent defect on screen (stale matrices from m_inv_V, a wrong NDC map from
// screen_res, a collapsed view-space reconstruction from pos_decompression_params), so it
// is named at load time.
//
// Not run from r5_attach_standard_binders: that runs once per STAGE, and a table whose
// stages are still arriving would report the same name on every merge.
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
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "  ! %s: reflected %s has no binder - it will read the previous draw's value", who, name);
	}

	const LPCSTR pos_decompress = "pos_decompression_params";
	const R_constant* C = table.get(pos_decompress);
	if (C && !C->handler)
	{
		if (r5_binder_registered(pos_decompress))
		{
			++violations;
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "  ! %s: reflected %s has no binder - view-space position reconstruction will collapse",
			    who, pos_decompress);
		}
		else
			RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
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
// The include-closure manifest names the cached .spv for this (source, name, defines,
// entry, profile) without the DXC preprocess, so a first use after a restart does not
// stall on it. A miss, a stale include or an unreadable .spv falls through to Prepare.
//
// `entry` and the trailing options exist for the background recipe pass, which must produce
// what a main-thread request would: `flush_manifest` false leaves the manifest write to the
// pass (one write per batch), `out_compiled` reports whether DXC ran, and `out_environmental`
// the failure code when it was the compiler's or an I/O step's rather than the source's
// (R5_IsEnvironmentalFailure), S_OK otherwise.
// that merely fails to compile reports S_OK.
static bool r5_acquire_spv(LPCSTR name, LPCSTR target, LPCSTR entry, IReader* file,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           void*& out_spv, u32& out_size, xr_string& out_error,
                           bool flush_manifest, bool* out_compiled, HRESULT* out_environmental)
{
	if (out_compiled)
		*out_compiled = false;
	if (out_environmental)
		*out_environmental = S_OK;
	out_spv = nullptr;
	out_size = 0;
	out_error.clear();

	xr_string cacheKey;
	u64 fastKey = 0;
	if (VK_ShaderCache::LookupPrepared(name, (LPCSTR)file->pointer(), file->length(), entry, target,
	                                   defines, fastKey, cacheKey))
		out_spv = VK_ShaderCache::Load(cacheKey.c_str(), out_size);
	if (out_spv)
		return true;

	xr_string prepared, prepErrors;
	VK_IncludeClosure closure;
	const HRESULT hr_prep = ShaderCompilerVK.Prepare(name, (LPCSTR)file->pointer(), file->length(),
	                                                 entry, target, defines, prepared, &prepErrors, &closure);
	if (FAILED(hr_prep))
	{
		out_error = prepErrors.empty() ? "compile failed" : prepErrors;
		if (out_environmental)
			*out_environmental = R5_IsEnvironmentalFailure(hr_prep) ? hr_prep : S_OK;
		return false;
	}

	cacheKey.clear();
	VK_ShaderCache::ComputeKey(prepared.c_str(), (UINT)prepared.size(), entry, target, defines, cacheKey);
	out_spv = VK_ShaderCache::Load(cacheKey.c_str(), out_size);
	if (!out_spv)
	{
		xr_string errors;
		const HRESULT hr = ShaderCompilerVK.CompilePrepared(name, prepared.c_str(), (UINT)prepared.size(),
		                                                    entry, target, &out_spv, &out_size, &errors);
		if (FAILED(hr) || !out_spv)
		{
			out_spv = nullptr;
			out_size = 0;
			out_error = errors.empty() ? "compile failed" : errors;
			if (out_environmental)
				*out_environmental = R5_IsEnvironmentalFailure(hr) ? hr : S_OK;
			return false;
		}
		VK_ShaderCache::Store(cacheKey.c_str(), out_spv, out_size);
		if (out_compiled)
			*out_compiled = true;
	}

	//	The .spv for cacheKey is on disk now, so the next start can skip Prepare. Written
	//	here because nothing else flushes a record made outside shader_compile.
	VK_ShaderCache::RecordPrepared(fastKey, cacheKey, closure);
	if (flush_manifest)
		VK_ShaderCache::FlushManifest();
	return true;
}

bool r5_corpus_acquire_spv(LPCSTR name, LPCSTR target, IReader* file,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           void*& out_spv, u32& out_size, xr_string& out_error, LPCSTR ext)
{
	if (!r5_acquire_spv(name, target, "main", file, defines, out_spv, out_size, out_error, true, nullptr, nullptr))
		return false;
	//	Only a request that produced SPIR-V is worth asking for again.
	VK_ShaderCache::RecordRecipe(name, name, ext, target, "main", defines);
	return true;
}

//////////////////////////////////////////////////////////////////////////
// Background recipe pass: VK_ShaderCache walks the recorded requests on its own
// low-priority thread and calls r5_recipe_compile per recipe. Contract in
// r5_corpus_shader.h.
//
// It runs the main thread's own acquisition (r5_acquire_spv, as r5_corpus_acquire_spv does
// and CRender::shader_compile does through the same VK_ShaderCache and ShaderCompilerVK
// calls) on the same source bytes (opened off $game_shaders$ so MO2/overlay order picks the
// body), name, entry, target and define pairs, so the SPIR-V and cache entries it leaves are
// the ones the main thread would have written.
//
// Thread safety: runs on the recipe thread, concurrently with the main thread and the
// prewarm/PPL workers. ShaderCompilerVK.Prepare/CompilePrepared are callable from any thread
// (each thread owns its DXC pair; the module lock is held shared per call, see
// vkShaderCompiler.h). VK_ShaderCache's tables are leaf-locked and .spv/manifest writes are
// atomic renames. Nothing here touches the device, the resource manager or render state. A
// main-thread request for a shader this thread is compiling compiles it a second time (each
// Store is a whole-file rename of identical bytes); that is accepted over serialising the two.

// Opens the recipe's source the way its original caller did: r3\<source><ext>
// under $game_shaders$. A resource-manager shader whose name carried the
// skinning suffix ("<name>_<n>") is opened as the unsuffixed file, as
// CResourceManager::_CreateVS does.
static IReader* r5_recipe_open_source(const VK_ShaderRecipe& recipe)
{
	string_path rel, full;
	const auto open = [&](LPCSTR source) -> IReader*
	{
		xr_strcpy(rel, "r3\\");
		xr_strcat(rel, source);
		if (!FS.exist(full, "$game_shaders$", rel, recipe.ext.c_str()))
			return nullptr;
		return FS.r_open(full);
	};

	if (IReader* file = open(recipe.source.c_str()))
		return file;
	const size_t n = recipe.source.size();
	if (n > 2 && recipe.source[n - 2] == '_' && recipe.source[n - 1] >= '0' && recipe.source[n - 1] <= '9' &&
	    recipe.source.find('(') == xr_string::npos)
		return open(recipe.source.substr(0, n - 2).c_str());
	return nullptr;
}

static VK_RecipeResult r5_recipe_compile(const VK_ShaderRecipe& recipe)
{
	if (!ShaderCompilerVK.IsLoaded())
		return VK_RecipeResult::Aborted;

	IReader* file = r5_recipe_open_source(recipe);
	if (!file)
		return VK_RecipeResult::SourceMissing;

	xr_vector<std::pair<shared_str, shared_str>> defines;
	defines.reserve(recipe.defines->size());
	for (const auto& d : *recipe.defines)
		defines.emplace_back(shared_str(d.first.c_str()), shared_str(d.second.c_str()));

	//	Cheap answer first: the manifest names the .spv under the current key and the file
	//	is there, so there is nothing to do.
	{
		u64 fastKey = 0;
		xr_string cacheKey;
		if (VK_ShaderCache::LookupPrepared(recipe.name.c_str(), (LPCSTR)file->pointer(), file->length(),
		                                   recipe.entry.c_str(), recipe.target.c_str(), defines, fastKey, cacheKey) &&
		    VK_ShaderCache::Contains(cacheKey.c_str()))
		{
			FS.r_close(file);
			return VK_RecipeResult::Cached;
		}
	}

	void* spv = nullptr;
	u32 spvSize = 0;
	xr_string error;
	bool compiled = false;
	HRESULT environmental = S_OK;
	bool ok;
	{
		PROF_EVENT_DYNAMIC(recipe.name.c_str());
		ok = r5_acquire_spv(recipe.name.c_str(), recipe.target.c_str(), recipe.entry.c_str(), file, defines, spv,
		                    spvSize, error, false, &compiled, &environmental);
	}
	FS.r_close(file);
	//	Load() parks the module it just reflected in a per-thread slot for the
	//	Parse that normally follows; nothing follows here.
	VK_ConstantTable::StashModule(nullptr);
	xr_free(spv);

	if (ok)
		return compiled ? VK_RecipeResult::Compiled : VK_RecipeResult::Cached;
	//	A compiler torn down under us is not this shader's fault.
	if (!ShaderCompilerVK.IsLoaded())
		return VK_RecipeResult::Aborted;

	//	One line, first line of the diagnostic only: DXC text can run to pages.
	const size_t eol = error.find('\n');
	if (eol != xr_string::npos)
		error.resize(eol);
	if (error.size() > 200)
		error.resize(200);
	//	Not the source's fault (no DXC instance, out of memory, an unreadable include, a DXC
	//	older than the one that recorded it): the recipe stays and is retried. A healthy
	//	compiler declining this one shader (storage image without a format) is also kept, but
	//	counted apart: the compiler already logged the first refusal.
	if (R5_IsUnsupportedByCompiler(environmental))
		return VK_RecipeResult::Unsupported;
	if (FAILED(environmental))
	{
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK recipes: %s (%s) not rebuilt, compiler or I/O failure - keeping it: %s", recipe.name.c_str(),
		    recipe.target.c_str(), error.c_str());
		return VK_RecipeResult::Transient;
	}
	RendererLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK recipes: %s (%s) does not compile, dropping it: %s", recipe.name.c_str(), recipe.target.c_str(),
	    error.c_str());
	return VK_RecipeResult::Failed;
}

void r5_shader_recipes_start_background()
{
	//	Never initialises the compiler: a level load that got here without one has
	//	no shaders to speak of, and starting DXC from a background request would
	//	race the teardown that ends it.
	if (ShaderCompilerVK.IsLoaded())
		VK_ShaderCache::StartRecipeWarm(&r5_recipe_compile);
}

//////////////////////////////////////////////////////////////////////////
// The one compile path for a DEPLOYED corpus shader: r3\<name><ext> off $game_shaders$
// (whatever body the VFS/overlay order resolves to), handing back the module plus its
// reflection merged into `table`. Declared in r5_corpus_shader.h.
//
// Not routed through create_shader_vk: that fills an SVS/SPS owned by a CResourceManager
// shader map, and the callers here (R5's corpus passes) hold caller-owned
// VkShaderModules. On every failure `out_module` is VK_NULL_HANDLE: a module
// this call created but could not reflect is destroyed here.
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
		//	Direct corpus loads fail closed. R4's ResourceManager substitutes stub_default for
		//	a missing source, which is only safe for the resource manager's expected
		//	interface: this loader's reflection feeds a caller-owned vertex layout and
		//	pipeline, and a generic stub can have incompatible varyings.
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "  - %s%s not in this install (direct corpus load refused)", name, ext);
		return false;
	}

	IReader* file = FS.r_open(full);
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: source could not be opened (direct corpus load refused)", name, ext);
		return false;
	}

	void* spv = nullptr;
	u32 spvSize = 0;
	xr_string acquireError;
	const bool have_spv = r5_corpus_acquire_spv(name, target, file, defines, spv, spvSize, acquireError, ext);
	FS.r_close(file);
	if (!have_spv)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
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
		//	Attach the standard handlers (as R4 does before publishing a constant table) to
		//	every name this stage merged in and every name an earlier stage merged into the
		//	same table; names an earlier stage already bound keep their handler.
		r5_attach_standard_binders(table);
	}
	else
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: module or reflection", name, ext);
	}

	xr_free(spv);
	return ok;
}
