#include "stdafx.h"
#pragma hdrstop

#include "ResourceManager.h"
#include "blenders\blender.h"

void CResourceManager::OnDeviceDestroy(BOOL)
{
    if (RDEVICE.b_is_Ready)
        return;
    ReleasePinnedShaders();
    m_textures_description.UnLoad();

    // Matrices
    for (map_Matrix::iterator m = m_matrices.begin(); m != m_matrices.end(); m++)
    {
        R_ASSERT(1 == m->second->ref_count.load(std::memory_order_relaxed));
        xr_delete(m->second);
    }
    m_matrices.clear();

    // Constants
    for (map_Constant::iterator c = m_constants.begin(); c != m_constants.end(); c++)
    {
        R_ASSERT(1 == c->second->ref_count.load(std::memory_order_relaxed));
        xr_delete(c->second);
    }
    m_constants.clear();

    // Release blenders
    for (map_BlenderIt b = m_blenders.begin(); b != m_blenders.end(); b++)
    {
        xr_free((char*&)b->first);
        IBlender::Destroy(b->second);
    }
    m_blenders.clear();

    // destroy TD
    for (map_TDIt _t = m_td.begin(); _t != m_td.end(); _t++)
    {
        xr_free((char*&)_t->first);
        xr_free((char*&)_t->second.T);
        xr_delete(_t->second.cs);
    }
    m_td.clear();

    // scripting
#ifndef _EDITOR
    LS_Unload();
#endif
}

void CResourceManager::OnDeviceCreate(IReader* F)
{
    if (!RDEVICE.b_is_Ready)
        return;

    string256 name;

#ifndef _EDITOR
    // scripting
    LS_Load();
#endif
    IReader* fs = 0;
    // Load constants
    fs = F->open_chunk(0);
    if (fs)
    {
        while (!fs->eof())
        {
            fs->r_stringZ(name, sizeof(name));
            CConstant* C = _CreateConstant(name);
            C->Load(fs);
        }
        fs->close();
    }

    // Load matrices
    fs = F->open_chunk(1);
    if (fs)
    {
        while (!fs->eof())
        {
            fs->r_stringZ(name, sizeof(name));
            CMatrix* M = _CreateMatrix(name);
            M->Load(fs);
        }
        fs->close();
    }

    // Load blenders
    fs = F->open_chunk(2);
    if (fs)
    {
        IReader* chunk = NULL;
        int chunk_id = 0;

        while ((chunk = fs->open_chunk(chunk_id)) != NULL)
        {
            CBlender_DESC desc;
            chunk->r(&desc, sizeof(desc));
#if RENDER != R_R1
            if (desc.CLS == B_SHADOW_WORLD)
            {
                chunk->close();
                chunk_id += 1;
                continue;
            }
#endif
            IBlender* B = IBlender::Create(desc.CLS);
            if (0 == B)
            {
                Msg("! Renderer doesn't support blender '%s'", desc.cName);
            }
            else
            {
                if (B->getDescription().version != desc.version)
                {
                    Msg("! Version conflict in shader '%s'", desc.cName);
                }

                chunk->seek(0);
                B->Load(*chunk, desc.version);

                std::pair<map_BlenderIt, bool> I = m_blenders.insert(mk_pair(xr_strdup(desc.cName), B));
                R_ASSERT2(I.second, "shader.xr - found duplicate name!!!");
            }
            chunk->close();
            chunk_id += 1;
        }
        fs->close();
    }

    m_textures_description.Load();
}

void CResourceManager::OnDeviceCreate(LPCSTR shName)
{
#ifdef _EDITOR
    if (!FS.exist(shName))
        return;
#endif

    // Check if file is compressed already
    string32 ID = "shENGINE";
    string32 id;
    IReader* F = FS.r_open(shName);
    R_ASSERT2(F, shName);
    F->r(&id, 8);
    if (0 == strncmp(id, ID, 8))
    {
        FATAL("Unsupported blender library. Compressed?");
    }
    OnDeviceCreate(F);
    FS.r_close(F);
}

void CResourceManager::StoreNecessaryTextures()
{
    if (!m_necessary.empty())
        return;

    // Snapshot the keys under creationGuard: this used to walk m_textures
    // directly with no lock at all, racing _CreateTexture's guarded insert on
    // other threads. Release the lock before calling T.create(), since that
    // re-enters _CreateTexture and takes creationGuard itself.
    xr_vector<LPCSTR> texture_names;
    {
        xrCriticalSectionGuard guard(creationGuard);
        texture_names.reserve(m_textures.size());
        for (auto& pair : m_textures)
        {
#ifdef USE_DX11
            // Only the weather mixer should retain streamed skies across levels.
            if (CTexture::IsStreamedSky(pair.first))
                continue;
#endif
            texture_names.push_back(pair.first);
        }
    }

    for (LPCSTR texture_name : texture_names)
    {
        if (strstr(texture_name, "\\levels\\"))
            continue;
        if (!strchr(texture_name, '\\'))
            continue;

        ref_texture T;
        T.create(texture_name);
        m_necessary.push_back(T);
    }
}

void CResourceManager::DestroyNecessaryTextures()
{
    m_necessary.clear();
}

void CResourceManager::_PrefetchTexture(LPCSTR Name)
{
    xrCriticalSectionGuard guard(creationGuard);
    const ref_texture T = _CreateTexture(Name);
    if (!T || T->bPrefetched)
        return;
    T->bPrefetched = true;
    m_prefetched.push_back(T);
}

void CResourceManager::PinShader(const ref_shader& S)
{
    xrCriticalSectionGuard guard(creationGuard);
    if (std::find(m_pinned_shaders.begin(), m_pinned_shaders.end(), S) == m_pinned_shaders.end())
        m_pinned_shaders.push_back(S);
}

void CResourceManager::ReleasePinnedShaders()
{
    xr_vector<ref_shader> pinned;
    {
        xrCriticalSectionGuard guard(creationGuard);
        pinned.swap(m_pinned_shaders);
    }
}
