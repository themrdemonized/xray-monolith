#pragma once

#include "../xrRender/r__dsgraph_manager.h"
#include "../xrRender/r__sector.h"
#include "../xrRender/r__occlusion.h"

#include "../xrRender/PSLibrary.h"

#include "../xrRender/r2_types.h"
#include "r4_rendertarget.h"

#include "../xrRender/hom.h"
#include "r4_hom.h"
#include "../xrRender/detailmanager.h"
#include "../xrRender/modelpool.h"
#include "../xrRender/wallmarksengine.h"

#include "smap_allocator.h"
#include "../xrRender/light_db.h"
#include "../xrRender/LightTrack.h"
#include "../xrRender/r_sun_cascades.h"

#include "../../xrEngine/irenderable.h"
#include "../../xrEngine/fmesh.h"

class dxRender_Visual;

// definition
class CRender : public IRender_interface, public pureFrame
{
public:
    enum
    {
        MSAA_ATEST_NONE = 0x0,
        //	Hi bit - DX10.1 mode
        MSAA_ATEST_DX10_0_ATOC = 0x1,
        //	Lo bit - ATOC mode
        MSAA_ATEST_DX10_1_NATIVE = 0x2,
        MSAA_ATEST_DX10_1_ATOC = 0x3,
    };

public:
    struct _options
    {
        u32 ssfx_branches : 1;
        u32 ssfx_blood : 1;
        u32 ssfx_rain : 1;
        u32 ssfx_hud_raindrops : 1;
        u32 ssfx_ssr : 1;
        u32 ssfx_terrain : 1;
        u32 ssfx_volumetric : 1;
        u32 ssfx_water : 1;
        u32 ssfx_ice : 1;
        u32 ssfx_ao : 1;
        u32 ssfx_il : 1;
        u32 ssfx_core : 1;
        u32 ssfx_bloom : 1;
        u32 ssfx_sss : 1;
        u32 ssfx_fog : 1;
        u32 ssfx_motionblur : 1;
        u32 ssfx_taa : 1;
        u32 ssfx_motionvectors : 1;
        u32 ssfx_glass : 1;

        u32 bug : 1;

        u32 ssao_blur_on : 1;
        u32 ssao_opt_data : 1;
        u32 ssao_half_data : 1;
        u32 ssao_hbao : 1;
        u32 ssao_hdao : 1;
        u32 ssao_ultra : 1;
        u32 hbao_vectorized : 1;

        u32 volsize : 16;
        u32 smapsize : 16;
        u32 depth16 : 1;
        u32 mrt : 1;
        u32 mrtmixdepth : 1;
        u32 fp16_filter : 1;
        u32 fp16_blend : 1;
        u32 albedo_wo : 1; // work-around albedo on less capable HW
        u32 HW_smap : 1;
        u32 HW_smap_PCF : 1;
        u32 HW_smap_FETCH4 : 1;

        u32 HW_smap_FORMAT : 32;

        u32 nvstencil : 1;
        u32 nvdbt : 1;

        u32 nullrt : 1;
        u32 no_ram_textures : 1; // don't keep textures in RAM

        u32 distortion : 1;
        u32 distortion_enabled : 1;

        u32 sunfilter : 1;
        u32 sunstatic : 1;
        u32 sjitter : 1;
        u32 noshadows : 1;
        u32 Tshadows : 1; // transluent shadows
        u32 disasm : 1;
        u32 advancedpp : 1; //	advanced post process (DOF, SSAO, volumetrics, etc.)
        u32 volumetricfog : 1;

        u32 dx10_msaa : 1;           //	DX10.0 path
        u32 dx10_msaa_hybrid : 1;    //	DX10.0 main path with DX10.1 A-test msaa allowed
        u32 dx10_msaa_opt : 1;       //	DX10.1 path
        u32 dx10_sm4_1 : 1;          //	DX10.1 path
        u32 dx10_msaa_alphatest : 2; //	A-test mode
        u32 dx10_msaa_samples : 4;

