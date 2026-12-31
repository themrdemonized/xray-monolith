#include "stdafx.h"
#include "dxEnvironmentRender.h"

#include "dxRenderDeviceRender.h"

#include "../../xrEngine/environment.h"
#include "../../Layers/xrRender/ResourceManager.h"
#ifdef USE_DX11
#include "../xrRenderPC_R4/TextureBudget.h"
void fix_texture_name(LPSTR fn);
#endif

#include "../../xrEngine/xr_efflensflare.h"

static Fmatrix mSky_prev = Fidentity;

//////////////////////////////////////////////////////////////////////////
// half box def
static Fvector3 hbox_verts[24] =
    {
        {-1.f, -1.f, -1.f}, {-1.f, -1.01f, -1.f}, // down
        {1.f, -1.f, -1.f},
        {1.f, -1.01f, -1.f}, // down
        {-1.f, -1.f, 1.f},
        {-1.f, -1.01f, 1.f}, // down
        {1.f, -1.f, 1.f},
        {1.f, -1.01f, 1.f}, // down
        /* AVO: sky box stretch fix
    {-1.f,	 2.f,	-1.f}, {-1.f,	 1.f,	-1.f},
    { 1.f,	 2.f,	-1.f}, { 1.f,	 1.f,	-1.f},
    {-1.f,	 2.f,	 1.f}, {-1.f,	 1.f,	 1.f},
    { 1.f,	 2.f,	 1.f}, { 1.f,	 1.f,	 1.f},
    */
        {-1.f, 1.f, -1.f},
        {-1.f, 1.f, -1.f},
        {1.f, 1.f, -1.f},
        {1.f, 1.f, -1.f},
        {-1.f, 1.f, 1.f},
        {-1.f, 1.f, 1.f},
        {1.f, 1.f, 1.f},
        {1.f, 1.f, 1.f},
        /* AVO: end */
        {-1.f, 0.f, -1.f},
        {-1.f, -1.f, -1.f}, // half
        {1.f, 0.f, -1.f},
        {1.f, -1.f, -1.f}, // half
        {1.f, 0.f, 1.f},
        {1.f, -1.f, 1.f}, // half
        {-1.f, 0.f, 1.f},
        {-1.f, -1.f, 1.f} // half
};
static u16 hbox_faces[20 * 3] =
    {
        0, 2, 3,
        3, 1, 0,
        4, 5, 7,
        7, 6, 4,
        0, 1, 9,
        9, 8, 0,
        8, 9, 5,
        5, 4, 8,
        1, 3, 10,
        10, 9, 1,
        9, 10, 7,
        7, 5, 9,
        3, 2, 11,
        11, 10, 3,
        10, 11, 6,
        6, 7, 10,
        2, 0, 8,
        8, 11, 2,
        11, 8, 4,
        4, 6, 11};

#pragma pack(push, 1)
struct v_skybox
{
    Fvector3 p;
    u32 color;
    Fvector3 uv[2];

    void set(Fvector3& _p, u32 _c, Fvector3& _tc)
    {
        p = _p;
        color = _c;
        uv[0] = _tc;
        uv[1] = _tc;
    }
};

const u32 v_skybox_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX2 | D3DFVF_TEXCOORDSIZE3(0) | D3DFVF_TEXCOORDSIZE3(1);

struct v_clouds
{
    Fvector3 p;
    u32 color;
    u32 intensity;

    void set(Fvector3& _p, u32 _c, u32 _i)
    {
        p = _p;
        color = _c;
        intensity = _i;
    }
};

const u32 v_clouds_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_SPECULAR;
#pragma pack(pop)

void dxEnvDescriptorRender::Copy(IEnvDescriptorRender& _in)
{
    *this = *(dxEnvDescriptorRender*)&_in;
}

void dxEnvDescriptorMixerRender::Copy(IEnvDescriptorMixerRender& _in)
{
    dxEnvDescriptorMixerRender* other = (dxEnvDescriptorMixerRender*)&_in;

#ifdef USE_DX11
    requestedSkies[0] = other->requestedSkies[0];
    requestedSkies[1] = other->requestedSkies[1];
    nextSky = other->nextSky;
    recentSkies.clear();
#endif

    clouds_r_textures.assign(other->clouds_r_textures.begin(), other->clouds_r_textures.end());
    clouds_r_textures.ref_count.fetch_add(1, std::memory_order_relaxed);

    sky_r_textures.assign(other->sky_r_textures.begin(), other->sky_r_textures.end());
    sky_r_textures.ref_count.fetch_add(1, std::memory_order_relaxed);

    sky_r_textures_env.assign(other->sky_r_textures_env.begin(), other->sky_r_textures_env.end());
    sky_r_textures_env.ref_count.fetch_add(1, std::memory_order_relaxed);
}

