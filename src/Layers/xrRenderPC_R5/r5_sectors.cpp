// r5_sectors.cpp : sector/portal load, store and teardown, R5-native
// ray-detect, the portal-clipped traverse collector, and the
// non-recursive volume-touch helpers.
//
// Load/store ports R4's own LoadSectors and the sector/portal third of
// its level_Unload; detect ports shared r__sector_detect.cpp onto the
// storage below; TraverseSectors is the R5-native replacement for shared
// CSector::traverse; detectSectorsBox/Frustum port shared
// detectSectors_sphere/frustum. See r5_sectors.h for the contract every
// entry point here has to satisfy, and for why the shared CSector/CPortal
// classes are not reused directly.

#include "stdafx.h"
#include "r5.h"
#include "r5_sectors.h"
#include "../xrRender/FBasicVisual.h"
#include "../../xrEngine/xrLevel.h"
#include "../../xrCDB/xrCDB.h"
#include "../../xrCDB/Frustum.h"
#include "../xrRenderVK/vkLog.h"
//	FVF::L/F_L, the R4-exact vertex format the fade-quad geometry uses.
#include "../xrRender/FVF.h"
//	CEnvDescriptor - fade_portals_render's ambient-tinted alpha read.
#include "../../xrEngine/environment.h"

//	r5.cpp owns the storage for these (recomputed in Calculate() every
//	frame); this is the same extern-per-TU pattern r5.cpp itself and shared
//	r__sector.cpp use for the identical globals. Needed here for
//	traverse_recurse's portal SSA-discard/SSA-fade gate.
extern float r_ssaDISCARD;
extern float r_ssaLOD_A, r_ssaLOD_B;

namespace
{
	// On-disk portal record, fsL_PORTALS. Identical layout to R4's private
	// b_portal, and kept file-local here too: it describes a wire format,
	// not an API other code calls.
	struct b_portal
	{
		u16 sector_front;
		u16 sector_back;
		svector<Fvector, 6> vertices;
	};
}

void CPortal_R5::Setup(const Fvector* V, u32 vcnt, CSector_R5* sec_front, CSector_R5* sec_back)
{
	Fbox BB;
	BB.invalidate();
	for (u32 v = 0; v < vcnt; v++)
		BB.modify(V[v]);
	BB.getsphere(sphere.P, sphere.R);

	poly.assign(V, V + vcnt);
	front = sec_front;
	back = sec_back;

	// Plane normal: average of the fan-triangulated face normals, exactly
	// shared CPortal::Setup's math including its x87 precision bracket -
	// ported verbatim rather than re-derived, because every portal-clip
	// test downstream has to agree with R4's geometry here.
	Fvector N, T;
	N.set(0.f, 0.f, 0.f);

	FPU::m64r();
	u32 cnt = 0;
	for (u32 i = 2; i < vcnt; i++)
	{
		T.mknormal_non_normalized(poly[0], poly[i - 1], poly[i]);
		float m = T.magnitude();
		if (m > EPS_S)
		{
			N.add(T.div(m));
			cnt++;
		}
	}
	R_ASSERT2(cnt, "Invalid portal detected");
	N.div(float(cnt));
	plane.build(poly[0], N);
	FPU::m24r();
}

void CSector_R5::load(IReader& fs)
{
	// Portal-ID list, resolved through CRender::getPortal - the same
	// lookup shape shared CSector::load uses, with the same contract: the
	// portal shell at that index already exists (LoadSectors sizes
	// m_portals before any sector is loaded) even though its geometry is
	// not Setup() until LoadSectors' second pass, after every sector is.
	u32 size = fs.find_chunk(fsP_Portals);
	R_ASSERT(0 == (size & 1));
	u32 count = size / 2;
	portals.reserve(count);
	while (count)
	{
		u16 ID = fs.r_u16();
		portals.push_back(static_cast<CPortal_R5*>(RImplementation.getPortal(ID)));
		count--;
	}

	// Root visual. Gated on g_dedicated_server exactly as shared
	// CSector::load is: a dedicated server never runs LoadVisuals, so
	// Visuals[] is empty and there is no visual to resolve.
	if (g_dedicated_server)
		root = nullptr;
	else
	{
		size = fs.find_chunk(fsP_Root);
		R_ASSERT(size == 4);
		root = static_cast<dxRender_Visual*>(RImplementation.getVisual(static_cast<int>(fs.r_u32())));
	}
}

