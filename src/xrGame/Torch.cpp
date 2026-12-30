#include "stdafx.h"
#include "torch.h"
#include "entity.h"
#include "actor.h"
#include "../xrEngine/LightAnimLibrary.h"
#include "../xrphysics/PhysicsShell.h"
#include "xrserver_objects_alife_items.h"
#include "ai_sounds.h"

#include "level.h"
#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/camerabase.h"
#include "../xrengine/xr_collide_form.h"
#include "inventory.h"
#include "game_base_space.h"

#include "UIGameCustom.h"
#include "CustomOutfit.h"
#include "ActorHelmet.h"

static const float TORCH_INERTION_CLAMP = PI_DIV_6;
static const float TORCH_INERTION_SPEED_MAX = 7.5f;
static const float TORCH_INERTION_SPEED_MIN = 0.5f;
static Fvector TORCH_OFFSET = {-0.2f, +0.1f, -0.3f};
static const Fvector OMNI_OFFSET = {-0.2f, +0.1f, -0.1f};
static const float OPTIMIZATION_DISTANCE = 100.f;

static bool stalker_use_dynamic_lights = false;

extern ENGINE_API int g_current_renderer;

CTorch::CTorch(void)
{
    light_render = ::Render->light_create();
    light_render->set_type(IRender_Light::SPOT);
    light_render->set_shadow(true);
    light_omni = ::Render->light_create();
    light_omni->set_type(IRender_Light::POINT);
    light_omni->set_shadow(false);

    m_switched_on = false;
    glow_render = ::Render->glow_create();
    lanim = 0;
    fBrightness = 1.f;

    m_prev_hp.set(0, 0);
    m_delta_h = 0;

    m_torch_offset = TORCH_OFFSET;
    m_omni_offset = OMNI_OFFSET;
    m_torch_inertion_speed_max = TORCH_INERTION_SPEED_MAX;
    m_torch_inertion_speed_min = TORCH_INERTION_SPEED_MIN;
    m_torch_inertion_clamp = TORCH_INERTION_CLAMP;

    m_bUseInertion = false;

    guid_bone = 0;
    light_trace_bone = "";
    m_light_section = "";

    isFlickering = false;
    lightRenderState = false;
    lastFlicker = 0.0f;
    l_flickerChance = 0;
    l_flickerDelay = 0.0f;
}

CTorch::~CTorch()
{
    light_render.destroy();
    light_omni.destroy();
    glow_render.destroy();
}

void CTorch::OnMoveToSlot(const SInvItemPlace& prev)
{
    CInventoryOwner* owner = smart_cast<CInventoryOwner*>(H_Parent());
    if (owner && !owner->attached(this))
    {
        owner->attach(this->cast_inventory_item());
    }
}

void CTorch::OnMoveToRuck(const SInvItemPlace& prev)
{
    if (prev.type == eItemPlaceSlot)
    {
        Switch(false);
    }
}

inline bool CTorch::can_use_dynamic_lights()
{
    if (!H_Parent())
        return (true);

    CInventoryOwner* owner = smart_cast<CInventoryOwner*>(H_Parent());
    if (!owner)
        return (true);

    return (owner->can_use_dynamic_lights());
}

void CTorch::Load(LPCSTR section)
{
    inherited::Load(section);
    light_trace_bone = pSettings->r_string(section, "light_trace_bone");

    m_light_section = READ_IF_EXISTS(pSettings, r_string, section, "light_section", "torch_definition");
    if (pSettings->line_exist(section, "snd_turn_on"))
        m_sounds.LoadSound(section, "snd_turn_on", "sndTurnOn", false, SOUND_TYPE_ITEM_USING);
    if (pSettings->line_exist(section, "snd_turn_off"))
        m_sounds.LoadSound(section, "snd_turn_off", "sndTurnOff", false, SOUND_TYPE_ITEM_USING);

    m_torch_offset = READ_IF_EXISTS(pSettings, r_fvector3, section, "torch_offset", TORCH_OFFSET);
    m_omni_offset = READ_IF_EXISTS(pSettings, r_fvector3, section, "omni_offset", OMNI_OFFSET);
    m_torch_inertion_speed_max = READ_IF_EXISTS(pSettings, r_float, section, "torch_inertion_speed_max",
                                                TORCH_INERTION_SPEED_MAX);
    m_torch_inertion_speed_min = READ_IF_EXISTS(pSettings, r_float, section, "torch_inertion_speed_min",
                                                TORCH_INERTION_SPEED_MIN);
    m_torch_inertion_clamp = READ_IF_EXISTS(pSettings, r_float, section, "torch_inertion_clamp",
                                            TORCH_INERTION_CLAMP);

    m_bUseInertion = READ_IF_EXISTS(pSettings, r_bool, section, "torch_inertion",
                                    true);
}

