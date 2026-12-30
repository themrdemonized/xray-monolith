#pragma once

#include "../xrRender/r__dsgraph_manager.h"
#include "../xrRender/r__sector.h"

#include "../xrRender/PSLibrary.h"

#include "../xrRender/hom.h"
#include "../xrRender/detailmanager.h"
#include "glowmanager.h"
#include "../xrRender/wallmarksengine.h"
#include "fstaticrender_rendertarget.h"
#include "../xrRender/modelpool.h"

#include "lightShadows.h"
#include "lightProjector.h"
#include "lightPPA.h"
#include "../xrRender/light_DB.h"
#include "../../xrEngine/fmesh.h"

class dxRender_Visual;
class CBackend;

// definition
class CRender : public IRender_interface, public pureFrame
{
public:
    struct _options
    {
        u32 vis_intersect : 1;      // config
        u32 distortion : 1;         // run-time modified
        u32 color_mapping : 1;      // true if SM 1.4 and higher
        u32 disasm : 1;             // config
        u32 forceskinw : 1;         // config
        u32 no_detail_textures : 1; // config
        u32 no_ram_textures : 1;    // don't keep textures in RAM
    } o;

    struct _stats
    {
        u32 o_queries, o_culled;
    } stats;

public:
    // Sector detection and visibility
    CSector* pLastSector;
    CSector* pOutdoorSector;
    Fvector vLastCameraPos;
    u32 uLastLTRACK;
    xr_vector<IRender_Portal*> Portals;
    xr_vector<IRender_Sector*> Sectors;
    xrXRC Sectors_xrc;
    CDB::MODEL* rmPortals;
    CHOM HOM;
    //.	R_occlusion													HWOCC;

    // Global containers
    xr_vector<FSlideWindowItem> SWIs;
    xr_vector<ref_shader> Shaders;
    typedef svector<D3DVERTEXELEMENT9, MAXD3DDECLLENGTH + 1> VertexDeclarator;
    xr_vector<VertexDeclarator> DCL;
    xr_vector<IDirect3DVertexBuffer9*> VB;
    xr_vector<IDirect3DIndexBuffer9*> IB;
    xr_vector<dxRender_Visual*> Visuals;
    CPSLibrary PSLibrary;

    CLight_DB* L_DB;
    CLightR_Manager* L_Dynamic;
    CLightShadows* L_Shadows;
    CLightProjector* L_Projector;
    CGlowManager* L_Glows;
    CWallmarksEngine* Wallmarks;
    CDetailManager* Details;
    CModelPool* Models;

    //CFrustum rainwet_cull_frustum;
    //Fvector3 rainwet_cull_COP;
    //Fmatrix rainwet_cull_xform;
    //
    //CDSGraphManager GMRainWet = CDSGraphManager(u32(0), u32(STYPE_RENDERABLE), { true,false,false,false,true,false,false });
    CDSGraphManager GMUI3D = CDSGraphManager(0, 0, {true, true, false, true, false, false, false}, PHASE_NORMAL);
    virtual IDSGraphManager* GetUI3DGraph() override
    {
        return &GMUI3D;
    }

    CDSGraphManager GMBase = CDSGraphManager(u32(CDSGraphManager::VQ_HOM + CDSGraphManager::VQ_SSA + CDSGraphManager::VQ_FADE),
                                             u32(STYPE_RENDERABLE + STYPE_PARTICLE + STYPE_LIGHTSOURCE),
                                             {true, true, true, true, false, false, false}, PHASE_NORMAL);

    CRenderTarget* Target; // Render-target

