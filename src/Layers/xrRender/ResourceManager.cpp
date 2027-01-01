
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#ifdef USE_DX11
#include "../xrRenderPC_R4/TextureBudget.h"
#endif
#include "xrRender_console.h"
#pragma hdrstop

#pragma warning(disable : 4995)
#include <d3dx9.h>
#pragma warning(default : 4995)

#include "ResourceManager.h"
#include "tss.h"
#include "blenders\blender.h"
#include "blenders\blender_recorder.h"
#include "../../xrCore/_thread_types.h"

//	Already defined in Texture.cpp
void fix_texture_name(LPSTR fn);

/*
void fix_texture_name(LPSTR fn)
{
    LPSTR _ext = strext(fn);
    if(  _ext					&&
      (0==stricmp(_ext,".tga")	||
        0==stricmp(_ext,".dds")	||
        0==stricmp(_ext,".bmp")	||
        0==stricmp(_ext,".ogm")	) )
        *_ext = 0;
}
*/
//--------------------------------------------------------------------------------------------------------------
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
IBlender* CResourceManager::_GetBlender(LPCSTR Name)
{
    R_ASSERT(Name && Name[0]);

    LPSTR N = LPSTR(Name);
    map_Blender::iterator I = m_blenders.find(N);
#ifdef _EDITOR
    if (I == m_blenders.end())
        return 0;
#else
    //	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11)
    if (I == m_blenders.end())
    {
        Msg("DX10: Shader '%s' not found in library.", Name);
        return 0;
    }
#endif
    if (I == m_blenders.end())
    {
        Debug.fatal(DEBUG_INFO, "Shader '%s' not found in library.", Name);
        return 0;
    }
#endif
    else
        return I->second;
}

IBlender* CResourceManager::_FindBlender(LPCSTR Name)
{
    if (!(Name && Name[0]))
        return 0;

    LPSTR N = LPSTR(Name);
    map_Blender::iterator I = m_blenders.find(N);
    if (I == m_blenders.end())
        return 0;
    else
        return I->second;
}

