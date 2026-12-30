#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable : 4995)
#include <d3dx9.h>
#ifndef _EDITOR
#pragma comment(lib, "d3dx9.lib")
#include "../../xrEngine/render.h"
#endif
#pragma warning(default : 4995)

#include "ResourceManager.h"
#include "tss.h"
#include "blenders\blender.h"
#include "blenders\blender_recorder.h"

void fix_texture_name(LPSTR fn);

void simplify_texture(string_path& fn)
{
    if (Core.ParamsData.test(ECoreParams::game_designer))
    {
        if (strstr(fn, "$user"))
            return;
        if (strstr(fn, "ui\\"))
            return;
        if (strstr(fn, "lmap#"))
            return;
        if (strstr(fn, "act\\"))
            return;
        if (strstr(fn, "fx\\"))
            return;
        if (strstr(fn, "glow\\"))
            return;
        if (strstr(fn, "map\\"))
            return;
        xr_strcpy(fn, "ed\\ed_not_existing_texture");
    }
}

template <class T>
BOOL reclaim(xr_vector<T*>& vec, const T* ptr)
{
    xr_vector<T*>::iterator it = vec.begin();
    xr_vector<T*>::iterator end = vec.end();
    for (; it != end; it++)
        if (*it == ptr)
        {
            vec.erase(it);
            return TRUE;
        }
    return FALSE;
}

//--------------------------------------------------------------------------------------------------------------
ref_state CResourceManager::_CreateState(SimulatorStates& state_code)
{
    xrCriticalSectionGuard guard(creationGuard);
    // Search equal state-code
    for (u32 it = 0; it < v_states.size(); it++)
    {
        SState* C = v_states[it];
        ;
        SimulatorStates& base = C->state_code;
        if (base.equal(state_code) && C->try_acquire())
            return ref_state(C, false);
    }

    // Create New
    v_states.push_back(xr_new<SState>());
    v_states.back()->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    v_states.back()->state = state_code.record();
    v_states.back()->state_code = state_code;
    return ref_state(v_states.back());
}