void dxEnvironmentRender::Copy(IEnvironmentRender& _in)
{
    *this = *(dxEnvironmentRender*)&_in;
}

particles_systems::library_interface const& dxEnvironmentRender::particles_systems_library()
{
    return (RImplementation.PSLibrary);
}

void dxEnvDescriptorMixerRender::Destroy()
{
#ifdef USE_DX11
    requestedSkies[0].destroy();
    requestedSkies[1].destroy();
    nextSky.destroy();
    recentSkies.clear();
#endif
    sky_r_textures.clear();
    sky_r_textures_env.clear();
    clouds_r_textures.clear();
}

void dxEnvDescriptorMixerRender::Clear()
{
    Destroy();
    std::pair<u32, ref_texture> zero = mk_pair(u32(0), ref_texture(0));
    sky_r_textures.push_back(zero);
    sky_r_textures.push_back(zero);
    sky_r_textures.push_back(zero);

    sky_r_textures_env.push_back(zero);
    sky_r_textures_env.push_back(zero);
    sky_r_textures_env.push_back(zero);

    clouds_r_textures.push_back(zero);
    clouds_r_textures.push_back(zero);
    clouds_r_textures.push_back(zero);
}

void dxEnvDescriptorMixerRender::SetSkyTextures(const ref_texture& a, const ref_texture& b)
{
#ifdef USE_DX11
    if (sky_r_textures.size() >= 2 && sky_r_textures[0].second == a && sky_r_textures[1].second == b)
        return;

    // The resource manager looks up textures by name but owns no reference.
    // Keep only inactive cubes here, most recently displayed first.
    recentSkies.erase(std::remove_if(recentSkies.begin(), recentSkies.end(),
                                     [&](const ref_texture& t)
                                     {
                                         return t == a || t == b || !t->flags.bLoaded;
                                     }),
                      recentSkies.end());
    for (const auto& slot : sky_r_textures)
    {
        const auto& t = slot.second;
        if (t && t != a && t != b && t->flags.bLoaded && CTexture::IsStreamedSky(t->cName.c_str()) &&
            (recentSkies.empty() || recentSkies.front() != t))
            recentSkies.insert(recentSkies.begin(), t);
    }

    // Keep two previous pairs regardless of the resolution of the sky pack.
    constexpr size_t maxCubes = 4;
    if (recentSkies.size() > maxCubes)
        recentSkies.resize(maxCubes);
#endif
    sky_r_textures.clear();
    sky_r_textures.push_back(mk_pair(0, a));
    sky_r_textures.push_back(mk_pair(1, b));
}

#ifdef USE_DX11
void dxEnvDescriptorMixerRender::RequestSkies(const dxEnvDescriptorRender& a, const dxEnvDescriptorRender& b)
{
    if (requestedSkies[0] && requestedSkies[1] &&
        requestedSkies[0]->cName == a.skyName && requestedSkies[1]->cName == b.skyName)
        return;

    // Workers own only textures. A forced change can replace the request at any
    // time without a completion callback publishing an obsolete pair.
    auto resolve = [&](const dxEnvDescriptorRender& desc) -> ref_texture
    {
        if (!desc.skyName.size())
            return desc.sky_texture;
        for (const auto& t : requestedSkies)
            if (t && t->cName == desc.skyName)
                return t;
        if (nextSky && nextSky->cName == desc.skyName)
            return nextSky;
        return DEV->AcquireTextureForSurface(*desc.skyName, false);
    };

    ref_texture first = resolve(a);
    ref_texture second = a.skyName.size() && a.skyName == b.skyName ? first : resolve(b);
    requestedSkies[0] = first;
    requestedSkies[1] = second;
}