void CRender::LoadSectors(IReader* fs)
{
	// Portal shells first. R4 resizes its Portals[] and heap-allocates a
	// CPortal per slot; R5 owns the shells by value in one allocation
	// instead. m_portals is sized exactly once, right here, and never
	// grows again for the level's lifetime, so every pointer taken into it
	// below (CSector_R5::load's portal-ID lookups, CPortal_R5::front/back)
	// stays valid without a per-portal xr_new/xr_delete pair.
	u32 portal_bytes = fs->find_chunk(fsL_PORTALS);
	R_ASSERT2(0 == portal_bytes % sizeof(b_portal),
	          "level.geom: fsL_PORTALS chunk size is not a multiple of "
	          "sizeof(b_portal) - level built against a different portal record layout");
	u32 portal_count = portal_bytes / sizeof(b_portal);
	m_portals.clear();
	m_portals.resize(portal_count);

	// Sectors: two passes over fsL_SECTORS. R4 push_backs a heap-allocated
	// CSector as it walks, so its container never needs the count up
	// front. R5 owns CSector_R5 by value, so the first pass only counts
	// sub-chunks (open/close, no allocation, no load) to size m_sectors
	// once and the second pass loads into stable in-place slots.
	//
	// Both passes must see the same sub-chunks, and do: each opens a FRESH
	// IReader over fsL_SECTORS and walks sub-chunk IDs 0..N-1 strictly
	// ascending, which is exactly the sequential pattern the chunk
	// finder's next-position cache is built for - the two passes agree
	// whether that cache hits or falls back to a rewind and full scan.
	//
	// Named deviation from R4: the counting pass is R5-only machinery, and
	// exists solely because these sectors are owned by value.
	u32 sector_count = 0;
	if (IReader* S = fs->open_chunk(fsL_SECTORS))
	{
		for (u32 i = 0;; i++)
		{
			IReader* P = S->open_chunk(i);
			if (!P)
				break;
			P->close();
			sector_count++;
		}
		S->close();
	}
	m_sectors.clear();
	m_sectors.resize(sector_count);
	if (sector_count)
	{
		IReader* S = fs->open_chunk(fsL_SECTORS);
		R_ASSERT(S);
		for (u32 i = 0; i < sector_count; i++)
		{
			IReader* P = S->open_chunk(i);
			R_ASSERT(P);
			m_sectors[i].id = i;
			m_sectors[i].load(*P);
			P->close();
		}
		S->close();

		//	Flat visited-portal table layout (R5_SectorFrustums::done_portal):
		//	every sector's portal list is final now, so hand each a contiguous
		//	slot run.
		u32 slot_base = 0;
		for (CSector_R5& sec : m_sectors)
		{
			sec.portal_slot_base = slot_base;
			slot_base += u32(sec.portals.size());
		}
	}

	// Portals, second pass: geometry + front/back wiring (m_sectors is
	// fully populated and stable by now) + triangulation into the CDB
	// collector rmPortals is built from. R4's shape verbatim.
	xr_delete(rmPortals);
	if (portal_count)
	{
		CDB::Collector CL;
		fs->find_chunk(fsL_PORTALS);
		for (u32 i = 0; i < portal_count; i++)
		{
			b_portal P;
			fs->r(&P, sizeof(P));
			m_portals[i].Setup(P.vertices.begin(), P.vertices.size(),
			                   sector_at(static_cast<int>(P.sector_front)),
			                   sector_at(static_cast<int>(P.sector_back)));
			for (u32 j = 2; j < P.vertices.size(); j++)
				CL.add_face_packed_D(P.vertices[0], P.vertices[j - 1], P.vertices[j], i);
		}
		if (CL.getTS() < 2)
		{
			// Degenerate fallback, verbatim R4: a portal set triangulating
			// to fewer than 2 faces (the minimum CDB::MODEL::build
			// accepts) gets one throwaway triangle far outside any real
			// level bound so the model still builds; nothing ever tests
			// against geometry out there.
			Fvector v1, v2, v3;
			v1.set(-20000.f, -20000.f, -20000.f);
			v2.set(-20001.f, -20001.f, -20001.f);
			v3.set(-20002.f, -20002.f, -20002.f);
			CL.add_face_packed_D(v1, v2, v3, 0);
		}
		rmPortals = xr_new<CDB::MODEL>();
		rmPortals->build(CL.getV(), int(CL.getVS()), CL.getT(), int(CL.getTS()));
	}

	// Reset BOTH halves of Calculate()'s camera-sector cache at the load
	// boundary, not just pLastSector: a stale vLastCameraPos from the
	// previous level could make the first Calculate() after this load see
	// "camera hasn't moved" and skip detection on a frame it must not.
	pLastSector = nullptr;
	//	Bump the generation stamp CLight_R5::resolve_smap_sector's
	//	cross-transition guard reads - see CRender::m_sectors_generation's
	//	own comment for the dangling/stale-pointer hazard this closes.
	++m_sectors_generation;
	vLastCameraPos.set(0.f, 0.f, 0.f);

	// Largest-root-box outdoor sector pick, verbatim R4: no on-disk flag
	// says which sector is outdoors, so the largest sector by root-visual
	// bounding volume stands in for it.
	CSector_R5* largest = nullptr;
	float largest_vol = 0.f;
	for (CSector_R5& S : m_sectors)
	{
		if (!S.root)
			continue;
		float vol = S.root->vis.box.getvolume();
		if (vol > largest_vol)
		{
			largest_vol = vol;
			largest = &S;
		}
	}
	pOutdoorSector = largest;

	if (RenderDebug::Enabled())
	{
		// Signed so "-1" reads unambiguously as "none" next to a real
		// index - m_sectors.size() can itself be a valid index-adjacent
		// number, which an unsigned sentinel would make ambiguous at a
		// glance.
		s32 outdoor_id = pOutdoorSector ? s32(pOutdoorSector - m_sectors.data()) : -1;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK level: %u sectors, %u portals, outdoor sector %d, rmPortals %u tri",
		    u32(m_sectors.size()), u32(m_portals.size()), outdoor_id,
		    rmPortals ? u32(rmPortals->get_tris_count()) : 0u);
	}
}

void CRender::UnloadSectors()
{
	// Symmetric with LoadSectors, R4's shape verbatim: rmPortals dies
	// first, then both storage vectors clear. Full teardown between
	// levels, unlike Details (kept alive and rebuilt on the next load) -
	// sectors/portals carry no cross-level state worth reusing.
	xr_delete(rmPortals);
	pLastSector = nullptr;
	vLastCameraPos.set(0.f, 0.f, 0.f);
	pOutdoorSector = nullptr;
	//	See the matching LoadSectors comment above.
	++m_sectors_generation;
	m_sectors.clear();
	m_portals.clear();
}

IRender_Portal* CRender::getPortal(int id)
{
	VERIFY2(id >= 0 && id < int(m_portals.size()), "bad portal id");
	return &m_portals[id];
}

CSector_R5* CRender::sector_at(int id)
{
	// R4's getSector(int) shape exactly: bounds-checked, nullptr on a miss
	// rather than an assert. Portal records carry the "no sector on this
	// side" case as an out-of-range u16 (open air/exterior), so a miss
	// here is an expected, not exceptional, input.
	if (id < 0 || id >= int(m_sectors.size()))
		return nullptr;
	return &m_sectors[id];
}

//	R5-native ray-detect, ported from shared r__sector_detect.cpp onto the
//	storage above. thread_local for the same reason the shared file's
//	collider is: detect can run off the frame-loop thread - the spatial
//	sector refresh calls CRender::detectSector(P) directly, not gated to
//	Calculate().
namespace
{
	thread_local xrXRC sector_detect_xrc;
}

