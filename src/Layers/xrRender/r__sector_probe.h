// Collision queries behind sector detection, shared by the R1-R4 sector code
// (r__sector_detect.cpp) and R5 (r5_sectors.cpp).
//
// Both renderers ray-test the same two CDB models (the portal triangles in
// rmPortals and the level's static collision model) and pick the nearest hit,
// but they keep sectors and portals in different storage (CSector/CPortal vs
// CSector_R5/CPortal_R5). The queries live here; the caller passes small
// callables that turn a hit into its own sector type:
//   portal_facing(portal_index)       sector on the query point's side of that portal
//   static_sector(sector_id)          sector for a static triangle's packed sector id
// The callables run only after a hit, with the same arguments the inlined
// R4 code used.
#pragma once

#include "../../xrCDB/xrXRC.h"
#include "../../xrCDB/Frustum.h"
#include "../../xrEngine/Render.h" // IRender_Sector

namespace sector_probe
{
	// Nearest of the portal model and the static model along `dir`. A tie
	// within EPS prefers the portal hit.
	template <class PortalFacing, class StaticSector>
	inline IRender_Sector* detect_nearest(xrXRC& xrc, const CDB::MODEL* portals, const CDB::MODEL* static_model,
	                                      const CDB::TRI* static_tris, const Fvector& P, const Fvector& dir,
	                                      PortalFacing&& portal_facing, StaticSector&& static_sector)
	{
		xrc.ray_options(CDB::OPT_ONLYNEAREST);
		// Portals model
		int id1 = -1;
		float range1 = 500.f;
		if (portals)
		{
			xrc.ray_query(portals, P, dir, range1);
			if (xrc.r_count())
			{
				CDB::RESULT* RP1 = xrc.r_begin();
				id1 = RP1->id;
				range1 = RP1->range;
			}
		}

		// Geometry model
		int id2 = -1;
		float range2 = range1;
		xrc.ray_query(static_model, P, dir, range2);
		if (xrc.r_count())
		{
			CDB::RESULT* RP2 = xrc.r_begin();
			id2 = RP2->id;
			range2 = RP2->range;
		}

		// Select ID
		int ID;
		if (id1 >= 0)
		{
			if (id2 >= 0) ID = (range1 <= range2 + EPS) ? id1 : id2; // both was found
			else ID = id1; // only id1 found
		}
		else if (id2 >= 0) ID = id2; // only id2 found
		else return nullptr;

		if (ID == id1)
		{
			// Take sector, facing to our point from portal
			const CDB::TRI* pTri = portals->get_tris() + ID;
			return portal_facing(pTri->dummy);
		}
		else
		{
			// Take triangle at ID and use it's Sector
			const CDB::TRI* pTri = static_tris + ID;
			return static_sector(pTri->sector);
		}
	}

	// First hit within 1000 m: the facing sector of a portal hit if
	// `portal_sector_if_inside(portal_index)` accepts it (it checks that the
	// query point lies inside that sector), otherwise the static model's
	// sector. Null when neither model is hit.
	template <class PortalSectorIfInside, class StaticSector>
	inline IRender_Sector* detect_last(xrXRC& xrc, const CDB::MODEL* portals, const CDB::MODEL* static_model,
	                                   const Fvector& P, const Fvector& dir,
	                                   PortalSectorIfInside&& portal_sector_if_inside, StaticSector&& static_sector)
	{
		xrc.ray_options(CDB::OPT_ONLYNEAREST);
		// Portals model
		if (portals)
		{
			xrc.ray_query(portals, P, dir, 1000.f);
			if (xrc.r_count())
			{
				CDB::RESULT* RP = xrc.r_begin();
				const CDB::TRI* pTri = portals->get_tris() + RP->id;
				if (IRender_Sector* S = portal_sector_if_inside(pTri->dummy))
					return S;
			}
		}

		// Geometry model
		xrc.ray_query(static_model, P, dir, 1000.f);
		if (xrc.r_count())
		{
			CDB::RESULT* RP = xrc.r_begin();
			return static_sector(RP->sector);
		}

		return nullptr;
	}

	// Straight down first (most callers stand on a floor), straight up as the
	// fallback. `probe(P, dir)` is one of the queries above.
	template <class Probe>
	inline IRender_Sector* down_then_up(const Fvector& P, Probe&& probe)
	{
		Fvector dir;
		dir.set(0, -1, 0);
		IRender_Sector* S = probe(P, dir);
		if (nullptr == S)
		{
			dir.set(0, 1, 0);
			S = probe(P, dir);
		}
		return S;
	}

	// Calls `on_portal(portal_index)` for every portal triangle in `portals`
	// that overlaps the volume. Callers handle a null model themselves.
	template <class OnPortal>
	inline void for_each_portal_in_box(xrXRC& xrc, const CDB::MODEL* portals, const Fvector& b_center,
	                                   const Fvector& b_dim, OnPortal&& on_portal)
	{
		xrc.box_options(CDB::OPT_FULL_TEST);
		xrc.box_query(portals, b_center, b_dim);
		for (int K = 0; K < xrc.r_count(); K++)
			on_portal(portals->get_tris()[xrc.r_begin()[K].id].dummy);
	}

	template <class OnPortal>
	inline void for_each_portal_in_frustum(xrXRC& xrc, const CDB::MODEL* portals, const CFrustum& frustum,
	                                       OnPortal&& on_portal)
	{
		xrc.frustum_options(CDB::OPT_FULL_TEST);
		xrc.frustum_query(portals, frustum);
		for (int K = 0; K < xrc.r_count(); K++)
			on_portal(portals->get_tris()[xrc.r_begin()[K].id].dummy);
	}
}