static CEnvDescriptor* UpcomingWeather(CEnvironment& env)
{
    // A deferred cycle change can leave Current[1] in the old cycle. Select
    // by time in the new cycle, including the wrap through midnight.
    const float boundary = env.Current[1]->exec_time;
    if (env.bWFX)
    {
        float remaining = boundary - env.GetGameTime();
        if (remaining < 0.f)
            remaining += DAY_LENGTH;
        if (env.wfx_time <= remaining + EPS)
            return env.WFX_end_desc[1];
    }

    // The editor and StartWeatherFXFromTime can shift times across midnight
    // without re-sorting the descriptors.
    CEnvDescriptor* next = nullptr;
    float nearest = DAY_LENGTH + 1.f;
    for (auto* desc : *env.CurrentWeather)
    {
        float delta = desc->exec_time - boundary;
        if (delta <= 0.f)
            delta += DAY_LENGTH;
        if (delta < nearest)
        {
            next = desc;
            nearest = delta;
        }
    }
    return next;
}

static bool SkyReady(const ref_texture& texture)
{
    return texture && texture->flags.bLoaded && !texture->flags.bLoading;
}

static bool SkyPairReady(const STextureList& textures)
{
    // OnFrame adds the tone map after the two cubes, including on R4.
    return textures.size() >= 2 && SkyReady(textures[0].second) && SkyReady(textures[1].second);
}

bool dxEnvDescriptorMixerRender::ReflectionsReady() const
{
    return SkyPairReady(sky_r_textures_env);
}

void dxEnvDescriptorMixerRender::UpdateSkies(CEnvironment& env)
{
    // Paused previews skip the engine's lerp, including after a device reset.
    if (env.m_paused && !requestedSkies[0])
        lerp(&*env.Current[0]->m_pDescriptor, &*env.Current[1]->m_pDescriptor);

    if (Device.dwFrame % 60 == 0 && !recentSkies.empty() && TextureBudget::Enabled() && TextureBudget::Read().MaxEdge())
        recentSkies.clear();

    // The combine pass only consumes ready reflections. It never uses Apply
    // to queue a replacement after a texture file has been reloaded.
    if (Device.b_is_Ready && !ReflectionsReady())
        for (const auto& slot : sky_r_textures_env)
            if (slot.second)
                slot.second->QueueLoad();

    const auto& a = requestedSkies[0];
    const auto& b = requestedSkies[1];
    const bool readyA = SkyReady(a);
    const bool readyB = SkyReady(b);
    if (readyA && readyB)
        SetSkyTextures(a, b);
    else
    {
        // A file reload can drop a surface without removing its registry entry.
        if (Device.b_is_Ready)
        {
            if (a && !readyA)
                a->QueueLoad();
            if (b && !readyB && b != a)
                b->QueueLoad();
        }

        const bool havePair = SkyPairReady(sky_r_textures);
        // A -> B has finished. Hold B in both slots until C arrives so the
        // new blend weight cannot rewind the sky to A. Keep unrelated previews.
        if (readyA && (!havePair || sky_r_textures[1].second == a))
            SetSkyTextures(a, a);
        else if (!havePair)
        {
            if (readyB)
                SetSkyTextures(b, b);
            else if (ReflectionsReady())
                SetSkyTextures(sky_r_textures_env[0].second, sky_r_textures_env[1].second);
            else
                sky_r_textures.clear();
        }
    }

    if (env.m_paused || !readyA || !readyB || !env.CurrentWeather || env.CurrentWeather->empty())
    {
        nextSky.destroy();
        return;
    }

    const auto* upcoming = UpcomingWeather(env);
    if (!upcoming)
    {
        nextSky.destroy();
        return;
    }
    const auto& name = static_cast<dxEnvDescriptorRender&>(*upcoming->m_pDescriptor).skyName;
    if (!name.size() || name == a->cName || name == b->cName)
        nextSky.destroy();
    else if (!nextSky || nextSky->cName != name)
        nextSky = DEV->AcquireTextureForSurface(*name, false);
    else if (Device.b_is_Ready && !nextSky->flags.bLoaded)
        nextSky->QueueLoad();
}
#endif

void dxEnvDescriptorMixerRender::lerp(IEnvDescriptorRender* inA, IEnvDescriptorRender* inB)
{
    dxEnvDescriptorRender* pA = (dxEnvDescriptorRender*)inA;
    dxEnvDescriptorRender* pB = (dxEnvDescriptorRender*)inB;

#ifdef USE_DX11
    RequestSkies(*pA, *pB);
#else
    SetSkyTextures(pA->sky_texture, pB->sky_texture);
#endif

    sky_r_textures_env.clear();

    sky_r_textures_env.push_back(mk_pair(0, pA->sky_texture_env));
    sky_r_textures_env.push_back(mk_pair(1, pB->sky_texture_env));

    clouds_r_textures.clear();
    clouds_r_textures.push_back(mk_pair(0, pA->clouds_texture));
    clouds_r_textures.push_back(mk_pair(1, pB->clouds_texture));
}

