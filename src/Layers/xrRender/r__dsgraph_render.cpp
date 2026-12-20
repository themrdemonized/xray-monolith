#include "stdafx.h"
#include "r__dsgraph_bus_mask.h"
#include "../../xrCore/profiler.h"

#include "../../xrEngine/render.h"
#include "../../xrEngine/irenderable.h"
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"
#include "../../xrEngine/CustomHUD.h"

#include "FBasicVisual.h"

extern ENGINE_API float psCamAttachedFOV;
using namespace R_dsgraph;

extern float r_ssaDISCARD;
extern float r_ssaDONTSORT;
extern float r_ssaHZBvsTEX;
extern float r_ssaGLOD_start, r_ssaGLOD_end;

ICF float calcLOD(float ssa/*fDistSq*/, float R)
{
	return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
}

// NORMAL
IC bool cmp_normal_items(const _NormalItem& N1, const _NormalItem& N2)
{
	return (N1.ssa > N2.ssa);
}

void __fastcall mapNormal_Render(mapNormalItems& N)
{
	// *** DIRECT ***
	std::sort(N.begin(), N.end(), cmp_normal_items);
	_NormalItem *I = &*N.begin(), *E = &*N.end();
	for (; I != E; I++)
	{
		_NormalItem& Ni = *I;
		float LOD = calcLOD(Ni.ssa, Ni.pVisual->vis.sphere.R);
#ifdef USE_DX11
		RCache.LOD.set_LOD(LOD);
#endif
		Ni.pVisual->Render(LOD);
	}
}

// Matrix
IC bool cmp_matrix_items(const _MatrixItem& N1, const _MatrixItem& N2)
{
	return (N1.ssa > N2.ssa);
}

static Fmatrix FTold;
static Fmatrix FPold;