void CResourceManager::ED_UpdateBlender(LPCSTR Name, IBlender* data)
{
    LPSTR N = LPSTR(Name);
    map_Blender::iterator I = m_blenders.find(N);
    if (I != m_blenders.end())
    {
        R_ASSERT(data->getDescription().CLS == I->second->getDescription().CLS);
        xr_delete(I->second);
        I->second = data;
    }
    else
    {
        m_blenders.insert(mk_pair(xr_strdup(Name), data));
    }
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
void CResourceManager::_ParseList(sh_list& dest, LPCSTR names)
{
    if (0 == names || 0 == names[0])
        names = "$null";

    ZeroMemory(&dest, sizeof(dest));
    char* P = (char*)names;
    svector<char, 128> N;

    while (*P)
    {
        if (*P == ',')
        {
            // flush
            N.push_back(0);
            strlwr(N.begin());

            fix_texture_name(N.begin());
            //. andy			if (strext(N.begin())) *strext(N.begin())=0;
            dest.push_back(N.begin());
            N.clear();
        }
        else
        {
            N.push_back(*P);
        }
        P++;
    }
    if (N.size())
    {
        // flush
        N.push_back(0);
        strlwr(N.begin());

        fix_texture_name(N.begin());
        //. andy		if (strext(N.begin())) *strext(N.begin())=0;
        dest.push_back(N.begin());
    }
}

// Shadow passes change a binding on a shared list. Only the list's key changes,
// since passes identify the list by address. Release the old texture outside the lock.
void CResourceManager::_SetTexture(STextureList& list, u32 stage, LPCSTR name)
{
    for (auto& binding : list)
    {
        if (binding.first != stage)
            continue;
        ref_texture texture;
        texture.create(name);
        xrCriticalSectionGuard guard(creationGuard);
        if (binding.second == texture)
            continue;
        auto change = [&] { binding.second.swap(texture); };
        if (list.dwFlags & xr_resource_flagged::RF_REGISTERED)
            lst_textures.update(&list, change);
        else
            change();
    }
}

ref_selement CResourceManager::_CreateElement(ShaderElement& S)
{
    if (S.passes.empty())
        return 0;

    xrCriticalSectionGuard guard(creationGuard);

    if (auto* element = v_elements.acquire(S))
        return ref_selement(element, false);

    // Create _new_ entry
    ShaderElement* N = xr_new<ShaderElement>(S);
    //N->_copy(S);
    N->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    v_elements.add(N);
    return ref_selement(N);
}

void CResourceManager::_DeleteElement(const ShaderElement* S)
{
    xrCriticalSectionGuard guard(creationGuard);
    if (0 == (S->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;
    if (v_elements.remove(S))
        return;
    Msg("! ERROR: Failed to find compiled 'shader-element'");
}

ref_shader CResourceManager::_cpp_Create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants,
                                         LPCSTR s_matrices)
{
    xrCriticalSectionGuard guard(compileGuard);

    CBlender_Compile C;
    Shader S;

    //.
    // if (strstr(s_shader,"transparent"))	__asm int 3;

    // Access to template
    C.BT = B;
    C.bEditor = FALSE;
    C.bDetail = FALSE;

#if defined(USE_DX11)
    C.HudElement = false;
#endif

#ifdef _EDITOR
    if (!C.BT)
    {
        ELog.Msg(mtError, "Can't find shader '%s'", s_shader);
        return 0;
    }
    C.bEditor = TRUE;
#endif

    // Parse names
    _ParseList(C.L_textures, s_textures);
    _ParseList(C.L_constants, s_constants);
    _ParseList(C.L_matrices, s_matrices);

#if defined(USE_DX11)
    if (::Render->hud_loading && RImplementation.o.ssfx_core)
    {
        C.HudElement = true;
    }
#endif

    // Compile element	(LOD0 - HQ)
    {
        C.iElement = 0;
        C.bDetail = m_textures_description.GetDetailTexture(C.L_textures[0], C.detail_texture, C.detail_scaler);
        //.		C.bDetail			= _GetDetailTexture(*C.L_textures[0],C.detail_texture,C.detail_scaler);
        ShaderElement E;
        C._cpp_Compile(&E);
        S.E[0] = _CreateElement(E);
    }

    // Compile element	(LOD1)
    {
        C.iElement = 1;
        //.		C.bDetail			= _GetDetailTexture(*C.L_textures[0],C.detail_texture,C.detail_scaler);
        C.bDetail = m_textures_description.GetDetailTexture(C.L_textures[0], C.detail_texture, C.detail_scaler);
        ShaderElement E;
        C._cpp_Compile(&E);
        S.E[1] = _CreateElement(E);
    }

    // Compile element
    {
        C.iElement = 2;
        C.bDetail = FALSE;
        ShaderElement E;
        C._cpp_Compile(&E);
        S.E[2] = _CreateElement(E);
    }

    // Compile element
    {
        C.iElement = 3;
        C.bDetail = FALSE;
        ShaderElement E;
        C._cpp_Compile(&E);
        S.E[3] = _CreateElement(E);
    }

    // Compile element
    {
        C.iElement = 4;
        C.bDetail = TRUE; //.$$$ HACK :)
        ShaderElement E;
        C._cpp_Compile(&E);
        S.E[4] = _CreateElement(E);
    }

    // Compile element
    {
        C.iElement = 5;
        C.bDetail = FALSE;
        ShaderElement E;
        C._cpp_Compile(&E);
        S.E[5] = _CreateElement(E);
    }

    // Hacky way to remove from the HUD mask transparent stuff. ( Let's try something better later... )
    if (::Render->hud_loading)
    {
        if (strstr(s_shader, "lens"))
            S.E[0]->passes[0]->ps->hud_disabled = TRUE;
    }

    // Search equal in shaders array, or create _new_ entry (under creationGuard)
    return _CreateShader(&S);
}

ref_shader CResourceManager::_cpp_Create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
    //#ifndef DEDICATED_SERVER
#ifndef _EDITOR
    if (!g_dedicated_server)
#endif
    {
        //	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11)
        IBlender* pBlender = _GetBlender(s_shader ? s_shader : "null");
        if (!pBlender)
            return NULL;
        return _cpp_Create(pBlender, s_shader, s_textures, s_constants, s_matrices);
#else  //	USE_DX10
        return _cpp_Create(_GetBlender(s_shader ? s_shader : "null"), s_shader, s_textures, s_constants, s_matrices);
#endif //	USE_DX10
        //#else
    }
#ifndef _EDITOR
    else
#endif
    {
        return NULL;
    }
    //#endif
}

ref_shader CResourceManager::Create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
    //#ifndef DEDICATED_SERVER
#ifndef _EDITOR
    if (!g_dedicated_server)
#endif
    {
        return _cpp_Create(B, s_shader, s_textures, s_constants, s_matrices);
        //#else
    }
#ifndef _EDITOR
    else
#endif
    {
        return NULL;
        //#endif
    }
}