int CRender::translateSector(IRender_Sector* pSector)
{
	//	Shared CRender::translateSector's contract: null in, -1 out; a
	//	non-null pointer that isn't one of ours is a caller bug (FATAL
	//	there). Linear scan by address equality against m_sectors, the same
	//	O(n) shape as R4's Sectors[] walk - equality is well-defined for an
	//	arbitrary IRender_Sector* the way relational comparison is not, so
	//	this never trusts pSector's provenance the way pointer-arithmetic
	//	indexing would.
	if (!pSector)
		return -1;

	for (size_t i = 0; i < m_sectors.size(); ++i)
	{
		if (static_cast<IRender_Sector*>(&m_sectors[i]) == pSector)
			return int(i);
	}

	R_ASSERT2(false, "Sector was not found!");
	return -1;
}

//	Two-direction probe shared by detectSector(P) below. Private the way
//	sector_at is: R4 exposes this overload publicly, but nothing outside
//	CRender::detectSector(P) calls it in-tree, matching sector_at's own
//	"load-time-only lookup, not part of the public contract" reasoning.
IRender_Sector* CRender::detectSector(const Fvector& P, Fvector& dir)
{
	//	One-sector fast path, verbatim R4: a level with a single sector (or
	//	none - nothing to disambiguate against) is that sector or nothing.
	if (SectorsCount() == 1)
		return pOutdoorSector;

	sector_detect_xrc.ray_options(CDB::OPT_ONLYNEAREST);

	//	Portal model: nearest rmPortals hit, if any.
	int id1 = -1;
	float range1 = 500.f;
	if (rmPortals)
	{
		sector_detect_xrc.ray_query(rmPortals, P, dir, range1);
		if (sector_detect_xrc.r_count())
		{
			CDB::RESULT* RP1 = sector_detect_xrc.r_begin();
			id1 = RP1->id;
			range1 = RP1->range;
		}
	}

	//	Static geometry model: g_pGameLevel->ObjectSpace's Static
	//	CDB::MODEL, the same collision geometry R4 ray-tests here - shared
	//	xrEngine state, not anything this renderer loads itself. Its
	//	CDB::TRI records come straight off level.cform's on-disk layout,
	//	which already carries the packed sector:16 bitfield the cform
	//	format has always had, so every renderer ray-tests the identical
	//	model and tri->sector resolution needs no R5-side tagging.
	int id2 = -1;
	float range2 = range1;
	sector_detect_xrc.ray_query(g_pGameLevel->ObjectSpace.GetStaticModel(), P, dir, range2);
	if (sector_detect_xrc.r_count())
	{
		CDB::RESULT* RP2 = sector_detect_xrc.r_begin();
		id2 = RP2->id;
		range2 = RP2->range;
	}

	//	Nearest of the two models wins; a tie (within EPS) prefers the
	//	portal hit, verbatim R4.
	int ID;
	if (id1 >= 0)
		ID = (id2 >= 0) ? ((range1 <= range2 + EPS) ? id1 : id2) : id1;
	else if (id2 >= 0)
		ID = id2;
	else
		return nullptr;

	if (ID == id1)
	{
		//	Portal hit: the sector on P's side of the portal plane.
		//	pTri->dummy is the raw portal index add_face_packed_D took as
		//	its 4th argument when LoadSectors triangulated rmPortals, not
		//	the packed material/sector bitfield add_face_packed uses -
		//	direct portal index, same as R4's Portals[pTri->dummy].
		CDB::TRI* pTri = rmPortals->get_tris() + ID;
		return m_portals[pTri->dummy].getSectorFacing(P);
	}
	else
	{
		//	Static hit: the tri's own packed sector field.
		CDB::TRI* pTri = g_pGameLevel->ObjectSpace.GetStaticTris() + ID;
		return sector_at(int(pTri->sector));
	}
}

IRender_Sector* CRender::detectSector(const Fvector& P)
{
	//	Verbatim R4: straight down first (the common case - most detect
	//	calls are for something standing on a floor), straight up as the
	//	fallback for a point below every floor a downward ray would hit
	//	(underslung geometry, a portal seam at foot level).
	Fvector dir;
	dir.set(0.f, -1.f, 0.f);
	IRender_Sector* S = detectSector(P, dir);
	if (!S)
	{
		dir.set(0.f, 1.f, 0.f);
		S = detectSector(P, dir);
	}
	return S;
}

IRender_Sector* CRender::detectLastSector(const Fvector& P)
{
	//	Verbatim R4: the same two-direction probe as detectSector(P), but
	//	capped to a shorter 1000 m ray and, on a portal hit, an extra
	//	containment check against the facing sector's root visual bounding
	//	box - a portal ray can graze a portal whose facing sector's
	//	geometry P does not actually sit inside (a portal on the far side
	//	of a thin wall, say). Calculate() drives this call every frame from
	//	the camera position, so the extra box test is worth paying for on
	//	the cache-refresh path specifically.
	if (SectorsCount() == 1)
		return pOutdoorSector;

	const auto probe = [this](const Fvector& probe_P, Fvector& dir) -> IRender_Sector*
	{
		sector_detect_xrc.ray_options(CDB::OPT_ONLYNEAREST);

		if (rmPortals)
		{
			sector_detect_xrc.ray_query(rmPortals, probe_P, dir, 1000.f);
			if (sector_detect_xrc.r_count())
			{
				CDB::RESULT* RP = sector_detect_xrc.r_begin();
				CDB::TRI* pTri = rmPortals->get_tris() + RP->id;
				CSector_R5* S = m_portals[pTri->dummy].getSectorFacing(probe_P);
				//	front/back can be null - that side opens onto no loaded
				//	sector, an exterior-facing portal - so S itself, not
				//	just S->root, needs the guard.
				if (S && S->root && S->root->vis.box.contains(probe_P))
					return S;
			}
		}

		sector_detect_xrc.ray_query(g_pGameLevel->ObjectSpace.GetStaticModel(), probe_P, dir, 1000.f);
		if (sector_detect_xrc.r_count())
		{
			CDB::RESULT* RP = sector_detect_xrc.r_begin();
			return sector_at(int(RP->sector));
		}

		return nullptr;
	};

	Fvector dir;
	dir.set(0.f, -1.f, 0.f);
	IRender_Sector* S = probe(P, dir);
	if (!S)
	{
		dir.set(0.f, 1.f, 0.f);
		S = probe(P, dir);
	}
	return S;
}

