#include "stdafx.h"
#pragma hdrstop

#ifndef _EDITOR
#include "render.h"
#endif

#include "Environment.h"
#include "xr_efflensflare.h"
#include "rain.h"
#include "thunderbolt.h"
#include "xrHemisphere.h"
#include "perlin.h"
#include "shader_bus.h"

#include "xr_input.h"

#include "../build_config_defines.h"

//#include "resourcemanager.h"

#ifndef _EDITOR
#include "IGame_Level.h"
#endif

//#include "D3DUtils.h"
#include "../xrcore/xrCore.h"

#include "../Include/xrRender/EnvironmentRender.h"
#include "../Include/xrRender/LensFlareRender.h"
#include "../Include/xrRender/RainRender.h"
#include "../Include/xrRender/ThunderboltRender.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
ENGINE_API float psVisDistance = 1.f;
static const float MAX_NOISE_FREQ = 0.03f;

//#define WEATHER_LOGGING

// real WEATHER->WFX transition time
#define WFX_TRANS_TIME 5.f

const float MAX_DIST_FACTOR = 0.95f;

extern Fvector4 ps_ssfx_wind_trees;

// shader bus lanes the engine fills while a shader declares them
static u32 bus_sun_los = 0;
static u32 bus_sky_open = 0;
#ifndef _EDITOR
static collide::ray_cache bus_sun_cache;
static string_path bus_sun_level = "";
#endif

//////////////////////////////////////////////////////////////////////////
// environment
CEnvironment::CEnvironment() : CurrentEnv(0),
                               m_ambients_config(0)
{
    bNeed_re_create_env = FALSE;
    bWFX = false;
    Current[0] = 0;
    Current[1] = 0;
    CurrentWeather = 0;
    CurrentWeatherName = 0;
    eff_Rain = 0;
    eff_LensFlare = 0;
    eff_Thunderbolt = 0;
    OnDeviceCreate();

    bus_sun_los = ShaderBus::register_engine("engine_sun_los",
                                             "1 when nothing blocks the ray from the camera toward the sun, else 0");
    bus_sky_open = ShaderBus::register_engine("engine_sky_open",
                                              "open sky over the view entity from 0 to 1, the value level.rain_hemi returns");
#ifdef _EDITOR
    ed_from_time = 0.f;
    ed_to_time = DAY_LENGTH;
#endif

#ifndef _EDITOR
    m_paused = false;
#endif

    fGameTime = 0.f;
    fTimeFactor = 12.f;

    wind_strength_factor = 0.f;
    wind_gust_factor = 0.f;

    wetness_factor = 0.f;

    wind_blast_strength = 0.f;
    wind_blast_direction.set(1.f, 0.f, 0.f);

    wind_blast_strength_start_value = 0.f;
    wind_blast_strength_stop_value = 0.f;

    wind_anim = {0.0f, 0.0f, 0.0f, 0.0f};

    // fill clouds hemi verts & faces
    const Fvector* verts;
    CloudsVerts.resize(xrHemisphereVertices(2, verts));
    CopyMemory(&CloudsVerts.front(), verts, CloudsVerts.size() * sizeof(Fvector));
    const u16* indices;
    CloudsIndices.resize(xrHemisphereIndices(2, indices));
    CopyMemory(&CloudsIndices.front(), indices, CloudsIndices.size() * sizeof(u16));

    // perlin noise
    PerlinNoise1D = xr_new<CPerlinNoise1D>(Random.randI(0, 0xFFFF));
    PerlinNoise1D->SetOctaves(2);
    PerlinNoise1D->SetAmplitude(0.66666f);

    // tsky0 = Device.Resources->_CreateTexture("$user$sky0");
    // tsky1 = Device.Resources->_CreateTexture("$user$sky1");

    string_path file_name;
    m_ambients_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\ambients.ltx"),
            TRUE,
            TRUE,
            FALSE);
    m_sound_channels_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\sound_channels.ltx"),
            TRUE,
            TRUE,
            FALSE);
    m_effects_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\effects.ltx"),
            TRUE,
            TRUE,
            FALSE);
    m_suns_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\suns.ltx"),
            TRUE,
            TRUE,
            FALSE);
    m_sun_pos_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\sun_positions.ltx"),
            TRUE,
            TRUE,
            FALSE);
    m_thunderbolt_collections_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\thunderbolt_collections.ltx"),
            TRUE,
            TRUE,
            FALSE);
    m_thunderbolts_config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\thunderbolts.ltx"),
            TRUE,
            TRUE,
            FALSE);

    CInifile* config =
        xr_new<CInifile>(
            FS.update_path(
                file_name,
                "$game_config$",
                "environment\\environment.ltx"),
            TRUE,
            TRUE,
            FALSE);
    // params
    p_var_alt = deg2rad(config->r_float("environment", "altitude"));
    p_var_long = deg2rad(config->r_float("environment", "delta_longitude"));
    p_min_dist = _min(.95f, config->r_float("environment", "min_dist_factor"));
    p_tilt = deg2rad(config->r_float("environment", "tilt"));
    p_second_prop = config->r_float("environment", "second_propability");
    clamp(p_second_prop, 0.f, 1.f);
    p_sky_color = config->r_float("environment", "sky_color");
    p_sun_color = config->r_float("environment", "sun_color");
    p_fog_color = config->r_float("environment", "fog_color");

    xr_delete(config);
}

