#include "stdafx.h"
#include "r2.h"
#include "../xrRender/fbasicvisual.h"
#include "../../xrEngine/xr_object.h"
#include "../../xrEngine/CustomHUD.h"
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"
#include "../xrRender/SkeletonCustom.h"
#include "../xrRender/LightTrack.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../xrRender/dxUIShader.h"
#include "../../xrCore/ShaderSourceCRC.h"
//#include "../../xrServerEntities/smart_cast.h"

CRender RImplementation;
LPCSTR c_lmaterial = "L_material";
LPCSTR c_sbase = "s_base";

//////////////////////////////////////////////////////////////////////////
class CGlow : public IRender_Glow
{
public:
    bool bActive;

public:
    CGlow() : bActive(false)
    {
    }

    virtual void set_active(bool b)
    {
        bActive = b;
    }
    virtual bool get_active()
    {
        return bActive;
    }

    virtual void set_position(const Fvector& P, const float eps = EPS_L)
    {
    }

    virtual void set_direction(const Fvector& D)
    {
    }

    virtual void set_radius(float R)
    {
    }

    virtual void set_texture(LPCSTR name)
    {
    }

    virtual void set_color(const Fcolor& C)
    {
    }

    virtual void set_color(float r, float g, float b)
    {
    }
};

bool CRender::is_sun()
{
    if (o.sunstatic)
        return FALSE;
    Fcolor sun_color = ((light*)Lights.sun_adapted._get())->color;
    return (ps_r2_ls_flags.test(R2FLAG_SUN) && (u_diffuse2s(sun_color.r, sun_color.g, sun_color.b) > EPS));
}

float r_dtex_range = 50.f;
//////////////////////////////////////////////////////////////////////////
ShaderElement* CRender::rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq, u32 phase)
{
    int id = SE_R2_SHADOW;
    if (CRender::PHASE_NORMAL == phase)
    {
        id = ((_sqrt(cdist_sq) - pVisual->vis.sphere.R) < r_dtex_range) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
    }
    return pVisual->shader->E[id]._get();
}

//////////////////////////////////////////////////////////////////////////
ShaderElement* CRender::rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq, u32 phase)
{
    int id = SE_R2_SHADOW;
    if (CRender::PHASE_NORMAL == phase)
    {
        id = ((_sqrt(cdist_sq) - pVisual->vis.sphere.R) < r_dtex_range) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
    }
    return pVisual->shader->E[id]._get();
}

static class cl_parallax : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float h = ps_r2_df_parallax_h;
        cmd_list.set_c(C, h, -h / 2.f, 1.f / r_dtex_range, 1.f / r_dtex_range);
    }
} binder_parallax;

static class cl_pos_decompress_params : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float VertTan = -1.0f * tanf(deg2rad(Device.fFOV / 2.0f));
        float HorzTan = -VertTan / Device.fASPECT;

        cmd_list.set_c(C, HorzTan, VertTan, (2.0f * HorzTan) / (float)Device.dwWidth,
                       (2.0f * VertTan) / (float)Device.dwHeight);
    }
} binder_pos_decompress_params;

static class cl_water_intensity : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        float fValue = E.m_fWaterIntensity;
        cmd_list.set_c(C, fValue, fValue, fValue, 0);
    }
} binder_water_intensity;

#ifdef TREE_WIND_EFFECT
static class cl_tree_amplitude_intensity : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        float fValue = E.m_fTreeAmplitudeIntensity;
        cmd_list.set_c(C, fValue, fValue, fValue, 0);
    }
} binder_tree_amplitude_intensity;
#endif

static class cl_sun_shafts_intensity : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        float fValue = E.m_fSunShaftsIntensity;
        cmd_list.set_c(C, fValue, fValue, fValue, 0);
    }
} binder_sun_shafts_intensity;

static class cl_meatchunks_stuff : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        float fValue1 = E.m_fHemiVibrance;
        float fValue2 = E.m_fHemiContrast;
        float fValue3 = E.m_fWetSurfaces;

        cmd_list.set_c(C, fValue1, fValue2, fValue3, 0);
    }
} binder_meatchunks_stuff;