bool CRender::is_sector_visible(const IRender_Sector* sector) const
{
	//	R4 CDSGraphManager::is_sector_visible contract: the traversal's
	//	start sector is always visible (also covers null==null); otherwise
	//	the sector needs a non-empty frustum list from this frame's
	//	TraverseSectors walk.
	if (sector == static_cast<const IRender_Sector*>(pLastSector))
		return true;

	//	Every sector R5 hands out is a CSector_R5 (m_sectors storage), so the
	//	downcast is exact; the lookup is one indexed read by CSector_R5::id.
	return m_camera_sector_frustums.is_reached(static_cast<const CSector_R5*>(sector));
}

bool R5_SectorFrustums::is_reached(const CSector_R5* s) const
{
	return s && is_reached(s->id);
}

const xr_vector<CFrustum>* R5_SectorFrustums::frustums_of(const CSector_R5* s) const
{
	if (!s || s->id >= by_sector.size() || by_sector[s->id].empty())
		return nullptr;
	return &by_sector[s->id];
}

void R5_SectorFrustums::push(const CSector_R5* s, const CFrustum& F)
{
	R_ASSERT(s && s->id < by_sector.size());
	xr_vector<CFrustum>& list = by_sector[s->id];
	if (list.empty())
		reached_ids.push_back(s->id);
	list.push_back(F);
}

//	Portal-clipped traverse collector. Full contract in r5_sectors.h beside
//	TraverseSectors' and CPortal_R5::getSector's declarations; this is the
//	recursion itself.
namespace
{
	//	Per-query state. The visited-portal guard and the sector-level dedup
	//	`visit` needs both live in `fr` (R5_SectorFrustums: dense, indexed by
	//	CSector_R5::id / portal slot, reusable across walks). External to
	//	CSector_R5 and scoped to a single TraverseSectors call - the same
	//	reason CSector_R5 carries no traverse() member.
	struct TraverseState
	{
		R5_SectorFrustums* fr = nullptr;
		CSector_R5* start = nullptr;
		u32 options = 0;
		xr_vector<FadedPortal>* out_faded = nullptr;
		SectorTraverseStats counters;
	};

	void traverse_recurse(CSector_R5* sector, const CFrustum& F, const Fvector& vBase,
	                       const Fmatrix& mFullXFORM, const SectorVisitor& visit,
	                       TraverseState& state, u32 depth)
	{
		if (depth > state.counters.max_depth)
			state.counters.max_depth = depth;

		//	Pushed on EVERY entry into this sector, not just the first,
		//	verbatim R4: a sector reached through two different portals ends
		//	up with two accumulated frustums, and the consuming per-leaf
		//	testSAABB must test against both (union semantics, R4's
		//	add_Static_MultiFrustum).
		//	A sector is "seen" exactly when it already holds a frustum, so the
		//	first-entry test reads the list before the push below.
		R5_SectorFrustums& fr = *state.fr;
		const bool first_entry = sector->id < fr.by_sector.size() && fr.by_sector[sector->id].empty();
		fr.push(sector, F);

		if (first_entry)
		{
			++state.counters.sectors_visited;
			visit(sector);
		}

		//	cam_pos/test_sphere_r hoisted out of the portal loop the same
		//	way R4 hoists them out of its own: they are per-traverse-call
		//	constants, not per-portal.
		const Fvector& cam_pos = Device.vCameraPosition_saved;
		const float test_sphere_r = VIEWPORT_NEAR + EPS_L;

		for (u32 pi = 0, pn = u32(sector->portals.size()); pi < pn; ++pi)
		{
			CPortal_R5* portal = sector->portals[pi];
			const u32 done_slot = sector->portal_slot_base + pi;
			//	Already recursed through this portal from this sector on an
			//	earlier entry into it - R4's per-sector visited-portal guard.
			if (fr.done_portal[done_slot])
				continue;

			++state.counters.portals_considered;

			//	Early-out sphere, verbatim R4 - pure frustum/bounding-sphere
			//	geometry, no Device dependency.
			if (!F.testSphere_dirty(portal->sphere.P, portal->sphere.R))
			{
				++state.counters.portals_rejected_sphere;
				continue;
			}

			//	Target sector: R4's exact two-branch gate - getSector(this)
			//	only when the portal's bounding sphere contains the render
			//	camera AND the camera sits within test_sphere_r of the
			//	portal plane (player standing in the doorway); otherwise
			//	getSectorBack(vBase), the general case. See
			//	CPortal_R5::getSectorBack's own comment for why the camera
			//	read is real R4 behaviour even from a per-light walk, not a
			//	camera-only special case to drop.
			CSector_R5* target =
			    (portal->sphere.P.distance_to(cam_pos) < portal->sphere.R &&
			     portal->distance(cam_pos) <= test_sphere_r)
			        ? portal->getSector(sector)
			        : portal->getSectorBack(vBase);
			if (!target || target == sector || target == state.start)
			{
				++state.counters.portals_rejected_target;
				continue;
			}

			//	Portal debug-overlay gate. R4 writes
			//	`i_options & VQ_FADE | VQ_SSA && psDeviceFlags.test(rsDrawPortals)`,
			//	which with C++ precedence (`&` > `|` > `&&`) parses as
			//	`((i_options & VQ_FADE) | VQ_SSA) && rsDrawPortals`. VQ_SSA is
			//	a nonzero compile-time constant, so the left operand is
			//	always true and the options operand drops out entirely: R4's
			//	effective condition, for every walk, is
			//	`psDeviceFlags.test(rsDrawPortals)` alone.
			//
			//	Two consequences this arm must preserve. With rsDrawPortals
			//	off (normal play) it is always false, so every portal falls
			//	through to the real SSA gate below and R4's else-branch
			//	exclusivity holds: large/near portals recurse only, tiny/far
			//	portals fade only, and only the narrow band between
			//	r_ssaLOD_B and r_ssaLOD_A does both. With rsDrawPortals on it
			//	fires for every portal any walk considers, but only the
			//	camera walk passes a non-null out_faded, so only its portals
			//	reach the green overlay draw - matching R4 draining only its
			//	main walk's own stash.
			if (psDeviceFlags.test(rsDrawPortals))
			{
				++state.counters.portals_fade_full;
				//	R4's fade_portal applies HOM.visible to the portal's
				//	unclipped bounding SPHERE; applied here before the
				//	stash rather than inside a member function.
				if (state.out_faded && RImplementation.HOM.visible(portal->sphere))
					state.out_faded->push_back({portal, 1.f});
			}
			else if (state.options & TQ_SSA)
			{
				//	R4's SSA derivation verbatim: solid angle scaled by the
				//	portal plane's facing against the direction to it.
				Fvector dir2portal;
				dir2portal.sub(portal->sphere.P, vBase);
				const float R = portal->sphere.R;
				const float distSQ = dir2portal.square_magnitude();
				float ssa = R * R / distSQ;
				dir2portal.div(_sqrt(distSQ));
				ssa *= _abs(portal->plane.n.dotproduct(dir2portal));
				if (ssa < r_ssaDISCARD)
				{
					++state.counters.portals_ssa_rejected;
					continue;
				}

				//	R4's fade band verbatim.
				if (state.options & TQ_FADE)
				{
					if (ssa < r_ssaLOD_A)
					{
						++state.counters.portals_ssa_faded;
						if (state.out_faded && RImplementation.HOM.visible(portal->sphere))
							state.out_faded->push_back({portal, ssa});
					}

					if (ssa < r_ssaLOD_B)
					{
						++state.counters.portals_rejected_ssa_band;
						continue;
					}
				}
			}

			//	Clip the portal polygon against the CURRENT frustum,
			//	verbatim R4. A portal polygon is at most 6 verts per the
			//	on-disk record above - well inside sPoly's FRUSTUM_SAFE
			//	capacity.
			sPoly src(portal->poly.data(), int(portal->poly.size()));
			sPoly dst;
			sPoly* clipped = F.ClipPoly(src, dst);
			++state.counters.portals_clipped;
			if (!clipped)
				continue;

			//	Cull by HOM (slower algo), verbatim R4, on the CLIPPED
			//	polygon: a different HOM overload and argument than the
			//	fade-stash gate above, which tests the portal's whole
			//	unclipped bounding sphere. Both are real R4 calls, not
			//	duplicates of each other.
			if ((state.options & TQ_HOM) && !RImplementation.HOM.visible(*clipped))
			{
				++state.counters.portals_rejected_hom;
				continue;
			}

			//	Mark this (sector, portal) pair done before recursing: a re-entry into
			//	this sector through another portal then skips it (R4 visited-portal guard).
			fr.done_portal[done_slot] = 1;
			fr.touched_done.push_back(done_slot);

			//	New frustum from the clipped portal, radiating from the same
			//	apex (vBase) the top-level call was seeded with.
			//	CFrustum::CreateFromPortal is the identical math shared
			//	r__sector.cpp duplicates file-locally, reused directly
			//	because it already lives in xrCDB with no Device or
			//	dsgraph-manager dependency. Its vPN parameter is never read
			//	in that function's body; the zeroed local below exists only
			//	to satisfy the signature.
			Fvector unusedVPN;
			unusedVPN.set(0.f, 0.f, 0.f);
			Fvector base = vBase;
			Fmatrix xform = mFullXFORM;
			CFrustum child;
			child.CreateFromPortal(clipped, unusedVPN, base, xform);

			traverse_recurse(target, child, vBase, mFullXFORM, visit, state, depth + 1);
		}
	}

