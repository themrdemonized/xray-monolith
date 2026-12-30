#pragma once
#include "firedeps.h"
#include "../xrEngine/ObjectAnimator.h"
#include "../Include/xrRender/Kinematics.h"
#include "../Include/xrRender/KinematicsAnimated.h"
#include "actor_defs.h"
#include "player_hud_legs.h"

#define SCOPE_ATTACH_IDX 2

class player_hud;
class CHudItem;
class CMotionDef;

struct motion_descr
{
    MotionID mid;
    shared_str name;
};

struct player_hud_motion
{
    shared_str m_alias_name;
    shared_str m_base_name;
    shared_str m_additional_name;
    float m_anim_speed = 1.f;
    float m_anim_end = 0.f;
    xr_vector<motion_descr> m_animations;
};

struct player_hud_motion_container
{
    xr_vector<player_hud_motion> m_anims;
    player_hud_motion* find_motion(const shared_str& name);
    void load(IKinematicsAnimated* model, const shared_str& sect);
    // additive animations
    BOOL load_single_motion(IKinematicsAnimated* model, const shared_str& alias, const shared_str& hand_anim, const shared_str& item_anim);
};

struct hand_motions
{
    shared_str section;
    player_hud_motion_container pm;
};

enum eMovementLayers
{
    eAimWalk = 0,
    eAimCrouch,
    eCrouch,
    eWalk,
    eRun,
    eSprint,
    eAimIdle,
    eIdle,
    move_anms_end
};

struct movement_layer
{
    xr_unique_ptr<CObjectAnimator> anm = xr_make_unique<CObjectAnimator>();
    float blend_amount[2];
    bool active;
    float m_power;
    Fmatrix blend;
    u8 m_part;

    movement_layer()
    {
        blend.identity();
        blend_amount[0] = 0.f;
        blend_amount[1] = 0.f;
        active = false;
        m_power = 1.f;
    }

    void Load(LPCSTR name)
    {
        if (xr_strcmp(name, anm->Name()))
            anm->Load(name);
    }

    void Play(bool bLoop = true)
    {
        if (!anm->Name() || !xr_strcmp("", anm->Name()))
            return;

        if (IsPlaying())
        {
            active = true;
            return;
        }

        anm->Play(bLoop);
        active = true;
    }

    bool IsPlaying()
    {
        return anm->IsPlaying();
    }

    void Stop(bool bForce)
    {
        if (bForce)
        {
            anm->Stop();
            blend_amount[0] = 0.f;
            blend_amount[1] = 0.f;
            blend.identity();
        }

        active = false;
    }

    const Fmatrix& XFORM(u8 part)
    {
        auto min_jerk_interp = [](float t)
        {
            return 10 * t * t * t - 15 * t * t * t * t + 6 * t * t * t * t * t;
        };

        float eased = min_jerk_interp(blend_amount[part]);

        // Rotation interpolation
        Fquaternion qA;
        qA.identity();
        Fquaternion qB;
        qB.set(anm->XFORM());
        {
            // Take m_power into account
            Fvector axis;
            float angle;
            if (qB.get_axis_angle(axis, angle))
            {
                angle *= m_power;
                qB.rotation(axis, angle);
            }
        }
        Fquaternion q;
        q.slerp(qA, qB, eased);

        // Translation interpolation
        Fvector t = anm->XFORM().c;
        t.mul(m_power * eased);

        blend.mk_xform(q, t);
        return blend;
    }
};

struct script_layer
{
    shared_str m_name;
    xr_unique_ptr<CObjectAnimator> anm = xr_make_unique<CObjectAnimator>();
    float blend_amount;
    float m_power;
    bool active;
    Fmatrix blend;
    u8 m_part;
    shared_str m_pivot_bone;
    float m_fade_time;

    script_layer(LPCSTR name, u8 part, float speed = 1.f, float power = 1.f, bool looped = true, LPCSTR pivot_bone = nullptr)
    {
        m_name = name;
        m_part = part;
        m_power = power;
        m_pivot_bone = pivot_bone;
        m_fade_time = .4f;
        blend.identity();
        anm->Load(name);
        anm->Play(looped);
        anm->Speed() = speed;
        blend_amount = 0.f;
        active = true;
    }

