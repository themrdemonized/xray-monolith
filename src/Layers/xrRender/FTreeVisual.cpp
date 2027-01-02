#include "stdafx.h"
#pragma hdrstop

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/igame_level.h"
#include "../../xrEngine/environment.h"
#include "../../xrEngine/fmesh.h"

#include "../../build_config_defines.h"

#include "ftreevisual.h"
#include "DetailManager.h"

shared_str m_xform;
shared_str m_xform_v;
shared_str c_consts;
shared_str c_wave;
shared_str c_wind;
shared_str c_c_bias;
shared_str c_c_scale;
shared_str c_c_sun;

shared_str c_prev_wave;
shared_str c_prev_wind;

shared_str c_c_PrevBendersPos;
shared_str c_c_BendersPos;
shared_str c_c_BendersSetup;

FTreeVisual::FTreeVisual(void)
{
}

FTreeVisual::~FTreeVisual(void)
{
}

void FTreeVisual::Release()
{
    dxRender_Visual::Release();
}

void FTreeVisual::Load(const char* N, IReader* data, u32 dwFlags)
{
    dxRender_Visual::Load(N, data, dwFlags);

    D3DVERTEXELEMENT9* vFormat = NULL;

    // read vertices
    R_ASSERT(data->find_chunk(OGF_GCONTAINER));
    {
        // verts
        u32 ID = data->r_u32();
        vBase = data->r_u32();
        vCount = data->r_u32();
        vFormat = RImplementation.getVB_Format(ID);

        VERIFY(NULL == p_rm_Vertices);

        p_rm_Vertices = RImplementation.getVB(ID);
        p_rm_Vertices->AddRef();

        // indices
        dwPrimitives = 0;
        ID = data->r_u32();
        iBase = data->r_u32();
        iCount = data->r_u32();
        dwPrimitives = iCount / 3;

        VERIFY(NULL == p_rm_Indices);
        p_rm_Indices = RImplementation.getIB(ID);
        p_rm_Indices->AddRef();
    }

    // load tree-def
    R_ASSERT(data->find_chunk(OGF_TREEDEF2));
    {
        data->r(&xform, sizeof(xform));
        data->r(&c_scale, sizeof(c_scale));
        c_scale.rgb.mul(.5f);
        c_scale.hemi *= .5f;
        c_scale.sun *= .5f;
        data->r(&c_bias, sizeof(c_bias));
        c_bias.rgb.mul(.5f);
        c_bias.hemi *= .5f;
        c_bias.sun *= .5f;
        //Msg				("hemi[%f / %f], sun[%f / %f]",c_scale.hemi,c_bias.hemi,c_scale.sun,c_bias.sun);
    }

    // Geom
    rm_geom.create(vFormat, p_rm_Vertices, p_rm_Indices);

    // Get constants
    m_xform = "m_xform";
    m_xform_v = "m_xform_v";
    c_consts = "consts";
    c_wave = "wave";
    c_wind = "wind";
    c_c_bias = "c_bias";
    c_c_scale = "c_scale";
    c_c_sun = "c_sun";

    c_prev_wave = "prev_wave";
    c_prev_wind = "prev_wind";

    c_c_PrevBendersPos = "benders_prevpos";
    c_c_BendersPos = "benders_pos";
    c_c_BendersSetup = "benders_setup";
}

struct FTreeVisual_setup
{
    u32 dwFrame;
    float scale;
    Fvector4 wave;
    Fvector4 wind;

    FTreeVisual_setup()
    {
        dwFrame = 0;
    }

    void calculate()
    {
        dwFrame = Device.dwFrame;

        // Calc wind-vector3, scale
        float tm_rot = PI_MUL_2 * Device.fTimeGlobal / ps_r__Tree_w_rot;

#ifdef TREE_WIND_EFFECT
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        float fValue = E.m_fTreeAmplitudeIntensity;
        wind.set(_sin(tm_rot), 0, _cos(tm_rot), 0);
        wind.normalize();
#if RENDER != R_R1
        wind.mul(fValue); // dir1*amplitude
#else                     // R1
        wind.mul(ps_r__Tree_w_amp); // dir1*amplitude
#endif                    //-RENDER!=R_R1
#else                     //!TREE_WIND_EFFECT
        wind.set(_sin(tm_rot), 0, _cos(tm_rot), 0);
        wind.normalize();
        wind.mul(ps_r__Tree_w_amp); // dir1*amplitude
#endif                    //-TREE_WIND_EFFECT
        scale = 1.f / float(FTreeVisual_quant);

        // setup constants
        wave.set(ps_r__Tree_Wave.x, ps_r__Tree_Wave.y, ps_r__Tree_Wave.z,
                 Device.fTimeGlobal * ps_r__Tree_w_speed); // wave
        wave.div(PI_MUL_2);
    }
};