	//	-dxdebug throttle state (R5_TraverseReport, render thread only), keyed
	//	per SEED SECTOR. A single global
	//	next-allowed-time would only ever let the first TraverseSectors call
	//	of each window through: call order within a frame is deterministic,
	//	so the same light/face would win every time and every other seed
	//	would go unsampled. g_traverse_dbg_agg instead accumulates over
	//	EVERY call regardless of throttle or seed, so "did anything recurse
	//	in the last window" is never contaminated by which single call the
	//	per-seed throttle printed - a point light's 6 faces share one seed
	//	sector and cannot be told apart by seed alone, but the aggregate
	//	counts all 6.
	struct TraverseDbgAgg
	{
		u32 calls = 0; // TraverseSectors invocations since the last print
		u32 recursed = 0; // of those, how many reached sectors_visited > 1
		u32 any_clip = 0; // of those, how many had portals_clipped > 0
	};
	xr_map<CSector_R5*, u32> g_traverse_dbg_next;
	TraverseDbgAgg g_traverse_dbg_agg;
	u32 g_traverse_dbg_agg_next = 0;
}

void TraverseSectors(CSector_R5* seed, const CFrustum& frustum, const Fvector& vBase,
                      const Fmatrix& mFullXFORM, const SectorVisitor& visit,
                      SectorTraverseStats* stats, u32 options,
                      xr_vector<FadedPortal>* out_faded,
                      R5_SectorFrustums* out_frustums)
{
	if (!seed)
		return;

	//	A caller without a reusable table (r5_fluid's per-frame query) gets a
	//	local one: the recursion's bookkeeping lives in it either way.
	R5_SectorFrustums local;
	R5_SectorFrustums* fr = out_frustums;
	if (!fr)
	{
		fr = &local;
		fr->reset(RImplementation.m_sectors.size());
	}

	//	Visited-portal table, one slot per (sector, portal-list entry). Sized
	//	lazily to the level's total; a size change means a different level, so
	//	nothing in it can be live.
	R_ASSERT(!RImplementation.m_sectors.empty());
	const CSector_R5& last = RImplementation.m_sectors.back();
	const size_t slot_count = size_t(last.portal_slot_base) + last.portals.size();
	if (fr->done_portal.size() != slot_count)
	{
		fr->done_portal.assign(slot_count, 0);
		fr->touched_done.clear();
	}

	TraverseState state;
	state.fr = fr;
	state.start = seed;
	state.options = options;
	state.out_faded = out_faded;
	traverse_recurse(seed, frustum, vBase, mFullXFORM, visit, state, 0);

	if (stats)
		*stats = state.counters;
}

