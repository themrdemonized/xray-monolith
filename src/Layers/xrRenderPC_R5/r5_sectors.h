// R5-owned sector/portal storage, the R5-native ray-detect helpers and the portal-clipped
// traverse collector (TraverseSectors, SectorVisitor, SectorTraverseStats below;
// detectSectorsBox/Frustum sit on CRender because they need rmPortals/m_portals).
//
// The DATA SHAPE of shared xrRender's CSector/CPortal is ported onto R5-native types rather
// than reusing the shared classes: CSector::traverse is entangled with CDSGraphManager state
// this query has no use for (the RGraph capture, f_portals' critical-section-guarded member
// list, and options/vBase/xform/start as class fields). TraverseSectors is a from-scratch
// recursion over CSector_R5/CPortal_R5 without that machinery, keeping R4's portal-level
// HOM/SSA/fade gates and its Device.vCameraPosition_saved target-selection gate as plain
// parameters.
#pragma once

#include "../../xrEngine/Render.h" // IRender_Sector, IRender_Portal
#include "../../xrCore/xr_delegate.h" // SectorVisitor
#include "../../xrCDB/Frustum.h" // CFrustum by value: R5_SectorFrustums below

class dxRender_Visual;
class CSector_R5;

// One loaded portal: its polygon (world space, as authored), bounding sphere and plane, and
// the two sectors it connects. Field shape ported from shared CPortal::Setup; a null
// front/back means that side opens onto no loaded sector (an exterior-facing portal), as R4's
// getSector() bounds check answers null for an out-of-range ID.
class CPortal_R5 : public IRender_Portal
{
public:
	xr_vector<Fvector> poly;
	Fsphere sphere;
	Fplane plane;
	CSector_R5* front = nullptr;
	CSector_R5* back = nullptr;

	void Setup(const Fvector* V, u32 vcnt, CSector_R5* sec_front, CSector_R5* sec_back);

		// Shared CPortal::getSectorFacing: the side of the portal plane P sits on decides which
		// sector a ray crossing this portal entered. front/back are Setup's sec_front/sec_back 1:1
		// (shared CPortal's pFace/pBack), so the classify() sign convention carries over.
	CSector_R5* getSectorFacing(const Fvector& P) const { return plane.classify(P) > 0.f ? front : back; }

		// Same plane classify as getSectorFacing but the OPPOSITE side: the sector a query point
		// at V is looking THROUGH this portal into. V is the walk's apex (light position for a
		// shadow-caster gather, camera position for a view walk).
	CSector_R5* getSectorBack(const Fvector& V) const { return plane.classify(V) > 0.f ? back : front; }

	// Unsigned plane distance, used only by TraverseSectors' near-camera
	// fine-classify gate.
	float distance(const Fvector& V) const { return _abs(plane.classify(V)); }

		// Structural adjacency: the side of this portal opposite `pFrom`. pFrom is always one of
		// front/back (a portal appears only in the portal lists of sectors it borders), so no
		// geometry test is needed. TraverseSectors uses it ONLY when the portal's bounding sphere
		// contains Device.vCameraPosition_saved AND the camera is within VIEWPORT_NEAR+EPS_L of
		// the portal plane (the player standing in the doorway); every other step uses
		// getSectorBack.
	CSector_R5* getSector(CSector_R5* pFrom) const { return pFrom == front ? back : front; }
};

// One loaded sector: the portals bounding it and its root visual (whole-sector geometry). A
// pure data holder with no traverse() member: the collector works over this data from
// outside, and a member would reintroduce the CDSGraphManager coupling this type avoids.
class CSector_R5 : public IRender_Sector
{
public:
	xr_vector<CPortal_R5*> portals;
	dxRender_Visual* root = nullptr;
		//	Dense index into CRender::m_sectors (0..size-1), assigned by LoadSectors. Keys
		//	R5_SectorFrustums and the traverse's visited-sector table.
	u32 id = 0;
		//	First slot of this sector's run in the traverse's flat visited-portal table: slot
		//	portal_slot_base + i is "portals[i] already recursed through from this sector". Prefix
		//	sum of the earlier sectors' portal counts, assigned by LoadSectors once every sector's
		//	portal list is loaded.
	u32 portal_slot_base = 0;