void CTorch::Switch()
{
    if (OnClient())
        return;
    bool bActive = !m_switched_on;
    Switch(bActive);
}

void CTorch::Switch(bool light_on)
{
    CActor* pActor = smart_cast<CActor*>(H_Parent());
    if (pActor)
    {
        if (light_on && !m_switched_on)
        {
            if (m_sounds.FindSoundItem("SndTurnOn", false))
                m_sounds.PlaySound("SndTurnOn", pActor->Position(), NULL, !!pActor->HUDview());
        }
        else if (!light_on && m_switched_on)
        {
            if (m_sounds.FindSoundItem("SndTurnOff", false))
                m_sounds.PlaySound("SndTurnOff", pActor->Position(), NULL, !!pActor->HUDview());
        }
    }

    m_switched_on = light_on;
    lightRenderState = light_on;
    if (can_use_dynamic_lights())
    {
        light_render->set_active(light_on);

        if (light_on && H_Parent() && H_Parent()->cast_actor())
        {
            m_prev_hp.x = -H_Parent()->cast_actor()->cam_Active()->yaw;
            m_prev_hp.y = -H_Parent()->cast_actor()->cam_Active()->pitch;
        }
        light_omni->set_active(light_on);
    }
    glow_render->set_active(light_on);

    if (*light_trace_bone)
    {
        IKinematics* pVisual = smart_cast<IKinematics*>(Visual());
        VERIFY(pVisual);
        u16 bi = pVisual->LL_BoneID(light_trace_bone);

        pVisual->LL_SetBoneVisible(bi, light_on, TRUE);
        pVisual->CalculateBones(TRUE);
    }
}

bool CTorch::torch_active() const
{
    return (m_switched_on);
}

BOOL CTorch::net_Spawn(CSE_Abstract* DC)
{
    CSE_Abstract* e = (CSE_Abstract*)(DC);
    CSE_ALifeItemTorch* torch = smart_cast<CSE_ALifeItemTorch*>(e);
    R_ASSERT(torch);
    cNameVisual_set(torch->get_visual());

    R_ASSERT(!CFORM());
    R_ASSERT(smart_cast<IKinematics*>(Visual()));
    collidable.model = xr_new<CCF_Skeleton>(this);

    if (!inherited::net_Spawn(DC))
        return (FALSE);

    LoadLightParams();

    Switch(torch->m_active);
    VERIFY(!torch->m_active || (torch->ID_Parent != 0xffff));

    return (TRUE);
}

