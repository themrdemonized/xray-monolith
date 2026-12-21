#pragma once

#include "../../xrEngine/render.h"
#include "../../xrcdb/ispatial.h"
#include "r__dsgraph_types.h"
#include "r__sector.h"

//////////////////////////////////////////////////////////////////////////
// feedback	for receiving visuals										//
//////////////////////////////////////////////////////////////////////////
class R_feedback
{
public:
	virtual void rfeedback_static(dxRender_Visual* V) = 0;
};

//////////////////////////////////////////////////////////////////////////
// common part of interface implementation for all D3D renderers		//
//////////////////////////////////////////////////////////////////////////
class R_dsgraph_structure : public IRender_interface, public pureFrame
{
public:
	IRenderable* val_pObject;
	Fmatrix* val_pTransform;
	BOOL val_bHUD;
	BOOL val_bUI3D;
	u32 val_busTag;
	// shader bus object mask bits live this frame, read once at the render start
	u32 bus_live_bits = 0;
	// mask layer bits this frame, 0 in a second viewport frame or while no layer target exists
	u32 bus_layer_bits = 0;
	// mask bits that also reach objects the game does not draw, 0 in a second viewport frame or while no mask target exists
	u32 bus_hidden_bits = 0;
	// mask bits that also reach forward and sorted meshes, 0 in a second viewport frame or while no mask target exists
	u32 bus_forward_bits = 0;
	// tagged forward leaves and hidden objects of this frame, drawn into the object mask after the forward pass
	xr_vector<R_dsgraph::_MatrixItemS> bus_forward;
	// mesh leaves of hidden tagged objects this frame, drawn into the object mask with their own depth first
	xr_vector<R_dsgraph::_MatrixItemS> bus_hidden;
	// the screen rectangles of the hidden objects listed this frame, where the scene depth is resolved
	xr_vector<Fvector4> bus_hidden_rects;
	// hidden tagged objects the deferred gather kept while occlusion was live, inserted by the forward gather
	xr_vector<CObject*> bus_hidden_found;
	BOOL val_bCamAttached;
	float val_fCustomFOV;
	BOOL val_bInvisible;
	// inserts go to the object mask list alone, for an object the game does not draw
	BOOL val_bMaskOnly = FALSE;
	BOOL val_bRecordMP; // record nearest for multi-pass
	BOOL val_bRainOccluder; // filling the rain occlusion map with a sheltering object
	float val_fRainLift; // m that object is drawn above itself there
	// per vertex layout, the shadow element of an opaque part seen on a rain occluder (see rain_cover_element)
	xr_vector<std::pair<ref_declaration, ref_selement>> rain_cover;
	// Dry cabins: the (up to 4) rain occluders nearest the camera, each as a world -> unit box transform (-1..1 across its
	// visual's bounds), filled while the rain map is drawn and passed to the rain pass as vho_cabin0..3 / vho_cabin_n.
	// The shader keeps a surface inside one dry when it faces into the car and the space just behind it is under the
	// car's own roof in the rain map (the rain_patch_normal_* shaders that read these constants)
	u32 rain_cabins;
	Fmatrix rain_cabin[4];
	float rain_cabin_d2[4];
	IRenderable* rain_cabin_obj[4];
	void rain_cabin_add(IRenderable* r);
	R_feedback* val_feedback; // feedback for geometry being rendered
	u32 val_feedback_breakp; // breakpoint
	xr_vector<Fbox3,render_alloc<Fbox3>>* val_recorder; // coarse structure recorder
	u32 phase;
	u32 marker;
	bool pmask [2];
	bool pmask_wmark;
public:
	// Dynamic scene graph
	//R_dsgraph::mapNormal_T										mapNormal	[2]		;	// 2==(priority/2)
	R_dsgraph::mapNormalPasses_T mapNormalPasses [2]; // 2==(priority/2)
	//R_dsgraph::mapMatrix_T										mapMatrix	[2]		;
	R_dsgraph::mapMatrixPasses_T mapMatrixPasses [2];
	R_dsgraph::mapSorted_T mapSorted;
	R_dsgraph::mapHUD_T mapHUDSorted;
	R_dsgraph::mapHUD_T mapCamAttachedSorted;
	R_dsgraph::mapHUD_T mapCustomFOVSorted;
	R_dsgraph::mapHUD_T mapHUD;
	R_dsgraph::mapHUD_T mapCamAttached;
	R_dsgraph::mapHUD_T mapCustomFOV;
	R_dsgraph::mapLOD_T mapLOD;
	R_dsgraph::mapSorted_T mapDistort;
	R_dsgraph::mapSorted_T mapHUDDistort;
	R_dsgraph::mapSorted_T mapCustomFOVDistort;
	R_dsgraph::mapHUD_T mapUI3D;
	R_dsgraph::mapHUD_T mapUI3DSorted;
#if defined(USE_DX11)
	R_dsgraph::mapScopeHUD_T mapScopeHUD;	//  Redotix99: for 3D Shader Based Scopes
	R_dsgraph::mapScopeHUD_T mapScopeCamAttached;
	R_dsgraph::mapScopeHUD_T mapScopeHUDSorted;
	R_dsgraph::mapScopeHUD_T mapScopeCamAttachedSorted;
    R_dsgraph::mapScopeHUD_T mapScopeHUDFix;
#endif
	R_dsgraph::mapLandscape_T mapLandscape;
    R_dsgraph::HUDMask_T HUDMask; // SSS 24
    R_dsgraph::mapSorted_T afterUpscaling;
	//R_dsgraph::HUDMask_T HUDMaskCamAttached;
	R_dsgraph::mapWater_T mapWater;

#if RENDER!=R_R1
	R_dsgraph::mapSorted_T										mapWmark;			// sorted
	R_dsgraph::mapSorted_T										mapEmissive;
	R_dsgraph::mapSorted_T										mapHUDEmissive;
	R_dsgraph::mapSorted_T										mapCamAttachedEmissive;
	R_dsgraph::mapSorted_T										mapCustomFOVEmissive;
	R_dsgraph::mapSorted_T										mapUI3DEmissive;
#endif