ref_shader CResourceManager::Create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
    //#ifndef DEDICATED_SERVER
#ifndef _EDITOR
    if (!g_dedicated_server)
#endif
    {
        //	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11)
        if (_lua_HasShader(s_shader))
            return _lua_Create(s_shader, s_textures);
        else
        {
            ref_shader pShader = _cpp_Create(s_shader, s_textures, s_constants, s_matrices);
            if (pShader)
                return pShader;
            else
            {
                if (_lua_HasShader("stub_default"))
                    return _lua_Create("stub_default", s_textures);
                else
                {
                    FATAL("Can't find stub_default.s");
                    return 0;
                }
            }
        }
#else //	USE_DX10
#ifndef _EDITOR
        if (_lua_HasShader(s_shader))
            return _lua_Create(s_shader, s_textures);
        else
#endif
            return _cpp_Create(s_shader, s_textures, s_constants, s_matrices);
#endif //	USE_DX10
    }
    //#else
#ifndef _EDITOR
    else
#endif
    {
        return NULL;
    }
    //#endif
}

void CResourceManager::Delete(const Shader* S)
{
    if (0 == (S->dwFlags & xr_resource_flagged::RF_REGISTERED))
        return;

    xrCriticalSectionGuard guard(creationGuard);

    if (v_shaders.remove(S))
        return;

    Msg("! ERROR: Failed to find complete shader");
}

bool CResourceManager::_GetTextureSize(LPCSTR Name, u32& w, u32& h)
{
    const ref_texture T = _FindTexture(Name);
    if (!T || !T->flags.bLoaded)
        return false;

    w = T->get_Width();
    h = T->get_Height();
    return true;
}