    // R1-specific global constants
    Fmatrix r1_dlight_tcgen;
    light* r1_dlight_light;
    float r1_dlight_scale;
    cl_light_PR r1_dlight_binder_PR;
    cl_light_C r1_dlight_binder_color;
    cl_light_XFORM r1_dlight_binder_xform;
    bool m_bMakeAsyncSS;
    bool m_bFirstFrameAfterReset; // Determines weather the frame is the first after resetting device.
    xr_list<light*> v_all_lights_dque;

private:
    // Loading / Unloading
    void LoadBuffers(CStreamReader* fs);
    void LoadVisuals(IReader* fs);
    void LoadLights(IReader* fs);
    void LoadSectors(IReader* fs);
    void LoadSWIs(CStreamReader* fs);

public:
    ShaderElement* rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq, u32 phase);
    ShaderElement* rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq, u32 phase);
    D3DVERTEXELEMENT9* getVB_Format(int id);
    IDirect3DVertexBuffer9* getVB(int id);
    IDirect3DIndexBuffer9* getIB(int id);
    FSlideWindowItem* getSWI(int id);
    IRender_Portal* getPortal(int id);
    IRender_Sector* getSectorActive();
    IRenderVisual* model_CreatePE(LPCSTR name);
    void ApplyBlur4(FVF::TL4uv* dest, u32 w, u32 h, float k);
    void apply_object(CBackend& cmd_list, IRenderable* O);