        u32 dx10_minmax_sm : 2;
        u32 dx10_minmax_sm_screenarea_threshold;

        u32 dx11_enable_tessellation : 1;

        u32 forcegloss : 1;
        u32 forceskinw : 1;
        u32 mt_calculate : 1;
        u32 mt_render : 1;
        u32 support_rt_arrays : 1;

        // HDR10
        u32 dx11_hdr10 : 1;

        float forcegloss_v;
    } o;

    struct _stats
    {
        u32 l_total, l_visible;
        u32 l_shadowed, l_unshadowed;
        s32 s_used, s_merged, s_finalclip;
        u32 o_queries, o_culled;
        u32 ic_total, ic_culled;
        u32 ls_shadowed_in;
        u32 ls_shadowed_after_vis;
        u32 ls_shadowed_rendered;
        u32 ls_shadowed_pending_skipped;
        u32 ls_shadowed_invisible_skipped;
        u32 ls_shadowed_peak_in;
        u32 ls_shadowed_peak_after_vis;
        u32 ls_unshadowed_point_in;
        u32 ls_unshadowed_spot_in;
        u32 ls_unshadowed_point_rendered;
        u32 ls_unshadowed_spot_rendered;
        // Local lights own their queries independently of R_occlusion.
        u32 light_queries_issued;
        u32 light_queries_polled;
        u32 light_queries_visible;
        u32 light_queries_culled;
        u32 light_queries_not_ready;
        u32 light_queries_failed;
    } stats;

public:
    bool is_sun();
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
    AutoHOM auto_hom;
    R_occlusion HWOCC;

    // Global vertex-buffer container
    xr_vector<FSlideWindowItem> SWIs;
    xr_vector<ref_shader> Shaders;
    typedef svector<D3DVERTEXELEMENT9, MAXD3DDECLLENGTH + 1> VertexDeclarator;
    xr_vector<VertexDeclarator> nDC, xDC;
    xr_vector<ID3DVertexBuffer*> nVB, xVB;
    xr_vector<ID3DIndexBuffer*> nIB, xIB;
    ID3DIndexBuffer* leaf_shadow_ib = nullptr;
    xr_vector<dxRender_Visual*> Visuals;
    CPSLibrary PSLibrary;

    CDetailManager* Details;
    CModelPool* Models;
    CWallmarksEngine* Wallmarks;

    CRenderTarget* Target; // Render-target

    CLight_DB Lights;
    SMAP_Allocator LP_smap_pool;
    light_Package LP_normal;
    light_Package LP_pending;

    bool m_bMakeAsyncSS;
    bool m_bFirstFrameAfterReset; // Determines weather the frame is the first after resetting device.
    xr_array<sun::cascade, light::DirectionalDataCount> m_sun_cascades;
    CDSGraphManagerPool::GraphContextID m_sun_contexts[light::DirectionalDataCount] =
        {
            CDSGraphManagerPool::ContextInvalid,
            CDSGraphManagerPool::ContextInvalid,
            CDSGraphManagerPool::ContextInvalid,
    };
    bool m_sun_pending = false;
    bool m_rain_pending = false;
    CDSGraphManagerPool::GraphContextID m_rain_context = CDSGraphManagerPool::ContextInvalid;

    u32 m_sun_frame[3]{};
    Fmatrix m_sun_savematrix[3];

    LPCSTR MapTextures[4]; // Buffer for 4 height textures
    bool UpdateSSFXTerrain_Textures;

    CFrustum rainwet_cull_frustum;
    Fvector3 rainwet_cull_COP;
    Fmatrix rainwet_cull_xform;

    CDSGraphManager GMUI3D = CDSGraphManager(0, 0, {true, true, false, true, false, false, false}, PHASE_NORMAL);
    virtual IDSGraphManager* GetUI3DGraph() override
    {
        return &GMUI3D;
    }