    bool IsPlaying()
    {
        return anm->IsPlaying();
    }

    void Stop(bool bForce)
    {
        if (bForce)
        {
            anm->Stop();
            blend_amount = 0.f;
            blend.identity();
        }

        active = false;
    }

    const Fmatrix& XFORM()
    {
        auto min_jerk_interp = [](float t)
        {
            return 10 * t * t * t - 15 * t * t * t * t + 6 * t * t * t * t * t;
        };

        float eased = min_jerk_interp(blend_amount);

        // Rotation interpolation
        Fquaternion qA;
        qA.identity();
        Fquaternion qB;
        qB.set(anm->XFORM());
        {
            // Take m_power into account
            Fvector axis;
            float angle;
            if (qB.get_axis_angle(axis, angle))
            {
                angle *= m_power;
                qB.rotation(axis, angle);
            }
        }
        Fquaternion q;
        q.slerp(qA, qB, eased);

        // Translation interpolation
        Fvector t = anm->XFORM().c;
        t.mul(m_power * eased);

        blend.mk_xform(q, t);
        return blend;
    }
};

struct hud_offset
{
    Fvector m_pos;
    Fvector m_rot;
    float blend_amount;
    float m_fade_time;
    bool active;
    Fmatrix blend;

    hud_offset()
    {
        clear();
    }

    void clear()
    {
        m_pos.set(0.f, 0.f, 0.f);
        m_rot.set(0.f, 0.f, 0.f);
        blend_amount = 0.f;
        m_fade_time = .4f;
        active = false;
        blend.identity();
    }

    const Fmatrix& XFORM()
    {
        auto min_jerk_interp = [](float t)
        {
            return 10 * t * t * t - 15 * t * t * t * t + 6 * t * t * t * t * t;
        };

        float eased = min_jerk_interp(blend_amount);

        Fvector ypr = m_rot;
        ypr.mul(PI / 180.f);

        Fmatrix full;
        // rotation signs match aim_hud_offset_rot
        full.setHPB(-ypr.x, -ypr.y, -ypr.z);

        Fquaternion qA;
        qA.identity();
        Fquaternion qB;
        qB.set(full);
        Fquaternion q;
        q.slerp(qA, qB, eased);

        Fvector t = m_pos;
        t.mul(eased);

        blend.mk_xform(q, t);
        return blend;
    }
};

struct BoneCallbackParams
{
    Fvector m_current;
    Fvector m_target;

    BoneCallbackParams()
    {
        m_current = {0, 0, 0};
        m_target = {0, 0, 0};
    }
};

enum EBoneCallbackParam
{
    r_finger0 = 0,
    r_finger01,
    r_finger02,
    //bip01_r_finger1,
    //bip01_r_finger11,
    //bip01_r_finger12,
};

struct hud_item_measures
{
    enum
    {
        e_fire_point = (1 << 0),
        e_fire_point2 = (1 << 1),
        e_shell_point = (1 << 2),
        e_16x9_mode_now = (1 << 3),
        e_fire_point_silencer = (1 << 4)
    };

    Flags8 m_prop_flags;

    Fvector m_item_attach[2];      // pos,rot
    Fvector m_hands_offset[2][9];  // pos,rot/ normal,aim,GL,aim_alt,safemode, normal2, attach_base (MAS), attach_mount (MAS) --#SM+#--
    Fvector m_strafe_offset[4][2]; // pos,rot,data1,data2/ normal,aim-GL	 --#SM+#--

    u16 m_fire_bone;
    Fvector m_fire_point_offset;
    u16 m_fire_bone2;
    Fvector m_fire_point2_offset;
    u16 m_fire_bone_silencer;
    Fvector m_fire_point_silencer;
    Fvector m_fire_direction;
    u16 m_shell_bone;
    Fvector m_shell_point_offset;

    Fvector m_hands_attach[2]; //pos,rot