void CTorch::LoadLightParams()
{
    bool b_r2 = !!psDeviceFlags.test(rsR2);
    b_r2 |= !!psDeviceFlags.test(rsR3);
    b_r2 |= !!psDeviceFlags.test(rsR4); //Alundaio

    xr_string light_definition = *m_light_section;

    if (parent_id() == g_actor->ID())
    {
        light_definition += "_actor";

        if (!pSettings->section_exist(light_definition.c_str()))
            light_definition = *m_light_section;

        // SSS23: Is a player torch
        light_render->set_is_playerlight(true);
    }

    IKinematics* K = smart_cast<IKinematics*>(Visual());
    /*CInifile* pUserData = K->LL_UserData();
    R_ASSERT3(pUserData, "Empty Torch user data!", torch->get_visual());
    R_ASSERT2(pUserData->section_exist(light_definition.c_str()),
    "Section not found in torch user data! Check 'light_section' field in config");*/
    def_lanim = pSettings->r_string(light_definition.c_str(), "color_animator");
    lanim = LALib.FindItem(def_lanim);
    guid_bone = K->LL_BoneID(pSettings->r_string(light_definition.c_str(), "guide_bone"));
    VERIFY(guid_bone != BI_NONE);

    Fcolor clr = pSettings->r_fcolor(light_definition.c_str(), (b_r2) ? "color_r2" : "color");
    def_clr = clr;
    fBrightness = clr.intensity();
    float range = pSettings->r_float(light_definition.c_str(), (b_r2) ? "range_r2" : "range");
    light_render->set_color(clr);
    light_render->set_range(range);

    Fcolor clr_o = pSettings->r_fcolor(light_definition.c_str(), (b_r2) ? "omni_color_r2" : "omni_color");
    float range_o = pSettings->r_float(light_definition.c_str(), (b_r2) ? "omni_range_r2" : "omni_range");
    light_omni->set_color(clr_o);
    light_omni->set_range(range_o);

    light_render->set_cone(deg2rad(pSettings->r_float(light_definition.c_str(), "spot_angle")));
    light_render->set_texture(READ_IF_EXISTS(pSettings, r_string, light_definition.c_str(), "spot_texture", (0)));

    glow_render->set_texture(pSettings->r_string(light_definition.c_str(), "glow_texture"));
    glow_render->set_color(clr);
    glow_render->set_radius(pSettings->r_float(light_definition.c_str(), "glow_radius"));

    light_render->set_volumetric(!!READ_IF_EXISTS(pSettings, r_bool, light_definition.c_str(), "volumetric", 0));
    light_render->set_volumetric_quality(READ_IF_EXISTS(pSettings, r_float, light_definition.c_str(), "volumetric_quality", 1.f));
    light_render->set_volumetric_intensity(READ_IF_EXISTS(pSettings, r_float, light_definition.c_str(), "volumetric_intensity",
                                                          1.f));
    light_render->set_volumetric_distance(READ_IF_EXISTS(pSettings, r_float, light_definition.c_str(), "volumetric_distance",
                                                         1.f));

    light_render->set_type((IRender_Light::LT)(READ_IF_EXISTS(pSettings, r_u8, light_definition.c_str(), "type", 2)));
    light_omni->set_type((IRender_Light::LT)(READ_IF_EXISTS(pSettings, r_u8, light_definition.c_str(), "omni_type", 1)));

    m_delta_h = PI_DIV_2 - atan((range * 0.5f) / _abs(m_torch_offset.x));
}

void CTorch::net_Destroy()
{
    Switch(false);

    inherited::net_Destroy();
}

void CTorch::OnH_A_Chield()
{
    inherited::OnH_A_Chield();
}

void CTorch::OnH_B_Independent(bool just_before_destroy)
{
    inherited::OnH_B_Independent(just_before_destroy);

    Switch(false);
}

//Switch light render on/off without touching torch state
void CTorch::SwitchLightOnly()
{
    lightRenderState = !lightRenderState;

    if (can_use_dynamic_lights())
    {
        light_render->set_active(lightRenderState);
        light_omni->set_active(lightRenderState);
    }

    glow_render->set_active(lightRenderState);

    if (*light_trace_bone)
    {
        IKinematics* pVisual = smart_cast<IKinematics*>(Visual());
        VERIFY(pVisual);
        u16 bi = pVisual->LL_BoneID(light_trace_bone);

        pVisual->LL_SetBoneVisible(bi, lightRenderState, TRUE);
        pVisual->CalculateBones(TRUE);
    }
}