	// Runtime structures 
	xr_vector<R_dsgraph::mapNormalVS::TNode*,render_alloc<R_dsgraph::mapNormalVS::TNode*>> nrmVS;
#if defined(USE_DX10) || defined(USE_DX11)
	xr_vector<R_dsgraph::mapNormalGS::TNode*,render_alloc<R_dsgraph::mapNormalGS::TNode*> >				nrmGS;
#endif	//	USE_DX10
	xr_vector<R_dsgraph::mapNormalPS::TNode*,render_alloc<R_dsgraph::mapNormalPS::TNode*>> nrmPS;
	xr_vector<R_dsgraph::mapNormalCS::TNode*,render_alloc<R_dsgraph::mapNormalCS::TNode*>> nrmCS;
	xr_vector<R_dsgraph::mapNormalStates::TNode*,render_alloc<R_dsgraph::mapNormalStates::TNode*>> nrmStates;
	xr_vector<R_dsgraph::mapNormalTextures::TNode*,render_alloc<R_dsgraph::mapNormalTextures::TNode*>> nrmTextures;
	xr_vector<R_dsgraph::mapNormalTextures::TNode*,render_alloc<R_dsgraph::mapNormalTextures::TNode*>> nrmTexturesTemp;

	xr_vector<R_dsgraph::mapMatrixVS::TNode*,render_alloc<R_dsgraph::mapMatrixVS::TNode*>> matVS;
#if defined(USE_DX10) || defined(USE_DX11)
	xr_vector<R_dsgraph::mapMatrixGS::TNode*,render_alloc<R_dsgraph::mapMatrixGS::TNode*> >				matGS;
#endif	//	USE_DX10
	xr_vector<R_dsgraph::mapMatrixPS::TNode*,render_alloc<R_dsgraph::mapMatrixPS::TNode*>> matPS;
	xr_vector<R_dsgraph::mapMatrixCS::TNode*,render_alloc<R_dsgraph::mapMatrixCS::TNode*>> matCS;
	xr_vector<R_dsgraph::mapMatrixStates::TNode*,render_alloc<R_dsgraph::mapMatrixStates::TNode*>> matStates;
	xr_vector<R_dsgraph::mapMatrixTextures::TNode*,render_alloc<R_dsgraph::mapMatrixTextures::TNode*>> matTextures;
	xr_vector<R_dsgraph::mapMatrixTextures::TNode*,render_alloc<R_dsgraph::mapMatrixTextures::TNode*>> matTexturesTemp;