    void load(const shared_str& sect_name, IKinematics* K);

    struct inertion_params
    {
        float m_tendto_speed;
        float m_tendto_speed_aim;
        float m_tendto_ret_speed;
        float m_tendto_ret_speed_aim;

        float m_min_angle;
        float m_min_angle_aim;

        Fvector4 m_offset_LRUD;
        Fvector4 m_offset_LRUD_aim;
    };

    inertion_params m_inertion_params;

    struct shooting_params
    {
        bool bShootShake;
        Fvector4 m_shot_max_offset_LRUD;
        Fvector4 m_shot_max_offset_LRUD_aim;
        Fvector2 m_shot_offset_BACKW;
        float m_ret_speed;
        float m_ret_speed_aim;
        float m_min_LRUD_power;
    };

    shooting_params m_shooting_params;

    float m_fFreelookZOffset;
    bool m_bLeadGunLeftHand;
    float m_attach_scale;
};

// hip inertia and strafe values a kept script hand sways on
struct hud_sway_params
{
    float m_tendto_speed;
    float m_tendto_ret_speed;
    float m_min_angle;
    Fvector4 m_offset_LRUD;

    Fvector m_strafe_pos;
    Fvector m_strafe_rot;
    float m_strafe_enabled;
    float m_strafe_time;
    float m_strafe_cam_limit;
    float m_strafe_cam_min_angle;

    hud_sway_params();
    void load(const shared_str& sect_name);
    void load(const hud_item_measures& measures);
    void blend(const hud_sway_params& src, float weight);
};

// per hand sway source weights for hands, item and own values, and the hand's sway factors
struct hud_sway
{
    Fvector m_weights;
    bool m_custom;
    bool m_own_valid;
    hud_sway_params m_own;

    float m_fLR_CameraFactor;
    float m_fLR_MovingFactor;
    float m_fLR_InertiaFactor;
    float m_fUD_InertiaFactor;

    hud_sway()
    {
        clear();
        reset();
    }

    void clear()
    {
        m_weights.set(1.f, 0.f, 0.f);
        m_custom = false;
        m_own_valid = false;
    }

    void reset()
    {
        m_fLR_CameraFactor = 0.f;
        m_fLR_MovingFactor = 0.f;
        m_fLR_InertiaFactor = 0.f;
        m_fUD_InertiaFactor = 0.f;
    }
};

// additive animations struct to hold blend IDs
struct anim_play_returns
{
    u32 anim_time_hands = 0;
    u32 anim_time_item = 0;
    IntVec m_model_blend_id;
    IntVec m_model_2_blend_id;
    IntVec Item_BlendID;
    u16 mode = 0;
};

struct attachable_hud_item
{
    player_hud* m_parent;
    CHudItem* m_parent_hud_item;
    shared_str m_sect_name;
    IKinematics* m_model;
    u16 m_attach_place_idx;
    hud_item_measures m_measures;

    shared_str m_shell_particles;
    bool m_shell_particles_override = false;

    //runtime positioning
    Fmatrix m_attach_offset;
    Fmatrix m_item_transform, m_item_transform_prev;

    // ver; final anim speed holder for use in motion mark timing scaling
    float final_anim_speed;

    player_hud_motion_container* m_hand_motions;

    attachable_hud_item(player_hud* pparent) : m_parent(pparent), m_upd_firedeps_frame(u32(-1)), m_parent_hud_item(nullptr),
                                               m_model(nullptr), m_attach_place_idx(0), m_attach_offset(Fidentity), m_item_transform(Fidentity), m_item_transform_prev(Fidentity), m_measures(), m_hand_motions(nullptr)
    {
    }
    ~attachable_hud_item();
    void load(const shared_str& sect_name);
    void update(bool bForce);
    void update_attachments_xform();
    void setup_firedeps(firedeps& fd);
    void render(IDSGraphManager* DM);
    void render_item_ui();
    bool render_item_ui_query();
    bool need_renderable();
    void set_bone_visible(const shared_str& bone_name, BOOL bVisibility, BOOL bSilent = FALSE);
    void debug_draw_firedeps();
    player_hud_motion* find_motion(const shared_str& anm_name);
    //hands bind position
    Fvector& hands_attach_pos();
    Fvector& hands_attach_rot();

