// r5_internal.h : declarations the CRender translation units share (r5.cpp,
// r5_smap.cpp, r5_scene.cpp). Private to xrRenderPC_R5. Include after stdafx.h
// and r5.h.

#pragma once

#include "r5.h"
#include "r5_vk_demand.h"
#include "../xrRender/flod.h"

//	Defined with Calculate() further down (recomputed per frame); the walker
//	below reads them.
extern float r_ssaDISCARD;

//	LOD impostor thresholds, also recomputed per frame in Calculate(). A is the
//	far bound (below it the billboard stands in for the object), B the near one
//	(above it the children draw at full detail); A > B, so between them R4
//	draws both and so does this walk.
extern float r_ssaLOD_A, r_ssaLOD_B;

//	Fade-band shape, registered by the shared console (xrRender_console.cpp).
extern float ps_r__ssaDISCARD_fade_k;
extern float ps_r__ssaDISCARD_exp;

//	Owned by vkDraw.cpp, applied to the dynamic viewport at every draw.
extern float r5_vp_depth_min, r5_vp_depth_max;

//	Calculate() derives it per frame; r5.cpp's element selector, the parallax binder
//	and render_scene_static's census read it.
extern float r_dtex_range;

//	R4's screen-area-to-progressive-LOD curve, verbatim. `R` is unused in R4's
//	own body too (its signature keeps it for the call-site shape,
//	`calcLOD(item.ssa, V->vis.sphere.R)`) - kept here for the same call-site
//	parity.
static inline float calcLOD(float ssa, float R)
{
	return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
}

//	Static population census (VK-vs-DX rs_stats STATIC verts/dip):
//	cheap population-census bucket for an admitted static draw's ssa, no
//	transcendental call (log2f et al) so it is safe in the per-draw hot loops
//	below - a fixed-iteration (<=7) loop of multiplies and compares instead.
//	Bucket 0 sits right at the discard edge; each higher bucket doubles the
//	screen-space area of the one below it, so bucket 7 is >=128x the discard
//	threshold (a big, close object). Shared by render_scene_static's G-buffer
//	walk and render_scene_smap's sun-cascade static-caster loop - the two
//	independently-reimplemented static-admission paths that both feed
//	RCache.stat.r.s_static - so their two census lines use identical edges and
//	stay directly comparable to each other and, run to run, to themselves.
static inline u32 r5_ssa_bucket(float ssa, float ssaDiscard)
{
	if (ssaDiscard <= 0.f || ssa <= ssaDiscard)
		return 0;
	float edge = ssaDiscard;
	u32 b = 0;
	while (b < 7 && ssa >= edge * 2.f)
	{
		edge *= 2.f;
		++b;
	}
	return b;
}

//	Wanted-controller prerequisite (r5_vk_demand.h/.cpp): the two category
//	checks EVERY admitted-draw call site below can make from fields already in
//	scope - V->Type (a plain enum read, MT_SKELETON_GEOMDEF_PM/_ST are the
//	skeleton-child-mesh values a skinned model's own recursion lands on, per
//	add_Dynamic's own "Type5Visual" comment) and E->flags.isLandscape (the same
//	bitfield r5.cpp's own HQ/LQ terrain-element selector already reads). Not a
//	lookup, not a recompute of ssa/distance - one bitfield and one enum
//	comparison.
static inline u32 r5_vk_demand_flags_for(dxRender_Visual* V, ShaderElement* E)
{
	u32 f = 0;
	if (V && (V->Type == MT_SKELETON_GEOMDEF_PM || V->Type == MT_SKELETON_GEOMDEF_ST))
		f |= vkDemandSkeleton;
	if (E && E->flags.isLandscape)
		f |= vkDemandLandscape;
	return f;
}

namespace
{
	constexpr u32 R5_FULLY_MASK = u32(-1);

	//	R4's add_Static / add_Static_MultiFrustum / add_leaf_Static
	//	(r__dsgraph_build.cpp) over the dense walk tables (CRender::m_walk_*),
	//	producing the set of Visuals[] indices that survive the WALK tests
	//	(sector-root reach, per-node frustum with mask propagation, HOM in the
	//	camera walk only, MT_LOD child gate) - NOT the admission resolve (SSA
	//	discard, element select, bucket routing), which the caller keeps.
	//
	//	Shadow walks (is_smap) take hom == nullptr: CHOM::visible writes
	//	vis.hom_frame/hom_tested, so a shadow walk must never call it - and that
	//	same absence is what lets shadow walks run on worker threads. A shadow
	//	walk reads the shared visuals strictly read-only: dedup lives in the
	//	per-walk R5_WalkScratch stamp table, never in V->vis.marker.
	//
	//	Eligibility is exactly the flat loops' per-leaf rule: a camera-walk leaf
	//	is any non-null Visuals[] entry (the admission loop rejects a missing
	//	shader); a shadow-walk leaf is what m_sun_castable admits - a shader and
	//	no eNoShadow flag, MT_HIERRARHY/MT_LOD never a leaf. eNoShadow is tested
	//	on LEAVES only, where R4 also prunes whole nodes carrying it: the flat
	//	sun path never did, and the walk must neither gain nor lose a caster
	//	against it.
	//
	//	Single-frustum sectors go through the multi-frustum body with n == 1:
	//	R4's add_Static (planes narrowed in place) and add_Static_MultiFrustum
	//	(per-frustum masks) admit identically for n == 1, so one body carries
	//	both and cannot drift.
	struct R5StaticWalk
	{
		const xr_vector<dxRender_Visual*>& visuals;
		const xr_vector<u32>& child_begin;
		const xr_vector<u32>& children;
		R5_WalkScratch& scratch;
		xr_vector<u32>& out;
		const bool is_smap;
		CHOM* hom; // camera walk only
		Fvector cam;
		u32 hom_tests = 0, hom_rasters = 0, hom_culled = 0, nodes = 0;

