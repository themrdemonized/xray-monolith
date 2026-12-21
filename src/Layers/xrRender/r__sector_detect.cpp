#include "stdafx.h"
#include "FHierrarhyVisual.h"
#include "r__sector.h"
#include "r__sector_probe.h"

#if (RENDER==R_R4)
#include "r4.h"
#elif (RENDER==R_R3)
#include "r3.h"
#elif (RENDER==R_R2)
#include "r2.h"
#elif (RENDER==R_R1)
#include "FStaticRender.h"
#endif

int CRender::translateSector(IRender_Sector* pSector)
{
	if (!pSector)
		return -1;

	for (u32 i = 0; i < Sectors.size(); ++i)
	{
		if (Sectors[i] == pSector)
			return i;
	}

	FATAL("Sector was not found!");
	NODEFAULT;

#ifdef DEBUG
	return			(-1);
#endif // #ifdef DEBUG
}

IRender_Sector* CRender::detectSector(const Fvector& P)
{
	return sector_probe::down_then_up(P, [this](const Fvector& p, Fvector& dir) { return detectSector(p, dir); });
}

thread_local xrXRC sectors_detect_xrc;
IRender_Sector* CRender::detectLastSector(const Fvector& P)
{
	if (SectorsCount() == 1)
		return pOutdoorSector;

	return sector_probe::down_then_up(P, [this](const Fvector& probe_P, Fvector& dir) -> IRender_Sector*
		{
			return sector_probe::detect_last(sectors_detect_xrc, rmPortals, g_pGameLevel->ObjectSpace.GetStaticModel(), probe_P, dir,
				[&](u32 portal) -> IRender_Sector*
				{
					CPortal* pPortal = (CPortal*)Portals[portal];
					CSector* S = pPortal->getSectorFacing(probe_P);
					FHierrarhyVisual* pV = (FHierrarhyVisual*)S->root();
					if (pV)
					{
						if (pV->vis.box.contains(probe_P))
							return S;
					}
					return nullptr;
				},
				[this](int sector) { return getSector(sector); });
		});
}

IRender_Sector* CRender::detectSector(const Fvector& P, Fvector& dir)
{
	if (SectorsCount() == 1)
		return pOutdoorSector;

	return sector_probe::detect_nearest(sectors_detect_xrc, rmPortals, g_pGameLevel->ObjectSpace.GetStaticModel(),
		g_pGameLevel->ObjectSpace.GetStaticTris(), P, dir,
		[&](u32 portal) { return ((CPortal*)Portals[portal])->getSectorFacing(P); },
		[this](int sector) { return getSector(sector); });
}

static void insert_portal_sectors(FixedSet<IRender_Sector*>& m_sectors, CPortal* pPortal)
{
	if (!pPortal)
		return;

	CSector* pFront = pPortal->Front();
	CSector* pBack = pPortal->Back();

	if (pFront)
		m_sectors.insert(pFront);

	if (pBack)
		m_sectors.insert(pBack);
}

void CRender::detectSectors_sphere(CSector* sector, FixedSet<IRender_Sector*>& m_sectors, const Fvector& b_center, const Fvector& b_dim)
{
	m_sectors.clear();
	m_sectors.insert(sector);
	if (rmPortals)
		sector_probe::for_each_portal_in_box(sectors_detect_xrc, rmPortals, b_center, b_dim,
			[&](u32 portal) { insert_portal_sectors(m_sectors, (CPortal*)Portals[portal]); });
}

void CRender::detectSectors_frustum(CSector* sector, FixedSet<IRender_Sector*>& m_sectors, CFrustum* _frustum)
{
	m_sectors.clear();
	m_sectors.insert(sector);
	if (rmPortals)
		sector_probe::for_each_portal_in_frustum(sectors_detect_xrc, rmPortals, *_frustum,
			[&](u32 portal) { insert_portal_sectors(m_sectors, (CPortal*)Portals[portal]); });
}