    CDSGraphManagerPool DSGraphPool{
        u32(CDSGraphManager::VQ_HOM + CDSGraphManager::VQ_SSA + CDSGraphManager::VQ_FADE),
        u32(STYPE_RENDERABLE + STYPE_PARTICLE + STYPE_LIGHTSOURCE),
        {true, true, true, true, false, false, false},
        PHASE_NORMAL};
    CDSGraphManager& GMBase = DSGraphPool.get_immediate_context();

    static constexpr u32 MinStaticPackets = 256;

    struct StaticRange
    {
        u32 start = 0, count = 0;
        bool early = false;
    };

    struct StaticPlan
    {
        StaticRange ranges[RenderContext::SceneStaticCount];
        u32 workers = 0;
    } scene_plan;

    // Values used by opaque shaders before Device publishes the final frame matrices.
    struct StaticFrame
    {
        Fvector4 eye, direction, top, screen, screen_params, near_far, jitter;
        Fvector4 fog_plane, fog_params, fog_color, rain, wind, wind_anim;
        Fvector4 sun_color, sun_world, sun_eye, ambient, hemi, hmodel;
        Fvector4 decompress, parallax, pom, terrain_pom, terrain_offset, flora;
        Fvector4 upscaling;
        const Fvector4* renderer_value(const R_constant_setup* setup) const;
        void capture(const CRenderDevice::CameraFrame& camera);
    };

    struct EarlyVisibility
    {
        // Written on the render thread before dispatch. The camera stays fixed until all workers finish.
        u32 frame = u32(-1);
        bool active = false;
        bool grass = false;
        bool sorted = false;
        bool record = false;
        int workers, adaptive;
        float detail_range;
        StaticFrame constants;
        const CRenderDevice::CameraFrame* camera = nullptr;
        Fvector4 prev_wind;
        xr_vector<StaticRange> safe_runs; // Scratch owned by the early static worker.
        xr_concurrency_event prepared;
        float lod, tree_lod_scale;
        CSector* sector = nullptr;
        xr_task_group statics, details;
        xr_concurrency_event traversed;
    } early;

    struct EarlySun
    {
        bool active = false;
        u32 update_mask;
        CSector* sector;
        Fvector position, direction;
        xr_array<sun::cascade, light::DirectionalDataCount> cascades;
        xr_concurrency_event ready[light::DirectionalDataCount];
    } early_sun;

    void start_early_sun();
    bool early_sun_matches() const;
    void discard_early_sun();
    void StartEarlyVisibility() override;
    void CancelEarlyVisibility() override;
    bool early_view_matches() const;
    void update_visibility_thresholds();
    void record_early_static();
    void discard_early_static();

    struct GrassBenders
    {
        int count = 0;
        Fvector4 setup;
        Fvector4 pos[16], dir[16], prev_pos[16], prev_dir[16];
        void capture();
    } benders;
    void CaptureGrassBenders() override
    {
        benders.capture();
    }

    xr_task_group main_calculate_task;
    // Each shadow worker can record its pass immediately after calculation.
    xr_task_group sun_calculate_task;
    xr_task_group rain_calculate_task;
    // Main-view details use packed instances and need no scene graph.
    CBackend detail_cmd_list;
    xr_task_group detail_render_task;
    CBackend scene_static_cmd_lists[RenderContext::SceneStaticCount];
    CBackend scene_dynamic_cmd_list;
    xr_task_group scene_static_tasks[RenderContext::SceneStaticCount];
    xr_task_group light_render_tasks[CDSGraphManagerPool::WorkerContextCount - 1];
    enum class SunRecording : u8
    {
        Pending,
        Async,
        Serial
    };
    SunRecording m_sun_recording = SunRecording::Pending;
    xr_concurrency_event m_detail_frame_ready;
    xr_atomic_bool m_cancel_sun_details{false};

