#include "stdafx.h"
#include "player_hud_legs.h"
#include "player_hud.h"
#include "actor.h"
#include "Car.h"
#include "inventory_item.h"
#include "Inventory.h"
#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "../xrEngine/FDemoRecord.h"
#include "../xrEngine/CameraBase.h"
#include "../xrEngine/bone.h"
#include "ai_space.h"
#include "script_engine.h"

BOOL g_legs_enabled = FALSE;
float legs_fwd_offset = -0.5f;
BOOL legs_attach_to_camera = TRUE;
extern int showActorBody;
extern xr_unordered_set<CDemoRecord*> pDemoRecords;
bool DriverUsesZoneCarsHands(const CCar* car);

static bool seated_cockpit(CActor* actor)
{
    CCar* car = actor ? smart_cast<CCar*>(actor->Holder()) : nullptr;
    return car && car->DriverPoseActive() && car->HUDView() && pDemoRecords.empty();
}

void player_legs_controller::destroy()
{
    for (IKinematics** model : { &m_model, &m_shadow_model })
    {
        if (!*model)
            continue;

        if (IRenderVisual* v = (*model)->dcast_RenderVisual())
            ::Render->model_Delete(v);

        *model = nullptr;
    }

    m_visual_name = "";
}

bool player_legs_controller::resolve_config(CActor* actor, shared_str& sect, shared_str& model)
{
    PIItem outfit = actor->inventory().ItemFromSlot(OUTFIT_SLOT);
    shared_str current_outfit = outfit
        ? outfit->object().cNameSect()
        : shared_str("actor");

    if (m_last_outfit_sect == current_outfit)
    {
        sect = m_last_outfit_sect;
        model = m_last_model;
        return true;
    }

    m_last_outfit_sect = current_outfit;

    if (outfit)
    {
        if (pSettings->line_exist(m_last_outfit_sect, "legs_visual"))
        {
            sect = m_last_outfit_sect;
            m_last_model = pSettings->r_string(m_last_outfit_sect, "legs_visual");
            model = m_last_model;
            return true;
        }

        if (pSettings->line_exist(m_last_outfit_sect, "actor_visual"))
        {
            sect = m_last_outfit_sect;
            m_last_model = pSettings->r_string(m_last_outfit_sect, "actor_visual");
            model = m_last_model;
            return true;
        }

        warn_once("outfit [%s] has no legs_visual or actor_visual, fallback to default", m_last_outfit_sect.c_str());
    }

    // default
    if (pSettings->line_exist("actor", "legs_visual"))
    {
        sect = m_last_outfit_sect;
        m_last_model = pSettings->r_string(m_last_outfit_sect, "legs_visual");
        model = m_last_model;
        return true;
    }

    if (pSettings->line_exist(m_last_outfit_sect, "visual"))
    {
        sect = m_last_outfit_sect;
        m_last_model = pSettings->r_string(m_last_outfit_sect, "visual");
        model = m_last_model;
        return true;
    }

    warn_once("actor has no legs_visual or visual");

    return false;
}

void player_legs_controller::warn_once(const char* fmt, ...)
{
    string512 buf;
    va_list args;
    va_start(args, fmt);
    vsprintf_s(buf, sizeof(buf), fmt, args);
    va_end(args);

    xr_string s = make_string("! [player_legs] %s", buf).c_str();
    static xr_unordered_flat_set<xr_string> warnings;
    if (warnings.find(s) == warnings.end())
    {
        warnings.insert(s);
        Msg(s.c_str());
    }
}

bool player_legs_controller::ensure_model(const shared_str& sect, const shared_str& model)
{
    if (m_model && m_visual_name == model)
        return true;

    destroy();

    // Separate instance for the shadow pass: the full body shadow must not touch the hidden bones
    // of the main model, which is drawn again after shadows (emissive, forward passes)
    for (IKinematics** target : { &m_model, &m_shadow_model })
    {
        IRenderVisual* raw = ::Render->model_Create(model.c_str());
        if (!raw)
        {
            destroy();
            warn_once("failed to create model [%s]", model.c_str());
            return false;
        }

        IKinematics* K = smart_cast<IKinematics*>(raw);
        if (!K)
        {
            ::Render->model_Delete(raw);
            destroy();
            warn_once("model [%s] is not a skeleton", model.c_str());
            return false;
        }

        *target = K;
    }

    m_visual_name = model;

    if (pSettings->line_exist(sect, "legs_fwd_offset"))
        m_fwd_offset = pSettings->r_float(sect, "legs_fwd_offset");
    else
        m_fwd_offset = std::nullopt;

    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("_G.player_legs_controller__OnCreateLegs", funct))
        funct(sect.c_str());

    return true;
}