void CResourceManager::DeferredUpload()
{
    PROF_EVENT("CResourceManager::DeferredUpload", PROF_CAT(Streaming));
    if (!RDEVICE.b_is_Ready)
        return;

    Msg("CResourceManager::DeferredUpload -> START, size = %d", m_textures.size());

    CTimer timer;
    timer.Start();

    // Snapshot the pointers under creationGuard so this walk doesn't run
    // concurrently with _CreateTexture's insert into the same std::map, then
    // release the lock before running Load() across PPL worker threads (some
    // of which may themselves need creationGuard, e.g. via _CreateTexture).
#ifdef USE_DX11
    const bool adaptive = TextureBudget::Enabled();
    xr_vector<ref_texture> cold;
    u32 deferred = 0;
#endif
    xr_vector<ref_texture> textures;
    {
        xrCriticalSectionGuard guard(creationGuard);
        textures.reserve(m_textures.size());
        for (auto& pair : m_textures)
        {
            CTexture* t = pair.second;
            if (!t->try_acquire())
                continue;
            ref_texture pin(t, false);
#ifdef USE_DX11
            // Neither the snapshot nor the prefetch cache is a material owner.
            if (adaptive && t->cold && !t->bNoEvict && !t->directAccess.load(std::memory_order_relaxed) &&
                t->ref_count.load(std::memory_order_relaxed) <= (t->bPrefetched ? 4u : 3u))
            {
                cold.push_back(pin);
                continue;
            }
#endif
            textures.push_back(pin);
        }
    }

    const DWORD this_thread_id = GetCurrentThreadId();
    xr_parallel_foreach(textures.begin(), textures.end(), [this_thread_id](const ref_texture& texture)
                        {
                            if (this_thread_id != GetCurrentThreadId())
                            {
                                PROF_THREAD("X-Ray PPL Thread")
                            }
                            texture->Load();
                        });

#ifdef USE_DX11
    if (adaptive)
    {
        // Recheck after the new level's uploads. A later lookup cancels deferral.
        const bool pressure = !cold.empty() && TextureBudget::Read(true).MaxEdge() != 0;
        textures.clear();
        {
            xrCriticalSectionGuard guard(creationGuard);
            for (auto& pin : cold)
            {
                CTexture* t = pin._get();
                const u32 refs = t->ref_count.load(std::memory_order_relaxed);
                if (refs == 1)
                    continue; // Only the temporary pin remains.
                if (pressure && refs <= (t->bPrefetched ? 4u : 3u) && t->cold && !t->bNoEvict &&
                    !t->directAccess.load(std::memory_order_relaxed))
                {
                    ++deferred; // Unload restored apply_load, which queues a reload on use.
                    continue;
                }
                textures.push_back(pin);
            }
        }
        xr_parallel_foreach(textures.begin(), textures.end(), [](const ref_texture& t)
                            {
                                t->Load();
                            });
        TextureBudget::LogStats(deferred);
    }
#endif
    Msg("texture loading time: %d", timer.GetElapsed_ms());
}

void CResourceManager::DeferredUnload()
{
    if (!RDEVICE.b_is_Ready)
        return;

    // Held so no release frees them here, a dying texture unloads itself
    xr_vector<ref_texture> textures;
    {
        xrCriticalSectionGuard guard(creationGuard);
        textures.reserve(m_textures.size());
        for (auto& pair : m_textures)
            if (pair.second->try_acquire())
                textures.push_back(ref_texture(pair.second, false));
    }

    xr_parallel_foreach(textures.begin(), textures.end(), [](const ref_texture& texture)
                        {
                            texture->Unload();
                        });
}

void CResourceManager::UnloadAllTexturesOnLevelUnload()
{
    if (!RDEVICE.b_is_Ready)
        return;

    xr_vector<ref_texture> textures_to_unload;
    xrCriticalSectionGuard guard(creationGuard);
    textures_to_unload.reserve(m_textures.size());

    for (const auto& pair : m_textures)
    {
        if (pair.second->try_acquire())
            textures_to_unload.emplace_back(pair.second, false);
    }

    for (const ref_texture& texture : textures_to_unload)
    {
        if (texture->flags.bUser)
            continue;

        // Preserve runtime targets and UI across level changes.
        LPCSTR name = *texture->cName;
        if (strstr(name, "$") || !strncmp(name, "ui\\", 3) || !strncmp(name, "ui/", 3))
            continue;

        texture->Unload();
#ifdef USE_DX11
        if (TextureBudget::Enabled())
        {
            texture->cold = texture->regularDDS.load(std::memory_order_acquire) &&
                            texture->previousUse == texture->dwLastUsedFrame &&
                            TextureBudget::IsMaterial(*texture->cName);
            texture->previousUse = texture->dwLastUsedFrame;
        }
#endif
    }
}