CEnvironment::~CEnvironment()
{
    xr_delete(PerlinNoise1D);
    OnDeviceDestroy();

    VERIFY(m_ambients_config);
    CInifile::Destroy(m_ambients_config);
    m_ambients_config = 0;

    VERIFY(m_sound_channels_config);
    CInifile::Destroy(m_sound_channels_config);
    m_sound_channels_config = 0;

    VERIFY(m_effects_config);
    CInifile::Destroy(m_effects_config);
    m_effects_config = 0;

    VERIFY(m_suns_config);
    CInifile::Destroy(m_suns_config);
    m_suns_config = 0;

    VERIFY(m_sun_pos_config);
    CInifile::Destroy(m_sun_pos_config);
    m_sun_pos_config = 0;

    VERIFY(m_thunderbolt_collections_config);
    CInifile::Destroy(m_thunderbolt_collections_config);
    m_thunderbolt_collections_config = 0;

    VERIFY(m_thunderbolts_config);
    CInifile::Destroy(m_thunderbolts_config);
    m_thunderbolts_config = 0;

    destroy_mixer();
}

void CEnvironment::Invalidate()
{
    bWFX = false;
    Current[0] = 0;
    Current[1] = 0;
    if (eff_Rain)
        eff_Rain->InvalidateState();
    if (eff_LensFlare)
        eff_LensFlare->Invalidate();
}

float CEnvironment::TimeDiff(float prev, float cur)
{
    if (prev > cur)
        return (DAY_LENGTH - prev) + cur;
    else
        return cur - prev;
}

float CEnvironment::TimeWeight(float val, float min_t, float max_t)
{
    float weight = 0.f;
    float length = TimeDiff(min_t, max_t);
    if (!fis_zero(length, EPS))
    {
        if (min_t > max_t)
        {
            if ((val >= min_t) || (val <= max_t))
                weight = TimeDiff(min_t, val) / length;
        }
        else
        {
            if ((val >= min_t) && (val <= max_t))
                weight = TimeDiff(min_t, val) / length;
        }
        clamp(weight, 0.f, 1.f);
    }
    return weight;
}

void CEnvironment::ChangeGameTime(float game_time)
{
    fGameTime = NormalizeTime(fGameTime + game_time);
};

void CEnvironment::SetGameTime(float game_time, float time_factor)
{
#ifndef _EDITOR
    if (m_paused)
    {
        g_pGameLevel->SetEnvironmentGameTimeFactor(iFloor(fGameTime * 1000.f), fTimeFactor);
        return;
    }
#endif
    if (bWFX)
        wfx_time -= TimeDiff(fGameTime, game_time);
    fGameTime = game_time;
    fTimeFactor = time_factor;
}

float CEnvironment::NormalizeTime(float tm)
{
    if (tm < 0.f)
        return tm + DAY_LENGTH;
    else if (tm > DAY_LENGTH)
        return tm - DAY_LENGTH;
    else
        return tm;
}