extern ENGINE_API BOOL r2_sun_static;
extern ENGINE_API BOOL r2_advanced_pp; //	advanced post process and effects
//////////////////////////////////////////////////////////////////////////
// Just two static storage
void CRender::create()
{
    Device.seqFrame.Add(this, REG_PRIORITY_HIGH + 0x12345678);

    Engine.External.SetSkinningMode();

    // hardware
    o.smapsize = 2048;
    o.support_rt_arrays = false;
    o.mrt = (HW.Caps.raster.dwMRT_count >= 3);
    o.mrtmixdepth = (HW.Caps.raster.b_MRT_mixdepth);

    // Check for NULL render target support
    D3DFORMAT nullrt = (D3DFORMAT)MAKEFOURCC('N', 'U', 'L', 'L');
    o.nullrt = HW.support(nullrt, D3DRTYPE_SURFACE, D3DUSAGE_RENDERTARGET);
    /*
    if (o.nullrt)		{
    Msg				("* NULLRT supported and used");
    };
    */
    if (o.nullrt)
    {
        Msg("* NULLRT supported");

        //.	    _tzset			();
        //.		??? _strdate	( date, 128 );	???
        //.		??? if (date < 22-march-07)
        if (0)
        {
            u32 device_id = HW.Caps.id_device;
            bool disable_nullrt = false;
            switch (device_id)
            {
            case 0x190:
            case 0x191:
            case 0x192:
            case 0x193:
            case 0x194:
            case 0x197:
            case 0x19D:
            case 0x19E: {
                disable_nullrt = true; //G80
                break;
            }
            case 0x400:
            case 0x401:
            case 0x402:
            case 0x403:
            case 0x404:
            case 0x405:
            case 0x40E:
            case 0x40F: {
                disable_nullrt = true; //G84
                break;
            }
            case 0x420:
            case 0x421:
            case 0x422:
            case 0x423:
            case 0x424:
            case 0x42D:
            case 0x42E:
            case 0x42F: {
                disable_nullrt = true; // G86
                break;
            }
            }
            if (disable_nullrt)
                o.nullrt = false;
        };
        if (o.nullrt)
            Msg("* ...and used");
    };

    // SMAP / DST
    o.HW_smap_FETCH4 = FALSE;
    o.HW_smap = HW.support(D3DFMT_D24X8, D3DRTYPE_TEXTURE, D3DUSAGE_DEPTHSTENCIL);
    o.HW_smap_PCF = o.HW_smap;
    if (o.HW_smap)
    {
        o.HW_smap_FORMAT = D3DFMT_D24X8;
        Msg("* HWDST/PCF supported and used");
    }

    o.fp16_filter = HW.support(D3DFMT_A16B16G16R16F, D3DRTYPE_TEXTURE, D3DUSAGE_QUERY_FILTER);
    o.fp16_blend = HW.support(D3DFMT_A16B16G16R16F, D3DRTYPE_TEXTURE, D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING);

    // search for ATI formats
    if (!o.HW_smap && !Core.ParamsData.test(ECoreParams::nodf24))
    {
        o.HW_smap = HW.support((D3DFORMAT)(MAKEFOURCC('D', 'F', '2', '4')), D3DRTYPE_TEXTURE, D3DUSAGE_DEPTHSTENCIL);
        if (o.HW_smap)
        {
            o.HW_smap_FORMAT = MAKEFOURCC('D', 'F', '2', '4');
            o.HW_smap_PCF = FALSE;
            o.HW_smap_FETCH4 = TRUE;
        }
        Msg("* DF24/F4 supported and used [%X]", o.HW_smap_FORMAT);
    }

    // emulate ATI-R4xx series
    if (Core.ParamsData.test(ECoreParams::r4xx))
    {
        o.mrtmixdepth = FALSE;
        o.HW_smap = FALSE;
        o.HW_smap_PCF = FALSE;
        o.fp16_filter = FALSE;
        o.fp16_blend = FALSE;
    }

    VERIFY2(o.mrt && (HW.Caps.raster.dwInstructions >= 256), "Hardware doesn't meet minimum feature-level");
    if (o.mrtmixdepth)
        o.albedo_wo = FALSE;
    else if (o.fp16_blend)
        o.albedo_wo = FALSE;
    else
        o.albedo_wo = TRUE;

    // nvstencil on NV40 and up
    // nvstencil should be enabled only for GF 6xxx and GF 7xxx
    // if hardware support early stencil (>= GF 8xxx) stencil reset trick only
    // slows down.
    o.nvstencil = FALSE;
    if ((HW.Caps.id_vendor == 0x10DE) && (HW.Caps.id_device >= 0x40))
    {
        //o.nvstencil = HW.support	((D3DFORMAT)MAKEFOURCC('R','A','W','Z'), D3DRTYPE_SURFACE, 0);
        //o.nvstencil = TRUE;
        o.nvstencil = (S_OK == HW.pD3D->CheckDeviceFormat(
                                   D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, 0, D3DRTYPE_TEXTURE,
                                   (D3DFORMAT MAKEFOURCC('R', 'A', 'W', 'Z'))));
    }

    if (Core.ParamsData.test(ECoreParams::nonvs))
        o.nvstencil = FALSE;

    // nv-dbt
    o.nvdbt = HW.support((D3DFORMAT)MAKEFOURCC('N', 'V', 'D', 'B'), D3DRTYPE_SURFACE, 0);
    if (o.nvdbt)
        Msg("* NV-DBT supported and used");

    o.no_ram_textures = Core.ParamsData.test(ECoreParams::noramtex) ? TRUE : ps_r__common_flags.test(RFLAG_NO_RAM_TEXTURES);
    if (o.no_ram_textures)
        Msg("* Managed textures disabled");
    else
        Msg("* Managed textures enabled");

    // options (smap-pool-size)
    if (Core.ParamsData.test(ECoreParams::smap1536))
        o.smapsize = 1536;
    if (Core.ParamsData.test(ECoreParams::smap2048))
        o.smapsize = 2048;
    if (Core.ParamsData.test(ECoreParams::smap2560))
        o.smapsize = 2560;
    if (Core.ParamsData.test(ECoreParams::smap3072))
        o.smapsize = 3072;
    if (Core.ParamsData.test(ECoreParams::smap4096))
        o.smapsize = 4096;

    // gloss
    char* g = strstr(Core.Params, "-gloss ");
    o.forcegloss = Core.ParamsData.test(ECoreParams::gloss);
    if (g)
    {
        o.forcegloss_v = float(atoi(g + xr_strlen("-gloss "))) / 255.f;
    }

    // options
    o.bug = Core.ParamsData.test(ECoreParams::bug);
    o.sunfilter = Core.ParamsData.test(ECoreParams::sunfilter);
    o.sunstatic = r2_sun_static;
    o.advancedpp = r2_advanced_pp;
    o.sjitter = Core.ParamsData.test(ECoreParams::sjitter);
    o.depth16 = Core.ParamsData.test(ECoreParams::depth16);
    o.noshadows = Core.ParamsData.test(ECoreParams::noshadows);
    o.Tshadows = Core.ParamsData.test(ECoreParams::tsh);
    o.distortion_enabled = !Core.ParamsData.test(ECoreParams::nodistort);
    o.distortion = o.distortion_enabled;
    o.disasm = Core.ParamsData.test(ECoreParams::disasm);
    o.forceskinw = Core.ParamsData.test(ECoreParams::skinw);

    o.ssao_blur_on = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR) && ps_r_ssao != 0;
    o.ssao_opt_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA) && (ps_r_ssao != 0);
    o.ssao_half_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HALF_DATA) && o.ssao_opt_data && (ps_r_ssao != 0);
    o.ssao_hbao = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO) && (ps_r_ssao != 0);

    if ((HW.Caps.id_vendor == 0x1002) && (HW.Caps.id_device <= 0x72FF))
    {
        o.ssao_opt_data = false;
        o.ssao_hbao = false;
    }

    // constants
    CResourceManager* RM = dxRenderDeviceRender::Instance().Resources;
    RM->RegisterConstantSetup("parallax", &binder_parallax);
    RM->RegisterConstantSetup("water_intensity", &binder_water_intensity);
    RM->RegisterConstantSetup("sun_shafts_intensity", &binder_sun_shafts_intensity);
    RM->RegisterConstantSetup("pos_decompression_params", &binder_pos_decompress_params);
    RM->RegisterConstantSetup("hmodel_stuff", &binder_meatchunks_stuff);

    m_bMakeAsyncSS = false;

    Target = xr_new<CRenderTarget>(); // Main target

    Models = xr_new<CModelPool>();
    PSLibrary.OnCreate();
    HWOCC.occq_create(occq_size);

    //rmNormal					();

    DSGraphPool.initialize();
    DSGraphPool.on_device_create(false);
    DSGraphPool.setup_states(false);

    Device.ModelDefferClear = xr_make_delegate(Models, &CModelPool::DeleteQueuedDeffer);
}