	void load(IReader& fs);
};

// R4's CDSGraphManager::m_sector_frustums made dense: per-sector list of the clipped portal
// frustums a traverse entered that sector through, indexed by CSector_R5::id. reached_ids
// lists the sectors with a non-empty list in first-reached order, so a consumer iterates
// reached sectors only and reset() clears O(reached) slots without freeing the inner vectors
// (steady state: zero allocations per walk). One instance per walk context; never shared
// between concurrently running walks.
struct R5_SectorFrustums
{
	xr_vector<xr_vector<CFrustum>> by_sector; // sized to the level's sector count
	xr_vector<u32> reached_ids;
		// TraverseSectors' bookkeeping, kept here so a reused instance makes the walk
		// allocation-free: done_portal[slot] != 0 marks a (sector, portal) pair already recursed
		// through (R4's per-sector visited-portal guard); touched_done lists the set slots so
		// reset() clears O(touched). Sector-level "seen" needs no table: a sector is seen exactly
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

// The collector every reachable-sector query below reports through. xr_delegate is this
// repo's lightweight callback idiom, used instead of std::function (heap-allocating) or a
// header-only template (which would pull TraverseSectors' body and visited-table bookkeeping
// into every including TU). Binds a free function or an object+member-function pair; no
// captures, no globals, no per-call heap allocation.
using SectorVisitor = xr_delegate<void(CSector_R5*)>;

// Portal culling options for TraverseSectors, bit-identical to shared CDSGraphManager::
// VQ_HOM/VQ_SSA/VQ_FADE so a cross-check against R4 needs no translation. In R4 only the main
// camera walk combines all three; the per-light, rain-wetness and sun-cascade walks use
// options=0. Callers here default to 0 and only the camera-admission walk passes
// TQ_HOM|TQ_SSA|TQ_FADE.
enum
{
	TQ_HOM = (1 << 0),
	TQ_SSA = (1 << 1),
	TQ_FADE = (1 << 2), // portal fade-quad stash: reached only through the SSA-band arm, and only produces output when out_faded is non-null - the debug-overlay "always fade" arm is decided by rsDrawPortals alone, independent of this bit
};

// One portal collected for the fade-quad draw. TraverseSectors applies R4's HOM.visible gate
// (against the portal's bounding sphere, not the clipped poly) before pushing, so every entry
// here already passed it.
struct FadedPortal
{
	CPortal_R5* portal;
	float ssa;
};

// Diagnostic counters for one traverse call: a handful of lightweight counters rather than
// R4's per-frame PortalTraverseDbg accumulator (CDSGraphManager-owned, excluded from the VK
// build). `portals_considered` plus the reject counters tell TraverseSectors' outcomes apart
// from a single diagnostic run: an empty per-sector portal list (considered stays 0 though a
// sector was visited: a loader/graph problem), a sphere reject, a target reject, or a ClipPoly
// reject (considered > 0, clipped > 0, every clip fails).
struct SectorTraverseStats
{
	u32 sectors_visited = 0; // distinct sectors reached (== TraverseSectors' output-set size)
	u32 portals_clipped = 0; // portals that reached the ClipPoly test (pass or fail)
	u32 max_depth = 0; // deepest recursion level reached (seed = 0)
	u32 portals_considered = 0; // portal-loop iterations across every visited sector, done-portals skipped
	u32 portals_rejected_sphere = 0; // failed testSphere_dirty before target selection
	u32 portals_rejected_target = 0; // passed the sphere test but target was null/sector/state.start
	// Portal SSA/fade/HOM gates:
	u32 portals_fade_full = 0; // took the "always fade" branch (TQ_FADE set, or the rsDrawPortals debug flag) - ssa=1.0 stash, no SSA test run at all
	u32 portals_ssa_rejected = 0; // TQ_SSA branch only: ssa < r_ssaDISCARD, portal dropped outright
	u32 portals_ssa_faded = 0; // TQ_SSA|TQ_FADE branch: r_ssaLOD_B <= ssa < r_ssaLOD_A, stashed for the fade draw (may still recurse if ssa >= r_ssaLOD_B)
	u32 portals_rejected_ssa_band = 0; // TQ_SSA|TQ_FADE branch: ssa < r_ssaLOD_B after the fade stash, recursion stops here
	u32 portals_rejected_hom = 0; // TQ_HOM set and the clipped polygon failed HOM.visible - recursion stops here
};

// Portal-clipped frustum recursion, the R5-native replacement for shared CSector::traverse.
// Ports R4's portal-level SSA discard, SSA fade stash and clipped-polygon HOM cull, gated per
// walk through `options` (the TQ_* enum above). Cut: no RGraph queue, no f_portals
// critical-section-guarded member state, no CDSGraphManager instance; `out_faded` is a
// caller-owned output and this is a free function over CSector_R5/CPortal_R5.
//
// Target selection runs R4's exact two-branch gate: structural adjacency
// (CPortal_R5::getSector) when the portal's bounding sphere contains
// Device.vCameraPosition_saved AND the camera sits within VIEWPORT_NEAR+EPS_L of the portal
// plane (the player standing in the doorway, a point exactly ON the plane); otherwise a plane
// classify against the walk's apex (CPortal_R5::getSectorBack). The camera gate applies to
// every walk, including a per-light walk whose apex is a light position: that is R4's actual
// coupling, not a camera-only special case.
//
// Pure query with three OPTIONAL side channels: `visit` fires exactly once per reachable
// sector (the seed included), in first-reached order; `stats`, if given, is populated;
// `out_faded`, if given, accumulates every portal R4 would stash for the fade draw. No draw
// calls, no writes to any CSector_R5/CPortal_R5 record. Recursion may re-enter an
// already-visited sector through a portal it has not yet been recursed through from (R4's
// per-sector visited-PORTAL guard, not a visited-SECTOR guard): a sector reached first through
// a narrow frustum can expose further sectors once a wider frustum from a second entry reaches
// it; `visit` still fires only once.
//
// vBase/mFullXFORM are CDSGraphManager::i_vBase/i_mXFORM made explicit: the apex the child
// frustums radiate from (light position for a shadow-map gather, camera position for a view
// gather) and the full view*projection transform CFrustum::CreateFromPortal's far-plane
// derivation needs (reused from xrCDB).
//
// `options` defaults to 0: no HOM/SSA/FADE gate, every reached portal recursing
// unconditionally once clipped, as R4's zero-option walks do. `out_faded` defaults to nullptr;
// with TQ_FADE the stash is then dropped instead of drawn.
//
// `out_frustums`, if given, accumulates R4's CDSGraphManager::m_sector_frustums: every reached
// sector's ENTIRE list of clipped child frustums, one push per recursion entry, unconditional
// even on a repeat entry into an already-visited sector through a different portal. One
// traverse per frame builds this map and both the static and the dynamic/particle admission
// walks read it instead of re-traversing, as R4's single camera traverse feeds both capture
// halves. The caller owns the R5_SectorFrustums and must have reset() it for this walk.
//
// Thread contract: with options == 0 and out_faded == nullptr (every shadow walk)
// TraverseSectors touches no shared mutable state (visited tables are thread_local, no
// logging), so independent walks may run concurrently on worker threads, each with its own
// R5_SectorFrustums/stats. The camera walk (HOM/fade side channels) stays on the render
// thread.
void TraverseSectors(CSector_R5* seed, const CFrustum& frustum, const Fvector& vBase,
                      const Fmatrix& mFullXFORM, const SectorVisitor& visit,
                      SectorTraverseStats* stats = nullptr, u32 options = 0,
                      xr_vector<FadedPortal>* out_faded = nullptr,
                      R5_SectorFrustums* out_frustums = nullptr);

// Diagnostic per-seed sample + aggregate throttled report for one finished TraverseSectors
// call, kept out of the walk so TraverseSectors stays free of shared mutable state. Render
// thread only: callers invoke it serially with the stats a walk produced, after any worker
// join. No-op unless RenderDebug::Enabled().
void R5_TraverseReport(CSector_R5* seed, const Fvector& vBase, u32 options,
                       const SectorTraverseStats& stats);