    //hands runtime offset
    Fvector& hands_offset_pos();
    Fvector& hands_offset_rot();

    Fvector& aim_offset_pos();
    Fvector& aim_offset_rot();

    Fvector& alt_aim_offset_pos();
    Fvector& alt_aim_offset_rot();

    Fvector& attach_base_offset_pos();
    Fvector& attach_base_offset_rot();
    Fvector& attach_mount_offset_pos();
    Fvector& attach_mount_offset_rot();
    float attach_scale();

    //props
    u32 m_upd_firedeps_frame;
    void tune(Ivector values);
    u32 anim_play(const shared_str& anim_name, BOOL bMixIn, const CMotionDef*& md, u8& rnd, float& speed, bool bMixIn2 = true);
    // additive animations
    u32 add_anim_play(const shared_str& anim_name, BOOL bMixIn, const CMotionDef*& md, u8& rnd, float& speed, bool bMixIn2 = true, anim_play_returns* returns = nullptr);
    void ClearAddBlends(anim_play_returns* returns = nullptr);
    // verdatim
    BOOL load_single_motion(shared_str sect_name, shared_str alias, shared_str hand_anim, shared_str item_anim);
    u16 get_motion_flag(const shared_str& anm_name_b);
    BOOL set_motion_flag(const shared_str& anm_name_b, u16 fl, BOOL Override);
    xr_vector<shared_str> ListMotions();
};

class player_hud
{
public:
    player_hud();
    ~player_hud();
    void load(const shared_str& model_name, bool force = false);
    void load_script(LPCSTR section);
    void reset_model_script()
    {
        script_override_arms = false;
        load(m_sect_name, true);
    };
    void load_default()
    {
        load("actor_hud_05", true);
    };
    void update(const Fmatrix& trans);
    void updateMovementLayerState();
    void StopScriptAnim(bool forced = false);
    void create_script_anim_item_model(LPCSTR section);
    void delete_script_anim_item_model();
    void PlayBlendAnm(LPCSTR name, u8 part = 0, float speed = 1.f, float power = 1.f, bool bLooped = true, bool no_restart = false, LPCSTR pivot_bone = nullptr);
    void StopBlendAnm(LPCSTR name, bool bForce = false);
    void StopAllBlendAnms(bool bForce);
    float SetBlendAnmTime(LPCSTR name, float time);
    void set_current_blend_falloff(u8 part, float falloff);
    void set_hand_pose(u8 hand, LPCSTR sect, LPCSTR anm, float accrue = 0.f, float falloff = 0.f, bool mixin = true);
    void clear_hand_pose(u8 hand, float accrue = 0.f, float falloff = 0.f);
    void render_hud(IDSGraphManager* DM);
    void render_item_ui();
    bool render_item_ui_query();
    u32 anim_play(u16 part, const MotionID& M, BOOL bMixIn, const CMotionDef*& md, float speed, u16 override_part = u16(-1));
    // additive animations
    u32 add_anim_play(u16 part, const MotionID& M, BOOL bMixIn, const CMotionDef*& md, float speed, u16 override_part, anim_play_returns* returns);
    BOOL create_hand_motion(shared_str section, shared_str alias, shared_str hand_anim, shared_str item_anim);

    u32 script_anim_play(u8 hand, LPCSTR itm_name, LPCSTR anm_name, bool bMixIn = true, float speed = 1.f);
    const shared_str& section_name() const
    {
        return m_sect_name;
    }
    bool set_hands_visuals(LPCSTR right_visual, LPCSTR left_visual);
    bool SetBareHands(LPCSTR section);
    const shared_str& bare_hands_section() const
    {
        return m_bare_hands_sect;
    }
    bool bare_hands_active() const;
    void OnFrame();
    void net_Relcase(CObject* obj);

