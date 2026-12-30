#include "stdafx.h"
#pragma hdrstop

#pragma warning(push)
#pragma warning(disable : 4995)
#include <d3dx9.h>
#pragma warning(pop)

#include "ResourceManager.h"
#include "blenders\Blender_Recorder.h"
#include "blenders\Blender.h"

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"
#include "../../xrEngine/shader_bus.h"

#include "dxRenderDeviceRender.h"

// matrices
#define BIND_DECLARE(xf)                                      \
    class cl_xform_##xf : public R_constant_setup             \
    {                                                         \
        virtual void setup(CBackend& cmd_list, R_constant* C) \
        {                                                     \
            cmd_list.xforms.set_c_##xf(C);                    \
        }                                                     \
    };                                                        \
    static cl_xform_##xf binder_##xf
BIND_DECLARE(w);
BIND_DECLARE(invw);
BIND_DECLARE(v);
BIND_DECLARE(p);
BIND_DECLARE(wv);
BIND_DECLARE(vp);
BIND_DECLARE(wvp);

BIND_DECLARE(v_prev);
BIND_DECLARE(p_prev);
BIND_DECLARE(wv_prev);
BIND_DECLARE(vp_prev);
BIND_DECLARE(wvp_prev);

#define DECLARE_TREE_BIND(c)                                  \
    class cl_tree_##c : public R_constant_setup               \
    {                                                         \
        virtual void setup(CBackend& cmd_list, R_constant* C) \
        {                                                     \
            cmd_list.tree.set_c_##c(C);                       \
        }                                                     \
    };                                                        \
    static cl_tree_##c tree_binder_##c

DECLARE_TREE_BIND(m_xform_v);
DECLARE_TREE_BIND(m_xform);
DECLARE_TREE_BIND(consts);
DECLARE_TREE_BIND(wave);
DECLARE_TREE_BIND(wind);
DECLARE_TREE_BIND(c_scale);
DECLARE_TREE_BIND(c_bias);
DECLARE_TREE_BIND(c_sun);

class cl_hemi_cube_pos_faces : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.hemi.set_c_pos_faces(C);
    }
};

static cl_hemi_cube_pos_faces binder_hemi_cube_pos_faces;

class cl_hemi_cube_neg_faces : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.hemi.set_c_neg_faces(C);
    }
};

static cl_hemi_cube_neg_faces binder_hemi_cube_neg_faces;

class cl_material : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.hemi.set_c_material(C);
    }
};

static cl_material binder_material;

class cl_texgen : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fmatrix mTexgen;

#if defined(USE_DX10) || defined(USE_DX11)
        Fmatrix mTexelAdjust =
            {
                0.5f, 0.0f, 0.0f, 0.0f,
                0.0f, -0.5f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f,
                0.5f, 0.5f, 0.0f, 1.0f};
#else  //	USE_DX10
        float _w = float(RDEVICE.dwWidth);
        float _h = float(RDEVICE.dwHeight);
        float o_w = (.5f / _w);
        float o_h = (.5f / _h);
        Fmatrix mTexelAdjust =
            {
                0.5f, 0.0f, 0.0f, 0.0f,
                0.0f, -0.5f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f,
                0.5f + o_w, 0.5f + o_h, 0.0f, 1.0f};
#endif //	USE_DX10

        mTexgen.mul(mTexelAdjust, cmd_list.xforms.m_wvp);

        cmd_list.set_c(C, mTexgen);
    }
};

static cl_texgen binder_texgen;

class cl_VPtexgen : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fmatrix mTexgen;

#if defined(USE_DX10) || defined(USE_DX11)
        Fmatrix mTexelAdjust =
            {
                0.5f, 0.0f, 0.0f, 0.0f,
                0.0f, -0.5f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f,
                0.5f, 0.5f, 0.0f, 1.0f};
#else  //	USE_DX10
        float _w = float(RDEVICE.dwWidth);
        float _h = float(RDEVICE.dwHeight);
        float o_w = (.5f / _w);
        float o_h = (.5f / _h);
        Fmatrix mTexelAdjust =
            {
                0.5f, 0.0f, 0.0f, 0.0f,
                0.0f, -0.5f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f,
                0.5f + o_w, 0.5f + o_h, 0.0f, 1.0f};
#endif //	USE_DX10

        mTexgen.mul(mTexelAdjust, cmd_list.xforms.m_vp);

        cmd_list.set_c(C, mTexgen);
    }
};

static cl_VPtexgen binder_VPtexgen;

// fog
#ifndef _EDITOR
static Fvector4 view_fog_plane(const Fmatrix& M, float near_plane, float far_plane)
{
    Fvector4 plane;
    plane.x = -(M._14 + M._13);
    plane.y = -(M._24 + M._23);
    plane.z = -(M._34 + M._33);
    plane.w = -(M._44 + M._43);
    plane.mul(-1.f / _sqrt(_sqr(plane.x) + _sqr(plane.y) + _sqr(plane.z)));
    const float scale = 1.f / (far_plane - near_plane);
    return {-plane.x * scale, -plane.y * scale, -plane.z * scale, 1 - (plane.w - near_plane) * scale};
}

class cl_fog_plane : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        const auto& env = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, view_fog_plane(Device.mFullTransform, env.fog_near, env.fog_far));
    }
};

static cl_fog_plane binder_fog_plane;

// fog-params
class cl_fog_params : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        // Near/Far
        float n = g_pGamePersistent->Environment().CurrentEnv->fog_near;
        float f = g_pGamePersistent->Environment().CurrentEnv->fog_far;
        float r = 1 / (f - n);
        cmd_list.set_c(C, -n * r, n, f, r);
    }
};

static cl_fog_params binder_fog_params;

// fog-color
class cl_fog_color : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, desc.fog_color.x, desc.fog_color.y, desc.fog_color.z, desc.fog_density);
    }
};

static cl_fog_color binder_fog_color;

static class cl_wind_params : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, E.wind_direction, E.wind_velocity, 0.0f, 0.0f);
    }
} binder_wind_params;

#endif

// times
class cl_times : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float t = RDEVICE.fTimeGlobal;
        cmd_list.set_c(C, t, t * 10, t / 10, _sin(t));
    }
};

static cl_times binder_times;

// game time
class cl_game_times : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float t = g_pGamePersistent->Environment().GetGameTime();
        cmd_list.set_c(C, t, t / DAY_LENGTH, t / (DAY_LENGTH / 24), floor(t / (DAY_LENGTH / 24)));
    }
};

static cl_game_times binder_game_times;

// eye-params
class cl_eye_P : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector& V = RDEVICE.vCameraPosition;
        cmd_list.set_c(C, V.x, V.y, V.z, 1);
    }
};
static cl_eye_P binder_eye_P;

// interpolated eye position (crookr scope parallax)
// We can improve this by clamping the magnitude of the travel here instead of in-shader.
// it would fix the issue with the fog "sticking" when moving too far off center
extern float scope_fog_interp;
extern float scope_fog_travel;
class cl_eye_PL : public R_constant_setup
{
    Fvector tV;
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector& V = RDEVICE.vCameraPosition;
        tV = tV.lerp(tV, V, scope_fog_interp);

        cmd_list.set_c(C, tV.x, tV.y, tV.z, 1);
    }
};
static cl_eye_PL binder_eye_PL;

// eye-params
class cl_eye_D : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector& V = RDEVICE.vCameraDirection;
        cmd_list.set_c(C, V.x, V.y, V.z, 0);
    }
};
static cl_eye_D binder_eye_D;