static void mask_cockpit_torso(IKinematics& model, bool maskArms)
{
    const u16 spine = model.LL_BoneID("bip01_spine");
    if (spine == BI_NONE)
    {
        const u16 neck = model.LL_BoneID("bip01_neck");
        if (neck != BI_NONE) model.LL_SetBoneVisible(neck, false, true);
        return;
    }

    const u16 leftShoulder = model.LL_BoneID("bip01_l_clavicle");
    const u16 rightShoulder = model.LL_BoneID("bip01_r_clavicle");
    const u16 leftArm = model.LL_BoneID("bip01_l_upperarm");
    const u16 rightArm = model.LL_BoneID("bip01_r_upperarm");
    const Fvector waist = model.LL_GetTransform(spine).c;
    // Keep the body sleeves only when the cockpit is drawing the native hands.
    const auto mask = [&](auto&& visit, CBoneData& data) -> void
    {
        const u16 id = data.GetSelfID();
        if (!maskArms && (id == leftShoulder || id == rightShoulder || id == leftArm || id == rightArm)) return;
        model.LL_SetBoneVisible(id, false, false);
        CBoneInstance& bone = model.LL_GetBoneInstance(id);
        bone.mTransform.c = waist;
        bone.mRenderTransform.mul_43(bone.mTransform, data.m2b_transform);
        for (CBoneData* child : data.children)
            visit(visit, *child);
    };
    mask(mask, model.LL_GetData(spine));
}

// TODO : clean up later
float legs_spine_offset_y = 0.1f;
void player_legs_controller::copy_bones_from_actor(CActor* actor)
{
    if (!actor || !m_model || !m_shadow_model)
        return;

    IKinematics* actor_K = actor->Visual()->dcast_PKinematics();
    if (!actor_K)
        return;

    actor_K->CalculateBones(TRUE);

    // Full body for shadows
    m_shadow_model->CopyBonesFrom(actor_K);

    const bool cockpit = seated_cockpit(actor);
    CCar* car = cockpit ? smart_cast<CCar*>(actor->Holder()) : nullptr;
    const bool zoneCarsHands = cockpit && DriverUsesZoneCarsHands(car);
    if (cockpit && !zoneCarsHands)
    {
        for (LPCSTR name : { "bip01_l_clavicle", "bip01_r_clavicle", "bip01_l_upperarm", "bip01_r_upperarm" })
        {
            const u16 id = m_model->LL_BoneID(name);
            if (id != BI_NONE && !m_model->LL_GetBoneVisible(id))
                m_model->LL_SetBoneVisible(id, true, true);
        }
    }

    m_model->CopyBonesFrom(actor_K);
    if (cockpit)
    {
        mask_cockpit_torso(*m_model, zoneCarsHands);
        return;
    }

    if (auto BoneID = m_model->LL_BoneID("bip01_spine"); BoneID != BI_NONE)
    {
        auto& BoneInstance = m_model->LL_GetData(BoneID);
        auto& transform = m_model->LL_GetTransform(BoneInstance.GetParentID());
        transform.c.y += legs_spine_offset_y;
        m_model->Bone_Calculate(&BoneInstance, &transform);
    }

    static LPCSTR bonesToHide[] = { "bip01_neck", "bip01_l_upperarm", "bip01_r_upperarm" };
    for (const auto& bone : bonesToHide)
    {
        u16 bone_id = m_model->LL_BoneID(bone);
        if (bone_id != BI_NONE)
        {
            m_model->LL_SetBoneVisible(bone_id, false, true);
        }
    }
}

void player_legs_controller::update(CActor* actor, bool isShadowPass)
{
    if (!actor) return;
    actor->XFORMShadow.set(actor->XFORM());

    if (seated_cockpit(actor))
    {
        if (ensure_model(actor->cNameSect(), actor->cNameVisual()))
        {
            copy_bones_from_actor(actor);
            m_legs_transform.set(actor->XFORM());
        }
        return;
    }

    if (!g_legs_enabled || showActorBody != 0)
    {
        destroy();
        return;
    }

    if (actor->Holder() != nullptr)
    {
        destroy();
        return;
    }

    // The cockpit masks torso bones on its private clone. Renew it when returning to the walking body.
    if (m_model)
    {
        const u16 spine = m_model->LL_BoneID("bip01_spine");
        if (spine != BI_NONE && !m_model->LL_GetBoneVisible(spine)) destroy();
    }

    shared_str sect;
    shared_str model;
    if (!resolve_config(actor, sect, model))
    {
        destroy();
        return;
    }

    if (!ensure_model(sect, model))
        return;

    // Bones of both models are set up once per frame, outside of the shadow pass
    if (!isShadowPass)
        copy_bones_from_actor(actor);

    m_legs_transform.set(actor->XFORM());
    if (legs_attach_to_camera && pDemoRecords.empty())
        m_legs_transform.c.set(Device.vCameraPosition.x, m_legs_transform.c.y, Device.vCameraPosition.z);

    Fvector fwd = m_legs_transform.k;
    fwd.y = 0.f;
    fwd.normalize_safe();

    float offset = m_fwd_offset.has_value() ? m_fwd_offset.value() : legs_fwd_offset;
    m_legs_transform.c.mad(fwd, offset);

    // Move actor's XFORM for correct shadow placement
    actor->XFORMShadow.translate_over(m_legs_transform.c);
}

void player_legs_controller::render(bool isShadowPass)
{
    IKinematics* model = isShadowPass ? m_shadow_model : m_model;
    if (!model)
        return;

    CActor* actor = Actor();
    if (!actor)
        return;

    u32 move_state = actor->MovingState();
    if ((move_state & mcClimb) && !seated_cockpit(actor))
        return;

    IRenderVisual* visual = model->dcast_RenderVisual();
    if (!visual)
        return;

    ::Render->set_Transform(&m_legs_transform);
    ::Render->add_Visual(visual);
}
