// R5-owned sector/portal storage, the R5-native ray-detect helpers, and
// the portal-clipped traverse collector (TraverseSectors, SectorVisitor,
// SectorTraverseStats below; detectSectorsBox/Frustum sit on CRender
// because they need rmPortals/m_portals).
//
// This ports the DATA SHAPE of shared xrRender's CSector/CPortal onto
// R5-native types rather than reusing the shared classes: CSector::traverse
// is entangled with CDSGraphManager state this query has no use for - the
// RGraph capture, f_portals' critical-section-guarded member list, and the
// CDSGraphManager instance itself carrying options/vBase/xform/start as
// class fields. TraverseSectors is a from-scratch recursion over
// CSector_R5/CPortal_R5 with that machinery cut, while keeping R4's
// portal-level HOM/SSA/fade gates and its Device.vCameraPosition_saved
// target-selection gate: those are real R4 behaviour, ported through plain
// parameters instead of a reintroduced CDSGraphManager.
#pragma once

#include "../../xrEngine/Render.h" // IRender_Sector, IRender_Portal
#include "../../xrCore/xr_delegate.h" // SectorVisitor
#include "../../xrCDB/Frustum.h" // CFrustum by value: R5_SectorFrustums below

class dxRender_Visual;
class CSector_R5;

// One loaded portal: its polygon (world space, as authored), bounding
// sphere and plane, and the two sectors it connects. Field shape ported
// from shared CPortal::Setup; nullptr front/back means that side opens
// onto no loaded sector - an exterior-facing portal, matching R4's
// getSector() bounds check answering null for an out-of-range ID.
class CPortal_R5 : public IRender_Portal
{
public:
	xr_vector<Fvector> poly;
	Fsphere sphere;
	Fplane plane;
	CSector_R5* front = nullptr;
	CSector_R5* back = nullptr;

	void Setup(const Fvector* V, u32 vcnt, CSector_R5* sec_front, CSector_R5* sec_back);

	// Shared CPortal::getSectorFacing: the side of the portal plane P sits
	// on decides which sector a ray crossing this portal entered.
	// front/back are Setup's sec_front/sec_back 1:1 (shared CPortal's
	// pFace/pBack), so the classify() sign convention carries over
	// unchanged.
	CSector_R5* getSectorFacing(const Fvector& P) const { return plane.classify(P) > 0.f ? front : back; }

	// Same plane classify as getSectorFacing but the OPPOSITE side: the
	// sector a query point at V is looking THROUGH this portal into, not
	// the one it is standing in. V is the walk's own apex - light position
	// for a shadow-caster gather, camera position for a view walk.
	CSector_R5* getSectorBack(const Fvector& V) const { return plane.classify(V) > 0.f ? back : front; }

	// Unsigned plane distance, used only by TraverseSectors' near-camera
	// fine-classify gate.
	float distance(const Fvector& V) const { return _abs(plane.classify(V)); }

	// Structural adjacency: the side of this portal opposite `pFrom`.
	// pFrom is always one of front/back - a portal only ever appears in
	// the portals list of the sector(s) it borders - so this is always
	// well-defined and needs no geometry test. TraverseSectors uses it
	// ONLY when the portal's bounding sphere contains
	// Device.vCameraPosition_saved AND the camera sits within
	// VIEWPORT_NEAR+EPS_L of the portal plane (the player standing in the
	// doorway); every other step selects through getSectorBack.
	CSector_R5* getSector(CSector_R5* pFrom) const { return pFrom == front ? back : front; }
};

// One loaded sector: the portals bounding it and its root visual (whole-
// sector geometry). Deliberately a pure data holder - no traverse()
// member: the collector operates over this data from the outside, and a
// member here would be the first step back toward the CDSGraphManager
// coupling this type exists to avoid.
class CSector_R5 : public IRender_Sector
{
public:
	xr_vector<CPortal_R5*> portals;
	dxRender_Visual* root = nullptr;
	//	Dense index into CRender::m_sectors (0..size-1), assigned by
	//	LoadSectors. Keys R5_SectorFrustums and the traverse's visited-sector
	//	table, replacing pointer-keyed xr_map/xr_set probes.
	u32 id = 0;
	//	First slot of this sector's run in the traverse's flat visited-portal
	//	table: slot portal_slot_base + i is "portals[i] already recursed through
	//	from this sector". Prefix sum of the earlier sectors' portal counts,
	//	assigned by LoadSectors once every sector's portal list is loaded.
	u32 portal_slot_base = 0;

	void load(IReader& fs);
};