// interpolated eye direction (crookr scope parallax)
class cl_eye_DL : public R_constant_setup
{
    Fvector tV;
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector& V = RDEVICE.vCameraDirection;
        tV = tV.lerp(tV, V, scope_fog_interp);

        cmd_list.set_c(C, tV.x, tV.y, tV.z, 0);
    }
};
static cl_eye_DL binder_eye_DL;

// eye-params
class cl_eye_N : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector& V = RDEVICE.vCameraTop;
        cmd_list.set_c(C, V.x, V.y, V.z, 0);
    }
};

static cl_eye_N binder_eye_N;

// fake scope params (crookr)
extern float scope_outerblur;
extern float scope_innerblur;
extern float scope_scrollpower;
extern float scope_brightness;
class cl_fakescope_params : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, scope_scrollpower, scope_innerblur, scope_outerblur, scope_brightness);
    }
};
static cl_fakescope_params binder_fakescope_params;

extern float scope_ca;
extern float scope_fog_attack;
extern float scope_fog_mattack;
//extern float scope_fog_travel;
class cl_fakescope_ca : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, scope_ca, scope_fog_attack, scope_fog_mattack, scope_fog_travel);
    }
};
static cl_fakescope_ca binder_fakescope_ca;

extern float scope_radius;
extern float scope_fog_radius;
extern float scope_fog_sharp;
//extern float scope_drift_amount;
class cl_fakescope_params3 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, scope_radius, scope_fog_radius, scope_fog_sharp, 0.0f);
    }
};
static cl_fakescope_params3 binder_fakescope_params3;

// Mark Switch
extern int ps_markswitch_current;
extern int ps_markswitch_count;
extern Fvector4 ps_markswitch_color;

static class markswitch_current : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_markswitch_current, 0, 0, 0);
    }
} markswitch_current;

static class markswitch_count : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_markswitch_count, 0, 0, 0);
    }
} markswitch_count;

static class markswitch_color : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_markswitch_color.x, ps_markswitch_color.y, ps_markswitch_color.z, ps_markswitch_color.w);
    }
} markswitch_color;

// Shader 3D Scopes
extern Fvector4 ps_s3ds_param_1;
extern Fvector4 ps_s3ds_param_2;
extern Fvector4 ps_s3ds_param_3;
extern Fvector4 ps_s3ds_param_4;

static class s3ds_param_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_s3ds_param_1.x, ps_s3ds_param_1.y, ps_s3ds_param_1.z, ps_s3ds_param_1.w);
    }
} s3ds_param_1;

static class s3ds_param_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_s3ds_param_2.x, ps_s3ds_param_2.y, ps_s3ds_param_2.z, ps_s3ds_param_2.w);
    }
} s3ds_param_2;

static class s3ds_param_3 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_s3ds_param_3.x, ps_s3ds_param_3.y, ps_s3ds_param_3.z, ps_s3ds_param_3.w);
    }
} s3ds_param_3;

static class s3ds_param_4 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_s3ds_param_4.x, ps_s3ds_param_4.y, ps_s3ds_param_4.z, ps_s3ds_param_4.w);
    }
} s3ds_param_4;

// Reflex Sights
extern Fvector4 ps_reflex_param;

static class reflex_param : public R_constant_setup
{
    void setup(CBackend& cmd_list, R_constant* C) override
    {
        cmd_list.set_c(C, ps_reflex_param.x, ps_reflex_param.y, ps_reflex_param.z, ps_reflex_param.w);
    }
} reflex_param;

//--DSR-- SilencerOverheat_start
static class cl_silencer_glowing : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.hemi.set_c_glowing(C);
    }
} binder_silencer_glowing;
//--DSR-- SilencerOverheat_end

//--DSR-- HeatVision_start
extern float heat_vision_mode;
extern Fvector4 heat_vision_steps;
extern Fvector4 heat_vision_blurring;
extern Fvector4 heat_vision_args_1;
extern Fvector4 heat_vision_args_2;

static class cl_heatvision_hotness : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.hemi.set_c_hotness(C);
    }
} binder_heatvision_hotness;

static class cl_heatvision_steps : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_r2_heatvision, heat_vision_steps.x, heat_vision_steps.y, heat_vision_steps.z);
    }
} binder_heatvision_params1;

static class cl_heatvision_blurring : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, heat_vision_blurring.x, heat_vision_blurring.y, heat_vision_blurring.z, heat_vision_mode);
    }
} binder_heatvision_params2;

static class cl_heatvision_args1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, heat_vision_args_1.x, heat_vision_args_1.y, heat_vision_args_1.z, heat_vision_args_1.w);
    }
} binder_heatvision_args1;

static class cl_heatvision_args2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, heat_vision_args_2.x, heat_vision_args_2.y, heat_vision_args_2.z, heat_vision_args_2.w);
    }
} binder_heatvision_args2;

//--DSR-- HeatVision_end

#ifndef _EDITOR
// D-Light0
class cl_sun0_color : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
#if RENDER == R_R1 //Lumscale control for R1
        cmd_list.set_c(C, desc.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x, desc.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y, desc.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z, 0);
#else
        cmd_list.set_c(C, desc.sun_color.x, desc.sun_color.y, desc.sun_color.z, 0);
#endif
    }
};

static cl_sun0_color binder_sun0_color;

class cl_sun0_dir_w : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, desc.sun_dir.x, desc.sun_dir.y, desc.sun_dir.z, 0);
    }
};

static cl_sun0_dir_w binder_sun0_dir_w;

class cl_sun0_dir_e : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector D;
        CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
        Device.mView.transform_dir(D, desc.sun_dir);
        D.normalize();
        cmd_list.set_c(C, D.x, D.y, D.z, 0);
    }
};

static cl_sun0_dir_e binder_sun0_dir_e;

//
class cl_amb_color : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptorMixer& desc = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, desc.ambient.x, desc.ambient.y, desc.ambient.z, desc.weight);
    }
};

static cl_amb_color binder_amb_color;

class cl_hemi_color : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, desc.hemi_color.x, desc.hemi_color.y, desc.hemi_color.z, desc.hemi_color.w);
    }
};

static cl_hemi_color binder_hemi_color;

class cl_sky_color : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
        cmd_list.set_c(C, desc.sky_color.x, desc.sky_color.y, desc.sky_color.z, desc.sky_rotation);
    }
};
static cl_sky_color binder_sky_color;
#endif

static class cl_screen_res : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, (float)RDEVICE.dwWidth, (float)RDEVICE.dwHeight, 1.0f / (float)RDEVICE.dwWidth,
                       1.0f / (float)RDEVICE.dwHeight);
    }
} binder_screen_res;

static class cl_screen_params : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float fov = float(Device.fFOV);
        float aspect = float(Device.fASPECT);
        cmd_list.set_c(C, fov, aspect, tan(deg2rad(fov) / 2), g_pGamePersistent->Environment().CurrentEnv->far_plane * 0.75f);
    }
};

static cl_screen_params binder_screen_params;

static class cl_hud_params : public R_constant_setup //--#SM+#--
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, g_pGamePersistent->m_pGShaderConstants->hud_params);
    }
} binder_hud_params;

static class cl_hud_fov_params : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, g_pGamePersistent->m_pGShaderConstants->hud_fov_params);
    }
} binder_hud_fov_params;

static class cl_script_params : public R_constant_setup //--#SM+#--
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, g_pGamePersistent->m_pGShaderConstants->m_script_params);
    }
} binder_script_params;