void CEnvironment::SetWeather(shared_str name, bool forced)
{
    //. static BOOL bAlready = FALSE;
    //. if(bAlready) return;
    if (name.size())
    {
        //. bAlready = TRUE;
        EnvsMapIt it = WeatherCycles.find(name);
        if (it == WeatherCycles.end())
        {
            Msg("! Invalid weather name: %s", name.c_str());
            return;
        }
        // R_ASSERT3(it != WeatherCycles.end(), "Invalid weather name.", *name);
        CurrentCycleName = it->first;
        if (forced)
        {
            Invalidate();
        }
        if (!bWFX)
        {
            CurrentWeather = &it->second;
            CurrentWeatherName = it->first;
        }
        if (forced)
        {
            SelectEnvs(fGameTime);
        }
#ifdef WEATHER_LOGGING
        Msg("Starting Cycle: %s [%s]", *name, forced ? "forced" : "deferred");
#endif
    }
    else
    {
#ifndef _EDITOR
        Msg("! Empty weather name");
#endif
    }
}

bool CEnvironment::SetWeatherFX(shared_str name)
{
    if (bWFX)
        return false;
    if (name.size())
    {
        EnvsMapIt it = WeatherFXs.find(name);
        R_ASSERT3(it != WeatherFXs.end(), "Invalid weather effect name.", *name);
        EnvVec* PrevWeather = CurrentWeather;
        VERIFY(PrevWeather);
        CurrentWeather = &it->second;
        CurrentWeatherName = it->first;

        float rewind_tm = WFX_TRANS_TIME * fTimeFactor;
        float start_tm = fGameTime + rewind_tm;
        float current_length;
        float current_weight;
        if (Current[0]->exec_time > Current[1]->exec_time)
        {
            float x = fGameTime > Current[0]->exec_time
                          ? fGameTime - Current[0]->exec_time
                          : (DAY_LENGTH - Current[0]->exec_time) + fGameTime;
            current_length = (DAY_LENGTH - Current[0]->exec_time) + Current[1]->exec_time;
            current_weight = x / current_length;
        }
        else
        {
            current_length = Current[1]->exec_time - Current[0]->exec_time;
            current_weight = (fGameTime - Current[0]->exec_time) / current_length;
        }
        clamp(current_weight, 0.f, 0.999f);

        std::sort(CurrentWeather->begin(), CurrentWeather->end(), sort_env_etl_pred);
        CEnvDescriptor* C0 = CurrentWeather->at(0);
        CEnvDescriptor* C1 = CurrentWeather->at(1);
        CEnvDescriptor* CE = CurrentWeather->at(CurrentWeather->size() - 2);
        CEnvDescriptor* CT = CurrentWeather->at(CurrentWeather->size() - 1);
        C0->copy(*Current[0]);
        C0->exec_time = NormalizeTime(fGameTime - rewind_tm * current_weight / (1.f - current_weight));
        C1->copy(*Current[1]);
        C1->exec_time = NormalizeTime(start_tm);
        for (EnvIt t_it = CurrentWeather->begin() + 2; t_it != CurrentWeather->end() - 1; t_it++)
            (*t_it)->exec_time = NormalizeTime(start_tm + (*t_it)->exec_time_loaded);
        SelectEnv(PrevWeather, WFX_end_desc[0], CE->exec_time);
        SelectEnv(PrevWeather, WFX_end_desc[1], WFX_end_desc[0]->exec_time + 0.5f);
        CT->copy(*WFX_end_desc[0]);
        CT->exec_time = NormalizeTime(CE->exec_time + rewind_tm);
        wfx_time = TimeDiff(fGameTime, CT->exec_time);
        bWFX = true;

        // sort wfx envs
        std::sort(CurrentWeather->begin(), CurrentWeather->end(), sort_env_pred);

        Current[0] = C0;
        Current[1] = C1;
#ifdef WEATHER_LOGGING
        Msg("Starting WFX: '%s' - %3.2f sec", *name, wfx_time);
        // for (EnvIt l_it=CurrentWeather->begin(); l_it!=CurrentWeather->end(); l_it++)
        // Msg (". Env: '%s' Tm: %3.2f",*(*l_it)->m_identifier.c_str(),(*l_it)->exec_time);
#endif
    }
    else
    {
#ifndef _EDITOR
        FATAL("! Empty weather effect name");
#endif
    }
    return true;
}