    xr_set<light*> v_all_lights;
    xr_list<light*> v_all_lights_dque;

private:
    // Loading / Unloading
    void clear_level_graphs();
    struct LevelGeometry;
    void LoadBuffers(CStreamReader* fs, BOOL _alternative, LevelGeometry* geometry = nullptr);
    void LoadVisuals(IReader* fs, const LevelGeometry& geometry);
    void LoadLights(IReader* fs);
    void LoadPortals(IReader* fs);
    void LoadSectors(IReader* fs);
    void LoadSWIs(CStreamReader* fs);
    void Load3DFluid();

public:
    IRender_Sector* rimp_detectSector(Fvector& P, Fvector& D);
    void render_forward();
    void render_Reticle();
    void render_smap_direct(Fmatrix& mCombined);
    void render_indirect(CBackend& cmd_list, light* L);
    void render_lights(CBackend& cmd_list, light_Package& LP);
    void calculate_main();
    void wait_main_calculation();
    void wait_sun_calculation();
    void wait_rain_calculation();
    void wait_calculation_tasks();
    void discard_calculations();
    void calculate_rain();
    void render_rain();
    void sync_rain();
    void flush_rain();

    void calculate_sun_cascade(u32 cascade_ind, sun::cascade_frame& frame);
    void calculate_sun_cascades();
    void begin_smap_pass(u32 cascade_ind, bool translucent_shadows);
    void render_sun_cascade(u32 cascade_ind);
    void accumulate_cascade(u32 cascade_ind);
    void init_cacades();
    void render_sun_cascades();
    void sync_sun_cascades();
    void flush_sun_cascades();

public:
    ShaderElement* rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq, u32 phase);
    ShaderElement* rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq, u32 phase);
    D3DVERTEXELEMENT9* getVB_Format(int id, BOOL _alt = FALSE);
    ID3DVertexBuffer* getVB(int id, BOOL _alt = FALSE);
    ID3DIndexBuffer* getIB(int id, BOOL _alt = FALSE);
    FSlideWindowItem* getSWI(int id);
    IRender_Portal* getPortal(int id);
    IRender_Sector* getSectorActive();
    IRenderVisual* model_CreatePE(LPCSTR name);
    IRender_Sector* detectSector(const Fvector& P, Fvector& D);
    IRender_Sector* detectLastSector(const Fvector& P);
    void detectSectors_sphere(CSector* sector, FixedSet<IRender_Sector*>& m_sectors, const Fvector& b_center, const Fvector& b_dim);
    void detectSectors_frustum(CSector* sector, FixedSet<IRender_Sector*>& m_sectors, CFrustum* _frustum);
    int translateSector(IRender_Sector* pSector);

    // HW-occlusion culling
    IC u32 occq_begin(u32& ID)
    {
        return HWOCC.occq_begin(ID);
    }
    IC void occq_end(u32& ID)
    {
        HWOCC.occq_end(ID);
    }
    IC R_occlusion::occq_result occq_get(u32& ID)
    {
        return HWOCC.occq_get(ID);
    }

    ICF void apply_object(CBackend& cmd_list, IRenderable* O, u32 phase = PHASE_NORMAL)
    {
        cmd_list.bus_object.apply(O);
        cmd_list.o_hotness_own = false;
        if (phase == PHASE_SMAP)
        {
            // Cascades can draw the same attachment concurrently. Even the lighting
            // getters can update its shared ROS, so use neutral inputs for apply_lmaterial.
            cmd_list.o_hemi = 0.f;
            cmd_list.o_sun = 0.f;
            for (float& face : cmd_list.o_hemi_cube)
                face = 0.f;
            if (!O || (!cmd_list.hemi.c_hotness && !cmd_list.hemi.c_glowing))
                return;
        }
        else
        {
            if (!O)
                return;
            auto* LT = static_cast<CROS_impl*>(O->renderable_ROS());
            if (!LT)
                return;
            LT->update_smooth(O);
            cmd_list.o_hemi = 0.75f * LT->get_hemi();
            cmd_list.o_sun = 0.75f * LT->get_sun();
            CopyMemory(cmd_list.o_hemi_cube, LT->get_hemi_cube(), sizeof(cmd_list.o_hemi_cube));
        }
        //--DSR-- HeatVision_start
        float hotness = O->GetHotness();
        cmd_list.o_hotness_own = ShaderBus::object_hotness(O->renderable.bus_values, hotness);
        cmd_list.hemi.set_hotness(hotness, O->GetTransparency(), 0.f, 0.f); //--DSR-- HeatVision
        cmd_list.hemi.set_glowing(                                          //--DSR-- SilencerOverheat
            sil_glow_color.x,
            sil_glow_color.y,
            sil_glow_color.z, O->GetGlowing());
        //--DSR-- HeatVision_end
    }