static class cl_blend_mode : public R_constant_setup //--#SM+#--
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, g_pGamePersistent->m_pGShaderConstants->m_blender_mode);
    }
} binder_blend_mode;

static class cl_rain_params : public R_constant_setup
{
    u32 marker;
    Fvector4 result;

    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float rainDensity = g_pGamePersistent->Environment().CurrentEnv->rain_density;
        float rainWetness = g_pGamePersistent->Environment().wetness_factor;

        cmd_list.set_c(C, rainDensity, rainWetness, 0.0f, 0.0f);
    }
} binder_rain_params;

static class cl_actor_params : public R_constant_setup
{
    u32 marker;
    Fvector4 result;

    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float actorHealth = g_pGamePersistent->actor_data.health;
        float actorStamina = g_pGamePersistent->actor_data.stamina;
        float actorBleeding = g_pGamePersistent->actor_data.bleeding;
        int actorHelmet = g_pGamePersistent->actor_data.helmet;

        cmd_list.set_c(C, actorHealth, actorStamina, actorBleeding, actorHelmet);
    }
} binder_actor_data;

static class cl_inv_v : public R_constant_setup
{
    u32 marker;

    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
#if RENDER == R_R4
        cmd_list.set_c(C, cmd_list.early_static ? RImplementation.early.camera->inv_view : Device.mInvView);
#else
        cmd_list.set_c(C, Device.mInvView);
#endif
    }
} binder_inv_v;

static class pp_image_corrections : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_r2_img_exposure, ps_r2_img_gamma, ps_r2_img_saturation, 1);
    }
} pp_image_corrections;

static class pp_color_grading : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_r2_img_cg.x, ps_r2_img_cg.y, ps_r2_img_cg.z, 1);
    }
} pp_color_grading;

static class cl_pda_params : public R_constant_setup
{
    u32 marker;
    Fvector4 result;

    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float pda_factor = g_pGamePersistent->pda_shader_data.pda_display_factor;
        float pda_psy_factor = g_pGamePersistent->pda_shader_data.pda_psy_influence;
        float pda_display_brightness = g_pGamePersistent->pda_shader_data.pda_displaybrightness;
        cmd_list.set_c(C, pda_factor, pda_psy_factor, pda_display_brightness, 0.0f);
    }

} binder_pda_params;

static class cl_near_far_plane : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        float nearPlane = float(VIEWPORT_NEAR);
        float farPlane = g_pGamePersistent->Environment().CurrentEnv->far_plane;
        cmd_list.set_c(C, nearPlane, farPlane, 0, 0);
    }
} binder_near_far_plane;

// Screen Space Shaders Stuff
extern Fvector4 ps_ssfx_flowmap_setup;
extern Fvector4 ps_ssfx_ice;
extern Fvector4 ps_ssfx_ice_color_close;
extern Fvector3 ps_ssfx_ice_color_far;

extern Fvector4 ps_ssfx_dev_1;
extern Fvector4 ps_ssfx_dev_2;
extern Fvector4 ps_ssfx_dev_3;

extern Fvector4 ps_ssfx_floravariation;
extern Fvector4 ps_ssfx_fog;
extern Fvector4 ps_ssfx_motionblur;

extern Fvector4 ps_ssfx_pom;
extern Fvector4 ps_ssfx_terrain_pom;

extern Fvector4 ps_ssfx_bloom_1;
extern Fvector4 ps_ssfx_bloom_2;
extern Fvector4 ps_ssfx_il_setup1;

extern float ps_ssfx_hud_hemi;
extern Fvector4 ps_ssfx_il;
extern Fvector4 ps_ssfx_il_setup1;
extern Fvector4 ps_ssfx_ao;
extern Fvector4 ps_ssfx_ao_setup1;
extern Fvector4 ps_ssfx_water;
extern Fvector4 ps_ssfx_water_setup1;
extern Fvector4 ps_ssfx_water_setup2;

extern Fvector4 ps_ssfx_volumetric;
extern Fvector4 ps_ssfx_ssr_2;
extern Fvector4 ps_ssfx_terrain_offset;

extern Fvector3 ps_ssfx_shadow_bias;
extern Fvector4 ps_ssfx_lut;
extern Fvector4 ps_ssfx_wind_grass;
extern Fvector4 ps_ssfx_wind_trees;

extern Fvector4 ps_ssfx_florafixes_1;
extern Fvector4 ps_ssfx_florafixes_2;

extern float ps_ssfx_gloss_factor;
extern Fvector3 ps_ssfx_gloss_minmax;

extern Fvector4 ps_ssfx_wetsurfaces_1;
extern Fvector4 ps_ssfx_wetsurfaces_2;

extern int ps_ssfx_is_underground;
extern Fvector4 ps_ssfx_lightsetup_1;
extern Fvector4 ps_ssfx_hud_drops_1;
extern Fvector4 ps_ssfx_hud_drops_2;
extern Fvector4 ps_ssfx_blood_decals;
extern Fvector4 ps_ssfx_wpn_dof_1;
extern float ps_ssfx_wpn_dof_2;

//Sneaky debug stuff
extern Fvector4 ps_dev_param_1;
extern Fvector4 ps_dev_param_2;
extern Fvector4 ps_dev_param_3;
extern Fvector4 ps_dev_param_4;
extern Fvector4 ps_dev_param_5;
extern Fvector4 ps_dev_param_6;
extern Fvector4 ps_dev_param_7;
extern Fvector4 ps_dev_param_8;

static class dev_param_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_1.x, ps_dev_param_1.y, ps_dev_param_1.z, ps_dev_param_1.w);
    }
} dev_param_1;

static class dev_param_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_2.x, ps_dev_param_2.y, ps_dev_param_2.z, ps_dev_param_2.w);
    }
} dev_param_2;

static class dev_param_3 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_3.x, ps_dev_param_3.y, ps_dev_param_3.z, ps_dev_param_3.w);
    }
} dev_param_3;

static class dev_param_4 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_4.x, ps_dev_param_4.y, ps_dev_param_4.z, ps_dev_param_4.w);
    }
} dev_param_4;

static class dev_param_5 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_5.x, ps_dev_param_5.y, ps_dev_param_5.z, ps_dev_param_5.w);
    }
} dev_param_5;

static class dev_param_6 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_6.x, ps_dev_param_6.y, ps_dev_param_6.z, ps_dev_param_6.w);
    }
} dev_param_6;

static class dev_param_7 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_7.x, ps_dev_param_7.y, ps_dev_param_7.z, ps_dev_param_7.w);
    }
} dev_param_7;

static class dev_param_8 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_dev_param_8.x, ps_dev_param_8.y, ps_dev_param_8.z, ps_dev_param_8.w);
    }
} dev_param_8;

static class ssfx_wpn_dof_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_wpn_dof_1.x, ps_ssfx_wpn_dof_1.y, ps_ssfx_wpn_dof_1.z, ps_ssfx_wpn_dof_1.w);
    }
} ssfx_wpn_dof_1;

static class ssfx_wpn_dof_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_wpn_dof_2, 0, 0, 0);
    }
} ssfx_wpn_dof_2;

static class ssfx_blood_decals : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_blood_decals);
    }
} ssfx_blood_decals;

static class ssfx_hud_drops_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_hud_drops_1);
    }
} ssfx_hud_drops_1;

static class ssfx_hud_drops_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_hud_drops_2);
    }
} ssfx_hud_drops_2;

static class ssfx_lightsetup_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_lightsetup_1);
    }
} ssfx_lightsetup_1;