static FTreeVisual_setup tvs, prev_tvs;

void FTreeVisual::update_wind()
{
    if (tvs.dwFrame != Device.dwFrame)
    {
        prev_tvs = tvs; // Save previous frame calculations
        tvs.calculate();
    }
}

void FTreeVisual::Render(CBackend& cmd_list, float LOD, u32)
{
    update_wind();
    // setup constants
#if RENDER != R_R1
    Fmatrix xform_v;
    xform_v.mul_43(cmd_list.get_xform_view(), xform);
    cmd_list.tree.set_m_xform_v(xform_v); // matrix
#endif
    float s = ps_r__Tree_SBC;
    cmd_list.tree.set_m_xform(xform);                     // matrix
    cmd_list.tree.set_consts(tvs.scale, tvs.scale, 0, 0); // consts/scale
    cmd_list.tree.set_wave(tvs.wave);                     // wave
    cmd_list.tree.set_wind(tvs.wind);                     // wind

    cmd_list.set_c(c_prev_wave, prev_tvs.wave);
    cmd_list.set_c(c_prev_wind, prev_tvs.wind);

#if RENDER != R_R1
    s *= 1.3333f;
    cmd_list.tree.set_c_scale(s * c_scale.rgb.x, s * c_scale.rgb.y, s * c_scale.rgb.z, s * c_scale.hemi); // scale
    cmd_list.tree.set_c_bias(s * c_bias.rgb.x, s * c_bias.rgb.y, s * c_bias.rgb.z, s * c_bias.hemi);      // bias
#else
    CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
    cmd_list.tree.set_c_scale(s * c_scale.rgb.x, s * c_scale.rgb.y, s * c_scale.rgb.z, s * c_scale.hemi); // scale
    cmd_list.tree.set_c_bias(s * c_bias.rgb.x + desc.ambient.x, s * c_bias.rgb.y + desc.ambient.y,
                             s * c_bias.rgb.z + desc.ambient.z, s * c_bias.hemi); // bias
#endif
    cmd_list.tree.set_c_sun(s * c_scale.sun, s * c_bias.sun, 0, 0); // sun

#if RENDER == R_R4
    const auto& benders = RImplementation.benders;
    if (benders.count)
        cmd_list.set_c(c_c_BendersSetup, benders.setup);
    upload_benders(cmd_list, c_c_BendersPos, benders.count, benders.pos, benders.dir);
    upload_benders(cmd_list, c_c_PrevBendersPos, benders.count, benders.prev_pos, benders.prev_dir);
#elif RENDER == R_R3
    const auto& grass = g_pGamePersistent->grass_shader_data;
    const int count = ps_ssfx_grass_interactive.y > 0 ? _min(16, int(ps_ssfx_grass_interactive.y) + 1) : 0;
    Fvector4 positions[16], directions[16];
    if (count)
    {
        cmd_list.set_c(c_c_BendersSetup, ps_ssfx_int_grass_params_1);
        positions[0].set(0.f, 0.f, 0.f, 0.f);
        if (ps_ssfx_grass_interactive.x > 0)
            positions[0].set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1.f);
        directions[0].set(0.f, -99.f, 0.f, 1.f);
        for (int i = 1; i < count; ++i)
        {
            positions[i].set(grass.pos[i].x, grass.pos[i].y, grass.pos[i].z, grass.radius_curr[i]);
            directions[i].set(grass.dir[i].x, grass.dir[i].y, grass.dir[i].z, grass.str[i]);
        }
    }
    upload_benders(cmd_list, c_c_BendersPos, count, positions, directions);
    upload_benders(cmd_list, c_c_PrevBendersPos, count, grass.prev_pos, grass.prev_dir);
#endif
}

#define PCOPY(a) a = pFrom->a