public:
    // feature level
    virtual GenerationLevel get_generation()
    {
        return IRender_interface::GENERATION_R2;
    }

    virtual bool is_sun_static()
    {
        return o.sunstatic;
    }
    virtual DWORD get_dx_level()
    {
        return HW.FeatureLevel >= D3D_FEATURE_LEVEL_10_1 ? 0x000A0001 : 0x000A0000;
    }

    // Loading / Unloading
    virtual void create();
    virtual void destroy();
    virtual void reset_begin();
    virtual void reset_end();

    virtual void level_Load(IReader*);
    virtual void level_Unload();

    ID3DBaseTexture* texture_load(LPCSTR fname, u32& msize, bool bStaging = false);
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
        return "r3\\";
    }
    virtual ref_shader getShader(int id);
    virtual IRender_Sector* getSector(int id);
    virtual IRenderVisual* getVisual(int id);
    virtual IRender_Sector* detectSector(const Fvector& P);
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

    // anglobes: Sun Values
    virtual Fvector GetSunPosition()
    {
        static Fvector default_pos = {0, 0, 0};
        light* sun = (light*)Lights.sun_adapted._get();
        if (!sun)
            return default_pos;
        return sun->position;
    };
    virtual Fcolor GetSunColor()
    {
        static Fcolor default_color = {0.0f, 0.0f, 0.0f, 0.0f};
        light* sun = (light*)Lights.sun_adapted._get();
        if (!sun)
            return default_color;
        return sun->color;
    };
    virtual float GetSunIntensity()
    {
        static float default_intensity = 0.0f;
        light* sun = (light*)Lights.sun_adapted._get();
        if (!sun)
            return default_intensity;
        return sun->color.intensity();
    };
    virtual bool IsSun()
    {
        return is_sun();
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
    bool GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution) override;
    bool BeginUI3DIconAtlas() override;
    void BeginUI3DIconAtlasItem() override;
    void EndUI3DIconAtlas() override;
    virtual void Screenshot(ScreenshotMode mode = SM_NORMAL, LPCSTR name = 0);
    virtual void Screenshot(ScreenshotMode mode, CMemoryWriter& memory_writer);
    virtual void ScreenshotAsyncBegin();
    virtual void ScreenshotAsyncEnd(CMemoryWriter& memory_writer);
    virtual void _BCL OnFrame();

    // Particles
    virtual void ExportParticles();
    virtual void ImportParticles();

    // Render mode
    virtual void rmNear(CBackend& cmd_list);
    virtual void rmFar(CBackend& cmd_list);
    virtual void rmNormal(CBackend& cmd_list);
    void RenderToTarget(RRT target) override;
    u32 ScopeBegin(LPCWSTR name) override;
    void ScopeEnd(u32 scope) override;
    // Constructor/destructor/loader
    CRender();
    virtual ~CRender();

    void addShaderOption(const char* name, const char* value);
    void clearAllShaderOptions()
    {
        m_ShaderOptions.clear();
    }

    virtual size_t SectorsCount()
    {
        return Sectors.size();
    }

private:
    xr_vector<D3D_SHADER_MACRO> m_ShaderOptions;

protected:
    virtual void ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer);

private:
    FS_FileSet m_file_set;
};

extern CRender RImplementation;