static class ssfx_is_underground : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_is_underground, 0, 0, 0);
    }
} ssfx_is_underground;

static class ssfx_wetsurfaces_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_wetsurfaces_1);
    }
} ssfx_wetsurfaces_1;

static class ssfx_wetsurfaces_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_wetsurfaces_2);
    }
} ssfx_wetsurfaces_2;

static class ssfx_gloss : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_gloss_minmax.x, ps_ssfx_gloss_minmax.y, ps_ssfx_gloss_factor, 0);
    }
} ssfx_gloss;

static class ssfx_florafixes_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_florafixes_1);
    }
} ssfx_florafixes_1;

static class ssfx_florafixes_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_florafixes_2);
    }
} ssfx_florafixes_2;

static class ssfx_wind_grass : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_wind_grass);
    }
} ssfx_wind_grass;

static class ssfx_wind_trees : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_wind_trees);
    }
} ssfx_wind_trees;

static class ssfx_wind_anim : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, g_pGamePersistent->Environment().wind_anim);
    }
} ssfx_wind_anim;

static class ssfx_wind_anim_prev : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, Device.wind_anim_prev);
    }
} ssfx_wind_anim_prev;

static class ssfx_lut : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_lut);
    }
} ssfx_lut;

static class ssfx_shadow_bias : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_shadow_bias.x, ps_ssfx_shadow_bias.y, 0, 0);
    }
} ssfx_shadow_bias;

static class ssfx_terrain_offset : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_terrain_offset);
    }
} ssfx_terrain_offset;

static class ssfx_ssr_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_ssr_2);
    }
} ssfx_ssr_2;

static class ssfx_volumetric : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_volumetric);
    }
} ssfx_volumetric;

static class ssfx_water : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_water);
    }
} ssfx_water;

static class ssfx_water_setup1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_water_setup1);
    }
} ssfx_water_setup1;

static class ssfx_water_setup2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_water_setup2);
    }
} ssfx_water_setup2;

static class ssfx_ao : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_ao);
    }
} ssfx_ao;

static class ssfx_ao_setup1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_ao_setup1);
    }
} ssfx_ao_setup1;

static class ssfx_il : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_il);
    }
} ssfx_il;

static class ssfx_il_setup1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_il_setup1);
    }
} ssfx_il_setup1;

static class ssfx_hud_hemi : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_hud_hemi, 0, 0, 0);
    }
} ssfx_hud_hemi;

static class ssfx_issvp : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, Device.m_SecondViewport.IsSVPFrame(), 0, 0, 0);
    }
} ssfx_issvp;

static class ssfx_bloom_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        Fvector4 BloomSetup = {0, 0, 0, 0};
        if (ps_ssfx_bloom_use_presets)
        {
            BloomSetup.x = g_pGamePersistent->Environment().CurrentEnv->bloom_threshold;
            BloomSetup.y = g_pGamePersistent->Environment().CurrentEnv->bloom_exposure;
            BloomSetup.w = g_pGamePersistent->Environment().CurrentEnv->bloom_sky_intensity;
        }
        else
        {
            BloomSetup.x = ps_ssfx_bloom_1.x;
            BloomSetup.y = ps_ssfx_bloom_1.y;
            BloomSetup.w = ps_ssfx_bloom_1.w;
        }

        cmd_list.set_c(C, BloomSetup);
    }
} ssfx_bloom_1;

static class ssfx_bloom_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_bloom_2);
    }
} ssfx_bloom_2;

static class ssfx_terrain_pom : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_terrain_pom);
    }
} ssfx_terrain_pom;

static class ssfx_pom : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_pom);
    }
} ssfx_pom;

static Fvector4 frame_jitter(u32 frame, u32 width, u32 height)
{
#ifdef USE_DX11
    if (ps_ssfx_upscaler > 0)
    {
        const auto& current = Device.HaltonJittering[frame % 72];
        const auto& previous = Device.HaltonJittering[(frame - 1) % 72];
        return {current.x * 2 / width, current.y * 2 / height,
                previous.x * 2 / width, previous.y * 2 / height};
    }
    if (ps_ssfx_taa.x > 0 && RImplementation.o.ssfx_taa)
    {
        static const Fvector2 offsets[4] = {{0, -1}, {-1, 0}, {1, 0}, {0, 1}};
        const auto& current = offsets[frame % 4];
        const auto& previous = offsets[(frame - 1) % 4];
        return {current.x / width * ps_ssfx_taa.y, current.y / height * ps_ssfx_taa.y,
                previous.x / width * ps_ssfx_taa.y, previous.y / height * ps_ssfx_taa.y};
    }
#endif
    return {0, 0, 0, 0};
}

static class ssfx_jitter : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        const bool upscale = ps_ssfx_upscaler > 0;
        cmd_list.set_c(C, frame_jitter(Device.dwFrame, upscale ? Device.Real_Width : Device.dwWidth,
                                       upscale ? Device.Real_Height : Device.dwHeight));
    }
} ssfx_jitter;

static class ssfx_fTimeDelta : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, Device.fTimeDelta, (float)Device.dwFrame, 0, 0);
    }
} ssfx_fTimeDelta;

static class ssfx_motionblur : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_motionblur);
    }
} ssfx_motionblur;

static class ssfx_fog : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_fog);
    }
} ssfx_fog;

static class ssfx_floravariation : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_floravariation);
    }
} ssfx_floravariation;

static class ssfx_smap_res : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
#if defined(USE_DX11)
        cmd_list.set_c(C, RImplementation.o.smapsize, 0, 0, 0);
#endif
    }
} ssfx_smap_res;

static class ssfx_ice : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_ice);
    }
} ssfx_ice;

static class ssfx_ice_color_close : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_ice_color_close);
    }
} ssfx_ice_color_close;

static class ssfx_ice_color_far : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_ice_color_far.x, ps_ssfx_ice_color_far.y, ps_ssfx_ice_color_far.z, 1);
    }
} ssfx_ice_color_far;

static class ssfx_flowmap_setup : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_flowmap_setup);
    }
} ssfx_flowmap_setup;

static class cl_screen_res_real : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, (float)RDEVICE.Real_Width, (float)RDEVICE.Real_Height, 1.0f / (float)RDEVICE.Real_Width,
                       1.0f / (float)RDEVICE.Real_Height);
    }
} binder_screen_res_real;

static class ssfx_upscaling_setup : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_upscaler, Device.Current_RenderScale, ps_ssfx_taa.x, 0); // 0 NO - 1 FSR - 2 DLSS
    }
} binder_ssfx_upscaling_setup;

static class ssfx_dev_1 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_dev_1);
    }
} ssfx_dev_1;

static class ssfx_dev_2 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_dev_2);
    }
} ssfx_dev_2;

static class ssfx_dev_3 : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_ssfx_dev_3);
    }
} ssfx_dev_3;

/* --- HDR10 parameters --- */
extern float ps_r4_hdr10_whitepoint_nits;
extern float ps_r4_hdr10_ui_nits;
extern float ps_r4_hdr10_pda_intensity;
extern int ps_r4_hdr10_pda;
extern int ps_r4_hdr10_on;

extern int ps_r4_hdr10_colorspace;
extern int ps_r4_hdr10_tonemapper;
extern int ps_r4_hdr10_tonemap_mode;
extern float ps_r4_hdr10_exposure;
extern float ps_r4_hdr10_contrast;
extern float ps_r4_hdr10_contrast_middle_gray;
extern float ps_r4_hdr10_saturation;
extern float ps_r4_hdr10_brightness;
extern float ps_r4_hdr10_gamma;
extern float ps_r4_hdr10_ui_saturation;