		bool hom_visible(dxRender_Visual* V)
		{
			++hom_tests;
			if (Device.dwFrame >= V->vis.hom_frame)
				++hom_rasters;
			if (hom->visible(V->vis))
				return true;
			++hom_culled;
			return false;
		}

		void leaf(u32 vi, dxRender_Visual* V)
		{
			//	Test BEFORE insert: a leaf rejected here (or pruned upstream)
			//	must stay admissible through another sector's frustum.
			if (scratch.seen(vi))
				return;
			if (is_smap && (!V->shader || V->flags.test(IRenderVisualFlags::eNoShadow)))
				return;
			scratch.mark(vi);
			out.push_back(vi);
		}

		void add_children_leafs(u32 vi)
		{
			for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
				add_leaf(children[k]);
		}

		//	R4's MT_LOD arm. The camera walk records the LOD parent (the
		//	admission loop owns the billboard-vs-discard-vs-skip decision, the
		//	same arm the flat loop already runs) and descends only when
		//	ssa > r_ssaLOD_B; a shadow walk never records a billboard and always
		//	descends (R4's `|| i_mask[fl_shmap]`), so a caster never vanishes with
		//	its billboard. Descent carries no frustum test, so a LOD reached
		//	twice (two sectors) need only be processed once.
		void lod(u32 vi, dxRender_Visual* V)
		{
			if (scratch.seen(vi))
				return;
			scratch.mark(vi);
			if (is_smap)
			{
				add_children_leafs(vi);
				return;
			}
			FLOD* pV = static_cast<FLOD*>(V);
			const float dsq = cam.distance_to_sqr(pV->vis.sphere.P);
			const float ssa = (pV->vis.sphere.R * pV->vis.sphere.R / (dsq + EPS)) * pV->lod_factor;
			out.push_back(vi);
			if (ssa < r_ssaLOD_A && ssa < r_ssaDISCARD)
				return; // R4: below the discard the whole LOD group is dropped
			if (ssa > r_ssaLOD_B)
				add_children_leafs(vi);
		}

		//	add_leaf_Static: node already known inside the frustum(s), no
		//	frustum test; the camera walk keeps its HOM test.
		void add_leaf(u32 vi)
		{
			dxRender_Visual* V = visuals[vi];
			if (hom && !hom_visible(V))
				return;
			switch (V->Type)
			{
			case MT_HIERRARHY:
				add_children_leafs(vi);
				break;
			case MT_LOD:
				lod(vi, V);
				break;
			default:
				leaf(vi, V);
				break;
			}
		}

		void tree(u32 vi, const CFrustum* frs, const u32* masks, u32 n)
		{
			++nodes;
			dxRender_Visual* V = visuals[vi];
			//	Stack buffer for the per-frustum child masks; the heap fallback
			//	exists only for a sector entered through more than 16 portals.
			u32 child_buf[16];
			xr_vector<u32> child_big;
			u32* cm = child_buf;
			if (n > 16)
			{
				child_big.resize(n);
				cm = child_big.data();
			}
			bool any = false, fully = false;
			for (u32 i = 0; i < n; ++i)
			{
				cm[i] = 0;
				u32 pm = masks[i];
				if (!pm)
					continue;
				if (R5_FULLY_MASK == pm)
				{
					any = fully = true;
					cm[i] = R5_FULLY_MASK;
					continue;
				}
				//	testSAABB takes the centre by non-const reference: test a
				//	stack copy, never the shared visual's own field.
				Fvector c = V->vis.sphere.P;
				const EFC_Visible r = frs[i].testSAABB(c, V->vis.sphere.R, V->vis.box.data(), pm);
				if (fcvNone == r)
					continue;
				any = true;
				if (fcvFully == r)
				{
					fully = true;
					cm[i] = R5_FULLY_MASK;
				}
				else
					cm[i] = pm;
			}
			if (!any)
				return;
			//	Camera walk only: prunes the whole occluded subtree. Never in a
			//	shadow walk - CHOM::visible mutates vis.hom_frame/hom_tested.
			if (hom && !hom_visible(V))
				return;
			switch (V->Type)
			{
			case MT_HIERRARHY:
				if (fully)
					add_children_leafs(vi);
				else
					for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
						tree(children[k], frs, cm, n);
				break;
			case MT_LOD:
				lod(vi, V);
				break;
			default:
				leaf(vi, V);
				break;
			}
		}

		//	One pass over every reached sector's root, R4's
		//	r_dsgraph_capture_static.
		void run(const R5_SectorFrustums& sf, const xr_vector<u32>& sector_root)
		{
			for (u32 sid : sf.reached_ids)
			{
				const u32 root = sector_root[sid];
				if (R5_NO_VISUAL == root)
					continue;
				const xr_vector<CFrustum>& frs = sf.by_sector[sid];
				const u32 n = u32(frs.size());
				u32 buf[16];
				xr_vector<u32> big;
				u32* masks = buf;
				if (n > 16)
				{
					big.resize(n);
					masks = big.data();
				}
				for (u32 i = 0; i < n; ++i)
					masks[i] = frs[i].getMask();
				tree(root, frs.data(), masks, n);
			}
		}
	};
}

//	True when the pass's constant table declares the cl_LOD binder (set_LOD would write a per-draw constant), which keeps
//	the pass out of grouped shadow replay (r5_mdi_pass_why, r5_smap.cpp). Defined in r5.cpp.
bool r5_mdi_table_has_lod(R_constant_table* t);
