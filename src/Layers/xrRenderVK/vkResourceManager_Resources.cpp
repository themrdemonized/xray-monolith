// vkResourceManager_Resources.cpp : CResourceManager's per-API resource factories under
// USE_VK. Counterpart of dx10ResourceManager_Resources.cpp, following the house pattern of
// one such file per API rather than arms in the shared one (the D3D9 flavour lives in
// xrRender/ResourceManager_Resources.cpp and neither builds into R5).
//
// The API-neutral factories (matrices, constants, the texture/matrix/constant lists, texture
// lookup and removal) are shared with the D3D files through
// xrRender/ResourceManagerFactories.h; what is left here is VK-specific.
//
// Differences from the dx10 file, all forced:
//  - the D3DX9 declaration helpers (D3DXGetDeclLength / GetDeclVertexSize /
//    DeclaratorFromFVF) are reimplemented locally; R5 links no d3dx9
//  - _CreateDecl stores only dcl_code: the input layout is baked into the pipeline
//    (SDeclaration's VK arm, SH_Atomic.h)
//  - no _CreateConstantBuffer / _CreateInputSignature: both are D3D constructs with no VK
//    counterpart (constant ring and reflected semantics instead)

#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/ResourceManager.h"
#include "../xrRender/ResourceManagerFactories.h"
#include "../xrRender/tss.h"
#include "../xrRender/blenders/blender.h"
#include "../xrRender/blenders/blender_recorder.h"
#include "../xrRender/ShaderResourceTraits.h"
#include "vkSH_Texture.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV - r5_texture_prefetch_adopt's deferred-load check
#include "vkResidency.h" // r5_vk_residency_below_content
#include "vkVertexDecl.h" // r5_decl_length / r5_decl_vertex_size defaults and R5_DECL_CAPACITY
#include "../../xrEngine/x_ray.h"
#include "../../xrEngine/shader_bus.h" // ShaderBus::count_pass_texture

void fix_texture_name(LPSTR fn);

// d3dx9mesh.h's constant; R5 pulls no D3DX header. One past the longest legal
// declaration (MAXD3DDECLLENGTH elements + the END marker).
#ifndef MAX_FVF_DECL_SIZE
#define MAX_FVF_DECL_SIZE (MAXD3DDECLLENGTH + 1)
#endif

//--------------------------------------------------------------------------------------------------------------
SHS* CResourceManager::_CreateHS(LPCSTR Name)
{
	return CreateShader<SHS>(Name);
}

void CResourceManager::_DeleteHS(const SHS* HS)
{
	DestroyShader(HS);
}

SDS* CResourceManager::_CreateDS(LPCSTR Name)
{
	return CreateShader<SDS>(Name);
}

void CResourceManager::_DeleteDS(const SDS* DS)
{
	DestroyShader(DS);
}

SCS* CResourceManager::_CreateCS(LPCSTR Name)
{
	return CreateShader<SCS>(Name);
}

void CResourceManager::_DeleteCS(const SCS* CS)
{
	DestroyShader(CS);
}

//--------------------------------------------------------------------------------------------------------------
using resource_factory::reclaim;

struct FactoryLog
{
	static void NotFound(const char* kind)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"ERROR: Failed to find %s", kind);
	}
	static void NotFound(const char* kind, const char* name)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"ERROR: Failed to find %s '%s'", kind, name);
	}
};

//--------------------------------------------------------------------------------------------------------------
// Shutdown-only sweep; see the declaration. The maps stay populated - only the
// GPU objects go, so a ref_shader destructing after the device finds a null
// handle and a still-registered CPU-side record to reclaim.
void CResourceManager::_ReleaseHWShaders()
{
	//	Through VK_HW::DestroyShaderModule, not vkDestroyShaderModule: it drops
	//	the module's identity record, retires every pipeline built from it and
	//	defers the destroy while a pipeline build is in flight. Those take their
	//	own locks, so the handles are collected under creationGuard and
	//	destroyed after it is dropped (same rule as _CreateVS's duplicate).
	xr_vector<VkShaderModule> doomed;
	auto take = [&doomed](VkShaderModule& m)
	{
		if (m)
		{
			doomed.push_back(m);
			m = VK_NULL_HANDLE;
		}
	};

	{
		xrCriticalSectionGuard guard(creationGuard);
		for (auto& kv : m_vs) take((VkShaderModule&)kv.second->vs);
		for (auto& kv : m_ps) take((VkShaderModule&)kv.second->ps);
		for (auto& kv : m_gs) take((VkShaderModule&)kv.second->gs);
		for (auto& kv : m_hs) take((VkShaderModule&)kv.second->sh);
		for (auto& kv : m_ds) take((VkShaderModule&)kv.second->sh);
		for (auto& kv : m_cs) take((VkShaderModule&)kv.second->sh);
	}
	for (VkShaderModule m : doomed)
		HWVK.DestroyShaderModule(m);
}

//--------------------------------------------------------------------------------------------------------------
SState* CResourceManager::_CreateState(SimulatorStates& state_code)
{
	xrCriticalSectionGuard guard(creationGuard);

	// Search equal state-code
	for (u32 it = 0; it < v_states.size(); it++)
	{
		SState* C = v_states[it];
		SimulatorStates& base = C->state_code;
		if (base.equal(state_code)) return C;
	}

	// Create New
	v_states.push_back(xr_new<SState>());
	v_states.back()->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	// ID3DState is vkState here (vkCommonTypes.h); the pipeline cache keys on
	// its uid, so the dedup above keeps one pipeline set per distinct state.
	v_states.back()->state = ID3DState::Create(state_code);
	v_states.back()->state_code = state_code;
	// Shader bus object-mask classification; mirrors dx10ResourceManager_Resources.cpp.
	const bool blend = state_code.get_RS(D3DRS_ALPHABLENDENABLE, FALSE) != FALSE;
	const u32 dst = state_code.get_RS(D3DRS_DESTBLEND, D3DBLEND_ZERO);
	v_states.back()->bus_additive = blend && dst == D3DBLEND_ONE;
	const u32 src = state_code.get_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	if (v_states.back()->bus_additive && src == D3DBLEND_ONE)
		v_states.back()->bus_add_source = SState::bus_add_one;
	else if (v_states.back()->bus_additive && src == D3DBLEND_SRCALPHA)
		v_states.back()->bus_add_source = SState::bus_add_alpha;
	v_states.back()->bus_alpha_blend = blend && dst == D3DBLEND_INVSRCALPHA;
	v_states.back()->bus_zwrite = state_code.get_RS(D3DRS_ZENABLE, TRUE) != FALSE
		&& state_code.get_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL) != D3DCMP_ALWAYS
		&& state_code.get_RS(D3DRS_ZWRITEENABLE, TRUE) != FALSE;
	return v_states.back();
}