extern int ps_r4_hdr10_bloom_on;
extern float ps_r4_hdr10_bloom_blur_scale;
extern float ps_r4_hdr10_bloom_intensity;

extern float ps_r4_hdr10_flare_threshold;
extern float ps_r4_hdr10_flare_power;
extern int ps_r4_hdr10_flare_ghosts;
extern float ps_r4_hdr10_flare_ghost_dispersal;
extern float ps_r4_hdr10_flare_center_falloff;
extern float ps_r4_hdr10_flare_halo_scale;
extern float ps_r4_hdr10_flare_halo_ca;
extern float ps_r4_hdr10_flare_ghost_ca;
extern float ps_r4_hdr10_flare_blur_scale;
extern float ps_r4_hdr10_flare_ghost_intensity;
extern float ps_r4_hdr10_flare_halo_intensity;
extern Fvector3 ps_r4_hdr10_flare_lens_color;

extern int ps_r4_hdr10_sun_on;
extern float ps_r4_hdr10_sun_intensity;
extern float ps_r4_hdr10_sun_inner_radius;
extern float ps_r4_hdr10_sun_outer_radius;
extern float ps_r4_hdr10_sun_dawn_begin;
extern float ps_r4_hdr10_sun_dawn_end;
extern float ps_r4_hdr10_sun_dusk_begin;
extern float ps_r4_hdr10_sun_dusk_end;

#define DECL_BINDER4F(name, x, y, z, w)                          \
    static class cl_##name : public R_constant_setup             \
    {                                                            \
        virtual void setup(CBackend& cmd_list, R_constant* C)    \
        {                                                        \
            cmd_list.set_c(                                      \
                C,                                               \
                (float)(x), (float)(y), (float)(z), (float)(w)); \
        }                                                        \
    } name

#if RENDER == R_R4
#define HDR10_ON (RImplementation.o.dx11_hdr10)
#else
#define HDR10_ON (0)
#endif

DECL_BINDER4F(binder_hdr10_parameters1,
              ps_r4_hdr10_whitepoint_nits,
              ps_r4_hdr10_ui_nits / ps_r4_hdr10_whitepoint_nits,
              HDR10_ON,
              ps_r4_hdr10_pda);

DECL_BINDER4F(binder_hdr10_parameters2,
              ps_r4_hdr10_colorspace,
              ps_r4_hdr10_pda_intensity,
              1u << ps_r4_hdr10_tonemapper,
              ps_r4_hdr10_tonemap_mode);

DECL_BINDER4F(binder_hdr10_parameters3,
              ps_r4_hdr10_exposure,
              ps_r4_hdr10_contrast + 1.0f,
              ps_r4_hdr10_saturation + 1.0f,
              ps_r4_hdr10_contrast_middle_gray);

DECL_BINDER4F(binder_hdr10_parameters4,
              ps_r4_hdr10_bloom_on,
              ps_r4_hdr10_bloom_blur_scale,
              ps_r4_hdr10_bloom_intensity,
              ps_r4_hdr10_sun_intensity);

DECL_BINDER4F(binder_hdr10_parameters5,
              ps_r4_hdr10_sun_dawn_begin,
              ps_r4_hdr10_sun_dawn_end,
              ps_r4_hdr10_sun_dusk_begin,
              ps_r4_hdr10_sun_dusk_end);

DECL_BINDER4F(binder_hdr10_parameters6,
              ps_r4_hdr10_brightness,
              1.0f / ps_r4_hdr10_gamma,
              ps_r4_hdr10_flare_threshold,
              ps_r4_hdr10_flare_power);

DECL_BINDER4F(binder_hdr10_parameters7,
              ps_r4_hdr10_flare_ghosts,
              ps_r4_hdr10_flare_ghost_dispersal,
              ps_r4_hdr10_flare_center_falloff,
              ps_r4_hdr10_flare_halo_scale);

DECL_BINDER4F(binder_hdr10_parameters8,
              ps_r4_hdr10_flare_halo_ca,
              ps_r4_hdr10_flare_ghost_ca,
              ps_r4_hdr10_flare_blur_scale,
              ps_r4_hdr10_ui_saturation + 1.0f);

DECL_BINDER4F(binder_hdr10_parameters9,
              ps_r4_hdr10_flare_ghost_intensity,
              ps_r4_hdr10_flare_halo_intensity,
              ps_r4_hdr10_sun_inner_radius,
              ps_r4_hdr10_sun_outer_radius);

DECL_BINDER4F(binder_hdr10_parameters10,
              ps_r4_hdr10_flare_lens_color.x,
              ps_r4_hdr10_flare_lens_color.y,
              ps_r4_hdr10_flare_lens_color.z,
              ps_r4_hdr10_sun_on);
/* --- HDR10 Parameters --- */

extern Fvector4 ps_vignette_control;
static class vignette_control : public R_constant_setup
{
    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        cmd_list.set_c(C, ps_vignette_control.x, ps_vignette_control.y, ps_vignette_control.z, ps_vignette_control.w);
    }
} vignette_control;

class bus_binder : public R_constant_setup
{
    ShaderBus::lane* lane;

public:
    bus_binder(ShaderBus::lane* l) : lane(l)
    {
    }

    virtual void setup(CBackend& cmd_list, R_constant* C)
    {
        lane->bound_frame.store(Device.dwFrame, std::memory_order_relaxed);
        cmd_list.set_c(C, lane->bound.x, lane->bound.y, lane->bound.z, lane->bound.w);
    }
};

// one binder per lane so the pass table dedup, which compares handler pointers, still matches
static xr_vector<bus_binder*> bus_binders;

// writes the lane's value on a table switch, each drawn object then writes its own
class bus_object_binder : public R_constant_setup
{
    ShaderBus::lane* lane;

public:
    bus_object_binder(ShaderBus::lane* l) : lane(l)
    {
    }

    void setup(CBackend& cmd_list, R_constant* C) override
    {
        lane->bound_frame.store(Device.dwFrame, std::memory_order_relaxed);
        cmd_list.bus_object.map(C, lane);
    }
};

static xr_vector<bus_object_binder*> bus_object_binders;

#if defined(USE_DX10) || defined(USE_DX11)
// copies every bound row, the setter zeroes declared rows past the last one set
class bus_row_binder : public R_constant_setup
{
    ShaderBus::lane* lane;

public:
    bus_row_binder(ShaderBus::lane* l) : lane(l)
    {
    }

    void setup(CBackend& cmd_list, R_constant* C) override
    {
        lane->bound_frame.store(Device.dwFrame, std::memory_order_relaxed);
        if (lane->rows_bound.empty())
            cmd_list.set_c_bytes(C, &lane->bound, sizeof(Fvector4));
        else
            cmd_list.set_c_bytes(C, &lane->rows_bound.front(), u32(lane->rows_bound.size() * sizeof(Fvector4)));
    }
};

static xr_vector<bus_row_binder*> bus_row_binders;
#endif

static const u32 bus_stages[] = {RC_dest_pixel, RC_dest_vertex, RC_dest_geometry, RC_dest_hull, RC_dest_domain, RC_dest_compute};

// declared size in 16 byte rows, the largest over every stage
static u32 bus_rows(R_constant* C)
{
    u32 rows = 1;
    for (u32 i = 0; i < sizeof(bus_stages) / sizeof(bus_stages[0]); ++i)
        if (C->destination & bus_stages[i])
            rows = _max(rows, (C->get_load(bus_stages[i]).size + 15) / 16);
    return rows;
}

