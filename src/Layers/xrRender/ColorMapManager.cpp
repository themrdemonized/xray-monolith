#include "stdafx.h"
#include "ColorMapManager.h"

#include "dxRenderDeviceRender.h"

ColorMapManager::ColorMapManager()
{
    m_CMap[0] = dxRenderDeviceRender::Instance().Resources->_CreateTexture("$user$cmap0");
    m_CMap[1] = dxRenderDeviceRender::Instance().Resources->_CreateTexture("$user$cmap1");
}

bool ColorMapManager::SetTextures(const shared_str& tex0, const shared_str& tex1)
{
    UpdateTexture(tex0, 0);
    UpdateTexture(tex1, 1);
    return m_strCMap[0] == tex0 && m_strCMap[1] == tex1;
}

void ColorMapManager::UpdateTexture(const shared_str& strTexName, int iTex)
{
    if (strTexName == m_strCMap[iTex])
        return;

    if (!strTexName.size() || 0 == stricmp(strTexName.c_str(), "$null"))
    {
        m_CMap[iTex]->surface_set(nullptr);
        m_strCMap[iTex] = strTexName;
        return;
    }

    auto it = m_TexCache.find(strTexName);
    ref_texture source;
#ifdef USE_DX11
    // A cached name can outlive its surface after a full level unload.
    // This consumer copies the surface directly and never goes through Apply.
    if (it == m_TexCache.end() || !it->second->flags.bLoaded)
        source = DEV->AcquireTextureForSurface(strTexName.c_str());
    else
        source = it->second;
#else
    if (it == m_TexCache.end())
    {
        source.create(strTexName.c_str());
        if (source)
            source->bNoEvict = true;
    }
    else
        source = it->second;
#endif
    if (!source)
        return;

    // Keep the source cached while a queued load is still pending.
    if (it == m_TexCache.end())
        m_TexCache.insert(mk_pair(strTexName, source));

    // Leave the previous binding and name intact so the next frame can retry.
    ID3DBaseTexture* surface = source->surface_get();
    if (!surface)
        return;

    m_CMap[iTex]->surface_set(surface);
    _RELEASE(surface);
    m_strCMap[iTex] = strTexName;
}