// Drops the loaded copy of a rewritten texture file, the next draw loads the new one
void CResourceManager::ReloadTextureFile(LPCSTR path)
{
    for (LPCSTR root : {"$game_saves$", "$game_textures$"})
    {
        string_path folder, name;
        FS.update_path(folder, root, "");
        const size_t length = xr_strlen(folder);
        if (_strnicmp(path, folder, length) != 0)
            continue;

        xr_strcpy(name, path + length);
        fix_texture_name(name);

        xr_vector<ref_texture> textures;
        {
            xrCriticalSectionGuard guard(creationGuard);
            for (const auto& pair : m_textures)
                if (0 == stricmp(pair.first, name))
                    if (pair.second->try_acquire())
                        textures.push_back(ref_texture(pair.second, false));
        }
        if (textures.empty())
            return;

        // Unload can wait for a loading thread, so it runs without the lock
        for (const ref_texture& texture : textures)
            texture->Unload();
    }
}

#ifdef _EDITOR
void CResourceManager::ED_UpdateTextures(AStringVec* names)
{
    // 1. Unload
    if (names)
    {
        for (u32 nid = 0; nid < names->size(); nid++)
        {
            map_TextureIt I = m_textures.find((*names)[nid].c_str());
            if (I != m_textures.end())
                I->second->Unload();
        }
    }
    else
    {
        for (map_TextureIt t = m_textures.begin(); t != m_textures.end(); t++)
            t->second->Unload();
    }

    // 2. Load
    // DeferredUpload	();
}
#endif

ref_shader CResourceManager::_CreateShader(Shader* InShader)
{
    xrCriticalSectionGuard guard(creationGuard);

    if (auto* shader = v_shaders.acquire(*InShader))
        return ref_shader(shader, false);

    // Create _new_ entry
    Shader* N = xr_new<Shader>(*InShader);
    //N->_copy(*InShader);
    N->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    v_shaders.add(N);

    return ref_shader(N);
}

bool CResourceManager::_GetMemoryUsage(u64& m_base, u32& c_base, u64& m_lmaps, u32& c_lmaps)
{
    // The stats thread walks the textures while loads add and remove them
    // An out of memory report can hold other locks here, so a busy lock returns false without waiting
    xrCriticalSectionTryGuard guard(creationGuard);
    m_base = c_base = m_lmaps = c_lmaps = 0;
    if (!guard.owns_lock())
        return false;

    map_Texture::iterator I = m_textures.begin();
    map_Texture::iterator E = m_textures.end();
    for (; I != E; I++)
    {
        u32 m = I->second->flags.MemoryUsage;
        if (strstr(I->first, "lmap"))
        {
            c_lmaps++;
            m_lmaps += m;
        }
        else
        {
            c_base++;
            m_base += m;
        }
    }
    return true;
}

void CResourceManager::_DumpMemoryUsage()
{
    xr_multimap<u32, std::pair<u32, shared_str>> mtex;

    // sort
    {
        xrCriticalSectionGuard guard(creationGuard);
        map_Texture::iterator I = m_textures.begin();
        map_Texture::iterator E = m_textures.end();
        for (; I != E; I++)
        {
            u32 m = I->second->flags.MemoryUsage;
            shared_str n = I->second->cName;
            mtex.insert(mk_pair(m, mk_pair(I->second->ref_count.load(std::memory_order_relaxed), n)));
        }
    }

    // dump
    {
        xr_multimap<u32, std::pair<u32, shared_str>>::iterator I = mtex.begin();
        xr_multimap<u32, std::pair<u32, shared_str>>::iterator E = mtex.end();
        for (; I != E; I++)
            Msg("* %4.1f : [%4d] %s", float(I->first) / 1024.f, I->second.first, I->second.second.c_str());
    }
}

void CResourceManager::Evict()
{
    //	TODO: DX10: check if we really need this method
#if !defined(USE_DX10) && !defined(USE_DX11)
    CHK_DX(HW.pDevice->EvictManagedResources());
#endif //	USE_DX10
}