void __fastcall mapMatrix_Render(mapMatrixItems& N, bool _clear)
{
	// *** DIRECT ***
	std::sort(N.begin(), N.end(), cmp_matrix_items);
	_MatrixItem *I = &*N.begin(), *E = &*N.end();
	for (; I != E; I++)
	{
		_MatrixItem& Ni = *I;
		RCache.set_xform_world(Ni.Matrix);

		if (Ni.fov != 0.f)
		{
			FTold = Device.mFullTransform;
			FPold = Device.mProject;

			::Render->rmNear();
			Fmatrix proj;
			proj.build_projection(deg2rad(Ni.fov), Device.fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
			Device.mFullTransform.mul(proj, Device.mView);
			RCache.set_xform_project(proj);
		}

		RImplementation.apply_object(Ni.pObject);
		RImplementation.apply_lmaterial();

		float LOD = calcLOD(Ni.ssa, Ni.pVisual->vis.sphere.R);
#ifdef USE_DX11
		RCache.LOD.set_LOD(LOD);
#endif
		Ni.pVisual->Render(LOD);

		if (Ni.fov != 0.f)
		{
			::Render->rmNormal();
			Device.mFullTransform.set(FTold);
			RCache.set_xform_project(FPold);
		}
	}
	if (_clear) N.clear();
}

#if defined(USE_DX10) || defined(USE_DX11)
// mapMatrix_Render for tagged items in the order part 0 drew them, with the mask shader and the item's tag in the blend factor
static void __fastcall mapMatrix_RenderBusMask(mapMatrixItems& N, bool _clear)
{
	_MatrixItem *I = &*N.begin(), *E = &*N.end();
	for (; I != E; I++)
	{
		_MatrixItem& Ni = *I;
		const u32 value = bus_mask_value(Ni.pObject, Ni.bus_tag);
		if (!value)
			continue;
		RCache.set_xform_world(Ni.Matrix);

		if (Ni.fov != 0.f)
		{
			FTold = Device.mFullTransform;
			FPold = Device.mProject;

			::Render->rmNear();
			Fmatrix proj;
			proj.build_projection(deg2rad(Ni.fov), Device.fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
			Device.mFullTransform.mul(proj, Device.mView);
			RCache.set_xform_project(proj);
		}

		RImplementation.apply_object(Ni.pObject);
		RImplementation.apply_lmaterial();

		float LOD = calcLOD(Ni.ssa, Ni.pVisual->vis.sphere.R);
#ifdef USE_DX11
		RCache.LOD.set_LOD(LOD);
#endif
		bus_mask_apply(value);
		Ni.pVisual->Render(LOD);

		if (Ni.fov != 0.f)
		{
			::Render->rmNormal();
			Device.mFullTransform.set(FTold);
			RCache.set_xform_project(FPold);
		}
	}
	if (_clear) N.clear();
}
#endif

// ALPHA
void __fastcall sorted_L1(mapSorted_Node* N)
{
	VERIFY(N);
	dxRender_Visual* V = N->val.pVisual;
	VERIFY(V && V->shader._get());
	RCache.set_Element(N->val.se);
	RCache.set_xform_world(N->val.Matrix);

	if (N->val.fov != 0.f)
	{
		FTold = Device.mFullTransform;
		FPold = Device.mProject;

		Fmatrix proj;
		proj.build_projection(deg2rad(N->val.fov), Device.fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
		Device.mFullTransform.mul(proj, Device.mView);
		RCache.set_xform_project(proj);
	}
    
	RImplementation.apply_object(N->val.pObject);
	RImplementation.apply_lmaterial();
	V->Render(calcLOD(N->key, V->vis.sphere.R));

	if (N->val.fov != 0.f)
	{
		Device.mFullTransform.set(FTold);
		RCache.set_xform_project(FPold);
	}
}

void __fastcall sorted_UI3D(mapSorted_Node* N)
{
	VERIFY(N);
	dxRender_Visual* V = N->val.pVisual;
	VERIFY(V && V->shader._get());
	// The icon material must use the same vertex layout and bone weights as the mesh.
	R_ASSERT(V->skinning >= -1 && V->skinning <= 4);
	RCache.set_Shader(RImplementation.Target->s_ui_icons[V->skinning + 1]);
	// Shader variants are shared across icons; textures still belong to the original material.
	RCache.set_Textures(V->shader._get()->E[0]->passes[0]->T);
	RCache.set_xform_world(N->val.Matrix);
#if RENDER == R_R4
	RImplementation.apply_object(N->val.pObject);
	RImplementation.apply_lmaterial();
#endif
	V->Render(0.f);
}

#if defined(USE_DX10) || defined(USE_DX11)
// sorted_L1 with the mask shader and the node's tag in the blend factor
static void __fastcall sorted_L1_bus_mask(mapSorted_Node* N)
{
	VERIFY(N);
	dxRender_Visual* V = N->val.pVisual;
	VERIFY(V && V->shader._get());
	RCache.set_Element(N->val.se);
	bus_mask_apply(N->val.bus_tag);
	RCache.set_xform_world(N->val.Matrix);

	if (N->val.fov != 0.f)
	{
		FTold = Device.mFullTransform;
		FPold = Device.mProject;

		Fmatrix proj;
		proj.build_projection(deg2rad(N->val.fov), Device.fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
		Device.mFullTransform.mul(proj, Device.mView);
		RCache.set_xform_project(proj);
	}

	RImplementation.apply_object(N->val.pObject);
	RImplementation.apply_lmaterial();
	V->Render(calcLOD(N->key, V->vis.sphere.R));

	if (N->val.fov != 0.f)
	{
		Device.mFullTransform.set(FTold);
		RCache.set_xform_project(FPold);
	}
}
#endif

void __fastcall water_node_ssr(mapSorted_Node* N)
{
#ifdef USE_DX11
	VERIFY(N);
	dxRender_Visual* V = N->val.pVisual;
	VERIFY(V);

	RCache.set_Shader(RImplementation.Target->s_ssfx_water_ssr);

	RCache.set_xform_world(N->val.Matrix);
	RImplementation.apply_object(N->val.pObject);
	RImplementation.apply_lmaterial();

	RCache.set_c("cam_pos", RImplementation.Target->Position_previous.x, RImplementation.Target->Position_previous.y, RImplementation.Target->Position_previous.z, 0.0f);

	// Previous matrix data
	RCache.set_c("m_current", RImplementation.Target->Matrix_current);
	RCache.set_c("m_previous", RImplementation.Target->Matrix_previous);

	V->Render(calcLOD(N->key, V->vis.sphere.R));
#endif
}

void __fastcall water_node(mapSorted_Node* N)
{
	VERIFY(N);
	dxRender_Visual* V = N->val.pVisual;
	VERIFY(V);

#ifdef USE_DX11
    if (RImplementation.o.ssfx_water || RImplementation.o.ssfx_ice)
    {
        if (!RImplementation.o.ssfx_ice)
            RCache.set_Shader(RImplementation.Target->s_ssfx_water);
        else
            RCache.set_Shader(RImplementation.Target->s_ssfx_ice);
    }
#endif

	RCache.set_xform_world(N->val.Matrix);
	RImplementation.apply_object(N->val.pObject);
	RImplementation.apply_lmaterial();

	// Wind settings
	float WindDir = g_pGamePersistent->Environment().CurrentEnv->wind_direction;
	float WindVel = g_pGamePersistent->Environment().CurrentEnv->wind_velocity;
	RCache.set_c("wind_setup", WindDir, WindVel, 0, 0);

	V->Render(calcLOD(N->key, V->vis.sphere.R));
}

void __fastcall fullhud_node(mapSorted_Node* N)
{
    VERIFY(N);
    dxRender_Visual* V = N->val.pVisual;
    VERIFY(V && V->shader._get());

    if (V->shader->E[0]._get()->flags.iScopeLense == 1)
        return;

    RCache.set_Element(N->val.se);

    // We don't want jitter here
    RCache.set_c("ssfx_jitter", 0, 0, 0, 0);

    RCache.set_xform_world(N->val.Matrix);

    V->Render(calcLOD(N->key, V->vis.sphere.R));
}

/*void __fastcall hud_node(mapSorted_Node* N)
{
	VERIFY(N);
	dxRender_Visual* V = N->val.pVisual;
	VERIFY(V && V->shader._get());
	RCache.set_xform_world(N->val.Matrix);

#ifdef USE_DX11

	if (N->val.se->passes[0]->ps->hud_disabled)
		return;

	int skinning = N->val.se->passes[0]->vs->skinning;
	RCache.set_Shader(RImplementation.Target->s_ssfx_hud[skinning]);

	RImplementation.Target->Matrix_HUD_previous.set(N->val.PrevMatrix);
	N->val.PrevMatrix.set(RCache.xforms.m_wvp);

	RImplementation.Target->RVelocity = true;

#endif

	V->Render(calcLOD(N->key, V->vis.sphere.R));

#ifdef USE_DX11
	RImplementation.Target->RVelocity = false;
#endif
}*/

IC bool cmp_vs_nrm(mapNormalVS::TNode* N1, mapNormalVS::TNode* N2)
{
	return (N1->val.ssa > N2->val.ssa);
}

IC bool cmp_vs_mat(mapMatrixVS::TNode* N1, mapMatrixVS::TNode* N2)
{
	return (N1->val.ssa > N2->val.ssa);
}

IC bool cmp_ps_nrm(mapNormalPS::TNode* N1, mapNormalPS::TNode* N2)
{
#ifdef USE_DX11
	return (N1->val.mapCS.ssa > N2->val.mapCS.ssa);
#else
	return (N1->val.ssa > N2->val.ssa);
#endif
}

IC bool cmp_ps_mat(mapMatrixPS::TNode* N1, mapMatrixPS::TNode* N2)
{
#ifdef USE_DX11
	return (N1->val.mapCS.ssa > N2->val.mapCS.ssa);
#else
	return (N1->val.ssa > N2->val.ssa);
#endif
}

#if defined(USE_DX10) || defined(USE_DX11)
IC bool cmp_gs_nrm(mapNormalGS::TNode* N1, mapNormalGS::TNode* N2) { return (N1->val.ssa > N2->val.ssa); }
IC bool cmp_gs_mat(mapMatrixGS::TNode* N1, mapMatrixGS::TNode* N2) { return (N1->val.ssa > N2->val.ssa); }
#endif	//	USE_DX10

IC bool cmp_cs_nrm(mapNormalCS::TNode* N1, mapNormalCS::TNode* N2) { return (N1->val.ssa > N2->val.ssa); }
IC bool cmp_cs_mat(mapMatrixCS::TNode* N1, mapMatrixCS::TNode* N2) { return (N1->val.ssa > N2->val.ssa); }

IC bool cmp_states_nrm(mapNormalStates::TNode* N1, mapNormalStates::TNode* N2) { return (N1->val.ssa > N2->val.ssa); }
IC bool cmp_states_mat(mapMatrixStates::TNode* N1, mapMatrixStates::TNode* N2) { return (N1->val.ssa > N2->val.ssa); }

IC bool cmp_textures_lex2_nrm(mapNormalTextures::TNode* N1, mapNormalTextures::TNode* N2)
{
	STextureList* t1 = N1->key;
	STextureList* t2 = N2->key;
	if ((*t1)[0] < (*t2)[0]) return true;
	if ((*t1)[0] > (*t2)[0]) return false;
	if ((*t1)[1] < (*t2)[1]) return true;
	else return false;
}

IC bool cmp_textures_lex2_mat(mapMatrixTextures::TNode* N1, mapMatrixTextures::TNode* N2)
{
	STextureList* t1 = N1->key;
	STextureList* t2 = N2->key;
	if ((*t1)[0] < (*t2)[0]) return true;
	if ((*t1)[0] > (*t2)[0]) return false;
	if ((*t1)[1] < (*t2)[1]) return true;
	else return false;
}

IC bool cmp_textures_lex3_nrm(mapNormalTextures::TNode* N1, mapNormalTextures::TNode* N2)
{
	STextureList* t1 = N1->key;
	STextureList* t2 = N2->key;
	if ((*t1)[0] < (*t2)[0]) return true;
	if ((*t1)[0] > (*t2)[0]) return false;
	if ((*t1)[1] < (*t2)[1]) return true;
	if ((*t1)[1] > (*t2)[1]) return false;
	if ((*t1)[2] < (*t2)[2]) return true;
	else return false;
}

IC bool cmp_textures_lex3_mat(mapMatrixTextures::TNode* N1, mapMatrixTextures::TNode* N2)
{
	STextureList* t1 = N1->key;
	STextureList* t2 = N2->key;
	if ((*t1)[0] < (*t2)[0]) return true;
	if ((*t1)[0] > (*t2)[0]) return false;
	if ((*t1)[1] < (*t2)[1]) return true;
	if ((*t1)[1] > (*t2)[1]) return false;
	if ((*t1)[2] < (*t2)[2]) return true;
	else return false;
}

IC bool cmp_textures_lexN_nrm(mapNormalTextures::TNode* N1, mapNormalTextures::TNode* N2)
{
	STextureList* t1 = N1->key;
	STextureList* t2 = N2->key;
	return std::lexicographical_compare(t1->begin(), t1->end(), t2->begin(), t2->end());
}

IC bool cmp_textures_lexN_mat(mapMatrixTextures::TNode* N1, mapMatrixTextures::TNode* N2)
{
	STextureList* t1 = N1->key;
	STextureList* t2 = N2->key;
	return std::lexicographical_compare(t1->begin(), t1->end(), t2->begin(), t2->end());
}

IC bool cmp_textures_ssa_nrm(mapNormalTextures::TNode* N1, mapNormalTextures::TNode* N2)
{
	return (N1->val.ssa > N2->val.ssa);
}

IC bool cmp_textures_ssa_mat(mapMatrixTextures::TNode* N1, mapMatrixTextures::TNode* N2)
{
	return (N1->val.ssa > N2->val.ssa);
}

void sort_tlist_nrm
(
	xr_vector<mapNormalTextures::TNode*,render_alloc<mapNormalTextures::TNode*>>& lst,
	xr_vector<mapNormalTextures::TNode*,render_alloc<mapNormalTextures::TNode*>>& temp,
	mapNormalTextures& textures,
	BOOL bSSA
)
{
	int amount = textures.begin()->key->size();
	if (bSSA)
	{
		if (amount <= 1)
		{
			// Just sort by SSA
			textures.getANY_P(lst);
			std::sort(lst.begin(), lst.end(), cmp_textures_ssa_nrm);
		}
		else
		{
			// Split into 2 parts
			mapNormalTextures::TNode* _it = textures.begin();
			mapNormalTextures::TNode* _end = textures.end();
			for (; _it != _end; _it++)
			{
				if (_it->val.ssa > r_ssaHZBvsTEX) lst.push_back(_it);
				else temp.push_back(_it);
			}

			// 1st - part - SSA, 2nd - lexicographically
			std::sort(lst.begin(), lst.end(), cmp_textures_ssa_nrm);
			if (2 == amount) std::sort(temp.begin(), temp.end(), cmp_textures_lex2_nrm);
			else if (3 == amount) std::sort(temp.begin(), temp.end(), cmp_textures_lex3_nrm);
			else std::sort(temp.begin(), temp.end(), cmp_textures_lexN_nrm);

			// merge lists
			lst.insert(lst.end(), temp.begin(), temp.end());
		}
	}
	else
	{
		textures.getANY_P(lst);
		if (2 == amount) std::sort(lst.begin(), lst.end(), cmp_textures_lex2_nrm);
		else if (3 == amount) std::sort(lst.begin(), lst.end(), cmp_textures_lex3_nrm);
		else std::sort(lst.begin(), lst.end(), cmp_textures_lexN_nrm);
	}
}

void sort_tlist_mat
(
	xr_vector<mapMatrixTextures::TNode*,render_alloc<mapMatrixTextures::TNode*>>& lst,
	xr_vector<mapMatrixTextures::TNode*,render_alloc<mapMatrixTextures::TNode*>>& temp,
	mapMatrixTextures& textures,
	BOOL bSSA
)
{
	int amount = textures.begin()->key->size();
	if (bSSA)
	{
		if (amount <= 1)
		{
			// Just sort by SSA
			textures.getANY_P(lst);
			std::sort(lst.begin(), lst.end(), cmp_textures_ssa_mat);
		}
		else
		{
			// Split into 2 parts
			mapMatrixTextures::TNode* _it = textures.begin();
			mapMatrixTextures::TNode* _end = textures.end();
			for (; _it != _end; _it++)
			{
				if (_it->val.ssa > r_ssaHZBvsTEX) lst.push_back(_it);
				else temp.push_back(_it);
			}

			// 1st - part - SSA, 2nd - lexicographically
			std::sort(lst.begin(), lst.end(), cmp_textures_ssa_mat);
			if (2 == amount) std::sort(temp.begin(), temp.end(), cmp_textures_lex2_mat);
			else if (3 == amount) std::sort(temp.begin(), temp.end(), cmp_textures_lex3_mat);
			else std::sort(temp.begin(), temp.end(), cmp_textures_lexN_mat);

			// merge lists
			lst.insert(lst.end(), temp.begin(), temp.end());
		}
	}
	else
	{
		textures.getANY_P(lst);
		if (2 == amount) std::sort(lst.begin(), lst.end(), cmp_textures_lex2_mat);
		else if (3 == amount) std::sort(lst.begin(), lst.end(), cmp_textures_lex3_mat);
		else std::sort(lst.begin(), lst.end(), cmp_textures_lexN_mat);
	}
}

template<bool BusMask>
void R_dsgraph_structure::r_dsgraph_render_graph(u32 _priority, bool _clear)
{
	//PIX_EVENT(r_dsgraph_render_graph);
	Device.Statistic->RenderDUMP.Begin();

	// **************************************************** NORMAL
	// Perform sorting based on ScreenSpaceArea
	// Sorting by SSA and changes minimizations
	if constexpr (!BusMask)
	{
		RCache.set_xform_world(Fidentity);

		// Render several passes
		for (u32 iPass = 0; iPass < SHADER_PASSES_MAX; ++iPass)
		{
			//mapNormalVS&	vs				= mapNormal	[_priority];
			mapNormalVS& vs = mapNormalPasses[_priority][iPass];
			vs.getANY_P(nrmVS);
			std::sort(nrmVS.begin(), nrmVS.end(), cmp_vs_nrm);
			for (u32 vs_id = 0; vs_id < nrmVS.size(); vs_id++)
			{
				mapNormalVS::TNode* Nvs = nrmVS[vs_id];
				RCache.set_VS(Nvs->key);

#if defined(USE_DX10) || defined(USE_DX11)
				//	GS setup
				mapNormalGS& gs = Nvs->val;
				gs.ssa = 0;

				gs.getANY_P(nrmGS);
				std::sort(nrmGS.begin(), nrmGS.end(), cmp_gs_nrm);
				for (u32 gs_id = 0; gs_id < nrmGS.size(); gs_id++)
				{
					mapNormalGS::TNode* Ngs = nrmGS[gs_id];
					RCache.set_GS(Ngs->key);

					mapNormalPS& ps = Ngs->val;
					ps.ssa = 0;
#else	//	USE_DX10
				mapNormalPS& ps = Nvs->val;
				ps.ssa = 0;
#endif	//	USE_DX10

				ps.getANY_P(nrmPS);
				std::sort(nrmPS.begin(), nrmPS.end(), cmp_ps_nrm);
				for (u32 ps_id = 0; ps_id < nrmPS.size(); ps_id++)
				{
					mapNormalPS::TNode* Nps = nrmPS[ps_id];
					RCache.set_PS(Nps->key);
#ifdef USE_DX11
						mapNormalCS& cs = Nps->val.mapCS;
						cs.ssa = 0;
						RCache.set_HS(Nps->val.hs);
						RCache.set_DS(Nps->val.ds);
#else
					mapNormalCS& cs = Nps->val;
					cs.ssa = 0;
#endif
					cs.getANY_P(nrmCS);
					std::sort(nrmCS.begin(), nrmCS.end(), cmp_cs_nrm);
					for (u32 cs_id = 0; cs_id < nrmCS.size(); cs_id++)
					{
						mapNormalCS::TNode* Ncs = nrmCS[cs_id];
						RCache.set_Constants(Ncs->key);

						mapNormalStates& states = Ncs->val;
						states.ssa = 0;
						states.getANY_P(nrmStates);
						std::sort(nrmStates.begin(), nrmStates.end(), cmp_states_nrm);
						for (u32 state_id = 0; state_id < nrmStates.size(); state_id++)
						{
							mapNormalStates::TNode* Nstate = nrmStates[state_id];
							RCache.set_States(Nstate->key);

							mapNormalTextures& tex = Nstate->val;
							tex.ssa = 0;
							sort_tlist_nrm(nrmTextures, nrmTexturesTemp, tex, true);
							for (u32 tex_id = 0; tex_id < nrmTextures.size(); tex_id++)
							{
								mapNormalTextures::TNode* Ntex = nrmTextures[tex_id];
								RCache.set_Textures(Ntex->key);
								RImplementation.apply_lmaterial();

								mapNormalItems& items = Ntex->val;
								items.ssa = 0;
								mapNormal_Render(items);
								items.clear();
							}
							nrmTextures.clear();
							nrmTexturesTemp.clear();
							tex.clear();
						}
						nrmStates.clear();
						states.clear();
					}
					nrmCS.clear();
					cs.clear();
				}
				nrmPS.clear();
				ps.clear();
#if defined(USE_DX10) || defined(USE_DX11)
				}
				nrmGS.clear();
				gs.clear();
#endif	//	USE_DX10
			}
			nrmVS.clear();
			vs.clear();
		}
	}

	// **************************************************** MATRIX
	// Perform sorting based on ScreenSpaceArea
	// Sorting by SSA and changes minimizations
	// Render several passes
	for (u32 iPass = 0; iPass < SHADER_PASSES_MAX; ++iPass)
	{
		//mapMatrixVS&	vs				= mapMatrix	[_priority];
		mapMatrixVS& vs = mapMatrixPasses[_priority][iPass];
		vs.getANY_P(matVS);
		std::sort(matVS.begin(), matVS.end(), cmp_vs_mat);
		for (u32 vs_id = 0; vs_id < matVS.size(); vs_id++)
		{
			mapMatrixVS::TNode* Nvs = matVS[vs_id];
			RCache.set_VS(Nvs->key);

#if defined(USE_DX10) || defined(USE_DX11)
			mapMatrixGS& gs = Nvs->val;
			gs.ssa = 0;

			gs.getANY_P(matGS);
			std::sort(matGS.begin(), matGS.end(), cmp_gs_mat);
			for (u32 gs_id = 0; gs_id < matGS.size(); gs_id++)
			{
				mapMatrixGS::TNode* Ngs = matGS[gs_id];
				RCache.set_GS(Ngs->key);

				mapMatrixPS& ps = Ngs->val;
				ps.ssa = 0;
#else	//	USE_DX10
			mapMatrixPS& ps = Nvs->val;
			ps.ssa = 0;
#endif	//	USE_DX10

			ps.getANY_P(matPS);
			std::sort(matPS.begin(), matPS.end(), cmp_ps_mat);
			for (u32 ps_id = 0; ps_id < matPS.size(); ps_id++)
			{
				mapMatrixPS::TNode* Nps = matPS[ps_id];
				if constexpr (!BusMask)
					RCache.set_PS(Nps->key);

#ifdef USE_DX11
					mapMatrixCS& cs = Nps->val.mapCS;
					cs.ssa = 0;
					RCache.set_HS(Nps->val.hs);
					RCache.set_DS(Nps->val.ds);
#else
				mapMatrixCS& cs = Nps->val;
				cs.ssa = 0;
#endif
				cs.getANY_P(matCS);
				std::sort(matCS.begin(), matCS.end(), cmp_cs_mat);
				for (u32 cs_id = 0; cs_id < matCS.size(); cs_id++)
				{
					mapMatrixCS::TNode* Ncs = matCS[cs_id];
					RCache.set_Constants(Ncs->key);

					mapMatrixStates& states = Ncs->val;
					states.ssa = 0;
					states.getANY_P(matStates);
					std::sort(matStates.begin(), matStates.end(), cmp_states_mat);
					for (u32 state_id = 0; state_id < matStates.size(); state_id++)
					{
						mapMatrixStates::TNode* Nstate = matStates[state_id];
						RCache.set_States(Nstate->key);

						mapMatrixTextures& tex = Nstate->val;
						tex.ssa = 0;
						sort_tlist_mat(matTextures, matTexturesTemp, tex, true);
						for (u32 tex_id = 0; tex_id < matTextures.size(); tex_id++)
						{
							mapMatrixTextures::TNode* Ntex = matTextures[tex_id];
							RCache.set_Textures(Ntex->key);
							RImplementation.apply_lmaterial();

							mapMatrixItems& items = Ntex->val;
							items.ssa = 0;
#if defined(USE_DX10) || defined(USE_DX11)
							if constexpr (BusMask)
							{
								mapMatrix_RenderBusMask(items, _clear);
								continue;
							}
#endif
							mapMatrix_Render(items, _clear);
						}
						matTextures.clear();
						matTexturesTemp.clear();
						if (_clear) tex.clear();
					}
					matStates.clear();
					if (_clear) states.clear();
				}
				matCS.clear();
				if (_clear) cs.clear();
			}
			matPS.clear();
			if (_clear) ps.clear();
#if defined(USE_DX10) || defined(USE_DX11)
			}
			matGS.clear();
			if (_clear) gs.clear();
#endif	//	USE_DX10
		}
		matVS.clear();
		if (_clear) vs.clear();
	}

	Device.Statistic->RenderDUMP.End();
}

#if defined(USE_DX10) || defined(USE_DX11)
void R_dsgraph_structure::r_dsgraph_render_bus_mask()
{
	PROF_EVENT("r_dsgraph_render_bus_mask");
	ID3DRenderTargetView* saved[4];
	const bool ids = RImplementation.Target->rt_bus_object_id;
	const u32 layer = bus_layer_bits;
	bus_mask_bind(saved);
	r_dsgraph_render_graph<true>(0, !ids && !layer);
	// the object ids draw in a second walk of the same items with the same depth test
	if (ids)
	{
		bus_mask_pass_begin(bus_pass_id, RImplementation.Target->rt_bus_object_id->pRT, 0);
		r_dsgraph_render_graph<true>(0, !layer);
	}
	// the layer bits draw again with no depth buffer, so walls hide nothing
	if (layer)
	{
		ID3DDepthStencilView* zb = RCache.get_ZB();
		bus_mask_pass_begin(bus_pass_layer, RImplementation.Target->rt_bus_mask_layer->pRT, layer);
		r_dsgraph_render_graph<true>(0, true);
		RCache.set_ZB(zb);
	}
	bus_mask_unbind(saved);
}

// a leaf with its per-object constants over the states the caller set, in its own field of view when it has one
static void bus_leaf_render(R_dsgraph::_MatrixItemS& P)
{
	RCache.set_xform_world(P.Matrix);
	// queue draws with their own field of view take the near depth range, sorted ones keep the scene's
	const bool near_depth = P.fov != 0.f && !P.se->flags.bStrictB2F;
	Fmatrix full, project;
	if (P.fov != 0.f)
	{
		full = Device.mFullTransform;
		project = Device.mProject;
		if (near_depth)
			::Render->rmNear();
		Fmatrix proj;
		proj.build_projection(deg2rad(P.fov), Device.fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
		Device.mFullTransform.mul(proj, Device.mView);
		RCache.set_xform_project(proj);
	}
	RImplementation.apply_object(P.pObject);
	RImplementation.apply_lmaterial();

	float LOD = calcLOD(P.ssa, P.pVisual->vis.sphere.R);
#ifdef USE_DX11
	RCache.LOD.set_LOD(LOD);
#endif
	P.pVisual->Render(LOD);
	if (P.fov != 0.f)
	{
		if (near_depth)
			::Render->rmNormal();
		Device.mFullTransform.set(full);
		RCache.set_xform_project(project);
	}
}

// one tagged forward draw into the bound mask target, a particle covers what it draws and a mesh copies its pass coverage
static void bus_forward_draw(R_dsgraph::_MatrixItemS& P, u32 value)
{
	RCache.set_Element(P.se);
	bool moved = false;
	if (P.pVisual->dcast_ParticleCustom())
		bus_mask_apply_particle(value, P.se->passes[0]._get());
	else
		moved = bus_mask_apply_mesh(value, P.se->passes[0]._get());
	bus_leaf_render(P);
	if (moved)
		bus_mask_slot0_restore();
}

// the listed items of the walk's kind into the target it points at, particles in the particle pass alone
static void bus_forward_redraw(xr_vector<R_dsgraph::_MatrixItemS>& list)
{
	const bool particles = bus_mask_pass == bus_pass_particle;
	for (R_dsgraph::_MatrixItemS& P : list)
	{
		if (!!P.pVisual->dcast_ParticleCustom() != particles)
			continue;
		if (!particles && !bus_mask_mesh_draws(P.se->passes[0]._get()))
			continue;
		const u32 value = bus_mask_value(P.pObject, P.bus_tag);
		if (value)
			bus_forward_draw(P, value);
	}
}

// the hidden leaves of this walk that write depth, with their own elements into the hidden depth and no colour target
static void bus_hidden_depth_pass(xr_vector<R_dsgraph::_MatrixItemS>& list, ID3DRenderTargetView* rt)
{
	RCache.set_RT(nullptr, 0);
	RCache.set_ZB(RImplementation.Target->rt_bus_hidden_depth->pZRT);
	for (R_dsgraph::_MatrixItemS& P : list)
	{
		const SPass* pass = P.se->passes[0]._get();
		if (!bus_hidden_writes_depth(pass) || !bus_mask_value(P.pObject, P.bus_tag))
			continue;
		RCache.set_Element(P.se);
		bus_hidden_depth_apply();
		bus_leaf_render(P);
	}
	RCache.set_RT(rt, 0);
}

// the hidden leaves into the target the walk points at, over the bound hidden depth
// a leaf that writes depth draws where it is nearest, one that does not keeps its own depth test
static void bus_hidden_redraw(xr_vector<R_dsgraph::_MatrixItemS>& list)
{
	for (R_dsgraph::_MatrixItemS& P : list)
	{
		const SPass* pass = P.se->passes[0]._get();
		const u32 value = bus_mask_mesh_draws(pass) ? bus_mask_value(P.pObject, P.bus_tag) : 0;
		if (!value)
			continue;
		RCache.set_Element(P.se);
		bool moved = false;
		if (bus_hidden_writes_depth(pass))
			bus_mask_apply(value);
		else
			moved = bus_mask_apply_mesh(value, pass);
		bus_leaf_render(P);
		if (moved)
			bus_mask_slot0_restore();
	}
}

// tagged forward leaves and hidden objects into the coverage targets and particles into their own target, the list cleared every frame
void R_dsgraph_structure::r_dsgraph_render_bus_forward()
{
	if (bus_forward.empty() && bus_hidden.empty())
	{
		bus_hidden_rects.clear();
		return;
	}

	CRenderTarget* T = RImplementation.Target;
	if (bus_live_bits && T->rt_bus_mask && !Device.m_SecondViewport.IsSVPFrame())
	{
		bool meshes = false;
		bool particles = false;
		for (R_dsgraph::_MatrixItemS& P : bus_forward)
			(P.pVisual->dcast_ParticleCustom() ? particles : meshes) = true;
		particles = particles && T->rt_bus_particle_mask;
		meshes = meshes && T->rt_bus_cover_mask;
		const bool hidden = !bus_hidden.empty() && !bus_hidden_rects.empty() && T->rt_bus_hidden_depth;
		if (meshes || hidden || particles)
		{
			PROF_EVENT("r_dsgraph_render_bus_forward");
			ID3DRenderTargetView* saved[4];
			bus_mask_bind(saved);
			ID3DDepthStencilView* zb = RCache.get_ZB();
			if (meshes || hidden)
			{
				bus_mask_pass_begin(bus_pass_tag, T->rt_bus_cover_mask->pRT, 0);
				bus_forward_redraw(bus_forward);
				if (hidden)
				{
					bus_hidden_depth_resolve(bus_hidden_rects);
					bus_hidden_depth_pass(bus_hidden, T->rt_bus_cover_mask->pRT);
					bus_hidden_redraw(bus_hidden);
					RCache.set_ZB(zb);
				}
				if (T->rt_bus_cover_object_id)
				{
					bus_mask_pass_begin(bus_pass_id, T->rt_bus_cover_object_id->pRT, 0);
					bus_forward_redraw(bus_forward);
					if (hidden)
					{
						RCache.set_ZB(T->rt_bus_hidden_depth->pZRT);
						bus_hidden_redraw(bus_hidden);
						RCache.set_ZB(zb);
					}
				}
				if (bus_layer_bits && T->rt_bus_cover_layer)
				{
					bus_mask_pass_begin(bus_pass_layer, T->rt_bus_cover_layer->pRT, bus_layer_bits);
					bus_forward_redraw(bus_forward);
					// hidden leaves on the layer cover through walls, so their depth starts empty
					if (hidden)
					{
						HW.pContext->ClearDepthStencilView(T->rt_bus_hidden_depth->pZRT, D3D_CLEAR_DEPTH, 1.f, 0);
						bus_hidden_depth_pass(bus_hidden, T->rt_bus_cover_layer->pRT);
						bus_hidden_redraw(bus_hidden);
					}
					RCache.set_ZB(zb);
				}
			}
			// particles draw their tags into their own target alone, so the mask keeps the objects behind them
			if (particles)
			{
				bus_mask_pass_begin(bus_pass_particle, T->rt_bus_particle_mask->pRT, 0);
				bus_forward_redraw(bus_forward);
			}
			bus_mask_unbind(saved);
		}
	}
	bus_forward.clear();
	bus_hidden.clear();
	bus_hidden_rects.clear();
}

// the tagged objects of the hidden bits the deferred gather drew nowhere, culled while occlusion is live, the nearest kept
void R_dsgraph_structure::r_dsgraph_collect_bus_hidden()
{
	static xr_vector<IRenderable*> holders;
	static xr_vector<std::pair<float, CObject*>> found;
	static bool truncated = false;
	bus_hidden_found.clear();
	ShaderBus::mask_holders(bus_hidden_bits, holders);
	found.clear();
	for (IRenderable* r : holders)
	{
		CObject* O = fast_dynamic_cast<CObject*>(r);
		dxRender_Visual* V = (dxRender_Visual*)r->renderable.visual;
		if (!O || O->H_Parent() || !V || !O->spatial.node_ptr || V->vis.hom_frame == Device.dwFrame)
			continue;
		if (!(O->spatial.type & STYPE_RENDERABLE))
			O->spatial_updatesector();
		CSector* sector = (CSector*)O->spatial.sector;
		if (!sector || PortalTraverser.i_marker != sector->r_marker)
			continue;
		bool seen = false;
		for (CFrustum& view : sector->r_frustums)
			if (view.testSphere_dirty(O->spatial.sphere.P, O->spatial.sphere.R))
			{
				seen = true;
				break;
			}
		if (!seen)
			continue;
		if (!(r->renderable.bus_mask & bus_hidden_bits & bus_layer_bits))
		{
			Fbox3 box = V->vis.box;
			box.xform(r->renderable.xform);
			if (!RImplementation.HOM.visible(box))
				continue;
		}
		found.emplace_back(Device.vCameraPosition.distance_to_sqr(O->spatial.sphere.P), O);
	}
	if (found.empty())
		return;

	std::sort(found.begin(), found.end(), [](const std::pair<float, CObject*>& a, const std::pair<float, CObject*>& b) { return a.first < b.first; });
	if (found.size() > bus_hidden_max)
	{
		if (!truncated)
			Msg("! [SHADER-BUS] more than %u hidden tagged objects in view, the farthest draw no mask", bus_hidden_max);
		truncated = true;
		found.resize(bus_hidden_max);
	}
	for (auto it = found.rbegin(); it != found.rend(); ++it)
		bus_hidden_found.push_back(it->second);
}

// the kept hidden objects into the forward mask list far to near, stamped and updated as seen objects
void R_dsgraph_structure::r_dsgraph_add_bus_hidden()
{
	for (CObject* O : bus_hidden_found)
	{
		dxRender_Visual* V = (dxRender_Visual*)O->renderable.visual;
		set_Object(O);
		val_busTag &= bus_hidden_bits;
		set_Transform(&O->renderable.xform);
		const size_t listed = bus_hidden.size();
		val_bMaskOnly = TRUE;
		RImplementation.add_Visual(O->renderable.visual);
		val_bMaskOnly = FALSE;
		// the rectangle of the current pose, for an object whose insert listed a mesh leaf
		if (bus_hidden.size() != listed)
		{
			Fbox3 box = bus_hidden_box(V);
			box.xform(O->renderable.xform);
			const Fvector4 rect = bus_hidden_rect(box);
			if (rect.x < rect.z && rect.y < rect.w)
				bus_hidden_rects.push_back(rect);
		}
		// stamped as drawn and made a crow, so the game updates it like a seen object at any range
		V->vis.hom_frame = Device.dwFrame;
		O->MakeMeCrow();
	}
	set_Object(0);
	bus_hidden_found.clear();
}
#endif

//////////////////////////////////////////////////////////////////////////
// HUD render
void R_dsgraph_structure::r_dsgraph_render_hud(bool NoPS)
{
	//PIX_EVENT(r_dsgraph_render_hud);

	// Change projection
	FTold = Device.mFullTransform;

	Device.mFullTransform = Device.mFullTransformHud;
	RCache.set_xform_project(Device.mProjectHud);

	// Apply HUD Matrix
	Fmatrix Pold_prev = Device.mProject_prev;
	RCache.set_xform_project_prev(Device.mProjectHud);

	// Rendering
	rmNear();
	if (!NoPS)
	{
		const bool mask = bus_mask_begin();
		mapHUD.traverseLR(sorted_L1);
#if defined(USE_DX10) || defined(USE_DX11)
		if (mask)
		{
			ID3DRenderTargetView* saved[4];
			bus_mask_bind(saved);
			mapHUD.traverseLR(sorted_L1_bus_mask);
			bus_mask_unbind(saved);
		}
#endif
		mapHUD.clear();

		mapCustomFOV.traverseLR(sorted_L1);
#if defined(USE_DX10) || defined(USE_DX11)
		if (mask)
		{
			ID3DRenderTargetView* saved[4];
			bus_mask_bind(saved);
			mapCustomFOV.traverseLR(sorted_L1_bus_mask);
			bus_mask_unbind(saved);
		}
#endif
		mapCustomFOV.clear();

        if (mapCamAttached.size())
        {
            Device.mFullTransform = Device.mFullTransformCamAttached;
            RCache.set_xform_project(Device.mProjectCamAttached);

            mapCamAttached.traverseLR(sorted_L1);
#if defined(USE_DX10) || defined(USE_DX11)
			if (mask)
			{
				ID3DRenderTargetView* saved[4];
				bus_mask_bind(saved);
				mapCamAttached.traverseLR(sorted_L1_bus_mask);
				bus_mask_unbind(saved);
			}
#endif
            mapCamAttached.clear();
        }

		rmNormal();
		
#if defined(USE_DX11) //  Redotix99: for 3D Shader Based Scopes 		

		if (scope_3D_fake_enabled)
		{
			RCache.set_RT(RImplementation.Target->rt_ssfx_temp->pRT, 3); // Render scope_3D to any buffer

            Device.mFullTransform = Device.mFullTransformHud;
            RCache.set_xform_project(Device.mProjectHud);

			mapScopeHUD.traverseLR(sorted_L1);
			if (mask)
			{
				ID3DRenderTargetView* saved[4];
				bus_mask_bind(saved);
				mapScopeHUD.traverseLR(sorted_L1_bus_mask);
				bus_mask_unbind(saved);
			}

            if (mapScopeCamAttached.size())
            {
                Device.mFullTransform = Device.mFullTransformCamAttached;
                RCache.set_xform_project(Device.mProjectCamAttached);

                mapScopeCamAttached.traverseLR(sorted_L1);
            }

			if (!RImplementation.o.ssfx_motionvectors)
				RCache.set_RT(NULL, 3);
			else
				RCache.set_RT(RImplementation.Target->rt_ssfx_motion_vectors->pRT, 3);
		}
		mapScopeHUD.clear();
        mapScopeCamAttached.clear();
#endif
		}

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);

	// Restore Prev Matrix
	RCache.set_xform_project_prev(Pold_prev);
}

void R_dsgraph_structure::r_dsgraph_render_hud_ui()
{
	// Change projection
	FTold = Device.mFullTransform;

	Device.mFullTransform = Device.mFullTransformHud;
	RCache.set_xform_project(Device.mProjectHud);

	rmNear();
	g_hud->RenderActiveItemUI();
	rmNormal();

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);
}

void R_dsgraph_structure::r_dsgraph_render_cam_ui()
{
	// Change projection
	FTold = Device.mFullTransform;
	Device.mFullTransform = Device.mFullTransformCamAttached;
	RCache.set_xform_project(Device.mProjectCamAttached);

	// Rendering
	rmNear();
	g_hud->RenderCamAttachedUI();
	rmNormal();

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);
}

//////////////////////////////////////////////////////////////////////////
// UI render
void R_dsgraph_structure::r_dsgraph_render_ui_3d()
{
	const Fmatrix saved_world = RCache.get_xform_world();
	const Fmatrix saved_view = RCache.get_xform_view();
	const Fmatrix saved_project = RCache.get_xform_project();
	const Fmatrix saved_full_transform = Device.mFullTransform;
	RCache.set_xform_view(Device.mView);
	// Change projection
	Device.mFullTransform = Device.mFullTransform3DIcons;
	RCache.set_xform_project(Device.mProject3DIcons);

	// Rendering
	mapUI3D.traverseLR(sorted_UI3D);
	mapUI3D.clear();

#if	RENDER!=R_R1
	mapUI3DEmissive.traverseLR(sorted_UI3D);
	mapUI3DEmissive.clear();
#endif

#if RENDER == R_R4
	mapUI3DSorted.traverseLR(sorted_L1);
#else
	// Match the direct icon material for sorted meshes too, drawing far to near.
	mapUI3DSorted.traverseRL(sorted_UI3D);
#endif
	mapUI3DSorted.clear();

	Device.mFullTransform = saved_full_transform;
	RCache.set_xform_world(saved_world);
	RCache.set_xform_view(saved_view);
	RCache.set_xform_project(saved_project);
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void R_dsgraph_structure::r_dsgraph_render_sorted()
{
	// Sorted (back to front)
	mapSorted.traverseRL(sorted_L1);
	mapSorted.clear();

	mapCustomFOVSorted.traverseRL(sorted_L1);
	mapCustomFOVSorted.clear();

	// Change projection
	FTold = Device.mFullTransform;

	Device.mFullTransform = Device.mFullTransformHud;
	RCache.set_xform_project(Device.mProjectHud);

    // Apply HUD Matrix
    Fmatrix Pold_prev = Device.mProject_prev;
    RCache.set_xform_project_prev(Device.mProjectHud);

	// Rendering
	rmNear();
	mapHUDSorted.traverseRL(sorted_L1);
	mapHUDSorted.clear();

	// Camera Script Attachments
	if (mapCamAttachedSorted.size())
	{
		// Change projection
		Device.mFullTransform = Device.mFullTransformCamAttached;
		RCache.set_xform_project(Device.mProjectCamAttached);

		// Rendering
		mapCamAttachedSorted.traverseRL(sorted_L1);
		mapCamAttachedSorted.clear();
	}

	rmNormal();

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);

    // Restore Prev Matrix
    RCache.set_xform_project_prev(Pold_prev);
}

#if defined(USE_DX11)
//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void R_dsgraph_structure::r_dsgraph_render_ScopeSorted()  //  Redotix99: for 3D Shader Based Scopes 	
{
	// Change projection
	FTold = Device.mFullTransform;

	Device.mFullTransform = Device.mFullTransformHud;
	RCache.set_xform_project(Device.mProjectHud);

	// Rendering
	rmNear();
	mapScopeHUDSorted.traverseRL(sorted_L1);
	mapScopeHUDSorted.clear();

    // Camera Script Attachments
    if (mapScopeCamAttachedSorted.size())
    {
        // Change projection
        Device.mFullTransform = Device.mFullTransformCamAttached;
        RCache.set_xform_project(Device.mProjectCamAttached);

        // Rendering
        mapScopeCamAttachedSorted.traverseLR(sorted_L1);
        mapScopeCamAttachedSorted.clear();
    }

	rmNormal();

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);
}
#endif

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void R_dsgraph_structure::r_dsgraph_render_emissive(bool clear, bool renderHUD)
{
#if	RENDER!=R_R1
	// Sorted (back to front)
	mapEmissive.traverseLR(sorted_L1);
	if (clear)
		mapEmissive.clear();

	mapCustomFOVEmissive.traverseLR(sorted_L1);
	if (clear)
		mapCustomFOVEmissive.clear();

	// Change projection
	FTold = Device.mFullTransform;
	
	Device.mFullTransform = Device.mFullTransformHud;
	RCache.set_xform_project(Device.mProjectHud);

	// Rendering
	rmNear();
	// Sorted (back to front)
	mapHUDEmissive.traverseLR(sorted_L1);
	
	if (clear)
		mapHUDEmissive.clear();

	if (renderHUD)
		mapHUDSorted.traverseRL(sorted_L1);

	rmNormal();

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);
#endif
}