void FTreeVisual::Copy(dxRender_Visual* pSrc)
{
    dxRender_Visual::Copy(pSrc);

    FTreeVisual* pFrom = fast_dynamic_cast<FTreeVisual*>(pSrc);

    PCOPY(rm_geom);

    PCOPY(p_rm_Vertices);
    if (p_rm_Vertices)
        p_rm_Vertices->AddRef();

    PCOPY(vBase);
    PCOPY(vCount);

    PCOPY(p_rm_Indices);
    if (p_rm_Indices)
        p_rm_Indices->AddRef();

    PCOPY(iBase);
    PCOPY(iCount);
    PCOPY(dwPrimitives);

    PCOPY(xform);
    PCOPY(c_scale);
    PCOPY(c_bias);
}

//-----------------------------------------------------------------------------------
// Stripified Tree
//-----------------------------------------------------------------------------------
FTreeVisual_ST::FTreeVisual_ST(void)
{
}

FTreeVisual_ST::~FTreeVisual_ST(void)
{
}

void FTreeVisual_ST::Release()
{
    inherited::Release();
}

void FTreeVisual_ST::Load(const char* N, IReader* data, u32 dwFlags)
{
    inherited::Load(N, data, dwFlags);
}

void FTreeVisual_ST::Render(CBackend& cmd_list, float LOD, u32 phase)
{
    inherited::Render(cmd_list, LOD, phase);
    cmd_list.set_Geometry(rm_geom);
    cmd_list.Render(D3DPT_TRIANGLELIST, vBase, 0, vCount, iBase, dwPrimitives);
    cmd_list.stat.geometry(phase == IRender_interface::PHASE_SMAP).s_flora.add(vCount);
}

#if RENDER == R_R4
void FTreeVisual_ST::RenderLeafShadow(CBackend& commands, float lod)
{
    VERIFY(leaf_shadow_start != u32(-1) && RImplementation.leaf_shadow_ib);
    inherited::Render(commands, lod, IRender_interface::PHASE_SMAP);
    commands.set_Format(&*rm_geom->dcl);
    commands.set_Vertices(rm_geom->vb, rm_geom->vb_stride);
    commands.set_Indices(RImplementation.leaf_shadow_ib);
    commands.Render(D3DPT_TRIANGLELIST, vBase, 0, vCount, leaf_shadow_start, dwPrimitives / 2);
    commands.stat.geometry(true).s_flora.add(vCount);
}
#endif

void FTreeVisual_ST::Copy(dxRender_Visual* pSrc)
{
    inherited::Copy(pSrc);
#if RENDER == R_R4
    leaf_shadow_start = static_cast<const FTreeVisual_ST*>(pSrc)->leaf_shadow_start;
#endif
}

//-----------------------------------------------------------------------------------
// Progressive Tree
//-----------------------------------------------------------------------------------
FTreeVisual_PM::FTreeVisual_PM(void)
{
    pSWI = 0;
    last_lod = 0;
}

FTreeVisual_PM::~FTreeVisual_PM(void)
{
}

void FTreeVisual_PM::Release()
{
    inherited::Release();
}

void FTreeVisual_PM::Load(const char* N, IReader* data, u32 dwFlags)
{
    inherited::Load(N, data, dwFlags);
    R_ASSERT(data->find_chunk(OGF_SWICONTAINER));
    {
        u32 ID = data->r_u32();
        pSWI = RImplementation.getSWI(ID);
    }
}

void FTreeVisual_PM::Render(CBackend& cmd_list, float LOD, u32 phase)
{
    inherited::Render(cmd_list, LOD, phase);
    int lod_id;
    if (LOD >= 0.f)
    {
        lod_id = iFloor((1.f - LOD) * float(pSWI->count - 1) + 0.5f);
#if RENDER == R_R4
        if (phase != CRender::PHASE_SMAP)
#endif
            last_lod = lod_id;
    }
    else
        lod_id = last_lod;
    VERIFY(lod_id >= 0 && lod_id < int(pSWI->count));
    FSlideWindow& SW = pSWI->sw[lod_id];
    cmd_list.set_Geometry(rm_geom);
    cmd_list.Render(D3DPT_TRIANGLELIST, vBase, 0, SW.num_verts, iBase + SW.offset, SW.num_tris);
    cmd_list.stat.geometry(phase == IRender_interface::PHASE_SMAP).s_flora.add(SW.num_verts);
}

void FTreeVisual_PM::Copy(dxRender_Visual* pSrc)
{
    inherited::Copy(pSrc);
    FTreeVisual_PM* pFrom = fast_dynamic_cast<FTreeVisual_PM*>(pSrc);
    PCOPY(pSWI);
}