void CResourceManager::_DeleteState(const SState* state)
{
    if (0 == (state->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(v_states, state))
        return;
    Msg("! ERROR: Failed to find compiled stateblock");
}

//--------------------------------------------------------------------------------------------------------------
ref_pass CResourceManager::_CreatePass(const SPass& proto)
{
    xrCriticalSectionGuard guard(creationGuard);
    for (u32 it = 0; it < v_passes.size(); it++)
        if (v_passes[it]->equal(proto) && v_passes[it]->try_acquire())
            return ref_pass(v_passes[it], false);

    SPass* P = xr_new<SPass>();
    P->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    P->state = proto.state;
    P->ps = proto.ps;
    P->vs = proto.vs;
    P->constants = proto.constants;
    P->T = proto.T;
#ifdef _EDITOR
    P->M = proto.M;
#endif
    P->C = proto.C;

    v_passes.push_back(P);
    return ref_pass(P);
}

void CResourceManager::_DeletePass(const SPass* P)
{
    if (0 == (P->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(v_passes, P))
        return;
    Msg("! ERROR: Failed to find compiled pass");
}

//--------------------------------------------------------------------------------------------------------------
static BOOL dcl_equal(D3DVERTEXELEMENT9* a, D3DVERTEXELEMENT9* b)
{
    // check sizes
    u32 a_size = D3DXGetDeclLength(a);
    u32 b_size = D3DXGetDeclLength(b);
    if (a_size != b_size)
        return FALSE;
    return 0 == memcmp(a, b, a_size * sizeof(D3DVERTEXELEMENT9));
}

ref_declaration CResourceManager::_CreateDecl(D3DVERTEXELEMENT9* dcl)
{
    // Search equal code
    xrCriticalSectionGuard guard(creationGuard);
    for (u32 it = 0; it < v_declarations.size(); it++)
    {
        SDeclaration* D = v_declarations[it];
        ;
        if (dcl_equal(dcl, &*D->dcl_code.begin()) && D->try_acquire())
            return ref_declaration(D, false);
    }

    // Create _new
    SDeclaration* D = xr_new<SDeclaration>();
    u32 dcl_size = D3DXGetDeclLength(dcl) + 1;
    CHK_DX(HW.pDevice->CreateVertexDeclaration(dcl, &D->dcl));
    D->dcl_code.assign(dcl, dcl + dcl_size);
    D->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    v_declarations.push_back(D);
    return ref_declaration(D);
}

void CResourceManager::_DeleteDecl(const SDeclaration* dcl)
{
    if (0 == (dcl->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(v_declarations, dcl))
        return;
    Msg("! ERROR: Failed to find compiled vertex-declarator");
}

//--------------------------------------------------------------------------------------------------------------
#ifndef _EDITOR
ref_vs CResourceManager::_CreateVS(LPCSTR _name)
{
    xrCriticalSectionGuard guard(creationGuard);
    xr_string res_name = _name;

    const int m_skinning = Engine.External.GetSkinningMode();
    // SKIN_0 has a different vertex layout from SKIN_NONE (-1).
    if (m_skinning >= 0)
    {
        res_name += "_" + xr_string::ToString(m_skinning);
    }

    LPCSTR name = res_name.c_str();
    LPSTR N = LPSTR(name);
    map_VS::iterator I = m_vs.find(N);
    if (I != m_vs.end() && I->second->try_acquire())
        return ref_vs(I->second, false);
    else
    {
        // a dying namesake keeps its entry until its delete runs
        if (I != m_vs.end())
            m_vs.erase(I);
        SVS* _vs = xr_new<SVS>();
        _vs->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        m_vs.insert(mk_pair(_vs->set_name(name), _vs));
        if (0 == stricmp(_name, "null"))
        {
            _vs->vs = NULL;
            return ref_vs(_vs);
        }

        string_path cname;
        strconcat(sizeof(cname), cname, ::Render->getShaderPath(), _name, ".vs");
        FS.update_path(cname, "$game_shaders$", cname);
        //		LPCSTR						target		= NULL;

        IReader* fs = FS.r_open(cname);
        R_ASSERT3(fs, "shader file doesnt exist", cname);

        // Select target
        LPCSTR c_target = "vs_2_0";
        LPCSTR c_entry = "main";
        if (HW.Caps.geometry_major >= 2)
            c_target = "vs_2_0";
        else
            c_target = "vs_1_1";

        // duplicate and zero-terminate
        IReader* file = FS.r_open(cname);
        R_ASSERT2(file, cname);
        u32 const size = file->length();
        char* const data = (LPSTR)_alloca(size + 1);
        CopyMemory(data, file->pointer(), size);
        data[size] = 0;
        FS.r_close(file);

        if (strstr(data, "main_vs_1_1"))
        {
            c_target = "vs_1_1";
            c_entry = "main_vs_1_1";
        }
        if (strstr(data, "main_vs_2_0"))
        {
            c_target = "vs_2_0";
            c_entry = "main_vs_2_0";
        }

        Msg("compiling shader %s", name);
        HRESULT const _hr = ::Render->shader_compile(name, (DWORD const*)data, size, c_entry, c_target,
                                                     D3DXSHADER_DEBUG | D3DXSHADER_PACKMATRIX_ROWMAJOR, (void*&)_vs);

        if (FAILED(_hr))
        {
            xrLogger::FlushLog();
        }

        CHECK_OR_EXIT(
            !FAILED(_hr),
            make_string("Shader compilation failed, check your log file for additional information."));

        return ref_vs(_vs);
    }
}
#endif

void CResourceManager::_DeleteVS(const SVS* vs)
{
    if (0 == (vs->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(*vs->cName);
    map_VS::iterator I = m_vs.find(N);
    if (I != m_vs.end())
    {
        if (I->second == vs)
            m_vs.erase(I);
        return;
    }
    Msg("! ERROR: Failed to find compiled vertex-shader '%s'", *vs->cName);
}

#ifndef _EDITOR
//--------------------------------------------------------------------------------------------------------------
ref_ps CResourceManager::_CreatePS(LPCSTR name)
{
    LPSTR N = LPSTR(name);
    xrCriticalSectionGuard guard(creationGuard);
    map_PS::iterator I = m_ps.find(N);
    if (I != m_ps.end() && I->second->try_acquire())
        return ref_ps(I->second, false);
    else
    {
        // a dying namesake keeps its entry until its delete runs
        if (I != m_ps.end())
            m_ps.erase(I);
        SPS* _ps = xr_new<SPS>();
        _ps->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        m_ps.insert(mk_pair(_ps->set_name(name), _ps));
        if (0 == stricmp(name, "null"))
        {
            _ps->ps = NULL;
            return ref_ps(_ps);
        }

        // Open file
        string_path cname;
        LPCSTR shader_path = ::Render->getShaderPath();
        strconcat(sizeof(cname), cname, shader_path, name, ".ps");
        FS.update_path(cname, "$game_shaders$", cname);

        // duplicate and zero-terminate
        IReader* file = FS.r_open(cname);
        R_ASSERT2(file, cname);
        u32 const size = file->length();
        char* const data = (LPSTR)_alloca(size + 1);
        CopyMemory(data, file->pointer(), size);
        data[size] = 0;
        FS.r_close(file);

        // Select target
        LPCSTR c_target = "ps_2_0";
        LPCSTR c_entry = "main";
        if (strstr(data, "main_ps_1_1"))
        {
            c_target = "ps_1_1";
            c_entry = "main_ps_1_1";
        }
        if (strstr(data, "main_ps_1_2"))
        {
            c_target = "ps_1_2";
            c_entry = "main_ps_1_2";
        }
        if (strstr(data, "main_ps_1_3"))
        {
            c_target = "ps_1_3";
            c_entry = "main_ps_1_3";
        }
        if (strstr(data, "main_ps_1_4"))
        {
            c_target = "ps_1_4";
            c_entry = "main_ps_1_4";
        }
        if (strstr(data, "main_ps_2_0"))
        {
            c_target = "ps_2_0";
            c_entry = "main_ps_2_0";
        }

        Msg("compiling shader %s", name);
        HRESULT const _hr = ::Render->shader_compile(name, (DWORD const*)data, size, c_entry, c_target,
                                                     D3DXSHADER_DEBUG | D3DXSHADER_PACKMATRIX_ROWMAJOR, (void*&)_ps);

        if (FAILED(_hr))
        {
            xrLogger::FlushLog();
        }

        CHECK_OR_EXIT(
            !FAILED(_hr),
            make_string("Shader compilation failed, check your log file for additional information."));

        return ref_ps(_ps);
    }
}
#endif

void CResourceManager::_DeletePS(const SPS* ps)
{
    if (0 == (ps->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(*ps->cName);
    map_PS::iterator I = m_ps.find(N);
    if (I != m_ps.end())
    {
        if (I->second == ps)
            m_ps.erase(I);
        return;
    }
    Msg("! ERROR: Failed to find compiled pixel-shader '%s'", *ps->cName);
}

ref_ctable CResourceManager::_CreateConstantTable(R_constant_table& C)
{
    if (C.empty())
        return NULL;

    xrCriticalSectionGuard guard(creationGuard);
    for (u32 it = 0; it < v_constant_tables.size(); it++)
        if (v_constant_tables[it]->equal(C) && v_constant_tables[it]->try_acquire())
            return ref_ctable(v_constant_tables[it], false);

    auto NewElem = xr_new<R_constant_table>(C);
    //NewElem->_copy(C);
    NewElem->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    v_constant_tables.push_back(NewElem);
    return ref_ctable(NewElem);
}

void CResourceManager::_DeleteConstantTable(const R_constant_table* C)
{
    if (0 == (C->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(v_constant_tables, C))
        return;
    Msg("! ERROR: Failed to find compiled constant-table");
}

//--------------------------------------------------------------------------------------------------------------
CRT* CResourceManager::_CreateRT(LPCSTR Name, u32 w, u32 h, D3DFORMAT f, u32 SampleCount)
{
    R_ASSERT(Name && Name[0] && w && h);

    // ***** first pass - search already created RT
    LPSTR N = LPSTR(Name);
    xrCriticalSectionGuard guard(creationGuard);
    map_RT::iterator I = m_rtargets.find(N);
    if (I != m_rtargets.end())
        return I->second;
    else
    {
        CRT* RT = xr_new<CRT>();
        RT->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        m_rtargets.insert(mk_pair(RT->set_name(Name), RT));
        if (RDEVICE.b_is_Ready)
            RT->create(Name, w, h, f);
        return RT;
    }
}

void CResourceManager::_DeleteRT(const CRT* RT)
{
    if (0 == (RT->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(*RT->cName);
    map_RT::iterator I = m_rtargets.find(N);
    if (I != m_rtargets.end())
    {
        m_rtargets.erase(I);
        return;
    }
    Msg("! ERROR: Failed to find render-target '%s'", *RT->cName);
}

//--------------------------------------------------------------------------------------------------------------
void CResourceManager::DBG_VerifyGeoms()
{
    /*
    for (u32 it=0; it<v_geoms.size(); it++)
    {
    SGeometry* G					= v_geoms[it];

    D3DVERTEXELEMENT9		test	[MAX_FVF_DECL_SIZE];
    u32						size	= 0;
    G->dcl->GetDeclaration			(test,(unsigned int*)&size);
    u32 vb_stride					= D3DXGetDeclVertexSize	(test,0);
    u32 vb_stride_cached			= G->vb_stride;
    R_ASSERT						(vb_stride == vb_stride_cached);
    }
    */
}

ref_geom CResourceManager::CreateGeom(D3DVERTEXELEMENT9* decl, IDirect3DVertexBuffer9* vb, IDirect3DIndexBuffer9* ib)
{
    xrCriticalSectionGuard guard(creationGuard);
    R_ASSERT(decl && vb);

    ref_declaration dcl = _CreateDecl(decl);
    u32 vb_stride = D3DXGetDeclVertexSize(decl, 0);

    // ***** first pass - search already loaded shader
    for (u32 it = 0; it < v_geoms.size(); it++)
    {
        SGeometry& G = *(v_geoms[it]);
        if ((G.dcl == dcl) && (G.vb == vb) && (G.ib == ib) && (G.vb_stride == vb_stride) && G.try_acquire())
            return ref_geom(v_geoms[it], false);
    }

    SGeometry* Geom = xr_new<SGeometry>();
    Geom->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    Geom->dcl = dcl;
    Geom->vb = vb;
    Geom->vb_stride = vb_stride;
    Geom->ib = ib;
    v_geoms.push_back(Geom);
    return ref_geom(Geom);
}

ref_geom CResourceManager::CreateGeom(u32 FVF, IDirect3DVertexBuffer9* vb, IDirect3DIndexBuffer9* ib)
{
    D3DVERTEXELEMENT9 dcl[MAX_FVF_DECL_SIZE];
    xrCriticalSectionGuard guard(creationGuard);
    CHK_DX(D3DXDeclaratorFromFVF(FVF, dcl));
    return CreateGeom(dcl, vb, ib);
}

void CResourceManager::DeleteGeom(const SGeometry* Geom)
{
    if (0 == (Geom->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(v_geoms, Geom))
        return;
    Msg("! ERROR: Failed to find compiled geometry-declaration");
}

//--------------------------------------------------------------------------------------------------------------
xr_task_group textures_load_tasks;
ref_texture CResourceManager::_CreateTexture(LPCSTR Name)
{
    return ref_texture(_RegisterTexture(Name), false);
}

CTexture* CResourceManager::_RegisterTexture(LPCSTR _Name)
{
    // DBG_VerifyTextures	();
    if (0 == xr_strcmp(_Name, "null"))
        return 0;
    R_ASSERT(_Name && _Name[0]);
    xrCriticalSectionGuard guard(creationGuard);
    string_path Name;
    xr_strcpy(Name, _Name); //. andy if (strext(Name)) *strext(Name)=0;
    fix_texture_name(Name);

#ifdef DEBUG
    simplify_texture(Name);
#endif //	DEBUG

    // ***** first pass - search already loaded texture
    LPSTR N = LPSTR(Name);
    map_TextureIt I = m_textures.find(N);
    if (I != m_textures.end() && I->second->try_acquire())
        return I->second;
    else
    {
        // a dying namesake keeps its entry until its delete runs
        if (I != m_textures.end())
            m_textures.erase(I);
        CTexture* T = xr_new<CTexture>();
        T->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        m_textures.insert(mk_pair(T->set_name(Name), T));
        T->Preload();
        // The caller's reference, taken before the load task can let go of its own
        T->ref_count.fetch_add(1, std::memory_order_relaxed);
        if (Device.b_is_Ready)
        {
            // Pin keeps T alive while the task runs
            T->ref_count.fetch_add(1, std::memory_order_relaxed);
            const DWORD this_thread_id = GetCurrentThreadId();
            textures_load_tasks.run([T, this_thread_id]()
                                    {
                                        if (this_thread_id != GetCurrentThreadId())
                                        {
                                            PROF_THREAD("X-Ray PPL Thread")
                                        }
                                        // Frees the texture when every other holder let go during the load
                                        ref_texture pin(T, false);
                                        pin->Load();
                                    });
        }
        return T;
    }
}

void CResourceManager::_DeleteTexture(const CTexture* T)
{
    // DBG_VerifyTextures	();

    if (0 == (T->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(*T->cName);
    map_Texture::iterator I = m_textures.find(N);
    // A newer texture may hold the name, so only this texture's own entry goes
    if (I != m_textures.end())
    {
        if (I->second == T)
            m_textures.erase(I);
        return;
    }
    Msg("! ERROR: Failed to find texture surface '%s'", *T->cName);
}

ref_texture CResourceManager::_FindTexture(LPCSTR _Name)
{
    if (!_Name || !_Name[0])
        return 0;
    if (0 == xr_strcmp(_Name, "null"))
        return 0;

    xrCriticalSectionGuard guard(creationGuard);
    string_path Name;
    xr_strcpy(Name, _Name);
    fix_texture_name(Name);

    map_TextureIt I = m_textures.find(LPSTR(Name));
    if (I != m_textures.end() && I->second->try_acquire())
        return ref_texture(I->second, false);
    return 0;
}

#ifdef DEBUG
void CResourceManager::DBG_VerifyTextures()
{
    map_Texture::iterator I = m_textures.begin();
    map_Texture::iterator E = m_textures.end();
    for (; I != E; I++)
    {
        R_ASSERT(I->first);
        R_ASSERT(I->second);
        R_ASSERT(I->second->cName);
        R_ASSERT(0 == xr_strcmp(I->first, *I->second->cName));
    }
}
#endif

//--------------------------------------------------------------------------------------------------------------
CMatrix* CResourceManager::_CreateMatrix(LPCSTR Name)
{
    R_ASSERT(Name && Name[0]);
    if (0 == stricmp(Name, "$null"))
        return NULL;

    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(Name);
    map_Matrix::iterator I = m_matrices.find(N);
    if (I != m_matrices.end())
        return I->second;
    else
    {
        CMatrix* M = xr_new<CMatrix>();
        M->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        M->ref_count.store(1, std::memory_order_relaxed);
        m_matrices.insert(mk_pair(M->set_name(Name), M));
        return M;
    }
}

void CResourceManager::_DeleteMatrix(const CMatrix* M)
{
    if (0 == (M->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(*M->cName);
    map_Matrix::iterator I = m_matrices.find(N);
    if (I != m_matrices.end())
    {
        m_matrices.erase(I);
        return;
    }
    Msg("! ERROR: Failed to find xform-def '%s'", *M->cName);
}

//--------------------------------------------------------------------------------------------------------------
CConstant* CResourceManager::_CreateConstant(LPCSTR Name)
{
    R_ASSERT(Name && Name[0]);
    if (0 == stricmp(Name, "$null"))
        return NULL;

    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(Name);
    map_Constant::iterator I = m_constants.find(N);
    if (I != m_constants.end())
        return I->second;
    else
    {
        CConstant* C = xr_new<CConstant>();
        C->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        C->ref_count.store(1, std::memory_order_relaxed);
        m_constants.insert(mk_pair(C->set_name(Name), C));
        return C;
    }
}

void CResourceManager::_DeleteConstant(const CConstant* C)
{
    if (0 == (C->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    LPSTR N = LPSTR(*C->cName);
    map_Constant::iterator I = m_constants.find(N);
    if (I != m_constants.end())
    {
        m_constants.erase(I);
        return;
    }
    Msg("! ERROR: Failed to find R1-constant-def '%s'", *C->cName);
}

//--------------------------------------------------------------------------------------------------------------
bool cmp_tl(const std::pair<u32, ref_texture>& _1, const std::pair<u32, ref_texture>& _2)
{
    return _1.first < _2.first;
}

ref_texture_list CResourceManager::_CreateTextureList(STextureList& L)
{
    xrCriticalSectionGuard guard(creationGuard);
    std::sort(L.begin(), L.end(), cmp_tl);
    for (u32 it = 0; it < lst_textures.size(); it++)
    {
        STextureList* base = lst_textures[it];
        if (L.equal(*base) && base->try_acquire())
            return ref_texture_list(base, false);
    }
    STextureList* lst = xr_new<STextureList>(L);
    //lst->_copy(L);
    lst->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    lst_textures.push_back(lst);
    return ref_texture_list(lst);
}

void CResourceManager::_DeleteTextureList(const STextureList* L)
{
    if (0 == (L->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(lst_textures, L))
        return;
    Msg("! ERROR: Failed to find compiled list of textures");
}

//--------------------------------------------------------------------------------------------------------------
SMatrixList* CResourceManager::_CreateMatrixList(SMatrixList& L)
{
    BOOL bEmpty = TRUE;
    for (u32 i = 0; i < L.size(); i++)
        if (L[i])
        {
            bEmpty = FALSE;
            break;
        }
    if (bEmpty)
        return nullptr;
    xrCriticalSectionGuard guard(creationGuard);

    for (u32 it = 0; it < lst_matrices.size(); it++)
    {
        SMatrixList* base = lst_matrices[it];
        if (L.equal(*base))
            return base;
    }
    SMatrixList* lst = xr_new<SMatrixList>(L);
    //lst->_copy(L);
    lst->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    lst_matrices.push_back(lst);
    return lst;
}

void CResourceManager::_DeleteMatrixList(const SMatrixList* L)
{
    if (0 == (L->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(lst_matrices, L))
        return;
    Msg("! ERROR: Failed to find compiled list of xform-defs");
}

//--------------------------------------------------------------------------------------------------------------
ref_constant_list CResourceManager::_CreateConstantList(SConstantList& L)
{
    BOOL bEmpty = TRUE;
    for (u32 i = 0; i < L.size(); i++)
        if (L[i])
        {
            bEmpty = FALSE;
            break;
        }
    if (bEmpty)
        return nullptr;
    xrCriticalSectionGuard guard(creationGuard);

    for (u32 it = 0; it < lst_constants.size(); it++)
    {
        SConstantList* base = lst_constants[it];
        if (L.equal(*base) && base->try_acquire())
            return ref_constant_list(base, false);
    }
    SConstantList* lst = xr_new<SConstantList>(L);
    //lst->_copy(L);
    lst->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    lst_constants.push_back(lst);
    return ref_constant_list(lst);
}

void CResourceManager::_DeleteConstantList(const SConstantList* L)
{
    if (0 == (L->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    xrCriticalSectionGuard guard(creationGuard);
    if (reclaim(lst_constants, L))
        return;
    Msg("! ERROR: Failed to find compiled list of r1-constant-defs");
}

#ifdef _EDITOR
//--------------------------------------------------------------------------------------------------------------
class includer : public ID3DXInclude
{
public:
    HRESULT __stdcall Open(D3DXINCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID pParentData, LPCVOID* ppData, UINT* pBytes)
    {
        string_path pname;
        strconcat(sizeof(pname), pname, ::Render->getShaderPath(), pFileName);
        IReader* R = FS.r_open("$game_shaders$", pname);
        if (0 == R)
        {
            // possibly in shared directory or somewhere else - open directly
            R = FS.r_open("$game_shaders$", pFileName);
            if (0 == R)
                return E_FAIL;
        }

        // duplicate and zero-terminate
        u32 size = R->length();
        u8* data = xr_alloc<u8>(size + 1);
        CopyMemory(data, R->pointer(), size);
        data[size] = 0;
        FS.r_close(R);

        *ppData = data;
        *pBytes = size;
        return D3D_OK;
    }
    HRESULT __stdcall Close(LPCVOID pData)
    {
        xr_free(pData);
        return D3D_OK;
    }
};

SVS* CResourceManager::_CreateVS(LPCSTR _name)
{
    string_path name;
    xr_strcpy(name, _name);
    if (0 == ::Render->m_skinning)
        xr_strcat(name, "_0");
    if (1 == ::Render->m_skinning)
        xr_strcat(name, "_1");
    if (2 == ::Render->m_skinning)
        xr_strcat(name, "_2");
    if (3 == ::Render->m_skinning)
        xr_strcat(name, "_3");
    if (4 == ::Render->m_skinning)
        xr_strcat(name, "_4");
    LPSTR N = LPSTR(name);
    map_VS::iterator I = m_vs.find(N);
    if (I != m_vs.end())
        return I->second;
    else
    {
        SVS* _vs = xr_new<SVS>();
        _vs->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        m_vs.insert(mk_pair(_vs->set_name(name), _vs));
        if (0 == stricmp(_name, "null"))
        {
            _vs->vs = NULL;
            return _vs;
        }

        includer Includer;
        LPD3DXBUFFER pShaderBuf = NULL;
        LPD3DXBUFFER pErrorBuf = NULL;
        LPD3DXSHADER_CONSTANTTABLE pConstants = NULL;
        HRESULT _hr = S_OK;
        string_path cname;
        strconcat(sizeof(cname), cname, ::Render->getShaderPath(), _name, ".vs");
        FS.update_path(cname, "$game_shaders$", cname);
        //		LPCSTR						target		= NULL;

        IReader* fs = FS.r_open(cname);
        R_ASSERT3(fs, "shader file doesnt exist", cname);

        // Select target
        LPCSTR c_target = "vs_2_0";
        LPCSTR c_entry = "main";
        /*if (HW.Caps.geometry.dwVersion>=CAP_VERSION(3,0))			target="vs_3_0";
        else*/
        if (HW.Caps.geometry_major >= 2)
            c_target = "vs_2_0";
        else
            c_target = "vs_1_1";

        u32 needed_len = fs->length() + 1;
        LPSTR pfs = xr_alloc<char>(needed_len);
        strncpy_s(pfs, needed_len, (LPCSTR)fs->pointer(), fs->length());
        pfs[fs->length()] = 0;

        if (strstr(pfs, "main_vs_1_1"))
        {
            c_target = "vs_1_1";
            c_entry = "main_vs_1_1";
        }
        if (strstr(pfs, "main_vs_2_0"))
        {
            c_target = "vs_2_0";
            c_entry = "main_vs_2_0";
        }

        xr_free(pfs);

        // vertex
        R_ASSERT2(fs, cname);
        _hr = ::Render->shader_compile(name, LPCSTR(fs->pointer()), fs->length(), NULL, &Includer, c_entry, c_target, D3DXSHADER_DEBUG | D3DXSHADER_PACKMATRIX_ROWMAJOR /*| D3DXSHADER_PREFER_FLOW_CONTROL*/, &pShaderBuf, &pErrorBuf, NULL);
        //		_hr = D3DXCompileShader		(LPCSTR(fs->pointer()),fs->length(), NULL, &Includer, "main", target, D3DXSHADER_DEBUG | D3DXSHADER_PACKMATRIX_ROWMAJOR, &pShaderBuf, &pErrorBuf, NULL);
        FS.r_close(fs);

        if (SUCCEEDED(_hr))
        {
            if (pShaderBuf)
            {
                _hr = HW.pDevice->CreateVertexShader((DWORD*)pShaderBuf->GetBufferPointer(), &_vs->vs);
                if (SUCCEEDED(_hr))
                {
                    LPCVOID data = NULL;
                    _hr = D3DXFindShaderComment((DWORD*)pShaderBuf->GetBufferPointer(), MAKEFOURCC('C', 'T', 'A', 'B'), &data, NULL);
                    if (SUCCEEDED(_hr) && data)
                    {
                        pConstants = LPD3DXSHADER_CONSTANTTABLE(data);
                        _vs->constants.parse(pConstants, 0x2);
                    }
                    else
                    {
                        Log("! VS: ", _name);
                        Msg("! D3DXFindShaderComment hr == 0x%08x", _hr);
                        _hr = E_FAIL;
                    }
                }
                else
                {
                    Log("! VS: ", _name);
                    Msg("! CreateVertexShader hr == 0x%08x", _hr);
                }
            }
            else
            {
                Log("! VS: ", _name);
                Log("! pShaderBuf == NULL");
                _hr = E_FAIL;
            }
        }
        else
        {
            Log("! VS: ", _name);
            if (pErrorBuf)
                Log("! error: ", (LPCSTR)pErrorBuf->GetBufferPointer());
            else
                Msg("Can't compile shader hr=0x%08x", _hr);
        }

        _RELEASE(pShaderBuf);
        _RELEASE(pErrorBuf);
        pConstants = NULL;

        CHECK_OR_EXIT(
            !FAILED(_hr),
            make_string("Shader compilation failed, check your log file for additional information."));

        return _vs;
    }
}

//--------------------------------------------------------------------------------------------------------------
SPS* CResourceManager::_CreatePS(LPCSTR name)
{
    LPSTR N = LPSTR(name);
    map_PS::iterator I = m_ps.find(N);
    if (I != m_ps.end())
        return I->second;
    else
    {
        SPS* _ps = xr_new<SPS>();
        _ps->dwFlags |= xr_resource_flagged::RF_REGISTERED;
        m_ps.insert(mk_pair(_ps->set_name(name), _ps));
        if (0 == stricmp(name, "null"))
        {
            _ps->ps = NULL;
            return _ps;
        }

        // Open file
        includer Includer;
        string_path cname;
        LPCSTR shader_path = ::Render->getShaderPath();
        strconcat(sizeof(cname), cname, shader_path, name, ".ps");
        FS.update_path(cname, "$game_shaders$", cname);

        // duplicate and zero-terminate
        IReader* R = FS.r_open(cname);
        R_ASSERT2(R, cname);
        u32 size = R->length();
        char* data = xr_alloc<char>(size + 1);
        CopyMemory(data, R->pointer(), size);
        data[size] = 0;
        FS.r_close(R);

        // Select target
        LPCSTR c_target = "ps_2_0";
        LPCSTR c_entry = "main";
        if (strstr(data, "main_ps_1_1"))
        {
            c_target = "ps_1_1";
            c_entry = "main_ps_1_1";
        }
        if (strstr(data, "main_ps_1_2"))
        {
            c_target = "ps_1_2";
            c_entry = "main_ps_1_2";
        }
        if (strstr(data, "main_ps_1_3"))
        {
            c_target = "ps_1_3";
            c_entry = "main_ps_1_3";
        }
        if (strstr(data, "main_ps_1_4"))
        {
            c_target = "ps_1_4";
            c_entry = "main_ps_1_4";
        }
        if (strstr(data, "main_ps_2_0"))
        {
            c_target = "ps_2_0";
            c_entry = "main_ps_2_0";
        }

        // Compile
        LPD3DXBUFFER pShaderBuf = NULL;
        LPD3DXBUFFER pErrorBuf = NULL;
        LPD3DXSHADER_CONSTANTTABLE pConstants = NULL;
        HRESULT _hr = S_OK;
        _hr = ::Render->shader_compile(name, data, size, NULL, &Includer, c_entry, c_target, D3DXSHADER_DEBUG | D3DXSHADER_PACKMATRIX_ROWMAJOR, &pShaderBuf, &pErrorBuf, NULL);
        //_hr = D3DXCompileShader		(text,text_size, NULL, &Includer, c_entry, c_target, D3DXSHADER_DEBUG | D3DXSHADER_PACKMATRIX_ROWMAJOR, &pShaderBuf, &pErrorBuf, NULL);
        xr_free(data);

        if (SUCCEEDED(_hr))
        {
            if (pShaderBuf)
            {
                _hr = HW.pDevice->CreatePixelShader((DWORD*)pShaderBuf->GetBufferPointer(), &_ps->ps);
                if (SUCCEEDED(_hr))
                {
                    LPCVOID data = NULL;
                    _hr = D3DXFindShaderComment((DWORD*)pShaderBuf->GetBufferPointer(), MAKEFOURCC('C', 'T', 'A', 'B'), &data, NULL);
                    if (SUCCEEDED(_hr) && data)
                    {
                        pConstants = LPD3DXSHADER_CONSTANTTABLE(data);
                        _ps->constants.parse(pConstants, 0x1);
                    }
                    else
                    {
                        Log("! PS: ", name);
                        Msg("! D3DXFindShaderComment hr == 0x%08x", _hr);
                        _hr = E_FAIL;
                    }
                }
                else
                {
                    Log("! PS: ", name);
                    Msg("! CreatePixelShader hr == 0x%08x", _hr);
                }
            }
            else
            {
                Log("! PS: ", name);
                Log("! pShaderBuf == NULL");
                _hr = E_FAIL;
            }
        }
        else
        {
            Log("! PS: ", name);
            if (pErrorBuf)
                Log("! error: ", (LPCSTR)pErrorBuf->GetBufferPointer());
            else
                Msg("Can't compile shader hr=0x%08x", _hr);
        }

        _RELEASE(pShaderBuf);
        _RELEASE(pErrorBuf);
        pConstants = NULL;

        CHECK_OR_EXIT(
            !FAILED(_hr),
            make_string("Shader compilation failed, check your log file for additional information."));

        return _ps;
    }
}

#endif