void CRender::destroy()
{
    m_bMakeAsyncSS = false;
    discard_calculations();
    GMUI3D.clear();
    DSGraphPool.on_device_destroy();
    DSGraphPool.destroy();

    HWOCC.occq_destroy();
    xr_delete(Models);
    xr_delete(Target);
    PSLibrary.OnDestroy();
    Device.seqFrame.Remove(this);
    Device.ModelDefferClear = nullptr;
}

void CRender::reset_begin()
{
    discard_calculations();
    GMUI3D.clear();
    dxRenderDeviceRender::Instance().Resources->reset_begin();

    //AVO: let's reload details while changed details options on vid_restart
    if (b_loaded && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) || (ps_r__Detail_height != ps_current_detail_height)))
    {
        Details->Unload();
        xr_delete(Details);
    }
    //-AVO

    xr_delete(Target);
    HWOCC.occq_destroy();

    // Per-light queries are separate from HWOCC and also block a DX9 device reset.
    for (light* L : v_all_lights)
    {
        dx9_release_reset_resource(L->vis.Q, "light occlusion query");
        L->vis.pending = false;
    }
}

void CRender::reset_end()
{
    HWOCC.occq_create(occq_size);

    for (light* L : v_all_lights)
    {
        CHK_DX(HW.pDevice->CreateQuery(D3DQUERYTYPE_OCCLUSION, &L->vis.Q));
        L->vis.frame2test = 0;
        L->vis.visible = true;
        L->vis.pending = false;
    }

    Target = xr_new<CRenderTarget>();

    //AVO: let's reload details while changed details options on vid_restart
    if (b_loaded && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) || (ps_r__Detail_height != ps_current_detail_height)))
    {
        Details = xr_new<CDetailManager>();
        Details->Load();
    }
    //-AVO

    // Set this flag true to skip the first render frame,
    // that some data is not ready in the first frame (for example device camera position)
    m_bFirstFrameAfterReset = true;
}

void CRender::OnFrame()
{
    Models->DeleteQueue();

    if (details_reload_pending)
    {
        details_reload_pending = false;
        if (b_loaded)
            details_reload(Details);
    }

    {
        //Lights Delete queue
        for (light* L : v_all_lights_dque)
            xr_delete(L);

        v_all_lights_dque.clear();
    }
}

// Implementation
IRender_ObjectSpecific* CRender::ros_create(IRenderable* parent)
{
    return xr_new<CROS_impl>();
}
void CRender::ros_destroy(IRender_ObjectSpecific*& p)
{
    xr_delete(p);
}
IRenderVisual* CRender::model_Create(LPCSTR name, IReader* data)
{
    return Models->Create(name, data);
}
IRenderVisual* CRender::model_CreateChild(LPCSTR name, IReader* data)
{
    return Models->CreateChild(name, data);
}
IRenderVisual* CRender::model_Duplicate(IRenderVisual* V)
{
    return Models->Instance_Duplicate((dxRender_Visual*)V);
}

void CRender::model_Delete(IRenderVisual*& V, BOOL bDiscard)
{
    dxRender_Visual* pVisual = (dxRender_Visual*)V;
    if (Models)
        Models->Delete(pVisual, bDiscard);
    V = 0;
}

void CRender::model_Delete_Deffered(IRenderVisual*& V)
{
    dxRender_Visual* pVisual = (dxRender_Visual*)V;
    Models->DeleteDeffered(pVisual);
    V = 0;
}

IRender_DetailModel* CRender::model_CreateDM(IReader* F)
{
    CDetail* D = xr_new<CDetail>();
    D->Load(F);
    return D;
}

void CRender::model_Delete(IRender_DetailModel*& F)
{
    if (F)
    {
        CDetail* D = (CDetail*)F;
        D->Unload();
        xr_delete(D);
        F = NULL;
    }
}

IRenderVisual* CRender::model_CreatePE(LPCSTR name)
{
    PS::CPEDef* SE = PSLibrary.FindPED(name);
    R_ASSERT3(SE, "Particle effect doesn't exist", name);
    return Models->CreatePE(SE);
}

IRenderVisual* CRender::model_CreateParticles(LPCSTR name)
{
    PS::CPEDef* SE = PSLibrary.FindPED(name);
    if (SE)
        return Models->CreatePE(SE);
    else
    {
        PS::CPGDef* SG = PSLibrary.FindPGD(name);
        R_ASSERT3(SG, "Particle effect or group doesn't exist", name);
        return Models->CreatePG(SG);
    }
}

