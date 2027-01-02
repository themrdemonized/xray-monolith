// TextureManager.h: interface for the CTextureManager class.
//
//////////////////////////////////////////////////////////////////////

#ifndef ResourceManagerH
#define ResourceManagerH
#pragma once

#include <unordered_map>
#include "shader.h"
#include "tss_def.h"
#include "TextureDescrManager.h"
#ifdef USE_DX11
#include "render_context_defs.h"
#endif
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
#if defined(USE_DX10) || defined(USE_DX11)
    DEFINE_MAP_PRED(const char*, SGS*, map_GS, map_GSIt, str_pred);
#endif //	USE_DX10
#ifdef USE_DX11
    DEFINE_MAP_PRED(const char*, SHS*, map_HS, map_HSIt, str_pred);
    DEFINE_MAP_PRED(const char*, SDS*, map_DS, map_DSIt, str_pred);
    DEFINE_MAP_PRED(const char*, SCS*, map_CS, map_CSIt, str_pred);
#endif

    DEFINE_MAP_PRED(const char*, SPS*, map_PS, map_PSIt, str_pred);
    DEFINE_MAP_PRED(const char*, texture_detail, map_TD, map_TDIt, str_pred);

private:
    // data
    map_Blender m_blenders;
    map_Texture m_textures;
    map_Matrix m_matrices;
    map_Constant m_constants;
    map_RT m_rtargets;
    //	DX10 cut map_RTC												m_rtargets_c;
    map_VS m_vs;
    map_PS m_ps;
#if defined(USE_DX10) || defined(USE_DX11)
    map_GS m_gs;
#endif //	USE_DX10
    map_TD m_td;

    xr_vector<SState*> v_states;
    xr_vector<SDeclaration*> v_declarations;
    xr_vector<SGeometry*> v_geoms;
    xr_vector<R_constant_table*> v_constant_tables;

#if defined(USE_DX10) || defined(USE_DX11)
#ifdef USE_DX11
    xr_vector<dx10ConstantBuffer*> v_constant_buffer[RenderContext::ContextCount];
#else
    xr_vector<dx10ConstantBuffer*> v_constant_buffer;
#endif
    xr_vector<SInputSignature*> v_input_signature;
#endif //	USE_DX10

    // Non-owning, protected by creationGuard. A dying resource and its replacement
    // may share a key until the destructor removes the old pointer.
    template <class T>
    class ResourceIndex
    {
        xr_unordered_multimap<size_t, T*> entries;

        auto locate(const T* value)
        {
            auto [it, end] = entries.equal_range(value->content_hash());
            for (; it != end; ++it)
                if (it->second == value)
                    return it;
            return entries.end();
        }

    public:
        template <class Prototype>
        T* acquire(Prototype& prototype) const
        {
            auto [it, end] = entries.equal_range(prototype.content_hash());
            for (; it != end; ++it)
                if (it->second->equal(prototype) && it->second->try_acquire())
                    return it->second;
            return nullptr;
        }

        void add(T* value)
        {
            entries.emplace(value->content_hash(), value);
        }

        bool remove(const T* value)
        {
            auto it = locate(value);
            if (it == entries.end())
                return false;
            entries.erase(it);
            return true;
        }

        // Reuse the node when a shadow cascade switches textures during rendering.
        template <class Change>
        void update(T* value, Change change)
        {
            auto it = locate(value);
            R_ASSERT(it != entries.end());
            auto node = entries.extract(it);
            change();
            node.key() = value->content_hash();
            entries.insert(std::move(node));
        }

        u32 size() const
        {
            return u32(entries.size());
        }
    };

    // lists
    ResourceIndex<STextureList> lst_textures;
    xr_vector<SMatrixList*> lst_matrices;
    xr_vector<SConstantList*> lst_constants;

    // main shader-array
    ResourceIndex<SPass> v_passes;
    ResourceIndex<ShaderElement> v_elements;
    ResourceIndex<Shader> v_shaders;

    xr_vector<ref_texture> m_necessary;
    // Keeps prefetched textures cached until the manager goes
    xr_vector<ref_texture> m_prefetched;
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
    bool _GetMemoryUsage(u64& m_base, u32& c_base, u64& m_lmaps, u32& c_lmaps);
    void _DumpMemoryUsage();
    //.	BOOL							_GetDetailTexture	(LPCSTR Name, LPCSTR& T, R_constant_setup* &M);

    map_Blender& _GetBlenders()
    {
        return m_blenders;
    }

    // Debug
    void DBG_VerifyGeoms();
    void DBG_VerifyTextures();

    // Editor cooperation
    void ED_UpdateBlender(LPCSTR Name, IBlender* data);
#ifdef _EDITOR
    void ED_UpdateTextures(AStringVec* names);
#endif

    // Low level resource creation
#ifdef USE_DX11
    ref_texture AcquireTextureForSurface(LPCSTR name, bool wait = true);
#endif
    ref_texture _CreateTexture(LPCSTR Name);
    void _PrefetchTexture(LPCSTR Name);
    ref_texture _FindTexture(LPCSTR Name);
    bool _GetTextureSize(LPCSTR Name, u32& w, u32& h);
    void _DeleteTexture(const CTexture* T);

    CMatrix* _CreateMatrix(LPCSTR Name);
    void _DeleteMatrix(const CMatrix* M);

    CConstant* _CreateConstant(LPCSTR Name);
    void _DeleteConstant(const CConstant* C);

    ref_ctable _CreateConstantTable(R_constant_table& C);
    void _DeleteConstantTable(const R_constant_table* C);

