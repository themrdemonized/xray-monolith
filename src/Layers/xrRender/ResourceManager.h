// TextureManager.h: interface for the CTextureManager class.
//
//////////////////////////////////////////////////////////////////////

#ifndef ResourceManagerH
#define ResourceManagerH
#pragma once

#if defined(USE_VK)
#include	<atomic>
#endif
#include	"shader.h"
#include	"tss_def.h"
#include	"TextureDescrManager.h"
// refs
struct lua_State;

class dx10ConstantBuffer;

// defs
class ECORE_API CResourceManager
{
private:
	struct str_pred
	{
		IC bool operator()(LPCSTR x, LPCSTR y) const
		{
			return xr_strcmp(x, y) < 0;
		}
	};

	struct texture_detail
	{
		const char* T;
		R_constant_setup* cs;
	};

public:
	DEFINE_MAP_PRED(const char*, IBlender*, map_Blender, map_BlenderIt, str_pred);
	DEFINE_MAP_PRED(const char*, CTexture*, map_Texture, map_TextureIt, str_pred);
	DEFINE_MAP_PRED(const char*, CMatrix*, map_Matrix, map_MatrixIt, str_pred);
	DEFINE_MAP_PRED(const char*, CConstant*, map_Constant, map_ConstantIt, str_pred);
	DEFINE_MAP_PRED(const char*, CRT*, map_RT, map_RTIt, str_pred);
	//	DX10 cut DEFINE_MAP_PRED(const char*,CRTC*,			map_RTC,		map_RTCIt,			str_pred);
	DEFINE_MAP_PRED(const char*, SVS*, map_VS, map_VSIt, str_pred);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	DEFINE_MAP_PRED(const char*,SGS*,			map_GS,			map_GSIt,			str_pred);
#endif	//	USE_DX10
#if defined(USE_DX11) || defined(USE_VK)
	DEFINE_MAP_PRED(const char*, SHS*,			map_HS,			map_HSIt,			str_pred);
	DEFINE_MAP_PRED(const char*, SDS*,			map_DS,			map_DSIt,			str_pred);
	DEFINE_MAP_PRED(const char*, SCS*,			map_CS,			map_CSIt,			str_pred);
#endif

	DEFINE_MAP_PRED(const char*, SPS*, map_PS, map_PSIt, str_pred);
	DEFINE_MAP_PRED(const char*, texture_detail, map_TD, map_TDIt, str_pred);
private:
	// data
	map_Blender m_blenders;
	map_Texture m_textures;
#if defined(USE_VK)
	//	Bumped (release) under creationGuard whenever m_textures gains or loses
	//	an entry. TextureRegistryGen() exposes it to caches of name lookups.
	std::atomic<u64> m_texture_registry_gen{1};
#endif
	map_Matrix m_matrices;
	map_Constant m_constants;
	map_RT m_rtargets;
	//	DX10 cut map_RTC												m_rtargets_c;
	map_VS m_vs;
	map_PS m_ps;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	map_GS												m_gs;
#endif	//	USE_DX10
	map_TD m_td;

	xr_vector<SState*> v_states;
	xr_vector<SDeclaration*> v_declarations;
	xr_vector<SGeometry*> v_geoms;
	xr_vector<R_constant_table*> v_constant_tables;

#if defined(USE_DX10) || defined(USE_DX11)
	xr_vector<dx10ConstantBuffer*>						v_constant_buffer;
	xr_vector<SInputSignature*>							v_input_signature;
#endif	//	USE_DX10

	// lists
	xr_vector<STextureList*> lst_textures;
	xr_vector<SMatrixList*> lst_matrices;
	xr_vector<SConstantList*> lst_constants;

	// main shader-array
	xr_vector<SPass*> v_passes;
	xr_vector<ShaderElement*> v_elements;
	xr_vector<Shader*> v_shaders;

	xr_vector<ref_texture> m_necessary;
	xr_vector<ref_shader> m_pinned_shaders;
	// misc
	xrCriticalSection creationGuard;
	// serializes whole shader creation (blender/Lua compile, D3DCompile, global render state); creationGuard only guards the containers
	xrCriticalSection compileGuard;

public:
	CTextureDescrMngr m_textures_description;
	xr_vector<std::pair<shared_str, R_constant_setup*>> v_constant_setup;
	lua_State* LSVM;
	BOOL bDeferredLoad;
private:
	void LS_Load();
	void LS_Unload();
public:
	// Miscelaneous
	void _ParseList(sh_list& dest, LPCSTR names);
	IBlender* _GetBlender(LPCSTR Name);
	IBlender* _FindBlender(LPCSTR Name);
	void _GetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps);
	void _DumpMemoryUsage();
	//.	BOOL							_GetDetailTexture	(LPCSTR Name, LPCSTR& T, R_constant_setup* &M);

	map_Blender& _GetBlenders() { return m_blenders; }

	// Debug
	void DBG_VerifyGeoms();
	void DBG_VerifyTextures();

	// Editor cooperation
	void ED_UpdateBlender(LPCSTR Name, IBlender* data);