public:
    // feature level
    virtual GenerationLevel get_generation()
    {
        return IRender_interface::GENERATION_R1;
    }
    virtual DWORD get_dx_level()
    {
        return 0x00090000;
    }

    virtual bool is_sun_static()
    {
        return true;
    }

    // Loading / Unloading
    virtual void create();
    virtual void destroy();
    virtual void reset_begin();
    virtual void reset_end();

    virtual void level_Load(IReader*);
    virtual void level_Unload();

    virtual IDirect3DBaseTexture9* texture_load(LPCSTR fname, u32& msize);
    virtual HRESULT shader_compile(
        LPCSTR name,
        DWORD const* pSrcData,
        UINT SrcDataLen,
        LPCSTR pFunctionName,
        LPCSTR pTarget,
        DWORD Flags,
        void*& result);

    // Information
    virtual void Statistics(CGameFont* F);
    virtual LPCSTR getShaderPath()
    {
        return "r1\\";
    }
    virtual ref_shader getShader(int id);
    virtual IRender_Sector* getSector(int id);
    virtual IRenderVisual* getVisual(int id);
    virtual IRender_Sector* detectSector(const Fvector& P);
    IRender_Sector* detectLastSector(const Fvector& P);
    IRender_Sector* detectSector(const Fvector& P, Fvector& D);
    void detectSectors_sphere(CSector* sector, FixedSet<IRender_Sector*>& m_sectors, const Fvector& b_center, const Fvector& b_dim);
    void detectSectors_frustum(CSector* sector, FixedSet<IRender_Sector*>& m_sectors, CFrustum* _frustum);
    int translateSector(IRender_Sector* pSector);
    virtual IRender_Target* getTarget();
    virtual CBackend& get_imm_command_list();

    // Main
    virtual void flush();
    virtual void add_Occluder(Fbox2& bb_screenspace); // mask screen region as oclluded

    // wallmarks
    // demonized: add user defined rotation to wallmark
    virtual void add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true);
    virtual void add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl, bool ignore_opt, float rotation);
    virtual void add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true);
    virtual void add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl, bool ignore_opt, float rotation);

    virtual void add_StaticWallmark(const wm_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V);
    virtual void clear_static_wallmarks();
    virtual void add_SkeletonWallmark(intrusive_ptr<CSkeletonWallmark> wm);
    virtual void add_SkeletonWallmark(const Fmatrix* xf, CKinematics* obj, ref_shader& sh, const Fvector& start,
                                      const Fvector& dir, float size, float ttl = 0.f, bool ignore_opt = false);
    virtual void add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray, const Fvector& start,
                                      const Fvector& dir, float size, float ttl = 0.f, bool ignore_opt = false);

    virtual void remove_SkeletonWallmarksFromObject(const Fmatrix* xf);
    virtual void update_Wallmarks();

    //
    virtual IBlender* blender_create(CLASS_ID cls);
    virtual void blender_destroy(IBlender*&);

    //
    virtual IRender_ObjectSpecific* ros_create(IRenderable* parent);
    virtual void ros_destroy(IRender_ObjectSpecific*&);

    // Particle library
    virtual CPSLibrary* ps_library()
    {
        return &PSLibrary;
    }

    // Lighting
    virtual IRender_Light* light_create();
    virtual IRender_Glow* glow_create();

    // Models
    virtual IRenderVisual* model_CreateParticles(LPCSTR name);
    virtual IRender_DetailModel* model_CreateDM(IReader* F);
    virtual IRenderVisual* model_Create(LPCSTR name, IReader* data = 0);
    virtual IRenderVisual* model_CreateChild(LPCSTR name, IReader* data);
    virtual IRenderVisual* model_Duplicate(IRenderVisual* V);
    virtual void model_Delete(IRenderVisual*& V, BOOL bDiscard);
    virtual void model_Delete_Deffered(IRenderVisual*& V);
    virtual void model_Delete(IRender_DetailModel*& F);
    virtual void model_Logging(BOOL bEnable)
    {
        Models->Logging(bEnable);
    }
    virtual void models_Prefetch();
    virtual void models_PrefetchOne(LPCSTR name, bool assert = true);
    virtual void models_Clear(BOOL b_complete);
    virtual bool models_Exists(LPCSTR name, bool no_prefetch = false);

    // antglobes: Sun Values
    virtual Fvector GetSunPosition()
    {
        static Fvector default_pos = {0, 0, 0};
        light* sun = (light*)L_DB->sun_adapted._get();
        if (!sun)
            return default_pos;
        return sun->position;
    };
    virtual Fcolor GetSunColor()
    {
        static Fcolor default_color = {0.0f, 0.0f, 0.0f, 0.0f};
        light* sun = (light*)L_DB->sun_adapted._get();
        if (!sun)
            return default_color;
        return sun->color;
    };
    virtual float GetSunIntensity()
    {
        static float default_intensity = 0.0f;
        light* sun = (light*)L_DB->sun_adapted._get();
        if (!sun)
            return default_intensity;
        return sun->color.intensity();
    };
    virtual bool IsSun()
    {
        static bool is_sun_visible = false;
        light* sun = (light*)L_DB->sun_adapted._get();
        if (!sun)
            return is_sun_visible;

        Fcolor sun_color = sun->color;
        float v = (sun_color.r + sun_color.g + sun_color.b) / 3.f;
        return v > 1.0f ? true : is_sun_visible;
    };

    //antglobes: Selective DDS Screenshot
    virtual void TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding = eDXE_A8R8G8B8);

    // Occlusion culling
    virtual BOOL occ_visible(vis_data& V);
    virtual BOOL occ_visible(Fbox& B);
    virtual BOOL occ_visible(sPoly& P);

    // Main
    virtual void Calculate();
    virtual void Render();
    virtual void RenderMenu();
    virtual void RenderUI3DDirect();
    virtual void Screenshot(ScreenshotMode mode = SM_NORMAL, LPCSTR name = 0);
    virtual void Screenshot(ScreenshotMode mode, CMemoryWriter& memory_writer);
    virtual void ScreenshotAsyncBegin();
    virtual void ScreenshotAsyncEnd(CMemoryWriter& memory_writer);
    virtual void _BCL OnFrame();

    // Render mode
    virtual void rmNear(CBackend& cmd_list);
    virtual void rmFar(CBackend& cmd_list);
    virtual void rmNormal(CBackend& cmd_list);
    void RenderToTarget(RRT target) override;
    // Constructor/destructor/loader
    CRender();
    virtual ~CRender();

    virtual size_t SectorsCount()
    {
        return Sectors.size();
    }

protected:
    virtual void ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer);

private:
    FS_FileSet m_file_set;
};

extern CRender RImplementation;
extern LPCSTR c_ldynamic_props;