void R_dsgraph_structure::r_dsgraph_render_water_ssr()
{
	mapWater.traverseLR(water_node_ssr);
}

void R_dsgraph_structure::r_dsgraph_render_water()
{
	mapWater.traverseLR(water_node);
	mapWater.clear();
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void R_dsgraph_structure::r_dsgraph_render_wmarks()
{
#if	RENDER!=R_R1
	// Sorted (back to front)
	mapWmark.traverseLR(sorted_L1);
	mapWmark.clear();
#endif
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void R_dsgraph_structure::r_dsgraph_render_distort()
{
	// Sorted (back to front)
	mapDistort.traverseRL(sorted_L1);
	mapDistort.clear();

	mapCustomFOVDistort.traverseRL(sorted_L1);
	mapCustomFOVDistort.clear();

	// Change projection
	FTold = Device.mFullTransform;
	Device.mFullTransform = Device.mFullTransformHud;
	RCache.set_xform_project(Device.mProjectHud);

	rmNear();
	mapHUDDistort.traverseLR(sorted_L1);
	mapHUDDistort.clear();
	rmNormal();

	// Restore projection
	Device.mFullTransform = FTold;
	RCache.set_xform_project(Device.mProject);
}

//////////////////////////////////////////////////////////////////////////
// sub-space rendering - shortcut to render with frustum extracted from matrix
void R_dsgraph_structure::r_dsgraph_render_subspace(IRender_Sector* _sector, Fmatrix& mCombined, Fvector& _cop,
                                                    BOOL _dynamic, BOOL _precise_portals)
{
	CFrustum temp;
	temp.CreateFromMatrix(mCombined, FRUSTUM_P_ALL & (~FRUSTUM_P_NEAR));
	r_dsgraph_render_subspace(_sector, &temp, mCombined, _cop, _dynamic, _precise_portals);
}

// sub-space rendering - main procedure
void R_dsgraph_structure::r_dsgraph_render_subspace(IRender_Sector* _sector, CFrustum* _frustum, Fmatrix& mCombined,
                                                    Fvector& _cop, BOOL _dynamic, BOOL _precise_portals)
{
	VERIFY(_sector);
	RImplementation.marker ++; // !!! critical here

	// Save and build new frustum, disable HOM
	CFrustum ViewSave = ViewBase;
	ViewBase = *_frustum;
	View = &ViewBase;

	if (_precise_portals && RImplementation.rmPortals)
	{
		// Check if camera is too near to some portal - if so force DualRender
		Fvector box_radius;
		box_radius.set(EPS_L * 20, EPS_L * 20, EPS_L * 20);
		RImplementation.Sectors_xrc.box_options(CDB::OPT_FULL_TEST);
		RImplementation.Sectors_xrc.box_query(RImplementation.rmPortals, _cop, box_radius);
		for (int K = 0; K < RImplementation.Sectors_xrc.r_count(); K++)
		{
			CPortal* pPortal = (CPortal*)RImplementation.Portals[RImplementation.rmPortals->get_tris()[RImplementation
			                                                                                           .Sectors_xrc.
			                                                                                           r_begin()[K].id].
				dummy];
			pPortal->bDualRender = TRUE;
		}
	}

	// Traverse sector/portal structure
	PortalTraverser.traverse(_sector, ViewBase, _cop, mCombined, 0);

	// Determine visibility for static geometry hierrarhy
	for (u32 s_it = 0; s_it < PortalTraverser.r_sectors.size(); s_it++)
	{
		CSector* sector = (CSector*)PortalTraverser.r_sectors[s_it];
		dxRender_Visual* root = sector->root();
		for (u32 v_it = 0; v_it < sector->r_frustums.size(); v_it++)
		{
			set_Frustum(&(sector->r_frustums[v_it]));
			add_Geometry(root);
		}
	}

	if (_dynamic)
	{
		set_Object(0);

		// Traverse object database
		g_SpatialSpace->q_frustum
		(
			lstRenderables,
			ISpatial_DB::O_ORDERED,
			STYPE_RENDERABLE,
			ViewBase
		);

		// Determine visibility for dynamic part of scene
		for (u32 o_it = 0; o_it < lstRenderables.size(); o_it++)
		{
			ISpatial* spatial = lstRenderables[o_it];
			CSector* sector = (CSector*)spatial->spatial.sector;
			if (0 == sector) continue; // disassociated from S/P structure
			if (PortalTraverser.i_marker != sector->r_marker) continue; // inactive (untouched) sector
			for (u32 v_it = 0; v_it < sector->r_frustums.size(); v_it++)
			{
				set_Frustum(&(sector->r_frustums[v_it]));
				if (!View->testSphere_dirty(spatial->spatial.sphere.P, spatial->spatial.sphere.R)) continue;

				// renderable
				IRenderable* renderable = spatial->dcast_Renderable();
				if (0 == renderable) continue; // unknown, but renderable object (r1_glow???)
				// _dynamic 2 (the rain occlusion map): only the objects that shelter what is under them from rain
				if (_dynamic == 2)
				{
					if (!renderable->renderable_RainOccluder(val_fRainLift)) continue;
					val_bRainOccluder = TRUE;
					renderable->renderable_Render();
					val_bRainOccluder = FALSE;
					rain_cabin_add(renderable);
					continue;
				}

				renderable->renderable_Render();
			}
		}
	}

	// Restore
	ViewBase = ViewSave;
	View = 0;
}

// a rain occluder's box for the dry-cabin test, keeping the 4 nearest the camera (see rain_cabins)
void R_dsgraph_structure::rain_cabin_add(IRenderable* r)
{
	dxRender_Visual* v = (dxRender_Visual*)r->renderable.visual;
	if (!v) return;
	for (u32 i = 0; i < rain_cabins; ++i)
		if (rain_cabin_obj[i] == r) return; // seen through another frustum of the same pass
	const Fbox& b = v->vis.box;
	if (b.min.x > b.max.x || b.min.y > b.max.y || b.min.z > b.max.z) return; // not computed
	Fvector c, h;
	b.getcenter(c);
	b.getradius(h);
	h.set(_max(h.x, 0.1f), _max(h.y, 0.1f), _max(h.z, 0.1f));
	float d2 = r->renderable.xform.c.distance_to_sqr(Device.vCameraPosition);
	u32 slot = rain_cabins;
	if (slot >= 4)
	{
		slot = 0;
		for (u32 i = 1; i < 4; ++i)
			if (rain_cabin_d2[i] > rain_cabin_d2[slot]) slot = i;
		if (d2 >= rain_cabin_d2[slot]) return;
	}
	else
		++rain_cabins;
	Fmatrix unit, world;
	unit.scale(h);
	unit.translate_over(c);
	world.mul_43(r->renderable.xform, unit); // unit box -> model -> world
	rain_cabin[slot].invert(world);
	rain_cabin_d2[slot] = d2;
	rain_cabin_obj[slot] = r;
}

#include "fhierrarhyvisual.h"
#include "SkeletonCustom.h"
#include "../../xrEngine/fmesh.h"
#include "flod.h"

void R_dsgraph_structure::r_dsgraph_render_R1_box(IRender_Sector* _S, Fbox& BB, int sh)
{
	CSector* S = (CSector*)_S;
	lstVisuals.clear();
	lstVisuals.push_back(S->root());

	for (u32 test = 0; test < lstVisuals.size(); test++)
	{
		dxRender_Visual* V = lstVisuals[test];

		// Visual is 100% visible - simply add it
		xr_vector<IRenderVisual*>::iterator I, E; // it may be usefull for 'hierrarhy' visuals

		switch (V->Type)
		{
		case MT_HIERRARHY:
			{
				// Add all children
				FHierrarhyVisual* pV = (FHierrarhyVisual*)V;
				I = pV->children.begin();
				E = pV->children.end();
				for (; I != E; ++I)
				{
					dxRender_Visual* T = (dxRender_Visual*)*I;
					if (BB.intersect(T->vis.box)) lstVisuals.push_back(T);
				}
			}
			break;
		case MT_SKELETON_ANIM:
		case MT_SKELETON_RIGID:
			{
				// Add all children	(s)
				CKinematics* pV = (CKinematics*)V;
				pV->CalculateBones(TRUE);
				I = pV->children.begin();
				E = pV->children.end();
				for (; I != E; ++I)
				{
					dxRender_Visual* T = (dxRender_Visual*)*I;
					if (BB.intersect(T->vis.box)) lstVisuals.push_back(T);
				}
			}
			break;
		case MT_LOD:
			{
				FLOD* pV = (FLOD*)V;
				I = pV->children.begin();
				E = pV->children.end();
				for (; I != E; ++I)
				{
					dxRender_Visual* T = (dxRender_Visual*)*I;
					if (BB.intersect(T->vis.box)) lstVisuals.push_back(T);
				}
			}
			break;
		default:
			{
				// Renderable visual
				ShaderElement* E = V->shader->E[sh]._get();
				if (E && !(E->flags.bDistort))
				{
					for (u32 pass = 0; pass < E->passes.size(); pass++)
					{
						RCache.set_Element(E, pass);
						V->Render(-1.f);
					}
				}
			}
			break;
		}
	}
}

void __fastcall pLandscape_0(mapLandscape_Node *N)
{
	VERIFY(N);
	dxRender_Visual *V = N->val.pVisual;
	VERIFY(V && V->shader._get());
	RCache.set_Element(N->val.se, 0);
	float LOD = calcLOD(N->val.ssa, V->vis.sphere.R);
#ifdef USE_DX11
	RCache.LOD.set_LOD(LOD);
#endif
	V->Render(LOD);
}

void __fastcall pLandscape_1(mapLandscape_Node *N)
{
	VERIFY(N);
	dxRender_Visual *V = N->val.pVisual;
	VERIFY(V && V->shader._get());
	RCache.set_Element(N->val.se, 1);
	RImplementation.apply_lmaterial();
	float LOD = calcLOD(N->val.ssa, V->vis.sphere.R);
#ifdef USE_DX11
	RCache.LOD.set_LOD(LOD);
#endif
	V->Render(LOD);
}

void R_dsgraph_structure::r_dsgraph_render_landscape(u32 pass, bool _clear)
{
	RCache.set_xform_world(Fidentity);

	if (pass == 0) 
		mapLandscape.traverseLR(pLandscape_0);
	else 
		mapLandscape.traverseLR(pLandscape_1);

	if (_clear)
		mapLandscape.clear();
}

template void R_dsgraph_structure::r_dsgraph_render_graph<false>(u32, bool);
#if defined(USE_DX10) || defined(USE_DX11)
template void R_dsgraph_structure::r_dsgraph_render_graph<true>(u32, bool);
#endif

#ifdef USE_DX11

void __fastcall scopefix_node_0(mapSorted_Node* N)
{
    VERIFY(N);
    dxRender_Visual* V = N->val.pVisual;
    VERIFY(V);

    RCache.set_Shader(RImplementation.Target->s_ssfx_3dss_mask);

    RCache.set_c("m_center", 0, 0, 0, 1);

    RCache.set_xform_world(N->val.Matrix);
    RImplementation.apply_object(N->val.pObject);
    RImplementation.apply_lmaterial();

    V->Render(calcLOD(N->key, V->vis.sphere.R));
}

void __fastcall scopefix_node_1(mapSorted_Node* N)
{
    VERIFY(N);
    dxRender_Visual* V = N->val.pVisual;
    VERIFY(V);

    Fvector3 center_pos = { 0, 0, 0 };

    RCache.set_Shader(RImplementation.Target->s_ssfx_3dss_edge);
    V->vis.box.getcenter(center_pos);

    RCache.set_c("m_center", center_pos.x, center_pos.y, center_pos.z, 1.1);

    RCache.set_xform_world(N->val.Matrix);
    RImplementation.apply_object(N->val.pObject);
    RImplementation.apply_lmaterial();

    V->Render(calcLOD(N->key, V->vis.sphere.R));
}

void R_dsgraph_structure::r_dsgraph_render_3DSSFix(int phase)
{
    // Change projection
    Fmatrix FTold = Device.mFullTransform;

    Device.mFullTransform = Device.mFullTransformHud;
    RCache.set_xform_project(Device.mProjectHud);

    // Rendering
    rmNear();
    if (phase == 0)
        mapScopeHUDFix.traverseLR(scopefix_node_0);
    else
        mapScopeHUDFix.traverseLR(scopefix_node_1);

    rmNormal();

    // Restore projection
    Device.mFullTransform = FTold;
    RCache.set_xform_project(Device.mProject);
}

void R_dsgraph_structure::r_dsgraph_render_hudfull()
{
    // Change projection
    Fmatrix FTold = Device.mFullTransform;

    Device.mFullTransform = Device.mFullTransformHud;
    RCache.set_xform_project(Device.mProjectHud);

    // Apply HUD Matrix
    Fmatrix Pold_prev = Device.mProject_prev;
    RCache.set_xform_project_prev(Device.mProjectHud);

    // Rendering
    rmNear();

    HUDMask.traverseLR(fullhud_node);
    HUDMask.clear();

    // Restore projection
    Device.mFullTransform = FTold;
    RCache.set_xform_project(Device.mProject);

    // Restore Prev Matrix
    RCache.set_xform_project_prev(Pold_prev);
}

void R_dsgraph_structure::r_dsgraph_render_afterupscaling()
{
    // Change projection
    Fmatrix FTold = Device.mFullTransform;

    Device.mFullTransform = Device.mFullTransformHud;
    RCache.set_xform_project(Device.mProjectHud);

    // Rendering
    rmNear();
    afterUpscaling.traverseRL(fullhud_node); // fullhud_node to disable jitter
    afterUpscaling.clear();
    rmNormal();

    // Restore projection
    Device.mFullTransform = FTold;
    RCache.set_xform_project(Device.mProject);
}

#endif
