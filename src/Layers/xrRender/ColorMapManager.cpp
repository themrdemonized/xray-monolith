#include "stdafx.h"
#include "ColorMapManager.h"

#include "dxRenderDeviceRender.h"


ColorMapManager::ColorMapManager()
{
	m_CMap[0] = dxRenderDeviceRender::Instance().Resources->_CreateTexture("$user$cmap0");
	m_CMap[1] = dxRenderDeviceRender::Instance().Resources->_CreateTexture("$user$cmap1");
}

void ColorMapManager::SetTextures(const shared_str& tex0, const shared_str& tex1)
{
	UpdateTexture(tex0, 0);
	UpdateTexture(tex1, 1);
}


void ColorMapManager::UpdateTexture(const shared_str& strTexName, int iTex)
{
	if (strTexName == m_strCMap[iTex]) return;

	if (strTexName.size())
	{
		map_TexIt I = m_TexCache.find(strTexName);
		if (I == m_TexCache.end())
		{
			ref_texture tmp = dxRenderDeviceRender::Instance().Resources->_CreateTexture(strTexName.c_str());
			// The cache copies the surface on later uses and never applies it.
			tmp->bNoEvict = true;
			I = m_TexCache.insert(mk_pair(strTexName, tmp)).first;
		}
		if (!m_CMap[iTex]->surface_copy_if_loaded(I->second._get())) return;
	}
	else if (!m_CMap[iTex]->surface_copy_if_loaded(nullptr)) return;

	// Commit only after copying: the camera retries the requested names each frame.
	m_strCMap[iTex] = strTexName;
}