void dxEnvDescriptorRender::OnDeviceCreate(CEnvDescriptor& owner)
{
    auto& env = g_pGamePersistent->Environment();
    auto& mixRen = static_cast<dxEnvDescriptorMixerRender&>(*env.CurrentEnv->m_pDescriptorMixer);
    bool preview = env.m_paused;

#ifdef USE_DX11
    // Reloading the weather files while paused also visits every cycle descriptor.
    // Only the editor's CurrentEnv should replace the preview.
    preview = preview && &owner == env.CurrentEnv;
    skyName = nullptr;
    const char* name = owner.sky_texture_name.c_str();
    if (CTexture::IsStreamedSky(name))
    {
        string_path normalized;
        xr_strcpy(normalized, name);
        fix_texture_name(normalized);
        skyName = normalized;
        sky_texture.destroy();
    }
    else
#endif
        if (owner.sky_texture_name.size())
        {
            sky_texture.create(owner.sky_texture_name.c_str());
        }

    if (preview && owner.sky_texture_name.size())
    {
#ifdef USE_DX11
        mixRen.RequestSkies(*this, *this);
#else
        mixRen.SetSkyTextures(sky_texture, sky_texture);
#endif
    }

    if (owner.sky_texture_env_name.size())
    {
        sky_texture_env.create(owner.sky_texture_env_name.c_str());
        // The combine pass copies this cube with surface_get and never applies it
        sky_texture_env->bNoEvict = true;
        if (preview)
        {
            mixRen.sky_r_textures_env.clear();
            mixRen.sky_r_textures_env.push_back(mk_pair(0, sky_texture_env));
            mixRen.sky_r_textures_env.push_back(mk_pair(1, sky_texture_env));
        }
    }

    if (owner.clouds_texture_name.size())
    {
        clouds_texture.create(owner.clouds_texture_name.c_str());
        if (preview)
        {
            mixRen.clouds_r_textures.clear();
            mixRen.clouds_r_textures.push_back(mk_pair(0, clouds_texture));
            mixRen.clouds_r_textures.push_back(mk_pair(1, clouds_texture));
        }
    }
}

void dxEnvDescriptorRender::OnDeviceDestroy()
{
#ifdef USE_DX11
    skyName = nullptr;
#endif
    sky_texture.destroy();
    sky_texture_env.destroy();
    clouds_texture.destroy();
}

dxEnvironmentRender::dxEnvironmentRender()
{
    tsky0 = DEV->_CreateTexture("$user$sky0");
    tsky1 = DEV->_CreateTexture("$user$sky1");
}

void dxEnvironmentRender::OnFrame(CEnvironment& env)
{
    PROF_EVENT("EnvironmentRender::OnFrame", PROF_CAT(Rendering));
    dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*env.CurrentEnv->m_pDescriptorMixer;

#ifdef USE_DX11
    mixRen.UpdateSkies(env);
#endif

    if (::Render->get_generation() == IRender_interface::GENERATION_R2)
    {
        // A retained sky or paused preview can keep its bindings across frames.
        const u32 stage = HW.Caps.raster_major >= 3 && HW.Caps.geometry.bVTF ? u32(D3DVERTEXTEXTURESAMPLER0) : 2u;
        for (auto* textures : {&mixRen.sky_r_textures, &mixRen.sky_r_textures_env, &mixRen.clouds_r_textures})
            if (textures->size() == 2)
                textures->push_back(mk_pair(stage, tonemap));
    }

#ifdef USE_DX11
    if (!SkyPairReady(mixRen.sky_r_textures))
        return;
#endif

    //. Setup skybox textures, somewhat ugly
    ID3DBaseTexture* e0 = mixRen.sky_r_textures[0].second->surface_get();
    ID3DBaseTexture* e1 = mixRen.sky_r_textures[1].second->surface_get();

#ifdef USE_DX11
    // Both the texture and its view were created on the worker.
    tsky0->view_set(e0, mixRen.sky_r_textures[0].second->get_SRView());
    tsky1->view_set(e1, mixRen.sky_r_textures[1].second->get_SRView());
#else
    tsky0->surface_set(e0);
    tsky1->surface_set(e1);
#endif
    _RELEASE(e0);
    _RELEASE(e1);

    // ******************** Environment params (setting)
#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO: DX10: Implement environment parameters setting for DX10 (if necessary)
#else //	USE_DX10

#if RENDER == R_R1
    Fvector3 fog_color = env.CurrentEnv->fog_color;
    fog_color.mul(ps_r1_fog_luminance);
#else  //	RENDER==R_R1
    Fvector3& fog_color = env.CurrentEnv->fog_color;
#endif //	RENDER==R_R1

    CHK_DX(HW.pDevice->SetRenderState(D3DRS_FOGCOLOR, color_rgba_f(fog_color.x, fog_color.y, fog_color.z, 0)));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_FOGSTART, *(u32*)(&env.CurrentEnv->fog_near)));
    CHK_DX(HW.pDevice->SetRenderState(D3DRS_FOGEND, *(u32*)(&env.CurrentEnv->fog_far)));