bool CEnvironment::StartWeatherFXFromTime(shared_str name, float time)
{
    EnvVec* PrevWeather = CurrentWeather;
    if (!SetWeatherFX(name))
        return false;

    for (EnvIt it = CurrentWeather->begin(); it != CurrentWeather->end(); it++)
        (*it)->exec_time = NormalizeTime((*it)->exec_time - wfx_time + time);

    std::sort(CurrentWeather->begin(), CurrentWeather->end(), sort_env_etl_pred);
    CEnvDescriptor* CE = CurrentWeather->at(CurrentWeather->size() - 2);
    CEnvDescriptor* CT = CurrentWeather->at(CurrentWeather->size() - 1);
    SelectEnv(PrevWeather, WFX_end_desc[0], CE->exec_time);
    SelectEnv(PrevWeather, WFX_end_desc[1], WFX_end_desc[0]->exec_time + 0.5f);
    CT->copy(*WFX_end_desc[0]);

    std::sort(CurrentWeather->begin(), CurrentWeather->end(), sort_env_pred);
    SelectEnvs(CurrentWeather, Current[0], Current[1], fGameTime);

    wfx_time = time;
    return true;
}

void CEnvironment::StopWFX()
{
    VERIFY(CurrentCycleName.size());
    bWFX = false;
    SetWeather(CurrentCycleName, false);
    Current[0] = WFX_end_desc[0];
    Current[1] = WFX_end_desc[1];
#ifdef WEATHER_LOGGING
    Msg("WFX - end. Weather: '%s' Desc: '%s'/'%s' GameTime: %3.2f", CurrentWeatherName.c_str(), Current[0]->m_identifier.c_str(), Current[1]->m_identifier.c_str(), fGameTime);
#endif
}

IC bool lb_env_pred(const CEnvDescriptor* x, float val)
{
    return x->exec_time < val;
}

void CEnvironment::SelectEnv(EnvVec* envs, CEnvDescriptor*& e, float gt)
{
    EnvIt env = std::lower_bound(envs->begin(), envs->end(), gt, lb_env_pred);
    if (env == envs->end())
    {
        e = envs->front();
    }
    else
    {
        e = *env;
    }
}

void CEnvironment::SelectEnvs(EnvVec* envs, CEnvDescriptor*& e0, CEnvDescriptor*& e1, float gt)
{
    EnvIt env = std::lower_bound(envs->begin(), envs->end(), gt, lb_env_pred);
    if (env == envs->end())
    {
        e0 = *(envs->end() - 1);
        e1 = envs->front();
    }
    else
    {
        e1 = *env;
        if (env == envs->begin())
            e0 = *(envs->end() - 1);
        else
            e0 = *(env - 1);
    }
}

void CEnvironment::SelectEnvs(float gt)
{
    VERIFY(CurrentWeather);
    if ((Current[0] == Current[1]) && (Current[0] == 0))
    {
        VERIFY(!bWFX);
        // first or forced start
        SelectEnvs(CurrentWeather, Current[0], Current[1], gt);
    }
    else
    {
        bool bSelect = false;
        if (Current[0]->exec_time > Current[1]->exec_time)
        {
            // terminator
            bSelect = (gt > Current[1]->exec_time) && (gt < Current[0]->exec_time);
        }
        else
        {
            bSelect = (gt > Current[1]->exec_time);
        }
        if (bSelect)
        {
            Current[0] = Current[1];
            SelectEnv(CurrentWeather, Current[1], gt);
#ifdef WEATHER_LOGGING
            Msg("Weather: '%s' Desc: '%s' Time: %3.2f/%3.2f", CurrentWeatherName.c_str(), Current[1]->m_identifier.c_str(), Current[1]->exec_time, fGameTime);
#endif
        }
    }
}

int get_ref_count(IUnknown* ii)
{
    if (ii)
    {
        ii->AddRef();
        return ii->Release();
    }
    else
        return 0;
}