#if defined(USE_DX10) || defined(USE_DX11)
#ifdef USE_DX11
    ref_cbuffer _CreateConstantBuffer(u32 context_id, ID3DShaderReflectionConstantBuffer* pTable);
    void _DeleteConstantBuffer(u32 context_id, const dx10ConstantBuffer* pBuffer);
#else
    ref_cbuffer _CreateConstantBuffer(ID3DShaderReflectionConstantBuffer* pTable);
    void _DeleteConstantBuffer(const dx10ConstantBuffer* pBuffer);
#endif

    ref_input_sign _CreateInputSignature(ID3DBlob* pBlob);
    void _DeleteInputSignature(const SInputSignature* pSignature);

    // Finds a shader by its device object
    shared_str FindShaderName(const void* shader);
#endif //	USE_DX10

#ifdef USE_DX11
    CRT* _CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, u32 slices_num = 1, bool useUAV = false, bool mips = false);
#elif defined(USE_DX10)
    CRT* _CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1, bool mips = false);
#else
    CRT* _CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount = 1);
#endif
    void _DeleteRT(const CRT* RT);

    //	DX10 cut CRTC*							_CreateRTC			(LPCSTR Name, u32 size,	D3DFORMAT f);
    //	DX10 cut void							_DeleteRTC			(const CRTC*	RT	);
#if defined(USE_DX10) || defined(USE_DX11)
    ref_gs _CreateGS(LPCSTR Name);
    void _DeleteGS(const SGS* GS);
#endif //	USE_DX10

#ifdef USE_DX11
    ref_hs _CreateHS(LPCSTR Name);
    void _DeleteHS(const SHS* HS);

    ref_ds _CreateDS(LPCSTR Name);
    void _DeleteDS(const SDS* DS);

    ref_cs _CreateCS(LPCSTR Name);
    void _DeleteCS(const SCS* CS);
#endif //	USE_DX10

    ref_ps _CreatePS(LPCSTR Name);
    void _DeletePS(const SPS* PS);

    ref_vs _CreateVS(LPCSTR Name);
    void _DeleteVS(const SVS* VS);

    ref_pass _CreatePass(const SPass& proto);
    void _DeletePass(const SPass* P);

    // Shader compiling / optimizing
    ref_state _CreateState(SimulatorStates& Code);
    void _DeleteState(const SState* SB);

    ref_declaration _CreateDecl(D3DVERTEXELEMENT9* dcl);
    void _DeleteDecl(const SDeclaration* dcl);

    ref_texture_list _CreateTextureList(STextureList& L);
    void _DeleteTextureList(const STextureList* L);
    void _SetTexture(STextureList& list, u32 stage, LPCSTR name);

    SMatrixList* _CreateMatrixList(SMatrixList& L);
    void _DeleteMatrixList(const SMatrixList* L);

    ref_shader _CreateShader(Shader* InShader);

    ref_constant_list _CreateConstantList(SConstantList& L);
    void _DeleteConstantList(const SConstantList* L);

    ref_selement _CreateElement(ShaderElement& L);
    void _DeleteElement(const ShaderElement* L);

    ref_shader _cpp_Create(LPCSTR s_shader, LPCSTR s_textures = 0, LPCSTR s_constants = 0, LPCSTR s_matrices = 0);
    ref_shader _cpp_Create(IBlender* B, LPCSTR s_shader = 0, LPCSTR s_textures = 0, LPCSTR s_constants = 0,
                           LPCSTR s_matrices = 0);
    ref_shader _lua_Create(LPCSTR s_shader, LPCSTR s_textures);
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
    ref_shader Create(LPCSTR s_shader = 0, LPCSTR s_textures = 0, LPCSTR s_constants = 0, LPCSTR s_matrices = 0);
    ref_shader Create(IBlender* B, LPCSTR s_shader = 0, LPCSTR s_textures = 0, LPCSTR s_constants = 0,
                      LPCSTR s_matrices = 0);
    void Delete(const Shader* S);

    void RegisterConstantSetup(LPCSTR name, R_constant_setup* s)
    {
        v_constant_setup.push_back(mk_pair(shared_str(name), s));
    }

    ref_geom CreateGeom(D3DVERTEXELEMENT9* decl, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib);
    ref_geom CreateGeom(u32 FVF, ID3DVertexBuffer* vb, ID3DIndexBuffer* ib);
    void DeleteGeom(const SGeometry* VS);
    void DeferredLoad(BOOL E)
    {
        bDeferredLoad = E;
    }
    void DeferredUpload();
    void DeferredUnload();
    void UnloadAllTexturesOnLevelUnload();
    void ReloadTextureFile(LPCSTR path);
    void Evict();
    void EvictStalledTextures();
    void StoreNecessaryTextures();
    void DestroyNecessaryTextures();
    void PinShader(const ref_shader& S);
    void ReleasePinnedShaders();
    void Dump(bool bBrief);

private:
    // Returns the texture with a reference taken for the caller
    CTexture* _RegisterTexture(LPCSTR Name);

#ifdef USE_DX11
    map_DS m_ds;
    map_HS m_hs;
    map_CS m_cs;

    template <typename T>
    T& GetShaderMap();

    template <typename T>
    resptr_core<T, resptr_base<T>> CreateShader(const char* name);

    template <typename T>
    void DestroyShader(const T* sh);

#endif //	USE_DX10
};

#endif //ResourceManagerH