void CRender::models_Prefetch()
{
    Models->Prefetch();
}
void CRender::models_PrefetchOne(LPCSTR name, bool assert)
{
    Models->Prefetch_One(name, assert);
}
void CRender::models_Clear(BOOL b_complete)
{
    // A partial clear in remove_objects() drains the pool but keeps zero-ref bases.
    // Leave the instances for level_Unload() if it will perform a full clear.
    if (!b_complete && b_loaded && g_pGameLevel && !g_pGameLevel->bReady &&
        (psDeviceFlags2.test(rsClearModels) || psDeviceFlags2.test(rsClearAllResources)))
        return;

    Models->ClearPool(b_complete);
}
bool CRender::models_Exists(LPCSTR name, bool no_prefetch)
{
    return Models->Exists(name, no_prefetch);
}

ref_shader CRender::getShader(int id)
{
    VERIFY(id < int(Shaders.size()));
    return Shaders[id];
}

IRender_Portal* CRender::getPortal(int id)
{
    VERIFY(id < int(Portals.size()));
    return Portals[id];
}

IRender_Sector* CRender::getSector(int id)
{
    VERIFY(id < int(Sectors.size()));
    return Sectors[id];
}

IRender_Sector* CRender::getSectorActive()
{
    return pLastSector;
}

IRenderVisual* CRender::getVisual(int id)
{
    VERIFY(id < int(Visuals.size()));
    return Visuals[id];
}

D3DVERTEXELEMENT9* CRender::getVB_Format(int id, BOOL _alt)
{
    if (_alt)
    {
        VERIFY(id < int(xDC.size()));
        return xDC[id].begin();
    }
    else
    {
        VERIFY(id < int(nDC.size()));
        return nDC[id].begin();
    }
}

IDirect3DVertexBuffer9* CRender::getVB(int id, BOOL _alt)
{
    if (_alt)
    {
        VERIFY(id < int(xVB.size()));
        return xVB[id];
    }
    else
    {
        VERIFY(id < int(nVB.size()));
        return nVB[id];
    }
}

IDirect3DIndexBuffer9* CRender::getIB(int id, BOOL _alt)
{
    if (_alt)
    {
        VERIFY(id < int(xIB.size()));
        return xIB[id];
    }
    else
    {
        VERIFY(id < int(nIB.size()));
        return nIB[id];
    }
}

FSlideWindowItem* CRender::getSWI(int id)
{
    VERIFY(id < int(SWIs.size()));
    return &SWIs[id];
}

IRender_Target* CRender::getTarget()
{
    return Target;
}
CBackend& CRender::get_imm_command_list()
{
    return GMBase.cmd_list;
}

IRender_Light* CRender::light_create()
{
    return Lights.Create();
}
IRender_Glow* CRender::glow_create()
{
    return xr_new<CGlow>();
}

void CRender::flush()
{
    RImplementation.GMBase.r_dsgraph_render_graph(0);
}

BOOL CRender::occ_visible(vis_data& P)
{
    return HOM.visible(P);
}
BOOL CRender::occ_visible(sPoly& P)
{
    return HOM.visible(P);
}
BOOL CRender::occ_visible(Fbox& P)
{
    return HOM.visible(P);
}

// demonized: add user defined rotation to wallmark
void CRender::add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* verts, float ttl, bool ignore_opt, bool random_rotation)
{
    add_StaticWallmark(S, P, s, T, verts, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
}

void CRender::add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* verts, float ttl, bool ignore_opt, float rotation)
{
    if (T->suppress_wm)
        return;
    VERIFY2(_valid(P) && _valid(s) && T && verts && (s > EPS_L), "Invalid static wallmark params");
    Wallmarks->AddStaticWallmark(T, verts, P, &*S, s, ttl, ignore_opt, rotation);
}

void CRender::add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl, bool ignore_opt, bool random_rotation)
{
    add_StaticWallmark(pArray, P, s, T, V, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
}

void CRender::add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl, bool ignore_opt, float rotation)
{
    dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
    ref_shader* pShader = pWMA->dxGenerateWallmark();
    if (pShader)
        add_StaticWallmark(*pShader, P, s, T, V, ttl, ignore_opt, rotation);
}

void CRender::add_StaticWallmark(const wm_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V)
{
    dxUIShader* pShader = (dxUIShader*)&*S;
    add_StaticWallmark(pShader->hShader, P, s, T, V, 0.0f, false, true);
}

void CRender::clear_static_wallmarks()
{
    Wallmarks->clear();
}

void CRender::add_SkeletonWallmark(intrusive_ptr<CSkeletonWallmark> wm)
{
    Wallmarks->AddSkeletonWallmark(std::move(wm));
}

void CRender::add_SkeletonWallmark(const Fmatrix* xf, CKinematics* obj, ref_shader& sh, const Fvector& start,
                                   const Fvector& dir, float size, float ttl, bool ignore_opt)
{
    Wallmarks->AddSkeletonWallmark(xf, obj, sh, start, dir, size, ttl, ignore_opt);
}

void CRender::add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray, const Fvector& start,
                                   const Fvector& dir, float size, float ttl, bool ignore_opt)
{
    dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
    ref_shader* pShader = pWMA->dxGenerateWallmark();
    if (pShader)
        add_SkeletonWallmark(xf, (CKinematics*)obj, *pShader, start, dir, size, ttl, ignore_opt);
}

void CRender::remove_SkeletonWallmarksFromObject(const Fmatrix* xf)
{
    Wallmarks->RemoveSkeletonWallmarksFromObject(xf);
}

void CRender::update_Wallmarks()
{
    Wallmarks->UpdateWallmarks();
}

void CRender::add_Occluder(Fbox2& bb_screenspace)
{
    HOM.occlude(bb_screenspace);
}