// the vector binder serves a constant only where every stage declares one float to float4
static bool bus_fits_vector(R_constant* C)
{
    for (u32 i = 0; i < sizeof(bus_stages) / sizeof(bus_stages[0]); ++i)
    {
        if (!(C->destination & bus_stages[i]))
            continue;

        const R_constant_load& L = C->get_load(bus_stages[i]);
        if (L.cls != RC_1x1 && L.cls != RC_1x2 && L.cls != RC_1x3 && L.cls != RC_1x4)
            return false;
        if (L.size > sizeof(Fvector4))
            return false;
    }
    return true;
}

#if defined(USE_DX10) || defined(USE_DX11)
void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows);

// a slot past its stage's texture count would write past the backend's per-stage arrays
bool bus_slot_fits(u32 slot)
{
    if (slot < CTexture::rstVertex)
        return slot < CBackend::mtMaxPixelShaderTextures;
    if (slot < CTexture::rstGeometry)
        return slot - CTexture::rstVertex < CBackend::mtMaxVertexShaderTextures;
#ifdef USE_DX11
    if (slot >= CTexture::rstCompute)
        return slot - CTexture::rstCompute < CBackend::mtMaxComputeShaderTextures;
#endif
    return (slot - CTexture::rstGeometry) % 256 < CBackend::mtMaxGeometryShaderTextures;
}
#endif

#if RENDER == R_R4
// The back buffer can still have the UI resolution during actor update.
void CRender::StaticFrame::capture(const CRenderDevice::CameraFrame& camera)
{
    eye.set(camera.eye.x, camera.eye.y, camera.eye.z, 1.f);
    direction.set(camera.direction.x, camera.direction.y, camera.direction.z, 0.f);
    top.set(camera.top.x, camera.top.y, camera.top.z, 0.f);
    const float w = float(camera.width), h = float(camera.height);
    screen.set(w, h, 1.f / w, 1.f / h);
    jitter = frame_jitter(camera.frame, camera.width, camera.height);
    const auto& env = g_pGamePersistent->Environment();
    const auto& desc = *env.CurrentEnv;
    const float v = tanf(deg2rad(camera.fov / 2.f));
    const float u = v / camera.aspect;
    decompress.set(u, -v, 2.f * u / w, -2.f * v / h);
    screen_params.set(camera.fov, camera.aspect, v, camera.far_plane * .75f);
    near_far.set(camera.viewport_near, camera.far_plane, 0, 0);
    fog_plane = view_fog_plane(camera.transform, desc.fog_near, desc.fog_far);
    const float r = 1.f / (desc.fog_far - desc.fog_near);
    fog_params.set(-desc.fog_near * r, desc.fog_near, desc.fog_far, r);
    fog_color.set(desc.fog_color.x, desc.fog_color.y, desc.fog_color.z, desc.fog_density);
    rain.set(desc.rain_density, env.wetness_factor, 0, 0);
    wind.set(desc.wind_direction, desc.wind_velocity, 0, 0);
    wind_anim = env.wind_anim;
    sun_color.set(desc.sun_color.x, desc.sun_color.y, desc.sun_color.z, 0);
    sun_world.set(desc.sun_dir.x, desc.sun_dir.y, desc.sun_dir.z, 0);
    Fvector dir;
    camera.view.transform_dir(dir, desc.sun_dir);
    dir.normalize_safe();
    sun_eye.set(dir.x, dir.y, dir.z, 0);
    ambient.set(desc.ambient.x, desc.ambient.y, desc.ambient.z, desc.weight);
    hemi = desc.hemi_color;
    hmodel.set(desc.m_fHemiVibrance, desc.m_fHemiContrast, desc.m_fWetSurfaces, 0);
    extern float r_dtex_range;
    parallax.set(ps_r2_df_parallax_h, -ps_r2_df_parallax_h / 2.f, 1.f / r_dtex_range, 1.f / r_dtex_range);
    pom = ps_ssfx_pom;
    terrain_pom = ps_ssfx_terrain_pom;
    terrain_offset = ps_ssfx_terrain_offset;
    flora = ps_ssfx_floravariation;
    upscaling.set(float(ps_ssfx_upscaler), Device.Current_RenderScale, ps_ssfx_taa.x, 0);
}

// Resolve once at table creation. Unknown callbacks (including shader bus
// lanes and script data) keep the whole range on its regular schedule.
void R_constant_table::prepare_early_bindings()
{
    const auto& frame = RImplementation.early.constants;
    const R_constant_setup* local[] = {
        &binder_w, &binder_invw, &binder_v, &binder_p, &binder_wv, &binder_vp, &binder_wvp,
        &binder_v_prev, &binder_p_prev, &binder_wv_prev, &binder_vp_prev, &binder_wvp_prev,
        &binder_inv_v, &binder_texgen, &binder_VPtexgen, &binder_material, &binder_hemi_cube_pos_faces,
        &binder_hemi_cube_neg_faces, &binder_silencer_glowing, &binder_heatvision_hotness,
        &binder_times, &ssfx_fTimeDelta};
    const std::pair<const R_constant_setup*, const Fvector4*> values[] = {
        {&binder_eye_P, &frame.eye}, {&binder_eye_D, &frame.direction}, {&binder_eye_N, &frame.top}, {&binder_screen_res, &frame.screen}, {&binder_screen_res_real, &frame.screen}, {&binder_screen_params, &frame.screen_params}, {&binder_near_far_plane, &frame.near_far}, {&ssfx_jitter, &frame.jitter}, {&binder_fog_plane, &frame.fog_plane}, {&binder_fog_params, &frame.fog_params}, {&binder_fog_color, &frame.fog_color}, {&binder_rain_params, &frame.rain}, {&binder_wind_params, &frame.wind}, {&ssfx_wind_anim, &frame.wind_anim}, {&ssfx_wind_anim_prev, &RImplementation.early.prev_wind}, {&binder_sun0_color, &frame.sun_color}, {&binder_sun0_dir_w, &frame.sun_world}, {&binder_sun0_dir_e, &frame.sun_eye}, {&binder_amb_color, &frame.ambient}, {&binder_hemi_color, &frame.hemi}, {&ssfx_pom, &frame.pom}, {&ssfx_terrain_pom, &frame.terrain_pom}, {&ssfx_terrain_offset, &frame.terrain_offset}, {&ssfx_floravariation, &frame.flora}, {&binder_ssfx_upscaling_setup, &frame.upscaling}};
    for (const auto& entry : table)
    {
        auto* c = entry._get();
        if (!c->used || !c->handler)
            continue;
        const Fvector4* value = nullptr;
        if (!c->handler->early_local() && std::find(std::begin(local), std::end(local), c->handler) == std::end(local))
        {
            value = frame.renderer_value(c->handler);
            for (const auto& binding : values)
                if (binding.first == c->handler)
                    value = binding.second;
            if (!value)
            {
#if XRCORE_PROFILER == PROFILER_OPTICK
                // Keep every unsupported handler for the per-frame eligibility report.
                early_blockers.push_back(c);
                continue;
#else
                early_bindings.clear();
                return;
#endif
            }
        }
        early_bindings.push_back({c, value});
    }
#if XRCORE_PROFILER == PROFILER_OPTICK
    if (!early_blockers.empty())
    {
        early_bindings.clear();
        return;
    }
#endif
    early_safe = true;
}
#endif