#ifdef _EDITOR
	void							ED_UpdateTextures	(AStringVec* names);
#endif

	// Low level resource creation
	CTexture* _CreateTexture(LPCSTR Name);
	CTexture* _FindTexture(LPCSTR Name);
	void _DeleteTexture(const CTexture* T);

#if defined(USE_VK)
	//	Find-only name lookup: no create, no disk load. The VK draw path uses
	//	it to mirror DX11's name-driven SRV resolution for slots a shader
	//	declares but the blender's texture list never bound - registered
	//	$user$ targets (sky2's s_tonemap -> "$user$luminance_cur" was the
	//	black-sky-dome case) resolve exactly as they do on DX11, and a
	//	draw-time miss stays a miss.
	CTexture* FindTexture(LPCSTR Name)
	{
		//	creationGuard: _CreateTexture inserts and _DeleteTexture erases under it, so
		//	an unguarded find raced them (std::map find during an insert/erase). The
		//	guard is a Win32 CRITICAL_SECTION - recursive - and every caller runs on the
		//	render/console thread, never on a loader worker that a creationGuard holder
		//	waits for (Unload spins only on tasks that never take creationGuard).
		xrCriticalSectionGuard guard(creationGuard);
		//	Do NOT fold case here. The registry key comes straight from
		//	CTexture::cName, and dx10SH_Texture.cpp's GetMaterial/
		//	GetBumpName/GetDetailTexture key that same cName through a
		//	case-sensitive map_TD::find against on-disk THM filenames.
		//	1,205 THM files in a real install carry uppercase in their
		//	names, so lowercasing either side of this lookup silently
		//	defaults their material to 1.0f. Matches HEAD (ff2f98643514).
		map_TextureIt I = m_textures.find(Name);
		return (I == m_textures.end()) ? nullptr : I->second;
	}

	//	Acquire-load of m_texture_registry_gen. A caller that caches a FindTexture
	//	result must read this BEFORE the lookup and store that value with the
	//	result: an insert/erase landing between the two then leaves the cached
	//	generation behind the live one, and the cached result fails its next check.
	u64 TextureRegistryGen() const { return m_texture_registry_gen.load(std::memory_order_acquire); }

	//	RES-01 automatic controller (vkResidency.cpp, USE_VK): a bounded,
	//	cursor-resumed batch of STRONG refs into `out`, snapshotted under
	//	creationGuard exactly like EvictStalledTextures' own cursor/batch
	//	walk (ResourceManager.cpp) - held only long enough to copy pointers
	//	and AddRef them (ref_texture's constructor), never across whatever
	//	the caller does with the batch afterward. This is deliberately NOT
	//	EvictStalledTextures' pattern of holding the lock across real work
	//	(Unload() calls): the automatic controller's per-texture policy
	//	reads and its residency admission (its own lock, its own PPL task
	//	enqueue) must run with creationGuard released, so a scan/rank/admit
	//	pass never blocks concurrent _CreateTexture/_DeleteTexture for its
	//	duration. `cursor` persists across calls (caller-owned, e.g. a
	//	function-local static) so repeated bounded batches eventually cover
	//	every live texture without one unbounded scan.
	void SnapshotTextures(shared_str& cursor, u32 batch_size, xr_vector<ref_texture>& out);
#endif	//	USE_VK

	CMatrix* _CreateMatrix(LPCSTR Name);
	void _DeleteMatrix(const CMatrix* M);

	CConstant* _CreateConstant(LPCSTR Name);
	void _DeleteConstant(const CConstant* C);

	R_constant_table* _CreateConstantTable(R_constant_table& C);
	void _DeleteConstantTable(const R_constant_table* C);

#if defined(USE_DX10) || defined(USE_DX11)
	dx10ConstantBuffer*				_CreateConstantBuffer(ID3DShaderReflectionConstantBuffer* pTable);
	void							_DeleteConstantBuffer(const dx10ConstantBuffer* pBuffer);

	SInputSignature*				_CreateInputSignature(ID3DBlob* pBlob);
	void							_DeleteInputSignature(const SInputSignature* pSignature);
#endif	//	USE_DX10

#if defined(USE_DX11) || defined(USE_VK)
	CRT*							_CreateRT			(LPCSTR Name, u32 w, u32 h,	D3DFORMAT f, u32 SampleCount = 1, bool useUAV=false, bool mips=false );
#elif defined(USE_DX10)
	CRT* _CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool mips = false);