void CRender::rmNear(CBackend& cmd_list)
{
    IRender_Target* T = getTarget();
    D3D_VIEWPORT VP = {0, 0, T->get_width(cmd_list), T->get_height(cmd_list), 0, 0.02f};
    cmd_list.SetViewport(VP);
}

void CRender::rmFar(CBackend& cmd_list)
{
    IRender_Target* T = getTarget();
    D3D_VIEWPORT VP = {0, 0, T->get_width(cmd_list), T->get_height(cmd_list), 0.99999f, 1.f};
    cmd_list.SetViewport(VP);
}

void CRender::rmNormal(CBackend& cmd_list)
{
    IRender_Target* T = getTarget();
    D3D_VIEWPORT VP = {0, 0, T->get_width(cmd_list), T->get_height(cmd_list), 0, 1.f};
    cmd_list.SetViewport(VP);
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CRender::CRender()
    : m_bFirstFrameAfterReset(false)
{
    init_cacades();
}

CRender::~CRender()
{
    for (auto& it : SWIs)
    {
        xr_free(it.sw);
        it.sw = nullptr;
        it.count = 0;
    }
    SWIs.clear();
}

#include "../../xrEngine/GameFont.h"

void CRender::Statistics(CGameFont* _F)
{
    CGameFont& F = *_F;
    F.OutNext(" **** LT:%2d,LV:%2d **** ", stats.l_total, stats.l_visible);
    stats.l_visible = 0;
    F.OutNext("    S(%2d)   | (%2d)NS   ", stats.l_shadowed, stats.l_unshadowed);
    F.OutNext("LP sh(in:%u,vis:%u,r:%u) pk(%u/%u)", stats.ls_shadowed_in, stats.ls_shadowed_after_vis,
              stats.ls_shadowed_rendered, stats.ls_shadowed_peak_in, stats.ls_shadowed_peak_after_vis);
    F.OutNext("LP uns p(in:%u,r:%u) s(in:%u,r:%u)", stats.ls_unshadowed_point_in, stats.ls_unshadowed_point_rendered,
              stats.ls_unshadowed_spot_in, stats.ls_unshadowed_spot_rendered);
    F.OutNext("LP sh skip: pend[%u] inv[%u]", stats.ls_shadowed_pending_skipped, stats.ls_shadowed_invisible_skipped);
    stats.ls_shadowed_in = 0;
    stats.ls_shadowed_after_vis = 0;
    stats.ls_shadowed_rendered = 0;
    stats.ls_shadowed_pending_skipped = 0;
    stats.ls_shadowed_invisible_skipped = 0;
    stats.ls_shadowed_peak_in = 0;
    stats.ls_shadowed_peak_after_vis = 0;
    stats.ls_unshadowed_point_in = 0;
    stats.ls_unshadowed_spot_in = 0;
    stats.ls_unshadowed_point_rendered = 0;
    stats.ls_unshadowed_spot_rendered = 0;
    F.OutNext("smap use[%2d], merge[%2d], finalclip[%2d]", stats.s_used, stats.s_merged - stats.s_used,
              stats.s_finalclip);
    stats.s_used = 0;
    stats.s_merged = 0;
    stats.s_finalclip = 0;
    F.OutSkip();
    F.OutNext(" **** Occ-Q(%03.1f) **** ", 100.f * f32(stats.o_culled) / f32(stats.o_queries ? stats.o_queries : 1));
    F.OutNext(" total  : %2d", stats.o_queries);
    stats.o_queries = 0;
    F.OutNext(" culled : %2d", stats.o_culled);
    stats.o_culled = 0;
    F.OutSkip();
    u32 ict = stats.ic_total + stats.ic_culled;
    F.OutNext(" **** iCULL(%03.1f) **** ", 100.f * f32(stats.ic_culled) / f32(ict ? ict : 1));
    F.OutNext(" visible: %2d", stats.ic_total);
    stats.ic_total = 0;
    F.OutNext(" culled : %2d", stats.ic_culled);
    stats.ic_culled = 0;
#ifdef DEBUG
    HOM.stats();
#endif
}

/////////
#pragma comment(lib, "d3dx9.lib")
/*
extern "C"
{
LPCSTR WINAPI	D3DXGetPixelShaderProfile	(LPDIRECT3DDEVICE9  pDevice);
LPCSTR WINAPI	D3DXGetVertexShaderProfile	(LPDIRECT3DDEVICE9	pDevice);
};
*/
static HRESULT create_shader(
    LPCSTR const pTarget,
    DWORD const* buffer,
    u32 const buffer_size,
    LPCSTR const file_name,
    void*& result,
    bool const disasm)
{
    HRESULT _result = E_FAIL;
    if (pTarget[0] == 'p')
    {
        SPS* sps_result = (SPS*)result;
        _result = HW.pDevice->CreatePixelShader(buffer, &sps_result->ps);
        if (!SUCCEEDED(_result))
        {
            Log("! PS: ", file_name);
            Msg("! CreatePixelShader hr == 0x%08x", _result);
            return E_FAIL;
        }

        LPCVOID data = NULL;
        _result = D3DXFindShaderComment(buffer, MAKEFOURCC('C', 'T', 'A', 'B'), &data, NULL);
        if (SUCCEEDED(_result) && data)
        {
            LPD3DXSHADER_CONSTANTTABLE pConstants = LPD3DXSHADER_CONSTANTTABLE(data);
            sps_result->constants.parse(pConstants, 0x1);
        }
        else
        {
            Log("! PS: ", file_name);
            Msg("! D3DXFindShaderComment hr == 0x%08x", _result);
        }
    }
    else
    {
        SVS* svs_result = (SVS*)result;
        _result = HW.pDevice->CreateVertexShader(buffer, &svs_result->vs);
        if (!SUCCEEDED(_result))
        {
            Log("! VS: ", file_name);
            Msg("! CreatePixelShader hr == 0x%08x", _result);
            return E_FAIL;
        }

        LPCVOID data = NULL;
        _result = D3DXFindShaderComment(buffer, MAKEFOURCC('C', 'T', 'A', 'B'), &data, NULL);
        if (SUCCEEDED(_result) && data)
        {
            LPD3DXSHADER_CONSTANTTABLE pConstants = LPD3DXSHADER_CONSTANTTABLE(data);
            svs_result->constants.parse(pConstants, 0x2);
        }
        else
        {
            Log("! VS: ", file_name);
            Msg("! D3DXFindShaderComment hr == 0x%08x", _result);
        }
    }

    if (disasm)
    {
        ID3DXBuffer* disasm = 0;
        D3DXDisassembleShader(LPDWORD(buffer), FALSE, 0, &disasm);
        string_path dname;
        strconcat(sizeof(dname), dname, "disasm\\", file_name, ('v' == pTarget[0]) ? ".vs" : ".ps");
        IWriter* W = FS.w_open("$logs$", dname);
        W->w(disasm->GetBufferPointer(), disasm->GetBufferSize());
        FS.w_close(W);
        _RELEASE(disasm);
    }

    return _result;
}

static inline bool match_shader_id(LPCSTR const debug_shader_id, LPCSTR const full_shader_id,
                                   FS_FileSet const& file_set, string_path& result);

class includer : public ID3DXInclude
{
public:
    HRESULT __stdcall Open(D3DXINCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID pParentData, LPCVOID* ppData,
                           UINT* pBytes)
    {
        string_path pname;
        strconcat(sizeof(pname), pname, ::Render->getShaderPath(), pFileName);
        IReader* R = FS.r_open("$game_shaders$", pname);
        if (0 == R)
        {
            // possibly in shared directory or somewhere else - open directly
            R = FS.r_open("$game_shaders$", pFileName);
            if (0 == R)
                return E_FAIL;
        }

        // duplicate and zero-terminate
        u32 size = R->length();
        u8* data = xr_alloc<u8>(size + 1);
        CopyMemory(data, R->pointer(), size);
        data[size] = 0;
        FS.r_close(R);

        *ppData = data;
        *pBytes = size;
        return D3D_OK;
    }

    HRESULT __stdcall Close(LPCVOID pData)
    {
        xr_free(pData);
        return D3D_OK;
    }
};

HRESULT CRender::shader_compile(
    LPCSTR name,
    DWORD const* pSrcData,
    UINT SrcDataLen,
    LPCSTR pFunctionName,
    LPCSTR pTarget,
    DWORD Flags,
    void*& result)
{
    D3DXMACRO defines[128];
    int def_it = 0;
    char c_smapsize[32];
    char c_gloss[32];
    char c_sun_shafts[32];
    char c_ssao[32];
    char c_sun_quality[32];
    char c_smaa_quality[32];
    char c_shader_bus[32];

    char sh_name[MAX_PATH] = "";
    u32 len = 0;

    // options
    const int m_skinning = Engine.External.GetSkinningMode();
    {
        xr_sprintf(c_smapsize, "%04d", u32(o.smapsize));
        defines[def_it].Name = "SMAP_size";
        defines[def_it].Definition = c_smapsize;
        def_it++;
        VERIFY(xr_strlen(c_smapsize) == 4);
        xr_strcat(sh_name, c_smapsize);
        len += 4;
    }

    if (o.fp16_filter)
    {
        defines[def_it].Name = "FP16_FILTER";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.fp16_filter);
    ++len;

    if (o.fp16_blend)
    {
        defines[def_it].Name = "FP16_BLEND";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.fp16_blend);
    ++len;

    if (o.HW_smap)
    {
        defines[def_it].Name = "USE_HWSMAP";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.HW_smap);
    ++len;

    if (o.HW_smap_PCF)
    {
        defines[def_it].Name = "USE_HWSMAP_PCF";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.HW_smap_PCF);
    ++len;

    if (o.HW_smap_FETCH4)
    {
        defines[def_it].Name = "USE_FETCH4";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.HW_smap_FETCH4);
    ++len;

    if (o.sjitter)
    {
        defines[def_it].Name = "USE_SJITTER";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.sjitter);
    ++len;

    if (HW.Caps.raster_major >= 3)
    {
        defines[def_it].Name = "USE_BRANCHING";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(HW.Caps.raster_major >= 3);
    ++len;

    if (HW.Caps.geometry.bVTF)
    {
        defines[def_it].Name = "USE_VTF";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(HW.Caps.geometry.bVTF);
    ++len;

    if (o.Tshadows)
    {
        defines[def_it].Name = "USE_TSHADOWS";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.Tshadows);
    ++len;

    if (ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR))
    {
        defines[def_it].Name = "USE_MBLUR";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR));
    ++len;

    if (o.sunfilter)
    {
        defines[def_it].Name = "USE_SUNFILTER";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.sunfilter);
    ++len;

    if (o.sunstatic)
    {
        defines[def_it].Name = "USE_R2_STATIC_SUN";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.sunstatic);
    ++len;

    if (o.forcegloss)
    {
        xr_sprintf(c_gloss, "%f", o.forcegloss_v);
        defines[def_it].Name = "FORCE_GLOSS";
        defines[def_it].Definition = c_gloss;
        def_it++;
    }
    sh_name[len] = '0' + char(o.forcegloss);
    ++len;

    if (o.forceskinw)
    {
        defines[def_it].Name = "SKIN_COLOR";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.forceskinw);
    ++len;

    if (o.ssao_blur_on)
    {
        defines[def_it].Name = "USE_SSAO_BLUR";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.ssao_blur_on);
    ++len;

    if (o.ssao_hbao)
    {
        defines[def_it].Name = "USE_HBAO";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.ssao_hbao);
    ++len;

    if (o.ssao_opt_data)
    {
        defines[def_it].Name = "SSAO_OPT_DATA";
        if (o.ssao_half_data)
            defines[def_it].Definition = "2";
        else
            defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(o.ssao_opt_data ? (o.ssao_half_data ? 2 : 1) : 0);
    ++len;

    // skinning
    if (m_skinning < 0)
    {
        defines[def_it].Name = "SKIN_NONE";
        defines[def_it].Definition = "1";
        def_it++;
        sh_name[len] = '1';
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (0 == m_skinning)
    {
        defines[def_it].Name = "SKIN_0";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(0 == m_skinning);
    ++len;

    if (1 == m_skinning)
    {
        defines[def_it].Name = "SKIN_1";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(1 == m_skinning);
    ++len;

    if (2 == m_skinning)
    {
        defines[def_it].Name = "SKIN_2";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(2 == m_skinning);
    ++len;

    if (3 == m_skinning)
    {
        defines[def_it].Name = "SKIN_3";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(3 == m_skinning);
    ++len;

    if (4 == m_skinning)
    {
        defines[def_it].Name = "SKIN_4";
        defines[def_it].Definition = "1";
        def_it++;
    }
    sh_name[len] = '0' + char(4 == m_skinning);
    ++len;

    //	Igor: need restart options
    if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_SOFT_WATER))
    {
        defines[def_it].Name = "USE_SOFT_WATER";
        defines[def_it].Definition = "1";
        def_it++;
        sh_name[len] = '1';
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_SOFT_PARTICLES))
    {
        defines[def_it].Name = "USE_SOFT_PARTICLES";
        defines[def_it].Definition = "1";
        def_it++;
        sh_name[len] = '1';
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_DOF))
    {
        defines[def_it].Name = "USE_DOF";
        defines[def_it].Definition = "1";
        def_it++;
        sh_name[len] = '1';
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (RImplementation.o.advancedpp && ps_sunshafts_mode)
    {
        xr_sprintf(c_sun_shafts, "%d", ps_r_sun_shafts);
        defines[def_it].Name = "SUN_SHAFTS_QUALITY";
        defines[def_it].Definition = c_sun_shafts;
        def_it++;
        sh_name[len] = '0' + char(ps_r_sun_shafts);
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (RImplementation.o.advancedpp && ps_r_ssao)
    {
        xr_sprintf(c_ssao, "%d", ps_r_ssao);
        defines[def_it].Name = "SSAO_QUALITY";
        defines[def_it].Definition = c_ssao;
        def_it++;
        sh_name[len] = '0' + char(ps_r_ssao);
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (RImplementation.o.advancedpp && ps_r_sun_quality)
    {
        xr_sprintf(c_sun_quality, "%d", ps_r_sun_quality);
        defines[def_it].Name = "SUN_QUALITY";
        defines[def_it].Definition = c_sun_quality;
        def_it++;
        sh_name[len] = '0' + char(ps_r_sun_quality);
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_STEEP_PARALLAX))
    {
        defines[def_it].Name = "ALLOW_STEEPPARALLAX";
        defines[def_it].Definition = "1";
        def_it++;
        sh_name[len] = '1';
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }
    //////////////////////////////////lvutner

    if (ps_r2_anomaly_flags.test(R2_AN_FLAG_WATER_REFLECTIONS))
    {
        defines[def_it].Name = "USE_REFLECTIONS";
        defines[def_it].Definition = "1";
        def_it++;
        sh_name[len] = '1';
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    if (ps_smaa_quality)
    {
        xr_sprintf(c_smaa_quality, "%d", ps_smaa_quality);
        defines[def_it].Name = "SMAA_QUALITY";
        defines[def_it].Definition = c_smaa_quality;
        def_it++;
        sh_name[len] = '0' + char(ps_smaa_quality);
        ++len;
    }
    else
    {
        sh_name[len] = '0';
        ++len;
    }

    //Useful shit.
    if (HW.Caps.id_vendor == 0x1002) //AMD hardware
    {
        defines[def_it].Name = "INT_RENDER_AMD";
        defines[def_it].Definition = "1";
        def_it++;
    }

    if (HW.Caps.id_vendor == 0x10DE) //NVidia hardware
    {
        defines[def_it].Name = "INT_RENDER_NVIDIA";
        defines[def_it].Definition = "1";
        def_it++;
    }

    // the bus version, in the cache name too so each version keeps its own build
    xr_sprintf(c_shader_bus, "%d", ShaderBus::version());
    defines[def_it].Name = "SHADER_BUS";
    defines[def_it].Definition = c_shader_bus;
    def_it++;
    xr_strcat(sh_name, c_shader_bus);
    len += xr_strlen(c_shader_bus);

    /////////////////////////////////////////////
    defines[def_it].Name = 0;
    defines[def_it].Definition = 0;
    def_it++;

    HRESULT _result = E_FAIL;

    string_path folder_name, folder;
    xr_strcpy(folder, "r2\\objects\\r2\\");
    xr_strcat(folder, name);
    xr_strcat(folder, ".");

    char extension[3];
    strncpy_s(extension, pTarget, 2);
    xr_strcat(folder, extension);

    FS.update_path(folder_name, "$game_shaders$", folder);
    xr_strcat(folder_name, "\\");

    m_file_set.clear();
    FS.file_list(m_file_set, folder_name, FS_ListFiles | FS_RootOnly, "*");

    string_path temp_file_name, file_name;
    bool const useGeneratedShaderCache =
        psDeviceFlags2.test(rsPrecompiledShaders) || !match_shader_id(name, sh_name, m_file_set, temp_file_name);
    if (useGeneratedShaderCache)
    {
        //		Msg				( "no library shader found" );
        string_path file;
        xr_strcpy(file, "shaders_cache\\r2\\");
        xr_strcat(file, name);
        xr_strcat(file, ".");
        xr_strcat(file, extension);
        xr_strcat(file, "\\");
        xr_strcat(file, sh_name);
        FS.update_path(file_name, "$app_data_root$", file);
    }
    else
    {
        xr_strcpy(file_name, folder_name);
        xr_strcat(file_name, temp_file_name);
    }

    u32 source_crc = 0;
    if (useGeneratedShaderCache)
        source_crc = getShaderSourceCrc32(pSrcData, SrcDataLen, ::Render->getShaderPath());

    if (IReader* file = FS.r_open_optional(file_name))
    {
        //		Msg				( "opening library or cache shader..." );
        if (useGeneratedShaderCache)
        {
            if (file->length() > 8)
            {
                u32 const saved_source_crc = file->r_u32();
                if (saved_source_crc == source_crc)
                {
                    u32 const crc = file->r_u32();
                    u32 const real_crc = crc32(file->pointer(), file->elapsed());

                    if (real_crc == crc)
                    {
                        _result = create_shader(pTarget, (DWORD*)file->pointer(), file->elapsed(), file_name, result, o.disasm);
                        //if ( !SUCCEEDED(_result) ) {
                        //	Msg				("! create shader failed");
                        //}
                        //else {
                        //	Msg				( "create shaders succeeded" );
                        //}
                    }
                }
                else
                {
                    Msg("~Shader cache source CRC mismatch for '%s': cached=0x%08x current=0x%08x, recompiling",
                        name, saved_source_crc, source_crc);
                }
            }
        }
        else if (file->length() > 4)
        {
            u32 const crc = file->r_u32();

            u32 const real_crc = crc32(file->pointer(), file->elapsed());

            if (real_crc == crc)
            {
                _result = create_shader(pTarget, (DWORD*)file->pointer(), file->elapsed(), file_name, result, o.disasm);
                //if ( !SUCCEEDED(_result) ) {
                //	Msg				("! create shader failed");
                //}
                //else {
                //	Msg				( "create shaders succeeded" );
                //}
            }
        }
        FS.r_close(file);
    }

    if (FAILED(_result))
    {
        //
        if (0 == xr_strcmp(pFunctionName, "main"))
        {
            if ('v' == pTarget[0])
                pTarget = D3DXGetVertexShaderProfile(HW.pDevice); // vertex	"vs_2_a"; //
            else
                pTarget = D3DXGetPixelShaderProfile(HW.pDevice); // pixel	"ps_2_a"; //
        }

        includer Includer;
        LPD3DXBUFFER pShaderBuf = NULL;
        LPD3DXBUFFER pErrorBuf = NULL;
        LPD3DXCONSTANTTABLE pConstants = NULL;
        LPD3DXINCLUDE pInclude = (LPD3DXINCLUDE)&Includer;

        _result = D3DXCompileShader((LPCSTR)pSrcData, SrcDataLen, defines, pInclude, pFunctionName, pTarget,
                                    Flags, &pShaderBuf, &pErrorBuf, &pConstants);
        if (SUCCEEDED(_result))
        {
            //			Msg						( "shader compilation succeeded" );
            IWriter* file = FS.w_open_optional(file_name);

            u32 const crc = crc32(pShaderBuf->GetBufferPointer(), pShaderBuf->GetBufferSize());

            if (useGeneratedShaderCache)
                file->w_u32(source_crc);

            file->w_u32(crc);
            file->w(pShaderBuf->GetBufferPointer(), (u32)pShaderBuf->GetBufferSize());
            FS.w_close(file);

            _result = create_shader(pTarget, (DWORD*)pShaderBuf->GetBufferPointer(), pShaderBuf->GetBufferSize(),
                                    file_name, result, o.disasm);
        }
        else
        {
            //			Msg						( "! shader compilation failed" );
            Log("! ", file_name);
            if (pErrorBuf)
                Log("! error: ", (LPCSTR)pErrorBuf->GetBufferPointer());
            else
                Msg("Can't compile shader hr=0x%08x", _result);
        }
    }

    //if (!SUCCEEDED(_result)) {
    //	Msg							( "! FAILED" );
    //}
    return _result;
}

static inline bool match_shader(LPCSTR const debug_shader_id, LPCSTR const full_shader_id, LPCSTR const mask,
                                size_t const mask_length)
{
    u32 const full_shader_id_length = xr_strlen(full_shader_id);
    R_ASSERT2(
        full_shader_id_length == mask_length,
        make_string(
            "bad cache for shader %s, [%s], [%s]",
            debug_shader_id,
            mask,
            full_shader_id));
    char const* i = full_shader_id;
    char const* const e = full_shader_id + full_shader_id_length;
    char const* j = mask;
    for (; i != e; ++i, ++j)
    {
        if (*i == *j)
            continue;

        if (*j == '_')
            continue;

        return false;
    }

    return true;
}

static inline bool match_shader_id(LPCSTR const debug_shader_id, LPCSTR const full_shader_id,
                                   FS_FileSet const& file_set, string_path& result)
{
#if 0
    strcpy_s					( result, "" );
    return						false;
#else // #if 1
#ifdef DEBUG
    LPCSTR temp = "";
    bool found = false;
    FS_FileSet::const_iterator i = file_set.begin();
    FS_FileSet::const_iterator const e = file_set.end();
    for (; i != e; ++i)
    {
        if (match_shader(debug_shader_id, full_shader_id, (*i).name.c_str(), (*i).name.size()))
        {
            VERIFY(!found);
            found = true;
            temp = (*i).name.c_str();
        }
    }

    xr_strcpy(result, temp);
    return found;
#else  // #ifdef DEBUG
    FS_FileSet::const_iterator i = file_set.begin();
    FS_FileSet::const_iterator const e = file_set.end();
    for (; i != e; ++i)
    {
        if (match_shader(debug_shader_id, full_shader_id, (*i).name.c_str(), (*i).name.size()))
        {
            xr_strcpy(result, (*i).name.c_str());
            return true;
        }
    }

    return false;
#endif // #ifdef DEBUG
#endif // #if 1
}