//	-dxdebug report, kept out of TraverseSectors itself. Render thread only, fed the stats a
//	finished walk produced.
void R5_TraverseReport(CSector_R5* seed, const Fvector& vBase, u32 options, const SectorTraverseStats& counters)
{
	if (!seed)
		return;
	if (RenderDebug::Enabled())
	{
		//	Aggregate accumulates unconditionally, every call - see the
		//	TraverseDbgAgg comment above for why this is what makes the
		//	printed 'recursed'/'any clip' numbers trustworthy where a
		//	single throttled sample cannot be.
		++g_traverse_dbg_agg.calls;
		if (counters.sectors_visited > 1)
			++g_traverse_dbg_agg.recursed;
		if (counters.portals_clipped > 0)
			++g_traverse_dbg_agg.any_clip;

		//	Per-seed sample: one representative call's full breakdown,
		//	throttled per SEED SECTOR rather than through one shared global
		//	gate, so distinct seeds print independently instead of a
		//	deterministic first-call-of-the-window starving every other
		//	light/face. vBase is printed so a sample can be matched against
		//	the same frame's spot/point shadow-map lines to identify which
		//	light and call it came from. The portal SSA/fade/HOM columns
		//	must stay zero for options=0 walks, proving the gate is inert
		//	for them exactly as it is for R4's zero-option walks.
		if (r5_throttled(g_traverse_dbg_next[seed], 2000))
		{
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sector traverse: seed %p, vBase (%.2f %.2f %.2f), opt %u, %u sectors, %u portals clipped, depth %u, considered %u, rej sphere %u, rej target %u, faded %u, ssa-faded %u, ssa-rej %u, band-rej %u, hom-rej %u",
			    seed, vBase.x, vBase.y, vBase.z, options, counters.sectors_visited, counters.portals_clipped,
			    counters.max_depth, counters.portals_considered, counters.portals_rejected_sphere,
			    counters.portals_rejected_target, counters.portals_fade_full, counters.portals_ssa_faded,
			    counters.portals_ssa_rejected, counters.portals_rejected_ssa_band, counters.portals_rejected_hom);
		}

		//	Aggregate report, its own throttle: 'calls' below includes
		//	every call the per-seed sample above skipped - the one number
		//	on this line immune to which specific call a throttle let
		//	through. 'recursed'==0 across a real window near geometry that
		//	should recurse is the actual proof of a broken walk; a single
		//	sample's 'rej sphere == considered' is NOT that proof by
		//	itself - it is also exactly what a light/face whose cone
		//	legitimately contains no nearby portal looks like.
		if (r5_throttled(g_traverse_dbg_agg_next, 2000))
		{
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sector traverse agg: %u calls, %u recursed (sectors>1), %u had a clip",
			    g_traverse_dbg_agg.calls, g_traverse_dbg_agg.recursed, g_traverse_dbg_agg.any_clip);
			g_traverse_dbg_agg = TraverseDbgAgg{};
		}
	}
}

//	Non-recursive volume-touch helpers, the R5-native port of shared
//	detectSectors_sphere/frustum: the direct-portal-touch queries R4's light
//	callers use instead of a full recursive traverse. Every portal whose
//	triangle in rmPortals overlaps the query volume contributes its
//	front/back sector directly - one hop, no further recursion through
//	those sectors' own portals. Output goes through SectorVisitor rather
//	than R4's FixedSet out-param, dedup'd locally the same way a FixedSet
//	already is, so a caller sees each reachable sector exactly once
//	regardless of how many hit portals reference it.
namespace
{
	//	First-seen dedupe for one detectSectors query. A light touches a handful of adjacent sectors, so the
	//	common case lives entirely in the stack buffer and never allocates; only a query touching more
	//	distinct sectors than the buffer holds spills to a vector. Both parts are scanned linearly.
	struct SectorSeenSet
	{
		static constexpr size_t STACK_CAP = 64;
		CSector_R5* stack[STACK_CAP];
		size_t stack_n = 0;
		xr_vector<CSector_R5*> spill;

		// True when `s` was not present (and is now recorded).
		bool insert(CSector_R5* s)
		{
			for (size_t i = 0; i < stack_n; ++i)
				if (stack[i] == s)
					return false;
			for (CSector_R5* p : spill)
				if (p == s)
					return false;
			if (stack_n < STACK_CAP)
				stack[stack_n++] = s;
			else
				spill.push_back(s);
			return true;
		}
	};
} // namespace

void CRender::detectSectorsBox(CSector_R5* sector, const Fvector& center, const Fvector& half_dim, const SectorVisitor& visit)
{
	SectorSeenSet seen;
	auto emit = [&](CSector_R5* s)
	{
		if (s && seen.insert(s))
			visit(s);
	};

	emit(sector);
	if (!rmPortals)
		return;

	//	R4 names this overload detectSectors_sphere even though it is a box
	//	test - its point-light caller already passes a cube of half-extent
	//	`range` per axis, not a true sphere. Renamed here for accuracy;
	//	behaviour (the box_query call and its result walk) is unchanged.
	sector_detect_xrc.box_options(CDB::OPT_FULL_TEST);
	sector_detect_xrc.box_query(rmPortals, center, half_dim);
	for (int k = 0; k < sector_detect_xrc.r_count(); ++k)
	{
		CDB::TRI* tri = rmPortals->get_tris() + sector_detect_xrc.r_begin()[k].id;
		CPortal_R5& portal = m_portals[tri->dummy];
		emit(portal.front);
		emit(portal.back);
	}
}

void CRender::detectSectorsFrustum(CSector_R5* sector, const CFrustum& frustum, const SectorVisitor& visit)
{
	SectorSeenSet seen;
	auto emit = [&](CSector_R5* s)
	{
		if (s && seen.insert(s))
			visit(s);
	};

	emit(sector);
	if (!rmPortals)
		return;

	//	Verbatim R4's frustum overload.
	sector_detect_xrc.frustum_options(CDB::OPT_FULL_TEST);
	sector_detect_xrc.frustum_query(rmPortals, frustum);
	for (int k = 0; k < sector_detect_xrc.r_count(); ++k)
	{
		CDB::TRI* tri = rmPortals->get_tris() + sector_detect_xrc.r_begin()[k].id;
		CPortal_R5& portal = m_portals[tri->dummy];
		emit(portal.front);
		emit(portal.back);
	}
}