void CEnvironment::lerp(float& current_weight)
{
    if (bWFX && (wfx_time <= 0.f))
        StopWFX();

    SelectEnvs(fGameTime);
    VERIFY(Current[0] && Current[1]);

    current_weight = TimeWeight(fGameTime, Current[0]->exec_time, Current[1]->exec_time);
    // modifiers
    CEnvModifier EM;
    EM.far_plane = 0;
    EM.fog_color.set(0, 0, 0);
    EM.fog_density = 0;
    EM.ambient.set(0, 0, 0);
    EM.sky_color.set(0, 0, 0);
    EM.hemi_color.set(0, 0, 0);
    EM.use_flags.zero();

    Fvector view = Device.vCameraPosition;
    float mpower = 0;
    for (xr_vector<CEnvModifier>::iterator mit = Modifiers.begin(); mit != Modifiers.end(); mit++)
        mpower += EM.sum(*mit, view);

    // final lerp
    if (!m_paused)
        CurrentEnv->lerp(this, *Current[0], *Current[1], current_weight, EM, mpower);

    //Msg("Puddles amount: %f", wetness_factor);
}

void CEnvironment::set_lerp(float current_weight)
{
    if (!Current[0] || !Current[1])
        return;

    float t0 = Current[0]->exec_time;
    float t1 = Current[1]->exec_time;

    clamp(current_weight, 0.f, 1.f);

    // Preserve the interval length between descriptors
    float interval_length;

    if (t0 > t1)
    {
        // Wrapped time range
        interval_length = (DAY_LENGTH - t0) + t1;
    }
    else
    {
        // Normal time range
        interval_length = t1 - t0;
    }

    if (fis_zero(interval_length, EPS))
        return;

    // Position Current[0] such that fGameTime falls at current_weight position
    float new_t0 = NormalizeTime(fGameTime - current_weight * interval_length);
    float new_t1 = NormalizeTime(new_t0 + interval_length);

    Current[0]->exec_time = new_t0;
    Current[1]->exec_time = new_t1;
}

void CEnvironment::OnFrame()
{
    PROF_EVENT("CEnvironment::OnFrame", PROF_CAT(Scene));
#ifdef _EDITOR
    SetGameTime(fGameTime + Device.fTimeDelta * fTimeFactor, fTimeFactor);
    if (fsimilar(ed_to_time, DAY_LENGTH) && fsimilar(ed_from_time, 0.f))
    {
        if (fGameTime > DAY_LENGTH)
            fGameTime -= DAY_LENGTH;
    }
    else
    {
        if (fGameTime > ed_to_time)
        {
            fGameTime = fGameTime - ed_to_time + ed_from_time;
            Current[0] = Current[1] = 0;
        }
        if (fGameTime < ed_from_time)
        {
            fGameTime = ed_from_time;
            Current[0] = Current[1] = 0;
        }
    }
    if (!psDeviceFlags.is(rsEnvironment))
        return;
#else
    if (!g_pGameLevel)
        return;
#endif

    // Min wind velocity. [ ps_ssfx_wind_trees.w 0 ~ 1 ]
    float WindVel = _max(CurrentEnv->wind_velocity, ps_ssfx_wind_trees.w * 1000);

    // Limit min at 200 to avoid slow-mo at extremly low speed.
    WindVel = _max(WindVel, 200) * 0.001f;

    float WindDir = -CurrentEnv->wind_direction + PI_DIV_2;
    Fvector2 WDir = {_cos(WindDir), _sin(WindDir)};

    wind_anim.x += WindVel * WDir.x * Device.fTimeDelta;
    wind_anim.y += WindVel * WDir.y * Device.fTimeDelta;
    wind_anim.z += clampr(WindVel * 1.33f, 0.0f, 1.0f) * Device.fTimeDelta;
    wind_anim.w += 1.0f * Device.fTimeDelta;

    // if (pInput->iGetAsyncKeyState(DIK_O)) SetWeatherFX("surge_day");
    float current_weight;
    lerp(current_weight);

    // Igor. Dynamic sun position.
    //AVO: allow sun to move as defined in configs
#ifdef DYNAMIC_SUN_MOVEMENT
    if (!::Render->is_sun_static() && fGameTime > 18000.f && fGameTime < 79000.f)
        calculate_dynamic_sun_dir();
#endif
    //-AVO

#ifndef MASTER_GOLD
    if (CurrentEnv->sun_dir.y > 0)
    {
        Log("CurrentEnv->sun_dir", CurrentEnv->sun_dir);
        // Log("current_weight", current_weight);
        // Log("mpower", mpower);

        Log("Current[0]->sun_dir", Current[0]->sun_dir);
        Log("Current[1]->sun_dir", Current[1]->sun_dir);
    }
    VERIFY2(CurrentEnv->sun_dir.y < 0, "Invalid sun direction settings in lerp");
#endif // #ifndef MASTER_GOLD

    PerlinNoise1D->SetFrequency(wind_gust_factor * MAX_NOISE_FREQ);
    wind_strength_factor = clampr(PerlinNoise1D->GetContinious(Device.fTimeGlobal) + 0.5f, 0.f, 1.f);

    shared_str l_id;
    shared_str t_id;
    if (m_paused)
    {
        l_id = CurrentEnv->lens_flare_id;
        t_id = CurrentEnv->tb_id;
    }
    else
    {
        calculate_config_sun_dir();
        l_id = (current_weight < 0.5f) ? Current[0]->lens_flare_id : Current[1]->lens_flare_id;
        t_id = (current_weight < 0.5f) ? Current[0]->tb_id : Current[1]->tb_id;
    }

    eff_LensFlare->OnFrame(l_id);
    eff_Thunderbolt->OnFrame(t_id, CurrentEnv->bolt_period, CurrentEnv->bolt_duration);
    eff_Rain->OnFrame();

#ifndef _EDITOR
    if (ShaderBus::declared(bus_sun_los) && g_pGameLevel && g_pGameLevel->bReady)
    {
        // a triangle cached on another level is not geometry here
        const shared_str level = g_pGameLevel->name();
        LPCSTR level_name = level.size() ? level.c_str() : "";
        if (xr_strcmp(bus_sun_level, level_name))
        {
            xr_strcpy(bus_sun_level, level_name);
            bus_sun_cache = collide::ray_cache();
        }
        Fvector to_sun;
        to_sun.set(CurrentEnv->sun_dir).invert().normalize();
        const BOOL blocked = g_pGameLevel->ObjectSpace.RayTest(Device.vCameraPosition, to_sun, 500.f, collide::rqtBoth,
                                                               &bus_sun_cache, g_pGameLevel->CurrentViewEntity());
        ShaderBus::set(bus_sun_los, blocked ? 0.f : 1.f, 0.f, 0.f, 0.f);
    }
    if (ShaderBus::declared(bus_sky_open))
        ShaderBus::set(bus_sky_open, eff_Rain->GetRainHemi(), 0.f, 0.f, 0.f);
#endif

    // ******************** Environment params (setting)
    m_pRender->OnFrame(*this);
}