extern BOOL r_optimize_torch = TRUE;
void CTorch::Update()
{
    PROF_EVENT("CTorch::Update", PROF_CAT(GameLogic))
    if (!m_switched_on)
        return;

    if (isFlickering)
    {
        float tg = Device.fTimeGlobal;
        if (lastFlicker == NULL)
            lastFlicker = tg;
        if (tg - lastFlicker >= l_flickerDelay)
        {
            int rando = rand() % 100 + 1;
            if (rando <= l_flickerChance)
                SwitchLightOnly();
            lastFlicker = tg;
        }
    }

    Fmatrix M = PKinematics(Visual())->LL_GetTransform(guid_bone);

    if (H_Parent())
    {
        if (!AlwaysTheCrow())
            MakeMeCrow();

        CActor* actor = H_Parent()->cast_actor();
        //if (actor)		PKinematics(H_Parent()->Visual())->CalculateBones_Invalidate();

        if ((H_Parent()->XFORM().c.distance_to_sqr(Device.vCameraPosition) < _sqr(OPTIMIZATION_DISTANCE) || GameID() != eGameIDSingle))
        {
            // near camera
            //PKinematics(H_Parent()->Visual())->CalculateBones
            //(
            //	!!Render->ViewBase.testSphere_dirty(H_Parent()->SpatialComponent->spatial.sphere.P,
            //		H_Parent()->SpatialComponent->spatial.sphere.R + SpatialComponent->spatial.sphere.R + light_render->get_homdata().sphere.R)
            //);
            if (actor && actor->HUDview())
                PKinematics(H_Parent()->Visual())->CalculateBones(TRUE);

            M.mulA_43(XFORM());
        }
        else
        {
            // approximately the same
            M = H_Parent()->XFORM();
            H_Parent()->Center(M.c);
            M.c.y += H_Parent()->Radius() * 2.f / 3.f;
        }

        if (actor)
        {
            float eps = 0.001f;
            if (actor->active_cam() == eacLookAt)
            {
                m_prev_hp.x = angle_inertion_var(m_prev_hp.x, -actor->cam_Active()->yaw, m_torch_inertion_speed_min,
                                                 m_torch_inertion_speed_max, m_torch_inertion_clamp, Device.fTimeDelta);
                m_prev_hp.y = angle_inertion_var(m_prev_hp.y, -actor->cam_Active()->pitch, m_torch_inertion_speed_min,
                                                 m_torch_inertion_speed_max, m_torch_inertion_clamp, Device.fTimeDelta);
            }
            else
            {
                m_prev_hp.x = angle_inertion_var(m_prev_hp.x, -actor->cam_FirstEye()->yaw, m_torch_inertion_speed_min,
                                                 m_torch_inertion_speed_max, m_torch_inertion_clamp, Device.fTimeDelta);
                m_prev_hp.y = angle_inertion_var(m_prev_hp.y, -actor->cam_FirstEye()->pitch, m_torch_inertion_speed_min,
                                                 m_torch_inertion_speed_max, m_torch_inertion_clamp, Device.fTimeDelta);
            }

            Fvector dir, right, up;
            dir.setHP(m_prev_hp.x + m_delta_h, m_prev_hp.y);
            Fvector::generate_orthonormal_basis_normalized(dir, up, right);

            if (!m_bUseInertion && actor->HUDview())
            {
                CCameraBase* actorcam = actor->cam_FirstEye();
                Fvector offset = actorcam->vPosition;
                offset.mad(actorcam->Right(), m_torch_offset.x);
                offset.mad(actorcam->Up(), m_torch_offset.y);
                offset.mad(actorcam->Direction(), m_torch_offset.z);
                light_render->set_position(offset, eps);
                light_omni->set_position(offset, eps);
                glow_render->set_position(actorcam->vPosition, eps);
                light_render->set_rotation(actorcam->Direction(), actorcam->Right(), eps);
                light_omni->set_rotation(actorcam->Direction(), actorcam->Right(), eps);
                glow_render->set_direction(actorcam->Direction());
            }
            else
            {
                Fvector offset = M.c;
                offset.mad(M.i, m_torch_offset.x);
                offset.mad(M.j, m_torch_offset.y);
                offset.mad(M.k, m_torch_offset.z);
                light_render->set_position(offset, eps);
                glow_render->set_position(M.c, eps);
                light_omni->set_position(M.c, eps);
                light_render->set_rotation(dir, right, eps);
                light_omni->set_rotation(dir, right, eps);
                glow_render->set_direction(dir);
            }
        } // if(actor)
        else
        {
            float dist = Device.GetPerceivedDist(M.c);
            float eps = r_optimize_torch ? clampr<float>(dist * 0.002f, 0.01f, 0.12f) : 0.001f;
            float d_eps = r_optimize_torch ? 0.01f : 0.001f;
            if (can_use_dynamic_lights())
            {
                light_render->set_position(M.c, eps);
                light_render->set_rotation(M.k, M.i, d_eps);

                Fvector offset = M.c;
                offset.mad(M.i, m_omni_offset.x);
                offset.mad(M.j, m_omni_offset.y);
                offset.mad(M.k, m_omni_offset.z);
                light_omni->set_position(M.c, eps);
                light_omni->set_rotation(M.k, M.i, d_eps);
            }

            glow_render->set_position(M.c, eps);
            glow_render->set_direction(M.k);
        }
    } //if(HParent())
    else
    {
        if (getVisible() && m_pPhysicsShell)
        {
            M.mulA_43(XFORM());

            m_switched_on = false;
            light_render->set_active(false);
            light_omni->set_active(false);
            glow_render->set_active(false);
        }
    }

    if (!m_switched_on)
        return;

    // calc color animator
    if (!lanim)
        return;

    int frame;
    // возвращает в формате BGR
    u32 clr = lanim->CalculateBGR(Device.fTimeGlobal, frame);

    Fcolor fclr;
    fclr.set((float)color_get_B(clr), (float)color_get_G(clr), (float)color_get_R(clr), 1.f);
    fclr.mul_rgb(fBrightness / 255.f);
    if (can_use_dynamic_lights())
    {
        light_render->set_color(fclr);
        light_omni->set_color(fclr);
    }
    glow_render->set_color(fclr);
}