#else
	CRT* _CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1);
#endif
	void _DeleteRT(const CRT* RT);

	//	DX10 cut CRTC*							_CreateRTC			(LPCSTR Name, u32 size,	D3DFORMAT f);
	//	DX10 cut void							_DeleteRTC			(const CRTC*	RT	);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	SGS*							_CreateGS			(LPCSTR Name);
	void							_DeleteGS			(const SGS*	GS	);
#endif	//	USE_DX10

#if defined(USE_DX11) || defined(USE_VK)
	SHS*							_CreateHS			(LPCSTR Name);
	void							_DeleteHS			(const SHS*	HS	);

	SDS*							_CreateDS			(LPCSTR Name);
	void							_DeleteDS			(const SDS*	DS	);

    SCS*							_CreateCS			(LPCSTR Name);
	void							_DeleteCS			(const SCS*	CS	);
#endif	//	USE_DX10

	SPS* _CreatePS(LPCSTR Name);
	void _DeletePS(const SPS* PS);

	SVS* _CreateVS(LPCSTR Name);
	void _DeleteVS(const SVS* VS);

	SPass* _CreatePass(const SPass& proto);
	void _DeletePass(const SPass* P);

	// Shader compiling / optimizing
	SState* _CreateState(SimulatorStates& Code);
	void _DeleteState(const SState* SB);

	SDeclaration* _CreateDecl(D3DVERTEXELEMENT9* dcl);
	void _DeleteDecl(const SDeclaration* dcl);

	STextureList* _CreateTextureList(STextureList& L);
	void _DeleteTextureList(const STextureList* L);

	SMatrixList* _CreateMatrixList(SMatrixList& L);
	void _DeleteMatrixList(const SMatrixList* L);

	Shader* _CreateShader(Shader* InShader);

	SConstantList* _CreateConstantList(SConstantList& L);
	void _DeleteConstantList(const SConstantList* L);

	ShaderElement* _CreateElement(ShaderElement& L);
	void _DeleteElement(const ShaderElement* L);

	Shader* _cpp_Create(LPCSTR s_shader, LPCSTR s_textures = 0, LPCSTR s_constants = 0, LPCSTR s_matrices = 0);
	Shader* _cpp_Create(IBlender* B, LPCSTR s_shader = 0, LPCSTR s_textures = 0, LPCSTR s_constants = 0,
	                    LPCSTR s_matrices = 0);
	Shader* _lua_Create(LPCSTR s_shader, LPCSTR s_textures);
	BOOL _lua_HasShader(LPCSTR s_shader);

	CResourceManager() : bDeferredLoad(TRUE)
	{
	}

	~CResourceManager();

	void OnDeviceCreate(IReader* F);
	void OnDeviceCreate(LPCSTR name);
	void OnDeviceDestroy(BOOL bKeepTextures);

	void reset_begin();
	void reset_end();

	// Creation/Destroying
	Shader* Create(LPCSTR s_shader = 0, LPCSTR s_textures = 0, LPCSTR s_constants = 0, LPCSTR s_matrices = 0);
	Shader* Create(IBlender* B, LPCSTR s_shader = 0, LPCSTR s_textures = 0, LPCSTR s_constants = 0,
	               LPCSTR s_matrices = 0);
	void Delete(const Shader* S);

	void RegisterConstantSetup(LPCSTR name, R_constant_setup* s)
	{
		v_constant_setup.push_back(mk_pair(shared_str(name), s));
	}

	SGeometry* CreateGeom(D3DVERTEXELEMENT9* decl, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib);
	SGeometry* CreateGeom(u32 FVF, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib);
	void DeleteGeom(const SGeometry* VS);
	void DeferredLoad(BOOL E) { bDeferredLoad = E; }
	void DeferredUpload();
	void DeferredUnload();
	void UnloadAllTexturesOnLevelUnload();
	void Evict();
#if defined(USE_VK)
	//	Destroys every live VkShaderModule while the device still exists. For
	//	shutdown only: static ref_shader caches outlive DestroyHW, and their
	//	late destructors must find null handles rather than a dead device.
	void _ReleaseHWShaders();
#endif
    void EvictStalledTextures();
	void StoreNecessaryTextures();
	void DestroyNecessaryTextures();
	void PinShader(const ref_shader& S);
	void ReleasePinnedShaders();
	void Dump(bool bBrief);

private:
#if defined(USE_DX11) || defined(USE_VK)
	map_DS	m_ds;
	map_HS	m_hs;
	map_CS	m_cs;

	template<typename T>
	T& GetShaderMap();

	template<typename T>
	T* CreateShader(const char* name);

	template<typename T>
	void DestroyShader(const T* sh);

#endif	//	USE_DX10
};

#endif //ResourceManagerH