void CResourceManager::EvictStalledTextures()
{
#if defined(USE_DX11)
    if (!ps_r__tex_evict_enabled)
        return;
#ifdef DEBUG
    Msg("* [TexEvict] pass called, frame=%u", RDEVICE.dwFrame);
#endif // DEBUG
    if (!RDEVICE.b_is_Ready)
        return;

    u32 cur_frame = RDEVICE.dwFrame;
    u32 max_age = (u32)ps_r__tex_evict_age_frames;
#ifdef DEBUG
    u32 evicted = 0;
    u32 evicted_kb = 0;
    u32 skip_user = 0;
    u32 skip_name = 0;
    u32 skip_unloaded = 0;
    u32 skip_refs = 0;
    u32 skip_recent = 0;
#endif // DEBUG

    static xr_string s_evict_cursor;
    const u32 batch_size = (u32)ps_r__tex_evict_batch_size;

    creationGuard.Enter();

    map_Texture::iterator I;
    if (s_evict_cursor.empty())
    {
        I = m_textures.begin();
    }
    else
    {
        I = m_textures.lower_bound(s_evict_cursor.c_str());
        if (I == m_textures.end())
            I = m_textures.begin();
    }

    u32 scanned = 0;
    for (; I != m_textures.end() && scanned < batch_size; ++I, ++scanned)
    {
        CTexture* tex = I->second;
        if (tex->flags.bUser || tex->bNoEvict)
        {
#ifdef DEBUG
            skip_user++;
#endif // DEBUG
            continue;
        }
        if (tex->cName.size() && strstr(tex->cName.c_str(), "$user$"))
        {
#ifdef DEBUG
            skip_user++;
#endif // DEBUG
            continue;
        }
        if (tex->cName.size() && strstr(tex->cName.c_str(), "$null"))
        {
#ifdef DEBUG
            skip_user++;
#endif // DEBUG
            continue;
        }
        if (!tex->flags.bLoaded)
        {
#ifdef DEBUG
            skip_unloaded++;
#endif // DEBUG
            continue;
        }
        // UI textures — PDA, inventory icons, etc. — must never be evicted
        LPCSTR name = I->first;
        if (strncmp(name, "ui\\", 3) == 0 || strncmp(name, "ui/", 3) == 0)
        {
#ifdef DEBUG
            skip_name++;
#endif // DEBUG
            continue;
        }
        // The prefetch reference does not count as a user
        if (tex->ref_count.load(std::memory_order_relaxed) > (tex->bPrefetched ? 2u : 1u))
        {
#ifdef DEBUG
            u32 refs = tex->ref_count.load(std::memory_order_relaxed);
            if (refs > 2)
                Msg("* [TexEvict] stuck: [%4d] %s", refs, tex->cName.c_str());
            skip_refs++;
#endif // DEBUG
            continue;
        }
        if (cur_frame - tex->dwLastUsedFrame < max_age)
        {
#ifdef DEBUG
            skip_recent++;
#endif // DEBUG
            continue;
        }

#ifdef DEBUG
        evicted_kb += tex->flags.MemoryUsage / 1024;
#endif // DEBUG
        tex->Unload();
#ifdef DEBUG
        evicted++;
#endif // DEBUG
    }

    s_evict_cursor = (I != m_textures.end()) ? xr_string(I->first) : xr_string();

    creationGuard.Leave();

#ifdef DEBUG
    Msg("* [TexEvict] frame=%u total=%u scanned=%u evicted=%u skip_user=%u "
        "skip_name=%u skip_unloaded=%u skip_refs=%u skip_recent=%u freed_kb=%u",
        cur_frame, (u32)m_textures.size(), scanned, evicted, skip_user, skip_name,
        skip_unloaded, skip_refs, skip_recent, evicted_kb);
#endif // DEBUG
#endif
}

/*
BOOL	CResourceManager::_GetDetailTexture(LPCSTR Name,LPCSTR& T, R_constant_setup* &CS)
{
    LPSTR N = LPSTR(Name);
    map_TD::iterator I = m_td.find	(N);
    if (I!=m_td.end())
    {
        T	= I->second.T;
        CS	= I->second.cs;
        return TRUE;
    } else {
        return FALSE;
    }
}*/