void CBlender_Compile::SetMapping()
{
    // matrices
    r_Constant("m_W", &binder_w);
    r_Constant("m_invW", &binder_invw);
    r_Constant("m_V", &binder_v);
    r_Constant("m_P", &binder_p);
    r_Constant("m_WV", &binder_wv);
    r_Constant("m_VP", &binder_vp);
    r_Constant("m_WVP", &binder_wvp);
    r_Constant("m_inv_V", &binder_inv_v);

    r_Constant("m_v_prev", &binder_v_prev);
    r_Constant("m_p_prev", &binder_p_prev);
    r_Constant("m_wv_prev", &binder_wv_prev);
    r_Constant("m_vp_prev", &binder_vp_prev);
    r_Constant("m_wvp_prev", &binder_wvp_prev);

    r_Constant("m_xform_v", &tree_binder_m_xform_v);
    r_Constant("m_xform", &tree_binder_m_xform);
    r_Constant("consts", &tree_binder_consts);
    r_Constant("wave", &tree_binder_wave);
    r_Constant("wind", &tree_binder_wind);
    r_Constant("c_scale", &tree_binder_c_scale);
    r_Constant("c_bias", &tree_binder_c_bias);
    r_Constant("c_sun", &tree_binder_c_sun);

    //hemi cube
    r_Constant("L_material", &binder_material);
    r_Constant("hemi_cube_pos_faces", &binder_hemi_cube_pos_faces);
    r_Constant("hemi_cube_neg_faces", &binder_hemi_cube_neg_faces);

    //	Igor	temp solution for the texgen functionality in the shader
    r_Constant("m_texgen", &binder_texgen);
    r_Constant("mVPTexgen", &binder_VPtexgen);

#ifndef _EDITOR
    // fog-params
    r_Constant("fog_plane", &binder_fog_plane);
    r_Constant("fog_params", &binder_fog_params);
    r_Constant("fog_color", &binder_fog_color);
    r_Constant("wind_params", &binder_wind_params);
#endif
    // time
    r_Constant("timers", &binder_times);
    r_Constant("timers_game", &binder_game_times);

    // eye-params
    r_Constant("eye_position", &binder_eye_P);
    r_Constant("eye_position_lerp", &binder_eye_PL); // crookr
    r_Constant("eye_direction", &binder_eye_D);
    r_Constant("eye_direction_lerp", &binder_eye_DL); // crookr
    r_Constant("eye_normal", &binder_eye_N);

#ifndef _EDITOR
    // global-lighting (env params)
    r_Constant("L_sun_color", &binder_sun0_color);
    r_Constant("L_sun_dir_w", &binder_sun0_dir_w);
    r_Constant("L_sun_dir_e", &binder_sun0_dir_e);
    //	r_Constant				("L_lmap_color",	&binder_lm_color);
    r_Constant("L_hemi_color", &binder_hemi_color);
    r_Constant("L_ambient", &binder_amb_color);
#endif

    r_Constant("screen_res", &binder_screen_res);
    r_Constant("ogse_c_screen", &binder_screen_params);
    r_Constant("near_far_plane", &binder_near_far_plane);
    // misc
    r_Constant("m_hud_params", &binder_hud_params); //--#SM+#--
    r_Constant("m_hud_fov_params", &binder_hud_fov_params);
    r_Constant("m_script_params", &binder_script_params); //--#SM+#--
    r_Constant("m_blender_mode", &binder_blend_mode);     //--#SM+#--

    // Rain
    r_Constant("rain_params", &binder_rain_params);
    //Actor data
    r_Constant("actor_data", &binder_actor_data);
    //Image corrections
    r_Constant("pp_img_corrections", &pp_image_corrections);
    //Image corrections
    r_Constant("pp_img_cg", &pp_color_grading);

    // detail
    //if (bDetail	&& detail_scaler)
    //	Igor: bDetail can be overridden by no_detail_texture option.
    //	But shader can be deatiled implicitly, so try to set this parameter
    //	anyway.
    if (detail_scaler)
        r_Constant("dt_params", detail_scaler);

    // PDA
    r_Constant("pda_params", &binder_pda_params);

    // Screen Space Shaders
    r_Constant("ssfx_dev_1", &ssfx_dev_1);
    r_Constant("ssfx_dev_2", &ssfx_dev_2);
    r_Constant("ssfx_dev_3", &ssfx_dev_3);

    r_Constant("ssfx_upscaling_setup", &binder_ssfx_upscaling_setup);
    r_Constant("screen_res_real", &binder_screen_res_real);

    r_Constant("ssfx_flowmap_setup", &ssfx_flowmap_setup);
    r_Constant("ssfx_ice", &ssfx_ice);
    r_Constant("ssfx_ice_color_close", &ssfx_ice_color_close);
    r_Constant("ssfx_ice_color_far", &ssfx_ice_color_far);
    r_Constant("m_SMAP_res", &ssfx_smap_res);

    r_Constant("ssfx_floravariation", &ssfx_floravariation);
    r_Constant("ssfx_fog", &ssfx_fog);
    r_Constant("ssfx_timedelta", &ssfx_fTimeDelta);
    r_Constant("ssfx_motionblur", &ssfx_motionblur);
    r_Constant("ssfx_jitter", &ssfx_jitter);
    r_Constant("ssfx_pom", &ssfx_pom);

    r_Constant("ssfx_terrain_pom", &ssfx_terrain_pom);
    r_Constant("ssfx_bloom_1", &ssfx_bloom_1);
    r_Constant("ssfx_bloom_2", &ssfx_bloom_2);

    r_Constant("ssfx_issvp", &ssfx_issvp);
    r_Constant("ssfx_hud_hemi", &ssfx_hud_hemi);
    r_Constant("ssfx_il_setup", &ssfx_il);
    r_Constant("ssfx_il_setup2", &ssfx_il_setup1);
    r_Constant("ssfx_ao_setup", &ssfx_ao);
    r_Constant("ssfx_ao_setup2", &ssfx_ao_setup1);
    r_Constant("ssfx_water", &ssfx_water);
    r_Constant("ssfx_water_setup1", &ssfx_water_setup1);
    r_Constant("ssfx_water_setup2", &ssfx_water_setup2);

    r_Constant("ssfx_volumetric", &ssfx_volumetric);
    r_Constant("ssfx_ssr_2", &ssfx_ssr_2);
    r_Constant("ssfx_terrain_offset", &ssfx_terrain_offset);
    r_Constant("ssfx_shadow_bias", &ssfx_shadow_bias);
    r_Constant("ssfx_wind_anim", &ssfx_wind_anim);
    r_Constant("ssfx_wind_anim_prev", &ssfx_wind_anim_prev);
    r_Constant("sky_color", &binder_sky_color);
    r_Constant("ssfx_wpn_dof_1", &ssfx_wpn_dof_1);
    r_Constant("ssfx_wpn_dof_2", &ssfx_wpn_dof_2);
    r_Constant("ssfx_blood_decals", &ssfx_blood_decals);
    r_Constant("ssfx_hud_drops_1", &ssfx_hud_drops_1);
    r_Constant("ssfx_hud_drops_2", &ssfx_hud_drops_2);
    r_Constant("ssfx_lightsetup_1", &ssfx_lightsetup_1);
    r_Constant("ssfx_is_underground", &ssfx_is_underground);
    r_Constant("ssfx_wetsurfaces_1", &ssfx_wetsurfaces_1);
    r_Constant("ssfx_wetsurfaces_2", &ssfx_wetsurfaces_2);
    r_Constant("ssfx_gloss", &ssfx_gloss);
    r_Constant("ssfx_florafixes_1", &ssfx_florafixes_1);
    r_Constant("ssfx_florafixes_2", &ssfx_florafixes_2);
    r_Constant("ssfx_wsetup_grass", &ssfx_wind_grass);
    r_Constant("ssfx_wsetup_trees", &ssfx_wind_trees);
    r_Constant("ssfx_lut", &ssfx_lut);

    // Shader stuff
    r_Constant("shader_param_1", &dev_param_1);
    r_Constant("shader_param_2", &dev_param_2);
    r_Constant("shader_param_3", &dev_param_3);
    r_Constant("shader_param_4", &dev_param_4);
    r_Constant("shader_param_5", &dev_param_5);
    r_Constant("shader_param_6", &dev_param_6);
    r_Constant("shader_param_7", &dev_param_7);
    r_Constant("shader_param_8", &dev_param_8);

    // Mark Switch
    r_Constant("markswitch_current", &markswitch_current);
    r_Constant("markswitch_count", &markswitch_count);
    r_Constant("markswitch_color", &markswitch_color);

    // Shader 3D Scopes
    r_Constant("s3ds_param_1", &s3ds_param_1);
    r_Constant("s3ds_param_2", &s3ds_param_2);
    r_Constant("s3ds_param_3", &s3ds_param_3);
    r_Constant("s3ds_param_4", &s3ds_param_4);

    // Reflex Sights
    r_Constant("reflex_param", &reflex_param);

    // crookr
    r_Constant("fakescope_params1", &binder_fakescope_params);
    r_Constant("fakescope_params2", &binder_fakescope_ca);
    r_Constant("fakescope_params3", &binder_fakescope_params3);

    // other common
    for (u32 it = 0; it < DEV->v_constant_setup.size(); it++)
    {
        std::pair<shared_str, R_constant_setup*> cs = DEV->v_constant_setup[it];
        r_Constant(*cs.first, cs.second);
    }

    u32 object_lanes = 0;
    for (u32 it = 0; it < ctable.table.size(); it++)
    {
        R_constant* C = &*ctable.table[it];
        LPCSTR cname = C->name.c_str();
        if (!cname || 0 != strncmp(cname, "bus_", 4))
            continue;

#if defined(USE_DX10) || defined(USE_DX11)
        // a bus_ resource binds its lane's buffer or texture unless the .s binds that slot
        if (C->type == RC_dx10texture)
        {
            const u32 slot = C->samp.index;
            if (!bus_slot_fits(slot))
            {
                ShaderBus::refuse(cname, "is bound past the texture slots its shader stage has");
                continue;
            }

            bool taken = false;
            for (u32 i = 0; i < passTextures.size() && !taken; ++i)
                taken = passTextures[i].first == slot;
            if (taken)
                continue;

            string256 alias;
            if (C->dimension == D3D_SRV_DIMENSION_BUFFER)
            {
                const bool uint_rows = C->return_type == D3D_RETURN_TYPE_UINT;
                if (!uint_rows && C->return_type != D3D_RETURN_TYPE_FLOAT)
                {
                    ShaderBus::refuse(cname, "is a buffer of a type other than float4 or uint4");
                    continue;
                }
                if (!ShaderBus::declare(cname, 1, uint_rows ? ShaderBus::kind_uint : ShaderBus::kind_float))
                    continue;
                bus_alias(alias, sizeof(alias), cname + 4, true, uint_rows);
            }
            else
                xr_sprintf(alias, "$user$%s", cname);

            passTextures.push_back(mk_pair(slot, ref_texture(DEV->_CreateTexture(alias))));
            continue;
        }
#endif

        // a constant no stage reads declares no lane
        if (!C->used)
            continue;

        if (C->type != RC_float && C->type != RC_uint)
        {
            if (C->type == RC_int || C->type == RC_bool)
                ShaderBus::refuse(cname, "is an int or bool, a lane binds float or uint only");
            continue;
        }
        // uint lanes always take the byte copy so the raw bits arrive unchanged
        const bool fits = C->type == RC_float && bus_fits_vector(C);
        const u32 rows = bus_rows(C);

        // an obj_ lane takes its value from the drawn object
        const bool object = 0 == strncmp(cname, "bus_obj_", 8);
        if (object && !fits)
        {
            ShaderBus::refuse(cname, "is an object lane, which binds one float to float4 only");
            continue;
        }
        if (object && object_lanes == ShaderBus::max_object_lanes)
        {
            ShaderBus::refuse(cname, "is past the 16 object lanes one pass binds");
            continue;
        }
#if defined(USE_DX10) || defined(USE_DX11)
        if (rows > ShaderBus::max_rows)
        {
            ShaderBus::refuse(cname, "is larger than the 4096 rows a lane allows");
            continue;
        }
#else
        if (!fits)
        {
            ShaderBus::refuse(cname, "is an array or matrix, a lane binds one float to float4 only on this renderer");
            continue;
        }
#endif

        ShaderBus::lane* lane = ShaderBus::declare(cname, rows,
                                                   C->type == RC_uint ? ShaderBus::kind_uint : ShaderBus::kind_float);
        if (!lane)
            continue;

        if (object)
        {
            ++object_lanes;
            if (bus_object_binders.size() <= lane->index)
                bus_object_binders.resize(lane->index + 1, nullptr);
            if (!bus_object_binders[lane->index])
                bus_object_binders[lane->index] = xr_new<bus_object_binder>(lane);

            C->handler = bus_object_binders[lane->index];
            continue;
        }

#if defined(USE_DX10) || defined(USE_DX11)
        if (!fits)
        {
            if (bus_row_binders.size() <= lane->index)
                bus_row_binders.resize(lane->index + 1, nullptr);
            if (!bus_row_binders[lane->index])
                bus_row_binders[lane->index] = xr_new<bus_row_binder>(lane);

            C->handler = bus_row_binders[lane->index];
            continue;
        }
#endif

        if (bus_binders.size() <= lane->index)
            bus_binders.resize(lane->index + 1, nullptr);
        if (!bus_binders[lane->index])
            bus_binders[lane->index] = xr_new<bus_binder>(lane);

        C->handler = bus_binders[lane->index];
    }

    r_Constant("L_glowing", &binder_silencer_glowing); //--DSR-- SilencerOverheat
    //--DSR-- HeatVision_start
    r_Constant("L_hotness", &binder_heatvision_hotness);
    r_Constant("heatvision_params1", &binder_heatvision_params1);
    r_Constant("heatvision_params2", &binder_heatvision_params2);
    r_Constant("heatvision_params3", &binder_heatvision_args1);
    r_Constant("heatvision_params4", &binder_heatvision_args2);
    //--DSR-- HeatVision_end

    // HDR10 parameters
    r_Constant("hdr10_parameters1", &binder_hdr10_parameters1);
    r_Constant("hdr10_parameters2", &binder_hdr10_parameters2);
    r_Constant("hdr10_parameters3", &binder_hdr10_parameters3);
    r_Constant("hdr10_parameters4", &binder_hdr10_parameters4);
    r_Constant("hdr10_parameters5", &binder_hdr10_parameters5);
    r_Constant("hdr10_parameters6", &binder_hdr10_parameters6);
    r_Constant("hdr10_parameters7", &binder_hdr10_parameters7);
    r_Constant("hdr10_parameters8", &binder_hdr10_parameters8);
    r_Constant("hdr10_parameters9", &binder_hdr10_parameters9);
    r_Constant("hdr10_parameters10", &binder_hdr10_parameters10);

    r_Constant("vignette_control", &vignette_control);
}