#endif //	USE_DX10
}

#ifdef USE_DX11
void dxEnvironmentRender::ReleaseSkies(CEnvironment& env)
{
    tsky0->surface_set(nullptr);
    tsky1->surface_set(nullptr);
    env.CurrentEnv->m_pDescriptorMixer->Clear();
}
#endif

void dxEnvironmentRender::OnLoad()
{
    tonemap = DEV->_CreateTexture("$user$tonemap"); //. hack
}

void dxEnvironmentRender::OnUnload()
{
    tonemap = 0;
}

void dxEnvironmentRender::RenderSky(CEnvironment& env, bool OnlyMV)
{
    PROF_EVENT("EnvironmentRender::RenderSky", PROF_CAT(Rendering));
    // clouds_sh.create		("clouds","null");
    //. this is the bug-fix for the case when the sky is broken
    //. for some unknown reason the geoms happen to be invalid sometimes
    //. if vTune show this in profile, please add simple cache (move-to-forward last found)
    //. to the following functions:
    //.		CResourceManager::_CreateDecl
    //.		CResourceManager::CreateGeom
    if (env.bNeed_re_create_env)
    {
        sh_2sky.create(&m_b_skybox, "skybox_2t");
        sh_2geom.create(v_skybox_fvf, dxRenderDeviceRender::Instance().Vertex.Buffer(), dxRenderDeviceRender::Instance().Index.Buffer());
        clouds_sh.create("clouds", "null");
        clouds_geom.create(v_clouds_fvf, dxRenderDeviceRender::Instance().Vertex.Buffer(), dxRenderDeviceRender::Instance().Index.Buffer());
        env.bNeed_re_create_env = FALSE;
    }
    dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*env.CurrentEnv->m_pDescriptorMixer;
#ifdef USE_DX11
    if (!SkyPairReady(mixRen.sky_r_textures))
        return;
#endif
    ::Render->rmFar(RCache);

    // draw sky box
    Fmatrix mSky;
    mSky.rotateY(env.CurrentEnv->sky_rotation);
    mSky.translate_over(Device.vCameraPosition);

    u32 i_offset, v_offset;
    u32 C = color_rgba_f(env.CurrentEnv->sky_color.x, env.CurrentEnv->sky_color.y,
                         env.CurrentEnv->sky_color.z, env.CurrentEnv->weight);

    // Fill index buffer
    u16* pib = dxRenderDeviceRender::Instance().Index.Lock(20 * 3, i_offset);
    CopyMemory(pib, hbox_faces, 20 * 3 * 2);
    dxRenderDeviceRender::Instance().Index.Unlock(20 * 3);

    // Fill vertex buffer
    v_skybox* pv = (v_skybox*)dxRenderDeviceRender::Instance().Vertex.Lock(12, sh_2geom.stride(), v_offset);
    for (u32 v = 0; v < 12; v++)
        pv[v].set(hbox_verts[v * 2], C, hbox_verts[v * 2 + 1]);
    dxRenderDeviceRender::Instance().Vertex.Unlock(12, sh_2geom.stride());

    // Apply skybox matrix
    RCache.set_xform_world(mSky);

    if (OnlyMV)
    {
        RCache.set_xform_world_prev(mSky_prev);
        mSky_prev = mSky;

        RCache.set_Geometry(sh_2geom);
        RCache.set_Shader(sh_2sky);
        RCache.set_Element(sh_2sky->E[1]);
        RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, 12, i_offset, 20);

        RCache.set_xform_world_prev(Fidentity);
    }
    else
    {
        RCache.set_Geometry(sh_2geom);
        RCache.set_Shader(sh_2sky);
        RCache.set_Element(sh_2sky->E[0]);
        RCache.set_Textures(&mixRen.sky_r_textures);
        RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, 12, i_offset, 20);
    }

    // Sun
    ::Render->rmNormal(RCache);

    if (!OnlyMV)
    {
#if RENDER != R_R1
        //
        // This hack is done to make sure that the state is set for sure:
        // The state may be not set by RCache if the state is changed using API SetRenderState() function before
        // and the RCache flag will remain unchanged to it's old value.
        //
        RCache.set_Z(FALSE);
        RCache.set_Z(TRUE);
        env.eff_LensFlare->Render(TRUE, FALSE, FALSE);
        RCache.set_Z(FALSE);
#else
        env.eff_LensFlare->Render(TRUE, FALSE, FALSE);
#endif
    }
}