	xr_vector<R_dsgraph::_LodItem,render_alloc<R_dsgraph::_LodItem>> lstLODs;
	xr_vector<int,render_alloc<int>> lstLODgroups;
	xr_vector<ISpatial* /**,render_alloc<ISpatial*>/**/> lstRenderables;
	xr_vector<ISpatial* /**,render_alloc<ISpatial*>/**/> lstSpatial;
	xr_vector<dxRender_Visual*,render_alloc<dxRender_Visual*>> lstVisuals;

	xr_vector<dxRender_Visual*,render_alloc<dxRender_Visual*>> lstRecorded;

	u32 counter_S;
	u32 counter_D;
	BOOL b_loaded;
public:
	virtual void set_Transform(Fmatrix* M)
	{
		VERIFY(M);
		val_pTransform = M;
	}

	virtual void set_HUD(BOOL V) { val_bHUD = V; val_busTag = 0; }
	virtual BOOL get_HUD() { return val_bHUD; }
	virtual void set_UI3D(BOOL V) { val_bUI3D = V; }
	virtual BOOL get_UI3D() { return val_bUI3D; }
	virtual void set_BusTag(u32 tag) { val_busTag = tag; }
	virtual u32 get_BusTag() { return val_busTag; }
	virtual IRenderable* get_Object() { return val_pObject; }
	virtual void set_CamAttached(BOOL V) { val_bCamAttached = V; }
	virtual BOOL get_CamAttached() { return val_bCamAttached; }
	virtual void set_CustomFOV(float V) { val_fCustomFOV = V; }
	virtual float get_CustomFOV() { return val_fCustomFOV; }
	virtual void set_Invisible(BOOL V) { val_bInvisible = V; }

	void set_Feedback(R_feedback* V, u32 id)
	{
		val_feedback_breakp = id;
		val_feedback = V;
	}

	void set_Recorder(xr_vector<Fbox3,render_alloc<Fbox3>>* dest)
	{
		val_recorder = dest;
		if (dest) dest->clear();
	}

	void get_Counters(u32& s, u32& d)
	{
		s = counter_S;
		d = counter_D;
	}

	void clear_Counters() { counter_S = counter_D = 0; }
public:
	R_dsgraph_structure()
	{
		val_pObject = NULL;
		val_pTransform = NULL;
		val_bHUD = FALSE;
		val_bUI3D = FALSE;
		val_busTag = 0;
		val_bCamAttached = FALSE;
		val_bInvisible = FALSE;
		val_bRecordMP = FALSE;
		val_bRainOccluder = FALSE;
		val_fRainLift = 0.f;
		rain_cabins = 0;
		val_fCustomFOV = 0.f;
		val_feedback = 0;
		val_feedback_breakp = 0;
		val_recorder = 0;
		marker = 0;
		r_pmask(true, true);
		b_loaded = FALSE;
	};

	ShaderElement* rain_cover_element(dxRender_Visual* pVisual, ShaderElement* sh);

