#include "pch_script.h"
#include "script_game_object.h"
#include "script_game_object_impl.h"
#include "ai/monsters/bloodsucker/bloodsucker.h"
#include "ai/monsters/poltergeist/poltergeist.h"
#include "ai/monsters/burer/burer.h"
#include "ai/monsters/zombie/zombie.h"
#include "script_sound_info.h"
#include "script_monster_hit_info.h"
#include "script_monster_enemy_info.h"
#include "script_monster_home_info.h"
#include "script_monster_movement_info.h"
#include "ai/monsters/monster_home.h"
#include "ai/monsters/control_animation_base.h"
#include "ai/monsters/control_manager_custom.h"

//////////////////////////////////////////////////////////////////////////
// Burer

void CScriptGameObject::set_force_anti_aim(bool force)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not CBaseMonster to call set_force_anti_aim");
        return;
    }

    monster->set_force_anti_aim(force);
}

bool CScriptGameObject::get_force_anti_aim()
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not CBaseMonster to call get_force_anti_aim");
        return false;
    }

    return monster->get_force_anti_aim();
}

void CScriptGameObject::burer_set_force_gravi_attack(bool force)
{
    CBurer* monster = smart_cast<CBurer*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not CBurer to call burer_set_force_gravi_attack");
        return;
    }

    monster->set_force_gravi_attack(force);
}

bool CScriptGameObject::burer_get_force_gravi_attack()
{
    CBurer* monster = smart_cast<CBurer*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not CBurer to call burer_get_force_gravi_attack");
        return false;
    }

    return monster->get_force_gravi_attack();
}

void CScriptGameObject::burer_set_request_gravi_attack(bool request)
{
    CBurer* monster = smart_cast<CBurer*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not CBurer to call burer_set_request_gravi_attack");
        return;
    }

    monster->set_request_gravi_attack(request);
}

bool CScriptGameObject::burer_get_request_gravi_attack()
{
    CBurer* monster = smart_cast<CBurer*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not CBurer to call burer_get_request_gravi_attack");
        return false;
    }

    return monster->get_request_gravi_attack();
}

//////////////////////////////////////////////////////////////////////////
// Poltergeist

void CScriptGameObject::poltergeist_set_actor_ignore(bool ignore)
{
    CPoltergeist* monster = smart_cast<CPoltergeist*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not Poltergeist to call poltergeist_set_actor_ignore");
        return;
    }

    monster->set_actor_ignore(ignore);
}

bool CScriptGameObject::poltergeist_get_actor_ignore()
{
    CPoltergeist* monster = smart_cast<CPoltergeist*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "object is not Poltergeist to call poltergeist_get_actor_ignore");
        return false;
    }

    return monster->get_actor_ignore();
}

//////////////////////////////////////////////////////////////////////////
//CAI_Bloodsucker

void CScriptGameObject::force_visibility_state(int state)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member force_visibility_state!", object().cNameSect().c_str()).c_str());
        return;
    }

    monster->force_visibility_state(state);
}

void CScriptGameObject::bloodsucker_set_force_vampire(bool force)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CAI_Bloodsucker : cannot access class member bloodsucker_set_force_vampire!");
        return;
    }
    monster->set_force_vampire(force);
}

bool CScriptGameObject::bloodsucker_get_force_vampire()
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
        return false;
    return monster->get_force_vampire();
}

void CScriptGameObject::bloodsucker_set_veto_vampire(bool veto)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CAI_Bloodsucker : cannot access class member bloodsucker_set_veto_vampire!");
        return;
    }
    monster->set_veto_vampire(veto);
}

bool CScriptGameObject::bloodsucker_get_veto_vampire()
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
        return false;
    return monster->get_veto_vampire();
}

int CScriptGameObject::get_visibility_state()
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member get_visibility_state!", object().cNameSect().c_str()).c_str());
        return CAI_Bloodsucker::full_visibility;
    }

    return monster->get_visibility_state();
}

void CScriptGameObject::set_override_animation(pcstr anim_name)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "set_override_animation: object is not of CBaseMonster class!");
        return;
    }

    monster->anim().set_override_animation(anim_name);
}

void CScriptGameObject::set_override_animation(u32 AnimType, u32 AnimIndex)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "set_override_animation: object is not of CBaseMonster class!");
        return;
    }

    monster->anim().set_override_animation_script((EMotionAnim)AnimType, AnimIndex);
}

void CScriptGameObject::clear_override_animation()
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "clear_override_animation: object is not of CBaseMonster class!");
        return;
    }

    monster->anim().clear_override_animation();
}