void CEnvironment::calculate_config_sun_dir()
{
    float current_time = fGameTime / (DAY_LENGTH / 24);
    int weather_time = floor(current_time);
    float s_weight = current_time - weather_time;

    float real_sun_alt, real_sun_long;
    float s_alt = sun_hp[weather_time].x;
    float s_long = sun_hp[weather_time].y;

    if (s_weight > 0)
    {
        int next_hour = weather_time == 23 ? 0 : weather_time + 1;
        float s_alt2 = sun_hp[next_hour].x;
        float s_long2 = sun_hp[next_hour].y;

        real_sun_alt = _lerp(s_alt, s_alt2, s_weight);
        real_sun_long = _lerp(s_long, s_long2, s_weight);
    }
    else
    {
        real_sun_alt = s_alt;
        real_sun_long = s_long;
    }

    R_ASSERT(_valid(real_sun_alt));
    R_ASSERT(_valid(real_sun_long));

    CurrentEnv->sun_dir.setHP(
        deg2rad(real_sun_alt),
        deg2rad(real_sun_long));

    R_ASSERT(_valid(CurrentEnv->sun_dir));
}

void CEnvironment::calculate_dynamic_sun_dir()
{
    float g = (360.0f / 365.25f) * (180.0f + fGameTime / DAY_LENGTH);

    g = deg2rad(g);

    // Declination
    float D = 0.396372f - 22.91327f * _cos(g) + 4.02543f * _sin(g) - 0.387205f * _cos(2 * g) +
              0.051967f * _sin(2 * g) - 0.154527f * _cos(3 * g) + 0.084798f * _sin(3 * g);

    // Now calculate the time correction for solar angle:
    float TC = 0.004297f + 0.107029f * _cos(g) - 1.837877f * _sin(g) - 0.837378f * _cos(2 * g) -
               2.340475f * _sin(2 * g);

    // IN degrees
    float Longitude = -30.4f;

    float SHA = (fGameTime / (DAY_LENGTH / 24) - 12) * 15 + Longitude + TC;

    // Need this to correctly determine SHA sign
    if (SHA > 180)
        SHA -= 360;
    if (SHA < -180)
        SHA += 360;

    // IN degrees
    float const Latitude = 50.27f;
    float const LatitudeR = deg2rad(Latitude);

    // Now we can calculate the Sun Zenith Angle (SZA):
    float cosSZA = _sin(LatitudeR) * _sin(deg2rad(D)) + _cos(LatitudeR) *
                                                            _cos(deg2rad(D)) * _cos(deg2rad(SHA));

    clamp(cosSZA, -1.0f, 1.0f);

    float SZA = acosf(cosSZA);
    float SEA = PI / 2 - SZA;

    // To finish we will calculate the Azimuth Angle (AZ):
    float cosAZ = 0.f;
    float const sin_SZA = _sin(SZA);
    float const cos_Latitude = _cos(LatitudeR);
    float const sin_SZA_X_cos_Latitude = sin_SZA * cos_Latitude;
    if (!fis_zero(sin_SZA_X_cos_Latitude))
        cosAZ = (_sin(deg2rad(D)) - _sin(LatitudeR) * _cos(SZA)) / sin_SZA_X_cos_Latitude;

    clamp(cosAZ, -1.0f, 1.0f);
    float AZ = acosf(cosAZ) + PI; // AVO: sun direction fix

    const Fvector2 minAngle = Fvector2().set(deg2rad(1.0f), deg2rad(3.0f));

    if (SEA < minAngle.x)
        SEA = minAngle.x;

    float fSunBlend = (SEA - minAngle.x) / (minAngle.y - minAngle.x);
    clamp(fSunBlend, 0.0f, 1.0f);

    SEA = -SEA;

    if (SHA < 0)
        AZ = 2 * PI - AZ;

    R_ASSERT(_valid(AZ));
    R_ASSERT(_valid(SEA));
    CurrentEnv->sun_dir.setHP(AZ, SEA);
    R_ASSERT(_valid(CurrentEnv->sun_dir));
    CurrentEnv->sun_color.mul(fSunBlend);
}