void CTorch::shedule_Update(u32 dt)
{
    inherited::shedule_Update(dt);
    //Update();

    if (H_Parent() && m_switched_on && !AlwaysTheCrow() && enabled())
    {
        MakeMeCrow();
    }
}

void CTorch::UpdateCL()
{
    PROF_EVENT("CTorch::UpdateCL", PROF_CAT(GameLogic))
    inherited::UpdateCL();

    Update();
}

void CTorch::SetLanim(LPCSTR name, bool bFlicker, int flickerChance, float flickerDelay, float framerate)
{
    lanim = LALib.FindItem(name);
    if (lanim && framerate)
        lanim->SetFramerate(framerate);
    isFlickering = bFlicker;
    if (isFlickering)
    {
        l_flickerChance = flickerChance;
        l_flickerDelay = flickerDelay;
    }
}

void CTorch::ResetLanim()
{
    if (lanim)
    {
        lanim->ResetFramerate();
        if (lanim->cName != def_lanim)
            lanim = LALib.FindItem(def_lanim);
    }

    if (can_use_dynamic_lights())
    {
        light_render->set_color(def_clr);
        light_omni->set_color(def_clr);
    }
    glow_render->set_color(def_clr);

    isFlickering = false;
}

void CTorch::create_physic_shell()
{
    CPhysicsShellHolder::create_physic_shell();
}

void CTorch::activate_physic_shell()
{
    CPhysicsShellHolder::activate_physic_shell();
}

void CTorch::setup_physic_shell()
{
    CPhysicsShellHolder::setup_physic_shell();
}

void CTorch::net_Export(NET_Packet& P)
{
    inherited::net_Export(P);
    //	P.w_u8						(m_switched_on ? 1 : 0);

    BYTE F = 0;
    F |= (m_switched_on ? eTorchActive : 0);
    const CActor* pA = smart_cast<const CActor*>(H_Parent());
    if (pA)
    {
        if (pA->attached(this))
            F |= eAttached;
    }
    P.w_u8(F);
}

void CTorch::net_Import(NET_Packet& P)
{
    inherited::net_Import(P);

    BYTE F = P.r_u8();
    bool new_m_switched_on = !!(F & eTorchActive);

    if (new_m_switched_on != m_switched_on)
        Switch(new_m_switched_on);
}

bool CTorch::can_be_attached() const
{
    const CActor* pA = smart_cast<const CActor*>(H_Parent());
    if (pA)
        return pA->inventory().InSlot(this);
    else
        return true;
}

void CTorch::afterAttach()
{
    LoadLightParams();
}

void CTorch::afterDetach()
{
    inherited::afterDetach();
    Switch(false);
}

void CTorch::renderable_Render(IDSGraphManager* DM)
{
    inherited::renderable_Render(DM);
}

void CTorch::enable(bool value)
{
    inherited::enable(value);

    if (!enabled() && m_switched_on)
        Switch(false);
}