void dxEnvironmentRender::RenderClouds(CEnvironment& env)
{
    PROF_EVENT("EnvironmentRender::RenderClouds", PROF_CAT(Rendering));
    ::Render->rmFar(RCache);

    Fmatrix mXFORM, mScale;
    mScale.scale(10, 0.4f, 10);
    mXFORM.rotateY(env.CurrentEnv->sky_rotation);
    mXFORM.mulB_43(mScale);
    mXFORM.translate_over(Device.vCameraPosition);

    Fvector wd0, wd1;
    Fvector4 wind_dir;
    wd0.setHP(PI_DIV_4, 0);
    wd1.setHP(PI_DIV_4 + PI_DIV_8, 0);
    wind_dir.set(wd0.x, wd0.z, wd1.x, wd1.z).mul(0.5f).add(0.5f).mul(255.f);
    u32 i_offset, v_offset;
    u32 C0 = color_rgba(iFloor(wind_dir.x), iFloor(wind_dir.y), iFloor(wind_dir.w), iFloor(wind_dir.z));
    u32 C1 = color_rgba_f(env.CurrentEnv->clouds_color.x, env.CurrentEnv->clouds_color.y,
                          env.CurrentEnv->clouds_color.z, env.CurrentEnv->clouds_color.w);

    // Fill index buffer
    u16* pib = dxRenderDeviceRender::Instance().Index.Lock(env.CloudsIndices.size(), i_offset);
    CopyMemory(pib, &env.CloudsIndices.front(), env.CloudsIndices.size() * sizeof(u16));
    dxRenderDeviceRender::Instance().Index.Unlock(env.CloudsIndices.size());

    // Fill vertex buffer
    v_clouds* pv = (v_clouds*)dxRenderDeviceRender::Instance().Vertex.Lock(env.CloudsVerts.size(), clouds_geom.stride(), v_offset);
    for (FvectorIt it = env.CloudsVerts.begin(); it != env.CloudsVerts.end(); it++, pv++)
        pv->set(*it, C0, C1);
    dxRenderDeviceRender::Instance().Vertex.Unlock(env.CloudsVerts.size(), clouds_geom.stride());

    // Render
    RCache.set_xform_world(mXFORM);
    RCache.set_Geometry(clouds_geom);
    RCache.set_Shader(clouds_sh);
    dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*env.CurrentEnv->m_pDescriptorMixer;
    RCache.set_Textures(&mixRen.clouds_r_textures);
    RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, env.CloudsVerts.size(), i_offset, env.CloudsIndices.size() / 3);

    ::Render->rmNormal(RCache);
}

void dxEnvironmentRender::OnDeviceCreate()
{
    sh_2sky.create(&m_b_skybox, "skybox_2t");
    sh_2geom.create(v_skybox_fvf, dxRenderDeviceRender::Instance().Vertex.Buffer(), dxRenderDeviceRender::Instance().Index.Buffer());
    clouds_sh.create("clouds", "null");
    clouds_geom.create(v_clouds_fvf, dxRenderDeviceRender::Instance().Vertex.Buffer(), dxRenderDeviceRender::Instance().Index.Buffer());
}

void dxEnvironmentRender::OnDeviceDestroy()
{
    tsky0->surface_set(NULL);
    tsky1->surface_set(NULL);

    sh_2sky.destroy();
    sh_2geom.destroy();
    clouds_sh.destroy();
    clouds_geom.destroy();
}