//	R5's port of light::has_light_visible_from_sectors (xrRender/light.cpp):
//
//		bool light::has_light_visible_from_sectors(CDSGraphManager& DM)
//		{
//			if (RImplementation.SectorsCount() <= 1) return true;
//			xrCriticalSectionGuard guard(&sectors_lc);
//			if (!m_sectors.size())get_sectors();
//			for (auto& node : m_sectors)
//			{
//				CSector* sector_ = (CSector*)node.key;
//				if (DM.is_sector_visible(sector_))
//					return true;
//			}
//			return false;
//		}
//
//	`SectorsCount() <= 1` is that function's OWN early-true, ported verbatim below: a level whose portal graph is trivial (0
//	or 1 sector) has nothing this gate can reject against. R4's per-sector visibility test, CDSGraphManager::is_sector_visible
//	(r__dsgraph_manager.h), is a SEPARATE nested function: `if (sector == i_start) return true;` then a membership-plus-non-empty
//	lookup into that frame's traverse-reached frustum map (`if (m_sector_frustums.find(sector)) return
//	!node->val.first.empty()`). The membership-plus-non-empty half is the shape m_camera_sector_frustums' R5 consumers use
//	(r5_scene.cpp's static/dynamic/particle admission: `auto reached = m_camera_sector_frustums.find(owner); if (reached ==
//	m_camera_sector_frustums.end()) ...`), reused below. The `sector == i_start` half needs no separate R5 branch:
//	TraverseSectors pushes the seed sector's own frustum into out_frustums unconditionally on first entry (traverse_recurse's
//	push at the top of its body, "verbatim R4"), so pLastSector satisfies the membership test like every other reached sector.
//
//	R4's `m_sectors` is this light's OWN detectSectors_sphere/frustum result (light::get_sectors(), same file) -
//	CLight_R5::m_light_sectors (r5.h) is that field's port, refreshed here through detectSectorsBox (POINT)/
//	detectSectorsFrustum (SPOT) above, the pair get_sectors() itself calls through detectSectors_sphere/frustum.
//
//	Deliberate R5 divergence (product direction): R4's loop rejects (returns false) whenever get_sectors() could not resolve
//	this light's own seed sector on THIS call - but light::get_sectors() retries SpatialComponent->spatial_updatesector() on
//	EVERY call while the seed stays unresolved (`if(0==sector) spatial_updatesector()`), so an R4 light only vanishes for the
//	calls before its seed settles, never permanently. This gate ADMITS rather than rejects while the seed is unresolved (a light
//	this renderer cannot yet place must not simply vanish) but preserves R4's RETRY: resolve_smap_sector() (this file) clears its
//	OWN m_smap_sector_dirty unconditionally once it runs, even on a null result, so an unconditional dirty/gen stamp would hand
//	back the same cached miss without ever calling detectSector() again. The seed_unresolved branch below therefore re-arms
//	m_smap_sector_dirty directly (this class's `friend class CRender` grant, the access render_smap_static_cached uses on
//	m_static_caster_cache) so the NEXT resolve_smap_sector() call - from this gate, or from render_spot_smap/render_point_smap -
//	retries the raw lookup. m_light_sectors_dirty/_gen are left unstamped for the same reason, so THIS gate also re-enters the
//	block on every future call until a seed resolves. A resolved-but-genuinely-empty walk (this light's own portal touch reached
//	no sector) is the only case that stamps clean and rejects - matching R4's loop falling through an equally empty m_sectors to
//	`return false`, once "empty because unresolved" and "empty because resolved-and-isolated" are told apart.
//
//	Five-branch admission census, printed alongside the admitted/rejected line (r5_rendertarget_accum.cpp): trivial +
//	seed_unresolved + walk_empty + visible + not_visible must sum to the total number of calls this gate receives, so a zero in
//	any one branch is decidable rather than assumed.
u32 g_sector_admission_trivial = 0;
u32 g_sector_admission_seed_unresolved = 0;
u32 g_sector_admission_walk_empty = 0;
u32 g_sector_admission_visible = 0;
u32 g_sector_admission_not_visible = 0;

bool CRender::light_visible_from_sectors(CLight_R5* L)
{
	if (SectorsCount() <= 1)
	{
		++g_sector_admission_trivial;
		return true;
	}

	if (L->m_light_sectors_dirty || L->m_light_sectors_gen != m_sectors_generation)
	{
		L->m_light_sectors.clear();
		CSector_R5* seed = L->resolve_smap_sector();
		if (!seed)
		{
			//	Re-arm the seed resolver's own cache so the NEXT call
			//	retries detectSector() instead of replaying this cached
			//	miss - see this function's header comment above. Leave
			//	m_light_sectors_dirty/_gen unstamped too, so this gate
			//	itself keeps re-entering this block on every future call
			//	until a seed resolves.
			L->m_smap_sector_dirty = true;
			++g_sector_admission_seed_unresolved;
			return true;
		}

		//	Same-shaped file-local collector as StaticSectorCollector
		//	(r5_scene.cpp's render_scene_static) - detectSectorsBox/Frustum take
		//	a SectorVisitor (fastdelegate), which cannot bind a
		//	capturing lambda directly.
		struct LightSectorCollector
		{
			xr_vector<CSector_R5*>* out;
			void on_sector(CSector_R5* s) { out->push_back(s); }
		} collector{&L->m_light_sectors};
		const SectorVisitor visit = xr_make_delegate(&collector, &LightSectorCollector::on_sector);

		if (IRender_Light::SPOT == L->get_type())
		{
			//	R4's frustum overload (X.S.frustum, light::get_sectors) -
			//	build_spot_xform is this light's own shadow-frustum
			//	builder, the same CFrustum render_spot_smap's own walk
			//	seeds from.
			Fmatrix xform;
			CFrustum F;
			build_spot_xform(L, xform, F);
			detectSectorsFrustum(seed, F, visit);
		}
		else // POINT
		{
			//	R4's sphere overload, verbatim: `Fvector().set(range,
			//	range, range)` centred on the light's own position.
			Fvector half_dim;
			half_dim.set(L->get_range(), L->get_range(), L->get_range());
			detectSectorsBox(seed, L->get_position(), half_dim, visit);
		}

		//	Resolved (seed found, walk run) - stamp clean/gen only here,
		//	never on an unresolved seed above.
		L->m_light_sectors_dirty = false;
		L->m_light_sectors_gen = m_sectors_generation;
	}

	if (L->m_light_sectors.empty())
	{
		//	Structurally unreachable under the current detectSectorsBox/Frustum (this file, above): both unconditionally
		//	`emit(sector)` - the resolved seed itself - before any portal query, so once `seed` is non-null (the only way this block runs)
		//	m_light_sectors always contains at least that entry. R4's shared detectSectors_sphere/frustum (r__sector_detect.cpp:156-159,
		//	183-186) have the same property (`m_sectors.insert(sector)` unconditionally before their portal walk), so this counter reading
		//	zero is a PROVEN structural fact shared with R4, not an unverified "gate never fires" zero. It is distinct from
		//	seed_unresolved above (a null seed returns earlier) and is kept as a defensive census branch for the five-branch contract,
		//	and as a genuine reject path should either collector's seed emission ever stop being unconditional.
		++g_sector_admission_walk_empty;
		return false;
	}

	for (CSector_R5* sector : L->m_light_sectors)
	{
		if (m_camera_sector_frustums.is_reached(sector))
		{
			++g_sector_admission_visible;
			return true;
		}
	}
	++g_sector_admission_not_visible;
	return false;
}