    u8 script_anim_part;
    // the part of the last script motion, kept while the offset blends back out
    u8 script_anim_last_part;
    bool script_anim_keep_freelook[2];
    hud_offset m_hud_offsets[2];
    hud_sway m_hud_sway[2];
    hud_sway_params m_hud_sway_hands;
    shared_str m_hud_sway_hands_sect;
    Fvector script_anim_offset[2];
    shared_str script_anim_section;
    shared_str script_anim_name;
    u32 script_anim_end;
    float script_anim_offset_factor;
    bool m_bStopAtEndAnimIsRunning;
    bool script_anim_item_attached;
    bool script_override_arms;
    bool script_anim_lead_gun;
    float script_anim_lock_camera;
    float script_anim_lock_camera_target;
    float script_anim_lock_camera_time;
    IKinematicsAnimated* script_anim_item_model;
    Fvector item_pos[2];
    Fmatrix m_item_pos;
    u8 m_attach_idx;
    bool override_hand_pose[2];

    //Movement animation layers: 0 = aim_walk, 1 = aim_crouch, 2 = crouch, 3 = walk, 4 = run, 5 = sprint
    xr_vector<movement_layer*> m_movement_layers;
    xr_vector<script_layer*> m_script_layers;

    xr_vector<hand_motions*> m_hand_motions;
    player_hud_motion_container* get_hand_motions(LPCSTR section);

    void update_script_item();

    void attach_item(CHudItem* item);
    void re_sync_anim(u8 part);
    void re_sync_hand(bool left, float accrue = 0.f, float falloff = 0.f);
    void set_part_cycle_time(u8 part, float time, float set_time = 0.f);
    void set_part_cycle_speed(u8 part, float speed);
    bool allow_activation(CHudItem* item);
    attachable_hud_item* attached_item(u16 item_idx)
    {
        return m_attached_items[item_idx];
    };
    void detach_item_idx(u16 idx);
    void detach_item(CHudItem* item);

    bool allow_script_anim();
    int script_anim_blocked_reason();
    bool need_blend_anm(u8 part);

    void StopBlendAnmFade(LPCSTR name, bool bForce, float fade_time);
    bool BlendAnmState(LPCSTR name, bool& active, float& blend);

    void SetHudOffset(u8 part, const Fvector& pos, const Fvector& rot, float fade_time);
    void ClearHudOffset(u8 part, float fade_time);
    void SetScriptAnimFreelook(u8 part, bool keep);
    void SetHudSway(u8 part, float hands, float item, float own);
    void SetHudSwaySection(u8 part, LPCSTR section);
    void ClearHudSway(u8 part);
    bool hud_sway_active(u8 hand) const;
    void update_hud_sway(const Fmatrix& base, const bool* hands, Fmatrix& trans, Fmatrix& trans_2);

    void detach_all_items()
    {
        m_attached_items[0] = NULL;
        m_attached_items[1] = NULL;
        m_attached_items[SCOPE_ATTACH_IDX] = NULL;
    };

    Fmatrix m_transform, m_transform_prev;
    Fmatrix m_transform_2, m_transform_2_prev;

    Fmatrix m_attach_offset;
    Fmatrix m_attach_offset_2;