void CResourceManager::_DeleteState(const SState* state)
{
	if (0 == (state->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	if (reclaim(v_states, state)) return;
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled stateblock");
}

bool bus_slot_fits(u32 slot);

// Counts the engine bus textures a pass samples, so their targets live while the
// pass does (ShaderBus::samples_* stay false without it and no target is created).
static void bus_count_pass_textures(const SPass* P, bool live)
{
	if (!P->constants._get())
		return;
	for (const ref_constant& C : P->constants->table)
		if (C->type == RC_dx10texture && 0 == strncmp(C->name.c_str(), "bus_engine_", 11) && bus_slot_fits(C->samp.index))
			ShaderBus::count_pass_texture(C->name.c_str(), live);
}

//--------------------------------------------------------------------------------------------------------------
SPass* CResourceManager::_CreatePass(const SPass& proto)
{
	xrCriticalSectionGuard guard(creationGuard);
	for (u32 it = 0; it < v_passes.size(); it++)
		if (v_passes[it]->equal(proto))
			return v_passes[it];

	SPass* P = xr_new<SPass>();
	P->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	P->state = proto.state;
	P->ps = proto.ps;
	// _aref in the pixel shader title marks a pass that clips at def_aref
	P->bus_aref = proto.ps._get() && strstr(proto.ps->cName.c_str(), "_aref");
	P->vs = proto.vs;
	P->gs = proto.gs;
	P->hs = proto.hs;
	P->ds = proto.ds;
	P->cs = proto.cs;
	P->constants = proto.constants;
	P->T = proto.T;
#ifdef _EDITOR
	P->M = proto.M;
#endif
	P->C = proto.C;
	bus_count_pass_textures(P, true);

	v_passes.push_back(P);
	return v_passes.back();
}

void CResourceManager::_DeletePass(const SPass* P)
{
	if (0 == (P->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	if (reclaim(v_passes, P))
	{
		bus_count_pass_textures(P, false);
		return;
	}
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled pass");
}

//--------------------------------------------------------------------------------------------------------------
// _CreateVS/_CreatePS/_CreateGS hold creationGuard only for the map lookup and the
// insertion, never across shader_compile (DXC, the disk cache and module creation), so
// shader workers compile different shaders in parallel. The object being built is private
// to its creating thread until inserted, so nothing observes it half-built. Two threads that
// miss on the same name both compile; the first to re-take the lock inserts, the other finds
// the winner under the lock, returns it and destroys its own duplicate after dropping the
// lock (the destructor retires the module through VK_HW::DestroyShaderModule, which takes
// its own locks). One VkShaderModule per name stays registered, and the loser's is destroyed
// exactly once by its owner. The "null" placeholder never compiles and is inserted under
// the first lock.
SVS* CResourceManager::_CreateVS(LPCSTR _name)
{
	xr_string res_name = _name;

	const int m_skinning = Engine.External.GetSkinningMode();
	if (m_skinning > 0)
	{
		res_name += "_" + xr_string::ToString(m_skinning);
	}

	LPCSTR name = res_name.c_str();
	LPSTR N = LPSTR(name);
	{
		xrCriticalSectionGuard guard(creationGuard);
		map_VS::iterator I = m_vs.find(N);
		if (I != m_vs.end()) return I->second;
		if (0 == stricmp(_name, "null"))
		{
			SVS* _vs = xr_new<SVS>();
			_vs->skinning = m_skinning;
			_vs->dwFlags |= xr_resource_flagged::RF_REGISTERED;
			m_vs.insert(mk_pair(_vs->set_name(name), _vs));
			return _vs;
		}
	}

	SVS* _vs = xr_new<SVS>();
	_vs->skinning = m_skinning;

	string_path shName;
	{
		const char* pchr = strchr(_name, '(');
		ptrdiff_t size = pchr ? pchr - _name : xr_strlen(_name);
		strncpy(shName, _name, size);
		shName[size] = 0;
	}

	string_path cname;
	strconcat(sizeof(cname), cname, ::Render->getShaderPath(), shName, ".vs");
	FS.update_path(cname, "$game_shaders$", cname);

	IReader* file = FS.r_open(cname);
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: %s is missing. Replace with stub_default.vs", cname);
		strconcat(sizeof(cname), cname, ::Render->getShaderPath(), "stub_default", ".vs");
		FS.update_path(cname, "$game_shaders$", cname);
		file = FS.r_open(cname);
	}
	R_ASSERT2(file, cname);
	u32 const size = file->length();
	xr_vector<char> data_buf(size_t(size) + 1);	// heap, zero-initialised: modded shaders can be large
	char* const data = data_buf.data();
	CopyMemory(data, file->pointer(), size);
	data[size] = 0;
	FS.r_close(file);

		// Entry point only, exactly as the DX11 loader sniffs it: legacy shaders name it
		// main_vs_1_1 / main_vs_2_0 instead of main (the later match wins). There is no D3D9-era
		// TARGET sniffing: R5's shader_compile keys on target[0] only and always compiles vs_5_0
		// through DXC.
	LPCSTR c_entry = "main";
	if (strstr(data, "main_vs_1_1"))
		c_entry = "main_vs_1_1";
	if (strstr(data, "main_vs_2_0"))
		c_entry = "main_vs_2_0";
	HRESULT const _hr = ::Render->shader_compile(name, (DWORD const*)data, size, c_entry, "vs_5_0",
	                                             0, (void*&)_vs);

	CHECK_OR_EXIT(
		!FAILED(_hr),
		make_string("Shader compilation failed, check your log file for additional information.")
	);

	SVS* winner = nullptr;
	{
		xrCriticalSectionGuard guard(creationGuard);
		map_VS::iterator I = m_vs.find(N);
		if (I != m_vs.end())
			winner = I->second;
		else
		{
			_vs->dwFlags |= xr_resource_flagged::RF_REGISTERED;
			m_vs.insert(mk_pair(_vs->set_name(name), _vs));
			return _vs;
		}
	}
	// Lost the race: not registered, so ~SVS skips _DeleteVS and only retires
	// its own module.
	xr_delete(_vs);
	return winner;
}

void CResourceManager::_DeleteVS(const SVS* vs)
{
	if (0 == (vs->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	LPSTR N = LPSTR(*vs->cName);
	map_VS::iterator I = m_vs.find(N);
	if (I != m_vs.end())
	{
		// No per-declaration layout cache to purge (the dx10 file walks
		// vs_to_layout here): pipelines referencing this VS are retired by
		// VK_HW::DestroyShaderModule -> PurgeModule when ~SVS frees the module.
		m_vs.erase(I);
		return;
	}
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled vertex-shader '%s'", *vs->cName);
}

//--------------------------------------------------------------------------------------------------------------
SPS* CResourceManager::_CreatePS(LPCSTR _name)
{
	string_path name;
	xr_strcpy(name, _name);
	if (0 == ::Render->m_MSAASample) xr_strcat(name, "_0");
	if (1 == ::Render->m_MSAASample) xr_strcat(name, "_1");
	if (2 == ::Render->m_MSAASample) xr_strcat(name, "_2");
	if (3 == ::Render->m_MSAASample) xr_strcat(name, "_3");
	if (4 == ::Render->m_MSAASample) xr_strcat(name, "_4");
	if (5 == ::Render->m_MSAASample) xr_strcat(name, "_5");
	if (6 == ::Render->m_MSAASample) xr_strcat(name, "_6");
	if (7 == ::Render->m_MSAASample) xr_strcat(name, "_7");
	LPSTR N = LPSTR(name);
	{
		xrCriticalSectionGuard guard(creationGuard);
		map_PS::iterator I = m_ps.find(N);
		if (I != m_ps.end()) return I->second;
		if (0 == stricmp(_name, "null"))
		{
			SPS* _ps = xr_new<SPS>();
			_ps->dwFlags |= xr_resource_flagged::RF_REGISTERED;
			m_ps.insert(mk_pair(_ps->set_name(name), _ps));
			_ps->ps = NULL;
			return _ps;
		}
	}

	SPS* _ps = xr_new<SPS>();

	string_path shName;
	const char* pchr = strchr(_name, '(');
	ptrdiff_t strSize = pchr ? pchr - _name : xr_strlen(_name);
	strncpy(shName, _name, strSize);
	shName[strSize] = 0;

	// Open file
	string_path cname;
	strconcat(sizeof(cname), cname, ::Render->getShaderPath(), shName, ".ps");
	FS.update_path(cname, "$game_shaders$", cname);

	IReader* file = FS.r_open(cname);
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: %s is missing. Replace with stub_default.ps", cname);
		strconcat(sizeof(cname), cname, ::Render->getShaderPath(), "stub_default", ".ps");
		FS.update_path(cname, "$game_shaders$", cname);
		file = FS.r_open(cname);
	}
	R_ASSERT2(file, cname);
	u32 const size = file->length();
	xr_vector<char> data_buf(size_t(size) + 1);	// heap, zero-initialised: modded shaders can be large
	char* const data = data_buf.data();
	CopyMemory(data, file->pointer(), size);
	data[size] = 0;
	FS.r_close(file);

	// Legacy entry names, same order and precedence as the DX11 loader.
	LPCSTR c_entry = "main";
	if (strstr(data, "main_ps_1_1"))
		c_entry = "main_ps_1_1";
	if (strstr(data, "main_ps_1_2"))
		c_entry = "main_ps_1_2";
	if (strstr(data, "main_ps_1_3"))
		c_entry = "main_ps_1_3";
	if (strstr(data, "main_ps_1_4"))
		c_entry = "main_ps_1_4";
	if (strstr(data, "main_ps_2_0"))
		c_entry = "main_ps_2_0";
	HRESULT const _hr = ::Render->shader_compile(name, (DWORD const*)data, size, c_entry, "ps_5_0",
	                                             0, (void*&)_ps);

	//	A rejected pixel shader is not fatal (unlike the VS below). Leaving the
	//	module null would make PrepareDrawVK build a VS-only depth pipeline and
	//	draw undefined colour into the G-buffer, so the object is kept registered
	//	with the flag set and PrepareDrawVK skips every draw that binds it.
	if (FAILED(_hr))
	{
		_ps->ps = nullptr;
		_ps->vk_compile_failed = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: pixel shader %s rejected by the compiler - its draws are skipped", name);
	}

	SPS* winner = nullptr;
	{
		xrCriticalSectionGuard guard(creationGuard);
		map_PS::iterator I = m_ps.find(N);
		if (I != m_ps.end())
			winner = I->second;
		else
		{
			_ps->dwFlags |= xr_resource_flagged::RF_REGISTERED;
			m_ps.insert(mk_pair(_ps->set_name(name), _ps));
			return _ps;
		}
	}
	// Lost the race: see _CreateVS.
	xr_delete(_ps);
	return winner;
}

void CResourceManager::_DeletePS(const SPS* ps)
{
	if (0 == (ps->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	LPSTR N = LPSTR(*ps->cName);
	map_PS::iterator I = m_ps.find(N);
	if (I != m_ps.end())
	{
		m_ps.erase(I);
		return;
	}
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled pixel-shader '%s'", *ps->cName);
}

//--------------------------------------------------------------------------------------------------------------
SGS* CResourceManager::_CreateGS(LPCSTR name)
{
	LPSTR N = LPSTR(name);
	{
		xrCriticalSectionGuard guard(creationGuard);
		map_GS::iterator I = m_gs.find(N);
		if (I != m_gs.end()) return I->second;
		if (0 == stricmp(name, "null"))
		{
			SGS* _gs = xr_new<SGS>();
			_gs->dwFlags |= xr_resource_flagged::RF_REGISTERED;
			m_gs.insert(mk_pair(_gs->set_name(name), _gs));
			_gs->gs = NULL;
			return _gs;
		}
	}

	SGS* _gs = xr_new<SGS>();

	// Open file
	string_path cname;
	strconcat(sizeof(cname), cname, ::Render->getShaderPath(), name, ".gs");
	FS.update_path(cname, "$game_shaders$", cname);

	IReader* file = FS.r_open(cname);
	if (!file)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK: %s is missing. Replace with stub_default.gs", cname);
		strconcat(sizeof(cname), cname, ::Render->getShaderPath(), "stub_default", ".gs");
		FS.update_path(cname, "$game_shaders$", cname);
		file = FS.r_open(cname);
	}
	R_ASSERT2(file, cname);

	HRESULT const _hr = ::Render->shader_compile(name, (DWORD const*)file->pointer(), file->length(), "main",
	                                             "gs_5_0", 0, (void*&)_gs);

	FS.r_close(file);

	CHECK_OR_EXIT(
		!FAILED(_hr),
		make_string("Shader compilation failed, check your log file for additional information.")
	);

	SGS* winner = nullptr;
	{
		xrCriticalSectionGuard guard(creationGuard);
		map_GS::iterator I = m_gs.find(N);
		if (I != m_gs.end())
			winner = I->second;
		else
		{
			_gs->dwFlags |= xr_resource_flagged::RF_REGISTERED;
			m_gs.insert(mk_pair(_gs->set_name(name), _gs));
			return _gs;
		}
	}
	// Lost the race: see _CreateVS.
	xr_delete(_gs);
	return winner;
}

void CResourceManager::_DeleteGS(const SGS* gs)
{
	if (0 == (gs->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	LPSTR N = LPSTR(*gs->cName);
	map_GS::iterator I = m_gs.find(N);
	if (I != m_gs.end())
	{
		m_gs.erase(I);
		return;
	}
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled geometry shader '%s'", *gs->cName);
}

//--------------------------------------------------------------------------------------------------------------
// D3DX9 declaration helpers, reimplemented so nothing in R5 depends on d3dx9.
// The two the level loader also needs are declared in vkVertexDecl.h.
// Element count up to but not including the D3DDECL_END marker.
u32 r5_decl_length(const D3DVERTEXELEMENT9* dcl, u32 capacity)
{
	u32 n = 0;
	while (n < capacity && dcl[n].Stream != 0xFF)
		++n;
	return n;
}

static u32 r5_decl_type_size(u8 type)
{
	switch (type)
	{
	case D3DDECLTYPE_FLOAT1: return 4;
	case D3DDECLTYPE_FLOAT2: return 8;
	case D3DDECLTYPE_FLOAT3: return 12;
	case D3DDECLTYPE_FLOAT4: return 16;
	case D3DDECLTYPE_D3DCOLOR: return 4;
	case D3DDECLTYPE_UBYTE4: return 4;
	case D3DDECLTYPE_SHORT2: return 4;
	case D3DDECLTYPE_SHORT4: return 8;
	case D3DDECLTYPE_UBYTE4N: return 4;
	case D3DDECLTYPE_SHORT2N: return 4;
	case D3DDECLTYPE_SHORT4N: return 8;
	case D3DDECLTYPE_USHORT2N: return 4;
	case D3DDECLTYPE_USHORT4N: return 8;
	case D3DDECLTYPE_UDEC3: return 4;
	case D3DDECLTYPE_DEC3N: return 4;
	case D3DDECLTYPE_FLOAT16_2: return 4;
	case D3DDECLTYPE_FLOAT16_4: return 8;
	default: return 0;
	}
}

u32 r5_decl_vertex_size(const D3DVERTEXELEMENT9* dcl, u32 stream, u32 capacity)
{
	u32 size = 0;
	for (u32 i = 0; i < capacity && dcl[i].Stream != 0xFF; ++i)
	{
		if (dcl[i].Stream != stream)
			continue;
		const u32 end = u32(dcl[i].Offset) + r5_decl_type_size(dcl[i].Type);
		if (end > size)
			size = end;
	}
	return size;
}

static BOOL dcl_equal(D3DVERTEXELEMENT9* a, D3DVERTEXELEMENT9* b)
{
	// check sizes
	u32 a_size = r5_decl_length(a);
	u32 b_size = r5_decl_length(b);
	if (a_size != b_size) return FALSE;
	return 0 == memcmp(a, b, a_size * sizeof(D3DVERTEXELEMENT9));
}

// The subset of D3DXDeclaratorFromFVF the engine exercises: position
// (transformed or not), normal, point size, the two colours, and 2D texture
// coordinates. X-Ray's FVF geoms (FVF.h: F_L, F_TL, ...) use nothing else;
// anything unrecognised trips the assert rather than mis-striding silently.
static void r5_decl_from_fvf(u32 FVF, D3DVERTEXELEMENT9 (&dcl)[MAX_FVF_DECL_SIZE])
{
	u32 n = 0;
	u16 offset = 0;

	auto push = [&](u8 type, u8 usage, u8 usage_index)
	{
		D3DVERTEXELEMENT9 e = {0, offset, type, D3DDECLMETHOD_DEFAULT, usage, usage_index};
		dcl[n++] = e;
		offset = u16(offset + r5_decl_type_size(type));
	};

	switch (FVF & D3DFVF_POSITION_MASK)
	{
	case D3DFVF_XYZ: push(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_POSITION, 0);
		break;
	case D3DFVF_XYZRHW: push(D3DDECLTYPE_FLOAT4, D3DDECLUSAGE_POSITIONT, 0);
		break;
	default:
		R_ASSERT2(0, "unsupported FVF position type");
	}

	if (FVF & D3DFVF_NORMAL) push(D3DDECLTYPE_FLOAT3, D3DDECLUSAGE_NORMAL, 0);
	if (FVF & D3DFVF_PSIZE) push(D3DDECLTYPE_FLOAT1, D3DDECLUSAGE_PSIZE, 0);
	if (FVF & D3DFVF_DIFFUSE) push(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 0);
	if (FVF & D3DFVF_SPECULAR) push(D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR, 1);

	const u32 tex_count = (FVF & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
	R_ASSERT(tex_count <= 8);
	for (u32 t = 0; t < tex_count; ++t)
	{
		//	D3DFVF_TEXTUREFORMAT* are not in size order: 2D is 0, 3D is 1, 4D is
		//	2 and 1D is 3 (d3d9types.h). Reading 1 and 2 the other way round
		//	oversizes every 3-component set to a float4, so the declared stride
		//	runs ahead of the data the writer packs and every vertex past the
		//	first reads shifted - which surfaces as flat, hard-edged geometry
		//	rather than as an error.
		const u32 bits = (FVF >> (t * 2 + 16)) & 3;
		u8 type;
		switch (bits)
		{
		case 0: type = D3DDECLTYPE_FLOAT2; break;
		case 1: type = D3DDECLTYPE_FLOAT3; break;
		case 2: type = D3DDECLTYPE_FLOAT4; break;
		default: type = D3DDECLTYPE_FLOAT1; break;
		}
		push(type, D3DDECLUSAGE_TEXCOORD, u8(t));
	}

	const D3DVERTEXELEMENT9 end = D3DDECL_END();
	dcl[n] = end;
}

SDeclaration* CResourceManager::_CreateDecl(D3DVERTEXELEMENT9* dcl)
{
	xrCriticalSectionGuard guard(creationGuard);
	// Search equal code
	for (u32 it = 0; it < v_declarations.size(); it++)
	{
		SDeclaration* D = v_declarations[it];
		if (dcl_equal(dcl, &*D->dcl_code.begin())) return D;
	}

	// Create _new. dcl_code alone: the vertex-input state built from it lives
	// inside each pipeline, keyed on its vk_uid (the address is reused once the
	// declaration is freed).
	SDeclaration* D = xr_new<SDeclaration>();
	const u32 dcl_elements = r5_decl_length(dcl);
	R_ASSERT2(dcl_elements < R5_DECL_CAPACITY, "vertex declaration has no D3DDECL_END");
	u32 dcl_size = dcl_elements + 1;
	D->dcl_code.assign(dcl, dcl + dcl_size);
	D->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	v_declarations.push_back(D);
	return D;
}

void CResourceManager::_DeleteDecl(const SDeclaration* dcl)
{
	if (0 == (dcl->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	if (reclaim(v_declarations, dcl)) return;
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled vertex-declarator");
}

//--------------------------------------------------------------------------------------------------------------
R_constant_table* CResourceManager::_CreateConstantTable(R_constant_table& C)
{
	if (C.empty()) return NULL;

	xrCriticalSectionGuard guard(creationGuard);

	for (u32 it = 0; it < v_constant_tables.size(); it++)
		if (v_constant_tables[it]->equal(C))
			return v_constant_tables[it];

	auto NewElem = xr_new<R_constant_table>(C);
	NewElem->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	v_constant_tables.push_back(NewElem);
	return NewElem;
}

void CResourceManager::_DeleteConstantTable(const R_constant_table* C)
{
	if (0 == (C->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	if (reclaim(v_constant_tables, C)) return;
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled constant-table");
}

//--------------------------------------------------------------------------------------------------------------
CRT* CResourceManager::_CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount, bool useUAV, bool mips)
{
	R_ASSERT(Name && Name[0] && w && h);

	// ***** first pass - search already created RT
	LPSTR N = LPSTR(Name);
	xrCriticalSectionGuard guard(creationGuard);
	map_RT::iterator I = m_rtargets.find(N);
	if (I != m_rtargets.end()) return I->second;
	else
	{
		CRT* RT = xr_new<CRT>();
		RT->dwFlags |= xr_resource_flagged::RF_REGISTERED;
		m_rtargets.insert(mk_pair(RT->set_name(Name), RT));
		if (Device.b_is_Ready) RT->create(Name, w, h, f, SampleCount, useUAV, mips);
		return RT;
	}
}

void CResourceManager::_DeleteRT(const CRT* RT)
{
	if (0 == (RT->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	LPSTR N = LPSTR(*RT->cName);
	xrCriticalSectionGuard guard(creationGuard);
	map_RT::iterator I = m_rtargets.find(N);
	if (I != m_rtargets.end())
	{
		m_rtargets.erase(I);
		return;
	}
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find render-target '%s'", *RT->cName);
}

//--------------------------------------------------------------------------------------------------------------
void CResourceManager::DBG_VerifyGeoms()
{
}

SGeometry* CResourceManager::CreateGeom(D3DVERTEXELEMENT9* decl, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib)
{
	xrCriticalSectionGuard guard(creationGuard);
	R_ASSERT(decl && vb);

	SDeclaration* dcl = _CreateDecl(decl);
	u32 vb_stride = r5_decl_vertex_size(decl, 0);

	// ***** first pass - search already loaded shader
	for (u32 it = 0; it < v_geoms.size(); it++)
	{
		SGeometry& G = *(v_geoms[it]);
		if ((G.dcl == dcl) && (G.vb == vb) && (G.ib == ib) && (G.vb_stride == vb_stride)) return v_geoms[it];
	}

	SGeometry* Geom = xr_new<SGeometry>();
	Geom->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	Geom->dcl = dcl;
	Geom->vb = vb;
	Geom->vb_stride = vb_stride;
	Geom->ib = ib;
	v_geoms.push_back(Geom);
	return Geom;
}

SGeometry* CResourceManager::CreateGeom(u32 FVF, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib)
{
	D3DVERTEXELEMENT9 dcl [MAX_FVF_DECL_SIZE];
	r5_decl_from_fvf(FVF, dcl);
	return CreateGeom(dcl, vb, ib);
}

void CResourceManager::DeleteGeom(const SGeometry* Geom)
{
	if (0 == (Geom->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	xrCriticalSectionGuard guard(creationGuard);
	if (reclaim(v_geoms, Geom)) return;
	RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		"ERROR: Failed to find compiled geometry-declaration");
}

//--------------------------------------------------------------------------------------------------------------
// Texture load/reload task admission - see vkSH_Texture.h for the full
// contract (r5_texture_task_admit_load/_resume/_stop_and_wait/_pending).
// Everything below is this file's private implementation contract;
// vkSH_Texture.cpp's resptrcode_texture::create/CTexture::apply_load are
// the only admission callers.
xr_task_group textures_load_tasks;

namespace
{
		// Dedicated admission lock, never creationGuard. Guards all three fields below AND the
		// decision-plus-enqueue sequence in r5_texture_task_admit_load, so a `stop_and_wait` that
		// has not yet flipped s_texture_tasks_admitted never observes a later admission, and one
		// that already flipped it is never raced by an admission still reading the old value: the
		// two fully precede or fully follow each other under this lock, closing the "admits after
		// wait() already returned" race a bare check-then-run would leave open. Released before
		// textures_load_tasks.wait() is called (r5_texture_tasks_stop_and_wait): PPL workers run
		// independently of this lock, so holding it across the wait would only block admission
		// callers.
	xrCriticalSection s_texture_task_guard;
	BOOL s_texture_tasks_admitted = TRUE;
	LONG s_texture_task_epoch = 0;

	// One admission's life cycle, all transitions under s_texture_task_guard:
	//   Queued  -> Running  a worker dequeued the task and owns the entry
	//   Queued  -> Inline   a thread that must wait for the texture ran its
	//                       Load itself (r5_texture_task_steal); the queued
	//                       task is now a no-op
	// The thread that moved the entry out of Queued is the only one that ever
	// erases it, after Load() returned.
	enum class TaskState : u8 { Queued, Running, Inline };

	struct PendingTask
	{
		ref_texture owner;
		LONG epoch = 0; // s_texture_task_epoch at admission; a stale one never runs Load
		TaskState state = TaskState::Queued;
#if XR_PROFILER_ENABLED
		bool evicted_reload = false;
#endif
	};

	// Tasks admitted but not yet finished. The map covers both the queued and
	// running windows and owns one strong reference for that whole lifetime.
	// bLoading remains Load()'s "worker is inside Load" bit; setting it during
	// admission would make Load() return immediately without clearing it.
	xr_unordered_map<CTexture*, PendingTask> s_pending_tasks;

	// Loads running on waiting threads (state Inline). They are not part of
	// textures_load_tasks, so stop_and_wait drains them separately.
	LONG s_inline_loads = 0;

	// A thread that needs `t` now takes over its load when no worker has
	// started it: the task still waits in the pool queue behind every earlier
	// load, and spinning until a worker reaches it only adds that wait to the
	// frame. Returns true when this call ran Load() and released the entry.
	// Never claims under a stale epoch or a closed gate - those tasks must
	// reach their worker, which skips Load and releases the entry.
	bool r5_texture_task_steal(CTexture* t)
	{
		{
			xrCriticalSectionGuard guard(s_texture_task_guard);
			if (!s_texture_tasks_admitted)
				return false;
			const auto it = s_pending_tasks.find(t);
			if (it == s_pending_tasks.end() || it->second.state != TaskState::Queued ||
				it->second.epoch != s_texture_task_epoch)
				return false;
			it->second.state = TaskState::Inline;
			++s_inline_loads;
		}

		t->Load();

		ref_texture release_after_unlock;
		{
			xrCriticalSectionGuard guard(s_texture_task_guard);
			const auto it = s_pending_tasks.find(t);
			release_after_unlock = it->second.owner;
			s_pending_tasks.erase(it);
			--s_inline_loads;
		}
		return true;
	}
}

#if XR_PROFILER_ENABLED
namespace
{
	// Waits of at least this long are counted and summarised per session.
	constexpr float k_texture_wait_report_ms = 4.0f;

	struct TextureWaitName
	{
		u32 count = 0;
		float total_ms = 0.f;
	};

	xrCriticalSection s_texture_wait_guard;
	u32 s_texture_wait_count = 0;
	u32 s_texture_wait_queued = 0;
	u32 s_texture_wait_stolen = 0;
	float s_texture_wait_total_ms = 0.f;
	float s_texture_wait_max_ms = 0.f;
	xr_map<xr_string, TextureWaitName> s_texture_wait_names;

	void r5_texture_wait_note(LPCSTR name, float ms, bool queued, bool stolen)
	{
		xrCriticalSectionGuard guard(s_texture_wait_guard);
		++s_texture_wait_count;
		s_texture_wait_queued += queued ? 1 : 0;
		s_texture_wait_stolen += stolen ? 1 : 0;
		s_texture_wait_total_ms += ms;
		if (ms > s_texture_wait_max_ms)
			s_texture_wait_max_ms = ms;
		TextureWaitName& n = s_texture_wait_names[xr_string(name)];
		++n.count;
		n.total_ms += ms;
	}

	// One line per stop_and_wait (level unload, device shutdown, vid_restart),
	// then the window restarts.
	void r5_texture_wait_report()
	{
		xrCriticalSectionGuard guard(s_texture_wait_guard);
		if (0 == s_texture_wait_count)
			return;

		const TextureWaitName* top[3] = {};
		const xr_string* top_name[3] = {};
		for (const auto& e : s_texture_wait_names)
		{
			for (int i = 0; i < 3; ++i)
			{
				if (top[i] && top[i]->total_ms >= e.second.total_ms)
					continue;
				for (int j = 2; j > i; --j)
				{
					top[j] = top[j - 1];
					top_name[j] = top_name[j - 1];
				}
				top[i] = &e.second;
				top_name[i] = &e.first;
				break;
			}
		}
		char names[384];
		names[0] = 0;
		size_t used = 0;
		for (int i = 0; i < 3 && top[i]; ++i)
		{
			const int n = xr_sprintf(names + used, sizeof(names) - used, "%s%.100s %.1f ms x%u",
				i ? ", " : "", top_name[i]->c_str(), top[i]->total_ms, top[i]->count);
			if (n <= 0 || size_t(n) >= sizeof(names) - used)
				break;
			used += size_t(n);
		}

		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK texture waits >= %.0f ms: %u (%u queued behind other loads, %u loaded inline), total %.1f ms, max %.1f ms | top: %s",
			k_texture_wait_report_ms, s_texture_wait_count, s_texture_wait_queued, s_texture_wait_stolen,
			s_texture_wait_total_ms, s_texture_wait_max_ms, names);

		s_texture_wait_count = 0;
		s_texture_wait_queued = 0;
		s_texture_wait_stolen = 0;
		s_texture_wait_total_ms = 0.f;
		s_texture_wait_max_ms = 0.f;
		s_texture_wait_names.clear();
	}
}
#endif

void r5_texture_tasks_resume()
{
	xrCriticalSectionGuard guard(s_texture_task_guard);
	s_texture_tasks_admitted = TRUE;
}

void r5_texture_tasks_stop_and_wait()
{
	{
		xrCriticalSectionGuard guard(s_texture_task_guard);
		s_texture_tasks_admitted = FALSE;
		++s_texture_task_epoch;
	}
	// Outside the lock: this blocks on textures_load_tasks' own worker
	// threads finishing whatever they are already doing, never on a
	// render frame or another render-thread lock.
	textures_load_tasks.wait();

	// Loads a waiting thread took over run outside the task group. The gate
	// is already closed, so no further one can start and this drains.
	for (;;)
	{
		{
			xrCriticalSectionGuard guard(s_texture_task_guard);
			if (0 == s_inline_loads)
				break;
		}
		SwitchToThread();
	}
#if XR_PROFILER_ENABLED
	r5_texture_wait_report();
#endif
}

bool r5_texture_task_pending(CTexture* t)
{
	xrCriticalSectionGuard guard(s_texture_task_guard);
	return s_pending_tasks.find(t) != s_pending_tasks.end();
}

// One admission path for first loads and eviction-driven reloads. The guarded
// pending map owns the strong reference; the PPL callable captures only its
// stable raw key. Pending remains set until Load returns or a stale epoch
// rejects the task, so Unload cannot pass between dequeue and Load entry.
//
// Returns true when the texture needs nothing further from the caller: a new
// task was enqueued, or the texture is already loaded / inside Load() (the
// worker's park-or-upload outcome covers it). Returns false when the request
// was DROPPED - null/!Device.b_is_Ready, admission gated off, or an existing
// pending entry (which may belong to a worker that already ran Load() and has
// merely not erased its entry yet, so it cannot be assumed to cover this
// request). A caller that consumed state to make this request (the evicted
// marker in CTexture::surface_get_for_bind) must restore it on false.
bool r5_texture_task_admit_load(CTexture* t, [[maybe_unused]] bool evicted_reload)
{
	if (!t || !Device.b_is_Ready)
		return false;
	if (t->flags.bLoaded || t->flags.bLoading)
		return true;

	// Constructed before the guard so every submission-failure unwind unlocks
	// before this last local owner can destroy the texture.
	ref_texture pending_owner(t);
	xrCriticalSectionGuard guard(s_texture_task_guard);
	if (!s_texture_tasks_admitted)
		return false;
	PendingTask task;
	task.owner = pending_owner;
	task.epoch = s_texture_task_epoch;
#if XR_PROFILER_ENABLED
	task.evicted_reload = evicted_reload;
#endif
	if (!s_pending_tasks.emplace(t, task).second)
		return false;

	const DWORD this_thread_id = GetCurrentThreadId();
		//	No try/catch: the renderer builds with C++ exceptions off engine-wide, so a submission
		//	failure cannot unwind here; run() either enqueues or the process is already past
		//	recovery.
		//	The callable names no admission: if a waiting thread already ran this texture's Load
		//	(r5_texture_task_steal), it finds no Queued entry and returns. Should the texture have
		//	been admitted again meanwhile, the entry it finds is Queued too and running that one is
		//	equally correct: each entry is claimed by exactly one of its task, a thief and nobody
		//	else.
	textures_load_tasks.run([t, this_thread_id]()
	{
		if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread"); }

		bool still_current;
		{
			xrCriticalSectionGuard g(s_texture_task_guard);
			const auto it = s_pending_tasks.find(t);
			if (it == s_pending_tasks.end() || it->second.state != TaskState::Queued)
				return;
			it->second.state = TaskState::Running;
			still_current = (it->second.epoch == s_texture_task_epoch);
		}

		struct PendingGuard
		{
			CTexture* t;
			~PendingGuard()
			{
				ref_texture release_after_unlock;
				{
					xrCriticalSectionGuard g(s_texture_task_guard);
					const auto it = s_pending_tasks.find(t);
					if (it != s_pending_tasks.end())
					{
						release_after_unlock = it->second.owner;
						s_pending_tasks.erase(it);
					}
				}
			}
		} pending_guard{t};

		if (still_current)
			t->Load();
	});
	return true;
}

// Blocks until `t` has no load running or queued. A load no worker has started
// is run on this thread (r5_texture_task_steal); one already running is waited
// out. The caller owns a reference to `t` (surface_get pins one, the others
// hold it through their shader's texture list), so releasing the task's own
// reference inside the steal cannot destroy it.
void r5_texture_wait_loading(CTexture* t, bool allow_inline_load)
{
	if (!t->flags.bLoading && !r5_texture_task_pending(t))
		return;

#if XR_PROFILER_ENABLED
	// The zone opens only when this thread actually has to block.
	PROF_EVENT("CTexture wait for load", PROF_CAT(Wait));
	LPCSTR name = t->cName.c_str() ? t->cName.c_str() : "?";
	bool queued = false;
	bool evicted_reload = false;
	{
		xrCriticalSectionGuard guard(s_texture_task_guard);
		const auto it = s_pending_tasks.find(t);
		if (it != s_pending_tasks.end())
		{
			queued = it->second.state == TaskState::Queued;
			evicted_reload = it->second.evicted_reload;
		}
	}
	ZoneTextF("%s [%s%s]", name, queued ? "queued" : "loading", evicted_reload ? ", evicted-reload" : "");
	CTimer timer;
	timer.Start();
	bool stolen = false;
#endif

	for (;;)
	{
		// A stolen Load can still leave bLoading set when another thread
		// was inside Load() already (it returns at once then); the check
		// below keeps waiting for that thread.
		if (allow_inline_load)
		{
#if XR_PROFILER_ENABLED
			stolen |= r5_texture_task_steal(t);
#else
			(void)r5_texture_task_steal(t);
#endif
		}
		if (!t->flags.bLoading && !r5_texture_task_pending(t))
			break;
		SwitchToThread();
	}

#if XR_PROFILER_ENABLED
	if (stolen)
		ZoneText("Load ran on the waiting thread", sizeof("Load ran on the waiting thread") - 1);
	const float ms = timer.GetElapsed_ms_f();
	if (ms >= k_texture_wait_report_ms)
		r5_texture_wait_note(name, ms, queued, stolen);
#endif
}

// Prefetch set ownership stage - see vkSH_Texture.h for contract. The stage
// marker protects adoption while the deferred bulk pass is in flight; it does
// not apply a synthetic mip skip.
namespace
{
	xrCriticalSection s_prefetch_guard;
	xr_unordered_map<CTexture*, ref_texture> s_prefetch;
	volatile LONG s_prefetch_stage_active = 0;
}

void r5_texture_prefetch_pin(CTexture* t)
{
	ref_texture ref(t);
	xrCriticalSectionGuard guard(s_prefetch_guard);
	s_prefetch.emplace(t, ref);
}

void r5_texture_prefetch_stage(bool active)
{
	_InterlockedExchange(&s_prefetch_stage_active, active ? 1 : 0);
}

bool r5_texture_prefetch_stage_active()
{
	return 0 != _InterlockedCompareExchange(&s_prefetch_stage_active, 0, 0);
}

void r5_texture_prefetch_adopt(CTexture* t)
{
	if (r5_texture_prefetch_stage_active() || !DEV->bDeferredLoad)
		return;
	// Deferred level load: the bulk DeferredUpload pass ahead reloads an
	// unloaded texture at its content floor. Nothing is in flight for it -
	// IGame_Level::Load waits out the prefetch task before the level's own
	// creates run, and deferred mode admits no loader tasks.
	if (t->flags.bLoaded && !t->flags.bLoading && r5_vk_residency_below_content(t))
		t->Unload();
}

void r5_texture_prefetch_release_all()
{
	xr_unordered_map<CTexture*, ref_texture> released;
	{
		xrCriticalSectionGuard guard(s_prefetch_guard);
		released.swap(s_prefetch);
	}
	// Destructors run here, outside the guard: ~CTexture -> Unload ->
	// _DeleteTexture (creationGuard), none of which may nest under it.
}

CTexture* CResourceManager::_CreateTexture(LPCSTR _Name)
{
	PROF_EVENT("_CreateTexture");
	if (0 == xr_strcmp(_Name, "null")) return 0;
	R_ASSERT(_Name && _Name[0]);
	string_path Name;
	xr_strcpy(Name, _Name);
	xrCriticalSectionGuard guard(creationGuard);
	fix_texture_name(Name);
		//	NO xr_strlwr here: the registered key becomes CTexture::cName, which CTexture::Load
		//	passes to TextureDescrManager's GetMaterial/GetBumpName, a case-sensitive lookup keyed
		//	by on-disk THM filenames. Folding it would lose the material of every mixed-case asset.
		//	Same as the DX twin (dx10ResourceManager_Resources.cpp's _CreateTexture). Cost:
		//	_ParseList lowercases shader-declared names, so a mixed-case spelling of one asset can
		//	register a duplicate CTexture; fix that without rewriting the stored key.
	// ***** first pass - search already loaded texture
	LPSTR N = LPSTR(Name);
	//	The HUD-loading flag is per thread, read on the creating thread: a texture created
	//	for a HUD model loads its image with the load (CTexture::m_vk_eager).
	const bool hud = IRender_interface::HudLoadingGet();
	map_TextureIt I = m_textures.find(N);
	if (I != m_textures.end())
	{
		CTexture* T = I->second;
		if (hud && !T->m_vk_eager.load(std::memory_order_relaxed))
			T->m_vk_eager.store(true, std::memory_order_relaxed);
		return T;
	}
	else
	{
		CTexture* T = xr_new<CTexture>();
		//	Before the insert: a loader that finds the texture in the map sees the flag.
		if (hud)
			T->m_vk_eager.store(true, std::memory_order_relaxed);
		T->dwFlags |= xr_resource_flagged::RF_REGISTERED;
		m_textures.insert(mk_pair(T->set_name(Name), T));
		m_texture_registry_gen.fetch_add(1, std::memory_order_release);
		T->Preload();
		return T;
	}
}

void CResourceManager::_DeleteTexture(const CTexture* T)
{
	resource_factory::DeleteRegistered<FactoryLog>(m_textures, creationGuard, T, "texture surface",
		[this] { m_texture_registry_gen.fetch_add(1, std::memory_order_release); });
}

CTexture* CResourceManager::_FindTexture(LPCSTR _Name)
{
	return resource_factory::FindTexture(m_textures, creationGuard, _Name);
}

#ifdef DEBUG
void CResourceManager::DBG_VerifyTextures()
{
	resource_factory::VerifyTextures(m_textures);
}
#endif

//--------------------------------------------------------------------------------------------------------------
CMatrix* CResourceManager::_CreateMatrix(LPCSTR Name)
{
	return resource_factory::CreateRegistered<CMatrix>(m_matrices, creationGuard, Name);
}

void CResourceManager::_DeleteMatrix(const CMatrix* M)
{
	resource_factory::DeleteRegistered<FactoryLog>(m_matrices, creationGuard, M, "xform-def");
}

//--------------------------------------------------------------------------------------------------------------
CConstant* CResourceManager::_CreateConstant(LPCSTR Name)
{
	return resource_factory::CreateRegistered<CConstant>(m_constants, creationGuard, Name);
}

void CResourceManager::_DeleteConstant(const CConstant* C)
{
	resource_factory::DeleteRegistered<FactoryLog>(m_constants, creationGuard, C, "R1-constant-def");
}

//--------------------------------------------------------------------------------------------------------------
STextureList* CResourceManager::_CreateTextureList(STextureList& L)
{
	//	Registration holds creationGuard only for the list lookup; the admission
	//	below runs outside it.
	STextureList* result = resource_factory::RegisterTextureList(lst_textures, creationGuard, L);

	//	A HUD model's textures (m_vk_eager, set by _CreateTexture) are loaded now,
	//	on a loader worker, so their images exist before the first draw. Nothing
	//	else admits them: blenders build the list from plain ref_texture(
	//	_CreateTexture(..)), which only registers. Outside creationGuard, so the
	//	only lock order is s_texture_task_guard alone. `L` is the caller's list
	//	and holds a strong reference per entry for the whole call, which is what
	//	lets admission's own reference be released safely. Level loading
	//	(bDeferredLoad) leaves it to the DeferredUpload bulk pass.
	if (!bDeferredLoad)
	{
		xr_vector<CTexture*> admitted;
		for (const auto& entry : L)
		{
			CTexture* t = entry.second._get();
			if (!t || !t->m_vk_eager.load(std::memory_order_relaxed) ||
				std::find(admitted.begin(), admitted.end(), t) != admitted.end())
				continue;
			admitted.push_back(t);
			//	Returns true at once for a loaded/loading texture; a dropped
			//	request is retried by the first bind via apply_load.
			(void)r5_texture_task_admit_load(t);
			//	A texture the world model already loaded RAM-first is bLoaded, so
			//	admission above did nothing: make its image now. A parked payload
			//	(m_ram_state 1) is materialised on this thread; an evicted one
			//	(state 2) queues a reload, which creates the image directly for an
			//	eager texture; a texture with a surface or nothing parked returns
			//	at once. Not under creationGuard. The bind-time materialiser is safe
			//	off the render thread: m_ram_materializing excludes a concurrent
			//	bind and Unload, and r5_create_prepared is the loader workers' path.
			//	This thread may not be the render thread, which owns desc/desc_cache:
			//	publish the image only and let the render thread refresh them.
			if (t->flags.bLoaded.load(std::memory_order_acquire))
				(void)t->surface_get_for_bind(/*refresh_desc=*/false);
		}
	}
	return result;
}

void CResourceManager::_DeleteTextureList(const STextureList* L)
{
	resource_factory::DeleteList<FactoryLog>(lst_textures, creationGuard, L, "compiled list of textures");
}

//--------------------------------------------------------------------------------------------------------------
SMatrixList* CResourceManager::_CreateMatrixList(SMatrixList& L)
{
	return resource_factory::CreateNonEmptyList(lst_matrices, creationGuard, L);
}

void CResourceManager::_DeleteMatrixList(const SMatrixList* L)
{
	resource_factory::DeleteList<FactoryLog>(lst_matrices, creationGuard, L, "compiled list of xform-defs");
}

//--------------------------------------------------------------------------------------------------------------
SConstantList* CResourceManager::_CreateConstantList(SConstantList& L)
{
	return resource_factory::CreateNonEmptyList(lst_constants, creationGuard, L);
}

void CResourceManager::_DeleteConstantList(const SConstantList* L)
{
	resource_factory::DeleteList<FactoryLog>(lst_constants, creationGuard, L, "compiled list of r1-constant-defs");
}