void CScriptGameObject::force_stand_sleep_animation(u32 index)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member force_stand_sleep_animation!", object().cNameSect().c_str()).c_str());
        return;
    }

    monster->force_stand_sleep_animation(index);
}

void CScriptGameObject::release_stand_sleep_animation()
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member release_stand_sleep_animation!", object().cNameSect().c_str()).c_str());
        return;
    }

    monster->release_stand_sleep_animation();
}

void CScriptGameObject::set_invisible(bool val)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member set_invisible!", object().cNameSect().c_str()).c_str());
        return;
    }

    val ? monster->manual_activate() : monster->manual_deactivate();
}

void CScriptGameObject::set_manual_invisibility(bool val)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member set_manual_invisibility!", object().cNameSect().c_str()).c_str());
        return;
    }
    val ? monster->set_manual_control(true) : monster->set_manual_control(false);
}

void CScriptGameObject::bloodsucker_drag_jump(CScriptGameObject* e, LPCSTR e_str, const Fvector& position, float factor)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "bloodsucker_drag_jump: CScriptGameObject : cannot process drag, anim, jump for CAI_Bloodsucker!");
        return;
    }

    CGameObject* game_object = &e->object();
    CEntityAlive* entity_alive = smart_cast<CEntityAlive*>(game_object);

    monster->set_drag_jump(entity_alive, e_str, position, factor);
}

void CScriptGameObject::set_enemy(CScriptGameObject* e)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member set_enemy!", object().cNameSect().c_str()).c_str());
        return;
    }
    CGameObject* game_object = &e->object();
    CEntityAlive* entity_alive = smart_cast<CEntityAlive*>(game_object);
    monster->SetEnemy(entity_alive);
}

void CScriptGameObject::set_vis_state(float val)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member set_vis_state!", object().cNameSect().c_str()).c_str());
        return;
    }
    if (val == 1)
    {
        monster->set_vis();
    }
    if (val == -1)
    {
        monster->set_invis();
    }
}

void CScriptGameObject::off_collision(bool val)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member off_collision!", object().cNameSect().c_str()).c_str());
        return;
    }
    monster->set_collision_off(val);
}

void CScriptGameObject::set_alien_control(bool val)
{
    CAI_Bloodsucker* monster = smart_cast<CAI_Bloodsucker*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Bloodsucker [%s]: cannot access class member set_alien_control!", object().cNameSect().c_str()).c_str());
        return;
    }

    monster->set_alien_control(val);
}

CScriptSoundInfo CScriptGameObject::GetSoundInfo()
{
    CScriptSoundInfo ret_val;

    CBaseMonster* l_tpMonster = smart_cast<CBaseMonster*>(&object());
    if (l_tpMonster)
    {
        if (l_tpMonster->SoundMemory.IsRememberSound())
        {
            SoundElem se;
            bool bDangerous;
            l_tpMonster->SoundMemory.GetSound(se, bDangerous);

            const CGameObject* pO = smart_cast<const CGameObject*>(se.who);
            ret_val.set((pO && !pO->getDestroy()) ? pO->lua_game_object() : 0, bDangerous, se.position, se.power,
                        int(se.time), int(se.type), l_tpMonster->SoundMemory.GetNumSounds());
        }
    }
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CScriptGameObject [%s]: cannot access class member GetSoundInfo!", object().cNameSect().c_str()).c_str());
    }
    return (ret_val);
}

CScriptMonsterHitInfo CScriptGameObject::GetMonsterHitInfo()
{
    CScriptMonsterHitInfo ret_val;

    CBaseMonster* l_tpMonster = smart_cast<CBaseMonster*>(&object());
    if (l_tpMonster)
    {
        if (l_tpMonster->HitMemory.is_hit())
        {
            CGameObject* pO = smart_cast<CGameObject*>(l_tpMonster->HitMemory.get_last_hit_object());
            ret_val.set((pO && !pO->getDestroy()) ? pO->lua_game_object() : 0,
                        l_tpMonster->HitMemory.get_last_hit_dir(), int(l_tpMonster->HitMemory.get_last_hit_time()),
                        l_tpMonster->HitMemory.get_last_hit_position(), l_tpMonster->HitMemory.get_num_hits());
        }
    }
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CScriptGameObject [%s]: cannot access class member GetMonsterHitInfo!", object().cNameSect().c_str()).c_str());
    }
    return (ret_val);
}