    void calc_transform(u16 attach_slot_idx, const Fmatrix& offset, Fmatrix& result, bool leadGun = false);
    void tune(Ivector values);
    u32 motion_length(const MotionID& M, const CMotionDef*& md, float speed, bool ignore_stop_at_end = false);
    u32 motion_length_script(LPCSTR section, LPCSTR anm_name, float speed);
    u32 motion_length(const shared_str& anim_name, const shared_str& hud_name, const CMotionDef*& md, u8 anim_idx = 0, bool ignore_stop_at_end = false);
    bool motion_is_stop_at_end(const shared_str& anim_name, const shared_str& hud_name);
    void OnMovementChanged(ACTOR_DEFS::EMoveCommand cmd);
    bool inertion_allowed();

private:
    void setup_hands(const shared_str& player_hud_sect, bool b_reload);
    void notify_hands_changed(const shared_str& prev_sect);
    void update_bare_hands();
    u8 bare_hands_idle_kind();
    const Fvector attach_rot(u8 part) const;
    const Fvector attach_pos(u8 part) const;
    shared_str m_sect_name;
    shared_str m_bare_hands_sect;
    player_hud_motion_container* m_bare_hands_motions;
    u8 m_bare_hands_idle;
    bool m_bare_hands_live;
    bool m_bare_hands_replay;
    xr_vector<u16> m_ancors;
    attachable_hud_item* m_attached_items[3];
    static void _BCL FingerCallback(CBoneInstance* B);

public:
    IKinematicsAnimated* m_model;
    IKinematicsAnimated* m_model_2;
    Fvector m_adjust_offset[2][10]; // pos,rot/ normal,aim,GL,aim_alt,safemode, normal2, attach_base, attach_mount, aim for attach, alt aim for attach
    Fvector m_adjust_obj[2];        // pos,rot; used for the item/weapon itself
    Fvector m_adjust_ui_offset[2];  // pos,rot; used for custom device ui

    Fvector m_adjust_firepoint_shell[2][2];
    xr_map<EBoneCallbackParam, BoneCallbackParams*> m_bone_callback_params; // bonename,params
    int m_edit_attachment;
    float m_adjust_zoom_factor[3];
    float m_adjust_scale;
    bool m_adjust_mode;
    u16 m_edit_bone;
    xr_pair<Fmatrix, bool> m_ik_transforms[8];

    // Lua supplies the left-hand target; both arms are finalized after HUD layers.
    void finalize_hands_ik();
    void solve_hand_ik(int arm);
    // Script hand numbering: 0 right, 1 left, 2 both (setter only).
    void set_arm_ik_enabled(u8 hand, bool enabled);
    u32 m_ik_frame = u32(-1);
    struct ArmIK
    {
        bool enabled = false;
        bool initialized = false;
        Fmatrix wrist_from_forearm;
        Fmatrix hand_from_forearm;
        Fvector animation_pole_direction;
        bool animation_pole_direction_valid = false;
        u16 bones[4];
        float lengths[3];
        Fvector pole;
    };
    ArmIK m_arm_ik[2];                  // Left, right.
    Fmatrix m_ik_shoulder_reference[2]; // Camera + idle HUD offset + model attachment, left/right.
    void update_ik_shoulder_reference(const Fmatrix& camera);

    void reset_thumb(bool bForce)
    {
        if (bForce)
        {
            m_bone_callback_params[r_finger0]->m_current.set(0.f, 0.f, 0.f);
            m_bone_callback_params[r_finger01]->m_current.set(0.f, 0.f, 0.f);
            m_bone_callback_params[r_finger02]->m_current.set(0.f, 0.f, 0.f);
        }

        m_bone_callback_params[r_finger0]->m_target.set(0.f, 0.f, 0.f);
        m_bone_callback_params[r_finger01]->m_target.set(0.f, 0.f, 0.f);
        m_bone_callback_params[r_finger02]->m_target.set(0.f, 0.f, 0.f);
    }

    /*void reset_triggerfinger(bool bForce)
    {
        if (bForce)
        {
            m_bone_callback_params[bip01_r_finger1]->m_current.set(0.f, 0.f, 0.f);
            m_bone_callback_params[bip01_r_finger11]->m_current.set(0.f, 0.f, 0.f);
            m_bone_callback_params[bip01_r_finger12]->m_current.set(0.f, 0.f, 0.f);
        }

        m_bone_callback_params[bip01_r_finger1]->m_target.set(0.f, 0.f, 0.f);
        m_bone_callback_params[bip01_r_finger11]->m_target.set(0.f, 0.f, 0.f);
        m_bone_callback_params[bip01_r_finger12]->m_target.set(0.f, 0.f, 0.f);
    }*/

    DECLARE_SCRIPT_REGISTER_FUNCTION
};

extern player_hud* g_player_hud;

// -1 follows the console flag, 0 forces the movement blend off, 1 forces it on
extern int g_blend_move_anims_override;
bool blend_move_anims_enabled();