// R4's CDSGraphManager::m_sector_frustums made dense: per-sector list of the
// clipped portal frustums a traverse entered that sector through, indexed by
// CSector_R5::id. reached_ids lists the sectors with a non-empty list in
// first-reached order, so a consumer iterates reached sectors only and reset()
// clears O(reached) slots without freeing the inner vectors (steady state: zero
// allocations per walk). One instance per walk context - never shared between
// concurrently running walks.
struct R5_SectorFrustums
{
	xr_vector<xr_vector<CFrustum>> by_sector; // sized to the level's sector count
	xr_vector<u32> reached_ids;
	// TraverseSectors' own bookkeeping, kept here so a reused instance makes
	// the walk allocation-free: done_portal[slot] != 0 marks a (sector, portal)
	// pair already recursed through (R4's per-sector visited-portal guard);
	// touched_done lists the set slots so reset() clears O(touched), not the
	// whole table. Sector-level "seen" needs no table: a sector is seen exactly
	// when its by_sector list is non-empty.
	xr_vector<u8> done_portal;
	xr_vector<u32> touched_done;

	// Clears only the slots the previous walk touched. A changed sector count
	// (level load/unload) rebuilds the table.
	void reset(size_t sector_count)
	{
		if (by_sector.size() != sector_count)
		{
			by_sector.clear();
			by_sector.resize(sector_count);
		}
		else
		{
			for (u32 id : reached_ids)
				by_sector[id].clear();
		}
		reached_ids.clear();
		for (u32 slot : touched_done)
			if (slot < done_portal.size()) // table may have been rebuilt for a new level
				done_portal[slot] = 0;
		touched_done.clear();
	}

	bool is_reached(u32 id) const { return id < by_sector.size() && !by_sector[id].empty(); }
	bool is_reached(const CSector_R5* s) const;
	// nullptr when the sector was not reached (or s is null).
	const xr_vector<CFrustum>* frustums_of(const CSector_R5* s) const;
	// One push per traverse entry, repeat entries included (R4 semantics).
	void push(const CSector_R5* s, const CFrustum& F);
};

// The collector every reachable-sector query below reports through.
// xr_delegate is this repo's existing lightweight callback idiom - reused
// rather than std::function (heap-allocating) or a header-only template
// (which would pull TraverseSectors' body, and its visited-table
// bookkeeping, into every including TU). Binds a free function or an
// object+member-function pair; no captures, no globals, no heap
// allocation per call.
using SectorVisitor = xr_delegate<void(CSector_R5*)>;

// Portal culling options for TraverseSectors, bit-identical to shared
// CDSGraphManager::VQ_HOM/VQ_SSA/VQ_FADE on purpose: the gates below are
// keyed off exactly these three bits, so a caller cross-checking against
// R4 never has to translate bit values. In R4 only the main camera walk
// ever combines all three; the per-light, rain-wetness and sun-cascade
// walks construct with options=0. Callers here default to 0 to match
// those, and only the camera-admission walk passes TQ_HOM|TQ_SSA|TQ_FADE.
enum
{
	TQ_HOM = (1 << 0),
	TQ_SSA = (1 << 1),
	TQ_FADE = (1 << 2), // portal fade-quad stash: reached only through the SSA-band arm, and only produces output when out_faded is non-null - the debug-overlay "always fade" arm is decided by rsDrawPortals alone, independent of this bit
};

// One portal collected for the fade-quad draw. TraverseSectors applies
// R4's HOM.visible gate - against the portal's bounding sphere, not the
// clipped poly - before pushing, so every entry here already passed it.
struct FadedPortal
{
	CPortal_R5* portal;
	float ssa;
};

// -dxdebug counters for one traverse call. Deliberately a handful of
// lightweight counters rather than R4's per-frame PortalTraverseDbg
// accumulator, which is CDSGraphManager-owned and excluded from the VK
// build. `portals_considered` plus the reject counters exist to tell
// TraverseSectors' possible outcomes apart from a single -dxdebug run: an
// empty per-sector portal list (considered stays 0 even though a sector
// was visited - a loader/graph problem, not this walk), a sphere reject,
// a target reject, or a ClipPoly reject (considered > 0, clipped > 0, but
// every clip fails).
struct SectorTraverseStats
{
	u32 sectors_visited = 0; // distinct sectors reached (== TraverseSectors' output-set size)
	u32 portals_clipped = 0; // portals that reached the ClipPoly test (pass or fail)
	u32 max_depth = 0; // deepest recursion level reached (seed = 0)
	u32 portals_considered = 0; // portal-loop iterations across every visited sector, done-portals skipped
	u32 portals_rejected_sphere = 0; // failed testSphere_dirty before target selection
	u32 portals_rejected_target = 0; // passed the sphere test but target was null/sector/state.start
	// Portal SSA/fade/HOM gates:
	u32 portals_fade_full = 0; // took the "always fade" branch (TQ_FADE set, or -dxdebug's rsDrawPortals debug flag) - ssa=1.0 stash, no SSA test run at all
	u32 portals_ssa_rejected = 0; // TQ_SSA branch only: ssa < r_ssaDISCARD, portal dropped outright
	u32 portals_ssa_faded = 0; // TQ_SSA|TQ_FADE branch: r_ssaLOD_B <= ssa < r_ssaLOD_A, stashed for the fade draw (may still recurse if ssa >= r_ssaLOD_B)
	u32 portals_rejected_ssa_band = 0; // TQ_SSA|TQ_FADE branch: ssa < r_ssaLOD_B after the fade stash, recursion stops here
	u32 portals_rejected_hom = 0; // TQ_HOM set and the clipped polygon failed HOM.visible - recursion stops here
};