void CEnvironment::create_mixer()
{
    VERIFY(!CurrentEnv);
    CurrentEnv = xr_new<CEnvDescriptorMixer>("00:00:00");
}

void CEnvironment::destroy_mixer()
{
    xr_delete(CurrentEnv);
}

SThunderboltDesc* CEnvironment::thunderbolt_description(CInifile& config, shared_str const& section)
{
    SThunderboltDesc* result = xr_new<SThunderboltDesc>();
    result->load(config, section);
    return (result);
}

SThunderboltCollection* CEnvironment::thunderbolt_collection(CInifile* pIni, CInifile* thunderbolts, LPCSTR section)
{
    SThunderboltCollection* result = xr_new<SThunderboltCollection>();
    result->load(pIni, thunderbolts, section);
    return (result);
}

SThunderboltCollection* CEnvironment::thunderbolt_collection(xr_vector<SThunderboltCollection*>& collection,
                                                             shared_str const& id)
{
    typedef xr_vector<SThunderboltCollection*> Container;
    Container::iterator i = collection.begin();
    Container::iterator e = collection.end();
    for (; i != e; ++i)
        if ((*i)->section == id)
            return (*i);

    NODEFAULT;
#ifdef DEBUG
    return (0);
#endif // #ifdef DEBUG
}

CLensFlareDescriptor* CEnvironment::add_flare(xr_vector<CLensFlareDescriptor*>& collection, shared_str const& id)
{
    typedef xr_vector<CLensFlareDescriptor*> Flares;

    Flares::const_iterator i = collection.begin();
    Flares::const_iterator e = collection.end();
    for (; i != e; ++i)
    {
        if ((*i)->section == id)
            return (*i);
    }

    CLensFlareDescriptor* result = xr_new<CLensFlareDescriptor>();
    result->load(m_suns_config, id.c_str());
    collection.push_back(result);
    return (result);
}