CScriptMonsterEnemyInfo CScriptGameObject::GetMonsterEnemyInfo()
{
    CScriptMonsterEnemyInfo ret_val;

    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
    {
        const CEntityAlive* enemy = monster->EnemyMan.get_enemy();
        CGameObject* pO = smart_cast<CGameObject*>(const_cast<CEntityAlive*>(enemy));
        ret_val.set((pO && !pO->getDestroy()) ? pO->lua_game_object() : 0,
                    monster->EnemyMan.get_enemy_position(),
                    monster->EnemyMan.get_enemy_vertex(),
                    int(monster->EnemyMan.get_enemy_time_last_seen()),
                    int(monster->EnemyMan.get_enemies_count()),
                    monster->EnemyMan.get_my_vertex_enemy_last_seen(),
                    monster->EnemyMan.get_enemy_vertex_enemy_last_seen());
    }
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : cannot access class member GetMonsterEnemyInfo!");
    }
    return (ret_val);
}

CScriptMonsterHomeInfo CScriptGameObject::GetMonsterHomeInfo()
{
    CScriptMonsterHomeInfo ret_val;

    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster && monster->Home)
    {
        CMonsterHome* home = monster->Home;
        bool has = home->has_home();
        ret_val.set(home->get_home_point(),
                    home->get_min_radius(), home->get_mid_radius(), home->get_max_radius(),
                    home->is_aggressive(), has, has ? home->at_home() : false);
    }
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : cannot access class member GetMonsterHomeInfo!");
    }
    return (ret_val);
}

CScriptMonsterMovementInfo CScriptGameObject::GetMonsterMovementInfo()
{
    CScriptMonsterMovementInfo ret_val;

    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
    {
        CControl_Manager& ctrl = monster->control();
        CControlPathBuilder& pb = ctrl.path_builder();
        const int path_capturer = ctrl.is_captured(ControlCom::eControlPath)
                                      ? int(ctrl.com_type(ctrl.get_capturer(ControlCom::eControlPath)))
                                      : -1;
        ret_val.set(ctrl.movement().velocity_current(), ctrl.movement().velocity_target(),
                    ctrl.movement().real_velocity(),
                    pb.path_completed(), pb.actual_all(), path_capturer);
    }
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : cannot access class member GetMonsterMovementInfo!");
    }
    return (ret_val);
}

//////////////////////////////////////////////////////////////////////////
// CBaseMonster
void CScriptGameObject::skip_transfer_enemy(bool val)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->skip_transfer_enemy(val);
}

void CScriptGameObject::set_home(LPCSTR name, float r_min, float r_max, bool aggressive, float r_mid)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->Home->setup(name, r_min, r_max, aggressive, r_mid);
}

void CScriptGameObject::set_home(u32 lv_ID, float r_min, float r_max, bool aggressive, float r_mid)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->Home->setup(lv_ID, r_min, r_max, aggressive, r_mid);
}

void CScriptGameObject::remove_home()
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->Home->remove_home();
}

bool CScriptGameObject::fake_death_fall_down()
{
    CZombie* monster = smart_cast<CZombie*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CZombie [%s]: cannot access class member fake_death_fall_down!", object().cNameSect().c_str()).c_str());
        return false;
    }

    return monster->fake_death_fall_down();
}

void CScriptGameObject::fake_death_stand_up()
{
    CZombie* monster = smart_cast<CZombie*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CZombie [%s]: cannot access class member fake_death_stand_up!", object().cNameSect().c_str()).c_str());
        return;
    }

    monster->fake_death_stand_up();
}

void CScriptGameObject::berserk()
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->set_berserk();
}

void CScriptGameObject::set_custom_panic_threshold(float value)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->set_custom_panic_threshold(value);
}

void CScriptGameObject::set_default_panic_threshold()
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->set_default_panic_threshold();
}

void CScriptGameObject::set_monster_melee_strike(LPCSTR anim_left, LPCSTR anim_right, float rear_arc_deg)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (!monster || !monster->Visual())
        return;
    monster->com_man().add_melee_jump_data(anim_left, anim_right);
    // rear_arc_deg is the size of the rear cone that triggers the strike; <= 0 keeps 120 (the useful arc).
    // the engine fires when the enemy sits beyond (180 - arc/2) degrees off the front, so a wider arc = a lower threshold.
    float arc = (rear_arc_deg > 0.f) ? rear_arc_deg : 120.f;
    monster->set_melee_face_eps((180.f - arc * 0.5f) * 0.0174532925f);
}

void CScriptGameObject::set_max_hear_dist(float value)
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->set_max_hear_dist(value);
}

void CScriptGameObject::restore_max_hear_dist()
{
    CBaseMonster* monster = smart_cast<CBaseMonster*>(&object());
    if (monster)
        monster->restore_max_hear_dist();
}