//	Drains m_faded_portals - this frame's TQ_FADE stash from the camera
//	walk - into one back-to-front triangle-fan draw, R4's fade_portal +
//	fade_render re-derived. Called from render_scene_forward() at R4's exact
//	slot: after the priority-1 dynamic draw, before the strict-sorted draw.
//
//	R4's HOM.visible gate on the portal's bounding sphere is applied at
//	COLLECT time, inside TraverseSectors, so every entry reaching
//	m_faded_portals has already passed it and this drain gates nothing.
//
//	No critical-section guard, unlike R4's f_portals member, which multiple
//	threads can push into through the object-set entry points that run off
//	the main thread under R1's threaded object update: m_faded_portals is
//	filled synchronously and single-threaded by exactly one TraverseSectors
//	call per frame, then drained by exactly one call to this function later
//	the same frame. No second writer may exist.
void CRender::fade_portals_render()
{
	if (m_faded_portals.empty())
		return;

	//	Re-sort, back to front, verbatim R4. Skipped under rsDrawPortals
	//	exactly as R4 skips it: the debug overlay draws every faded portal
	//	green, so relative depth order does not matter for it.
	if (!psDeviceFlags.test(rsDrawPortals))
	{
		std::sort(m_faded_portals.begin(), m_faded_portals.end(),
		          [](const FadedPortal& _1, const FadedPortal& _2)
		          {
			          float d1 = Device.vCameraPosition.distance_to_sqr(_1.portal->sphere.P);
			          float d2 = Device.vCameraPosition.distance_to_sqr(_2.portal->sphere.P);
			          return d2 > d1; // descending, back to front
		          });
	}

	//	Lazy create on first non-empty drain - see m_fade_shader/m_fade_geom
	//	for the idiom. R4 instead creates its equivalents unconditionally at
	//	renderer-create time.
	if (!m_fade_shader)
	{
		m_fade_shader.create("portal");
		m_fade_geom.create(FVF::F_L, RCache.Vertex.Buffer(), 0);
	}

	// calc poly-count, verbatim R4 (CPortal_R5 exposes its polygon
	// directly, with no getPoly() accessor).
	u32 _pcount = 0;
	for (const FadedPortal& fp : m_faded_portals)
		_pcount += u32(fp.portal->poly.size()) - 2;

	// fill buffers, verbatim R4.
	u32 _offset = 0;
	FVF::L* _v = (FVF::L*)RCache.Vertex.Lock(_pcount * 3, m_fade_geom.stride(), _offset);
	const float ssaRange = r_ssaLOD_A - r_ssaLOD_B;
	const Fvector _ambient_f = g_pGamePersistent->Environment().CurrentEnv->ambient;
	const u32 _ambient = psDeviceFlags.test(rsDrawPortals)
	                          ? u32(-1)
	                          : color_rgba_f(_ambient_f.x, _ambient_f.y, _ambient_f.z, 0.f);
	for (const FadedPortal& fp : m_faded_portals)
	{
		CPortal_R5* _P = fp.portal;
		u32 _clr = u32(-1);
		if (psDeviceFlags.test(rsDrawPortals))
			_clr = color_rgba(0, 255, 100, 255);
		else
		{
			float _ssa = fp.ssa;
			float ssaDiff = _ssa - r_ssaLOD_B;
			float ssaScale = ssaDiff / ssaRange;
			int iA = iFloor((1 - ssaScale) * 255.5f);
			clamp(iA, 0, 255);
			_clr = subst_alpha(_ambient, u32(iA));
		}

		// fill polys
		u32 _polys = u32(_P->poly.size()) - 2;
		for (u32 _pit = 0; _pit < _polys; ++_pit)
		{
			_v->set(_P->poly[0], _clr); ++_v;
			_v->set(_P->poly[_pit + 1], _clr); ++_v;
			_v->set(_P->poly[_pit + 2], _clr); ++_v;
		}
	}
	RCache.Vertex.Unlock(_pcount * 3, m_fade_geom.stride());

	// render, verbatim R4.
	RCache.set_xform_world(Fidentity);
	RCache.set_Shader(m_fade_shader);
	RCache.set_Geometry(m_fade_geom);
	RCache.set_CullMode(CULL_NONE);
	RCache.Render(D3DPT_TRIANGLELIST, _offset, _pcount);
	RCache.set_CullMode(CULL_CCW);

	// cleanup
	m_faded_portals.clear();
}