	void r_dsgraph_destroy()
	{
		rain_cover.clear();
		nrmVS.clear();
		nrmPS.clear();
		nrmCS.clear();
		nrmStates.clear();
		nrmTextures.clear();
		nrmTexturesTemp.clear();

		matVS.clear();
		matPS.clear();
		matCS.clear();
		matStates.clear();
		matTextures.clear();
		matTexturesTemp.clear();

		lstLODs.clear();
		lstLODgroups.clear();
		lstRenderables.clear();
		lstSpatial.clear();
		lstVisuals.clear();

		lstRecorded.clear();

		//mapNormal[0].destroy	();
		//mapNormal[1].destroy	();
		//mapMatrix[0].destroy	();
		//mapMatrix[1].destroy	();
		for (int i = 0; i < SHADER_PASSES_MAX; ++i)
		{
			mapNormalPasses[0][i].destroy();
			mapNormalPasses[1][i].destroy();
			mapMatrixPasses[0][i].destroy();
			mapMatrixPasses[1][i].destroy();
		}
		mapSorted.destroy();
		mapHUD.destroy();
		mapUI3D.destroy();
		mapUI3DSorted.destroy();
		mapCamAttached.destroy();
		mapLOD.destroy();
		mapDistort.destroy();
		mapHUDSorted.destroy();
		mapHUDDistort.destroy();
		mapCamAttachedSorted.destroy();
		mapLandscape.destroy();
        HUDMask.destroy(); // SSS 24
        afterUpscaling.destroy();
		//HUDMaskCamAttached.destroy();
		mapCustomFOV.destroy();
		mapCustomFOVDistort.destroy();
		mapCustomFOVSorted.destroy();
		mapWater.destroy();

#if RENDER!=R_R1
		mapWmark.destroy();
		mapEmissive.destroy();
		mapHUDEmissive.destroy();
		mapUI3DEmissive.destroy();
		mapCustomFOVEmissive.destroy();
		mapCamAttachedEmissive.destroy();
#endif
	}

	void r_pmask(bool _1, bool _2, bool _wm = false)
	{
		pmask[0] = _1;
		pmask[1] = _2;
		pmask_wmark = _wm;
	}

	void r_dsgraph_insert_dynamic(dxRender_Visual* pVisual, Fvector& Center);
	void r_dsgraph_insert_static(dxRender_Visual* pVisual);

	template<bool BusMask = false>
	void r_dsgraph_render_graph(u32 _priority, bool _clear = true);
#if defined(USE_DX10) || defined(USE_DX11)
	// redraws the tagged priority 0 matrix items into the shader bus mask and clears them
	void r_dsgraph_render_bus_mask();
	// redraws the tagged forward leaves and hidden objects into the shader bus mask and clears them
	void r_dsgraph_render_bus_forward();
	// keeps the tagged objects of the hidden bits the frame drew nowhere, culled while occlusion is live
	void r_dsgraph_collect_bus_hidden();
	// inserts the kept hidden objects for the forward mask draw
	void r_dsgraph_add_bus_hidden();
#endif
	void r_dsgraph_render_hud(bool NoPS = false);
	void r_dsgraph_render_hud_ui();
	void r_dsgraph_render_ui_3d();
	void r_dsgraph_render_cam_ui();
	void r_dsgraph_render_lods(bool _setup_zb, bool _clear);
	void r_dsgraph_render_sorted();
#if defined(USE_DX11)
	void r_dsgraph_render_ScopeSorted(); // Redotix99: for 3D Shader Based Scopes
#endif
	void r_dsgraph_render_emissive(bool clear = true, bool renderHUD = false);
	void r_dsgraph_render_wmarks();
	void r_dsgraph_render_distort();
	void r_dsgraph_render_subspace(IRender_Sector* _sector, CFrustum* _frustum, Fmatrix& mCombined, Fvector& _cop,
	                               BOOL _dynamic, BOOL _precise_portals = FALSE);
	void r_dsgraph_render_subspace(IRender_Sector* _sector, Fmatrix& mCombined, Fvector& _cop, BOOL _dynamic,
	                               BOOL _precise_portals = FALSE);
	void r_dsgraph_render_R1_box(IRender_Sector* _sector, Fbox& _bb, int _element);

	void r_dsgraph_render_landscape(u32 pass, bool _clear);
	void r_dsgraph_render_water_ssr();
	void r_dsgraph_render_water();
    void r_dsgraph_render_3DSSFix(int phase);
    void r_dsgraph_render_hudfull();
    void r_dsgraph_render_afterupscaling();


public:
	virtual u32 memory_usage()
	{
#ifdef USE_DOUG_LEA_ALLOCATOR_FOR_RENDER
		return	(g_render_lua_allocator.get_allocated_size());
#else // USE_DOUG_LEA_ALLOCATOR_FOR_RENDER
		return (0);
#endif // USE_DOUG_LEA_ALLOCATOR_FOR_RENDER
	}
};