// Portal-clipped frustum recursion, the R5-native replacement for shared
// CSector::traverse. Ports R4's portal-level SSA discard, SSA fade stash
// and clipped-polygon HOM cull, gated per walk through `options` (see the
// TQ_* enum above). What stays cut: no RGraph queue, no f_portals
// critical-section-guarded member state, no CDSGraphManager instance at
// all - `out_faded` is a caller-owned output parameter, and this is a free
// function over CSector_R5/CPortal_R5 rather than a member (see
// CSector_R5's own comment).
//
// Target selection runs R4's exact two-branch gate: structural adjacency
// (CPortal_R5::getSector) when the portal's bounding sphere contains
// Device.vCameraPosition_saved AND the camera sits within
// VIEWPORT_NEAR+EPS_L of the portal plane (the player standing in the
// doorway - a real classification of a point exactly ON the plane),
// otherwise a plane classify against the walk's own apex
// (CPortal_R5::getSectorBack). The camera gate applies to every walk,
// including a per-light walk whose apex is a light position: that is R4's
// actual coupling, not a camera-only special case.
//
// Pure query, plus three OPTIONAL side channels: `visit` fires exactly
// once per reachable sector (the seed included), in first-reached order;
// `stats`, if given, gets populated; `out_faded`, if given, accumulates
// every portal R4 would have stashed for the fade draw. Nothing else
// observable changes: no draw calls, no writes to any CSector_R5/
// CPortal_R5 record. Recursion may re-enter an already-visited sector
// through a portal it has not yet been recursed through from (R4's
// per-sector visited-PORTAL guard, not a coarser visited-SECTOR guard) -
// a sector reached first through a narrow frustum can still expose further
// sectors once a wider frustum from a second entry point reaches it;
// `visit` itself still fires only once.
//
// vBase/mFullXFORM are CDSGraphManager::i_vBase/i_mXFORM made explicit:
// the apex the recursive child frustums radiate from (light position for a
// shadow-map gather, camera position for a view gather) and the full
// view*projection transform CFrustum::CreateFromPortal's far-plane
// derivation needs - reused from xrCDB rather than re-derived, since it is
// the same math with no Device/CDSGraphManager dependency.
//
// `options` defaults to 0: no HOM/SSA/FADE gate at all, every reached
// portal recursing unconditionally once clipped, matching R4's own
// zero-option walks. `out_faded` defaults to nullptr - safe even when
// TQ_FADE is passed, the stash is simply dropped instead of drawn.
//
// `out_frustums`, if given, accumulates R4's CDSGraphManager::
// m_sector_frustums explicitly: every reached sector's ENTIRE list of
// clipped child frustums, one push per recursion entry, unconditional even
// on a repeat entry into an already-visited sector through a different
// portal. One traverse per frame builds this map and both the static and
// the dynamic/particle admission walks read it instead of re-traversing,
// mirroring R4's single camera traverse feeding both capture halves. The
// caller owns the R5_SectorFrustums and must have reset() it for this walk.
//
// Thread contract: with options == 0 and out_faded == nullptr (every shadow
// walk) TraverseSectors touches no shared mutable state - its visited tables
// are thread_local and it does no logging - so independent walks may run
// concurrently on worker threads, each with its own R5_SectorFrustums/stats.
// The camera walk (HOM/fade side channels) stays on the render thread.
void TraverseSectors(CSector_R5* seed, const CFrustum& frustum, const Fvector& vBase,
                      const Fmatrix& mFullXFORM, const SectorVisitor& visit,
                      SectorTraverseStats* stats = nullptr, u32 options = 0,
                      xr_vector<FadedPortal>* out_faded = nullptr,
                      R5_SectorFrustums* out_frustums = nullptr);

// -dxdebug per-seed sample + aggregate throttled report for one finished
// TraverseSectors call (kept out of the walk so
// TraverseSectors itself stays free of shared mutable state). Render thread
// only: callers invoke it serially with the stats a walk produced, after any
// worker join. No-op unless RenderDebug::Enabled().
void R5_TraverseReport(CSector_R5* seed, const Fvector& vBase, u32 options,
                       const SectorTraverseStats& stats);
