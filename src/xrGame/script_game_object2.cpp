////////////////////////////////////////////////////////////////////////////
//	Module 		: script_game_object_script2.cpp
//	Created 	: 17.11.2004
//  Modified 	: 17.11.2004
//	Author		: Dmitriy Iassenev
//	Description : Script game object class script export
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "script_game_object.h"
#include "script_game_object_impl.h"
#include "ai_space.h"
#include "script_engine.h"
#include "../xrEngine/Render.h"
#include "explosive.h"
#include "script_zone.h"
#include "object_handler.h"
#include "script_hit.h"
#include "../Include/xrRender/Kinematics.h"
#include "pda.h"
#include "InfoPortion.h"
#include "memory_manager.h"
#include "ai_phrasedialogmanager.h"
#include "xrMessages.h"
#include "custommonster.h"
#include "memory_manager.h"
#include "visual_memory_manager.h"
#include "sound_memory_manager.h"
#include "hit_memory_manager.h"
#include "enemy_manager.h"
#include "item_manager.h"
#include "danger_manager.h"
#include "memory_space.h"
#include "actor.h"
#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/CameraBase.h"
#include "ai/stalker/ai_stalker.h"
#include "car.h"
#include "movement_manager.h"
#include "detail_path_manager.h"
#include "Inventory.h"
#include "InventoryOwner.h"
#include "CharacterPhysicsSupport.h"

#ifdef PROJECTOR_NEW
#include "searchlight.h"
#endif

void CScriptGameObject::explode(u32 level_time)
{
    CExplosive* explosive = smart_cast<CExplosive*>(&object());
    if (object().H_Parent())
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CExplosive : cannot explode object wiht parent!");
        return;
    }

    if (!explosive)
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CExplosive [%s]: cannot access class member explode!", object().cNameSect().c_str()).c_str());
    else
    {
        Fvector normal;
        explosive->FindNormal(normal);
        explosive->SetInitiator(object().ID());
        explosive->GenExplodeEvent(object().Position(), normal);
    }
}

void CScriptGameObject::set_initiator(u16 id)
{
    CExplosive* explosive = smart_cast<CExplosive*>(&object());
    if (!explosive)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CExplosive : cannot access class member set_initiator!");
        return;
    }

    explosive->SetInitiator(id);
}

bool CScriptGameObject::active_zone_contact(u16 id)
{
    CScriptZone* script_zone = smart_cast<CScriptZone*>(&object());
    if (!script_zone)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CScriptZone [%s]: cannot access class member active_zone_contact!", object().cNameSect().c_str()).c_str());
        return (false);
    }
    return (script_zone->active_contact(id));
}

CScriptGameObject* CScriptGameObject::best_weapon()
{
    CObjectHandler* object_handler = smart_cast<CObjectHandler*>(&object());
    if (!object_handler)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CScriptEntity [%s]: cannot access class member best_weapon!", object().cNameSect().c_str()).c_str());
        return (0);
    }
    else
    {
        //Alundaio: extra security
        CGameObject* game_object = object_handler->best_weapon() ? &object_handler->best_weapon()->object() : NULL;
        if (!game_object)
            return (0);

        if (!game_object->H_Parent() || game_object->H_Parent()->ID() != object().ID())
            return (0);
        //-Alundaio
        return (game_object->lua_game_object());
    }
}

void CScriptGameObject::set_item(MonsterSpace::EObjectAction object_action)
{
    CObjectHandler* object_handler = smart_cast<CObjectHandler*>(&object());
    if (!object_handler)
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CObjectHandler [%s]: cannot access class member set_item!", object().cNameSect().c_str()).c_str());
    else
        object_handler->set_goal(object_action);
}

void CScriptGameObject::set_item(MonsterSpace::EObjectAction object_action, CScriptGameObject* lua_game_object)
{
    CObjectHandler* object_handler = smart_cast<CObjectHandler*>(&object());
    if (!object_handler)
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CObjectHandler [%s]: cannot access class member set_item!", object().cNameSect().c_str()).c_str());
    else
        object_handler->set_goal(object_action, lua_game_object ? &lua_game_object->object() : 0);
}

void CScriptGameObject::set_item(MonsterSpace::EObjectAction object_action, CScriptGameObject* lua_game_object,
                                 u32 queue_size)
{
    CObjectHandler* object_handler = smart_cast<CObjectHandler*>(&object());
    if (!object_handler)
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CObjectHandler [%s]: cannot access class member set_item!", object().cNameSect().c_str()).c_str());
    else
        object_handler->set_goal(object_action, lua_game_object ? &lua_game_object->object() : 0, queue_size,
                                 queue_size);
}

void CScriptGameObject::set_item(MonsterSpace::EObjectAction object_action, CScriptGameObject* lua_game_object,
                                 u32 queue_size, u32 queue_interval)
{
    CObjectHandler* object_handler = smart_cast<CObjectHandler*>(&object());
    if (!object_handler)
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CObjectHandler [%s]: cannot access class member set_item!", object().cNameSect().c_str()).c_str());
    else
        object_handler->set_goal(object_action, lua_game_object ? &lua_game_object->object() : 0, queue_size,
                                 queue_size, queue_interval, queue_interval);
}

void CScriptGameObject::play_cycle(LPCSTR anim, bool mix_in)
{
    IKinematicsAnimated* sa = smart_cast<IKinematicsAnimated*>(object().Visual());
    if (sa)
    {
        MotionID m = sa->ID_Cycle(anim);
        if (m)
            sa->PlayCycle(m, (BOOL)mix_in);
        else
        {
            ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "play_cycle: CGameObject : has not cycle %s",
                                            anim);
        }
    }
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "play_cycle: CGameObject : is not animated object");
    }
}

void CScriptGameObject::play_cycle(LPCSTR anim)
{
    play_cycle(anim, true);
}

u32 CScriptGameObject::get_motion_length(LPCSTR name) const
{
    IKinematicsAnimated* animated = smart_cast<IKinematicsAnimated*>(object().Visual());
    if (!animated)
        return 0;

    // ID_Cycle_Safe returns an invalid id for a motion the model lacks, and LL_GetMotionDef only VERIFYs it
    MotionID motion = animated->ID_Cycle_Safe(name);
    if (!motion.valid())
        return 0;

    CMotionDef* def = animated->LL_GetMotionDef(motion);
    if (!def || !def->StopAtEnd() || def->Speed() <= 0.f)
        return 0;

    // iFloor misreads a value of 2^31 or more; 2147483520 is the largest float below it
    const float length_ms = _min(1000.f * animated->LL_GetRootMotion(motion)->GetLength() / def->Speed(), 2147483520.f);
    return iFloor(0.5f + length_ms);
}

void CScriptGameObject::Hit(CScriptHit* tpLuaHit)
{
    CScriptHit& tLuaHit = *tpLuaHit;
    // SHit's default source id is 0, the actor: a hit without a draftsman would count as the actor's
    if (!tLuaHit.m_tpDraftsman)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject [%s]: cannot hit without a draftsman!", object().cName().c_str());
        return;
    }

    NET_Packet P;
    SHit HS;
    HS.GenHeader(GE_HIT, object().ID());
    HS.ApplyScriptHit(&tLuaHit);
    if (xr_strlen(tLuaHit.m_caBoneName))
    {
        IKinematics* V = smart_cast<IKinematics*>(object().Visual());
        if (V)
            HS.boneID = (V->LL_BoneID(tLuaHit.m_caBoneName));
    }
    HS.p_in_bone_space = Fvector().set(0, 0, 0);
    HS.Write_Packet(P);

    object().u_EventSend(P);
}

#pragma todo("Dima to Dima : find out why user defined conversion operators work incorrect")

CScriptGameObject::operator CObject*()
{
    return (&object());
}

CScriptGameObject* CScriptGameObject::GetBestEnemy()
{
    const CCustomMonster* monster = smart_cast<const CCustomMonster*>(&object());
    if (!monster)
        return (0);

    if (monster->memory().enemy().selected())
        return (monster->memory().enemy().selected()->lua_game_object());
    return (0);
}

const CDangerObject* CScriptGameObject::GetBestDanger()
{
    const CCustomMonster* monster = smart_cast<const CCustomMonster*>(&object());
    if (!monster)
        return (0);

    if (!monster->memory().danger().selected())
        return (0);

    return (monster->memory().danger().selected());
}

CScriptGameObject* CScriptGameObject::GetBestItem()
{
    const CCustomMonster* monster = smart_cast<const CCustomMonster*>(&object());
    if (!monster)
        return (0);

    if (monster->memory().item().selected())
        return (monster->memory().item().selected()->lua_game_object());
    return (0);
}

u32 CScriptGameObject::memory_time(const CScriptGameObject& lua_game_object)
{
    if (CActor* actor = smart_cast<CActor*>(&object()))
        return (actor->visual_memory()->memory_time(&lua_game_object.object()));

    if (CCustomMonster* monster = smart_cast<CCustomMonster*>(&object()))
        return (monster->memory().memory_time(&lua_game_object.object()));

    ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                    make_string("CScriptEntity [%s]: cannot access class member memory_time!", object().cNameSect().c_str()).c_str());
    return (0);
}

Fvector CScriptGameObject::memory_position(const CScriptGameObject& lua_game_object)
{
    if (CActor* actor = smart_cast<CActor*>(&object()))
        return (actor->visual_memory()->memory_position(&lua_game_object.object()));

    if (CCustomMonster* monster = smart_cast<CCustomMonster*>(&object()))
        return (monster->memory().memory_position(&lua_game_object.object()));

    ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                    make_string("CScriptEntity [%s]: cannot access class member memory_position!", object().cNameSect().c_str()).c_str());
    return (Fvector().set(0.f, 0.f, 0.f));
}

void CScriptGameObject::enable_memory_object(CScriptGameObject* game_object, bool enable)
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CGameObject [%s]: cannot access class member enable_memory_object!", object().cNameSect().c_str()).c_str());
    else
        monster->memory().enable(&game_object->object(), enable);
}

const xr_vector<CNotYetVisibleObject>& CScriptGameObject::not_yet_visible_objects() const
{
    if (CActor* actor = smart_cast<CActor*>(&object()))
        return (actor->visual_memory()->not_yet_visible_objects());

    if (CCustomMonster* monster = smart_cast<CCustomMonster*>(&object()))
        return (monster->memory().visual().not_yet_visible_objects());

    ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                    make_string("CGameObject [%s]: cannot access class member not_yet_visible_objects!", object().cNameSect().c_str()).c_str());
    NODEFAULT;
}

float CScriptGameObject::visibility_threshold() const
{
    if (CActor* actor = smart_cast<CActor*>(&object()))
        return (actor->visual_memory()->visibility_threshold());

    if (CCustomMonster* monster = smart_cast<CCustomMonster*>(&object()))
        return (monster->memory().visual().visibility_threshold());

    ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                    make_string("CGameObject [%s]: cannot access class member visibility_threshold!", object().cNameSect().c_str()).c_str());
    NODEFAULT;
}

void CScriptGameObject::enable_vision(bool value)
{
    if (CActor* actor = smart_cast<CActor*>(&object()))
    {
        actor->visual_memory()->enable(value);
        return;
    }

    if (CCustomMonster* monster = smart_cast<CCustomMonster*>(&object()))
    {
        monster->memory().visual().enable(value);
        return;
    }

    ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                    make_string("CVisualMemoryManager [%s]: cannot access class member enable_vision!", object().cNameSect().c_str()).c_str());
}

bool CScriptGameObject::vision_enabled() const
{
    if (CActor* actor = smart_cast<CActor*>(&object()))
        return (actor->visual_memory()->enabled());

    if (CCustomMonster* monster = smart_cast<CCustomMonster*>(&object()))
        return (monster->memory().visual().enabled());

    ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                    make_string("CVisualMemoryManager [%s]: cannot access class member vision_enabled!", object().cNameSect().c_str()).c_str());
    return (false);
}

void CScriptGameObject::set_sound_threshold(float value)
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CSoundMemoryManager [%s]: cannot access class member set_sound_threshold!", object().cNameSect().c_str()).c_str());
        return;
    }
    monster->memory().sound().set_threshold(value);
}

void CScriptGameObject::restore_sound_threshold()
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CSoundMemoryManager [%s]: cannot access class member restore_sound_threshold!", object().cNameSect().c_str()).c_str());
        return;
    }
    monster->memory().sound().restore_threshold();
}

void CScriptGameObject::set_sound_threshold_floor(float value)
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CSoundMemoryManager : cannot access class member set_sound_threshold_floor!");
        return;
    }
    monster->memory().sound().set_min_threshold(value);
}

void CScriptGameObject::set_sound_factor(int sound_type, float value)
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CSoundMemoryManager : cannot access class member set_sound_factor!");
        return;
    }
    monster->memory().sound().set_factor(sound_type, value);
}

// re-reads the floor and the five factors from the object's own section, the same read net_Spawn does
void CScriptGameObject::restore_hearing()
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CSoundMemoryManager : cannot access class member restore_hearing!");
        return;
    }
    monster->memory().sound().reload(*monster->cNameSect());
    monster->memory().sound().restore_threshold();
}

float CScriptGameObject::get_sound_threshold() const
{
    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CSoundMemoryManager : cannot access class member get_sound_threshold!");
        return -1.f;
    }
    return monster->memory().sound().threshold();
}

void CScriptGameObject::SetStartDialog(LPCSTR dialog_id)
{
    CAI_PhraseDialogManager* pDialogManager = smart_cast<CAI_PhraseDialogManager*>(&object());
    if (!pDialogManager)
        return;
    pDialogManager->SetStartDialog(dialog_id);
}

void CScriptGameObject::GetStartDialog()
{
    CAI_PhraseDialogManager* pDialogManager = smart_cast<CAI_PhraseDialogManager*>(&object());
    if (!pDialogManager)
        return;
    pDialogManager->GetStartDialog();
}

void CScriptGameObject::RestoreDefaultStartDialog()
{
    CAI_PhraseDialogManager* pDialogManager = smart_cast<CAI_PhraseDialogManager*>(&object());
    if (!pDialogManager)
        return;
    pDialogManager->RestoreDefaultStartDialog();
}

void CScriptGameObject::SetActorPosition(Fvector pos, bool bskip_collision_correct, bool bkeep_speed)
{
    CActor* actor = smart_cast<CActor*>(&object());
    if (actor)
    {
        if (bskip_collision_correct)
        {
            Fmatrix F = actor->XFORM();
            F.c = pos;
            actor->XFORM().set(F);
            if (actor->character_physics_support()->movement()->CharacterExist())
            {
                actor->character_physics_support()->movement()->SetPosition(F.c);
                if (!bkeep_speed) // momopate: allow movespeed to be kept if bskip_collision_correct == true
                    actor->character_physics_support()->movement()->SetVelocity(0.f, 0.f, 0.f);
            }
        }
        else
        {
            Fmatrix F = actor->XFORM();
            F.c = pos;
            actor->ForceTransform(F);
        }
    }
    else
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call SetActorPosition method for non-actor object");
}

void CScriptGameObject::SetNpcPosition(Fvector pos)
{
    CCustomMonster* obj = smart_cast<CCustomMonster*>(&object());
    if (obj)
    {
        Fmatrix F = obj->XFORM();
        F.c = pos;
        obj->movement().detail().make_inactual();
        if (obj->animation_movement_controlled())
            obj->destroy_anim_mov_ctrl();
        obj->ForceTransform(F);
        //		actor->XFORM().c = pos;
    }
    else
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call SetNpcPosition method for non-CCustomMonster object");
}

// demonized: add pitch for set actor direction
void CScriptGameObject::SetActorDirection(float dir, float pitch, float roll)
{
    CActor* actor = smart_cast<CActor*>(&object());
    if (actor)
    {
        actor->cam_Active()->Set(dir, pitch, roll);
        //		actor->XFORM().setXYZ(0,dir,0);
    }
    else
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call SetActorDirection method for non-actor object");
}

void CScriptGameObject::SetActorDirection(float dir, float pitch)
{
    SetActorDirection(dir, pitch, 0);
}

void CScriptGameObject::SetActorDirection(float dir)
{
    SetActorDirection(dir, 0, 0);
}

// HPB vector input
void CScriptGameObject::SetActorDirection(const Fvector& dir)
{
    SetActorDirection(dir.x, dir.y, dir.z);
}

Fvector CScriptGameObject::GetActorDirection()
{
    Fvector res = {0.f, 0.f, 0.f};

    CActor* actor = smart_cast<CActor*>(&object());
    if (actor)
    {
        CCameraBase* cam = actor->cam_Active();
        res.set(cam->yaw, cam->pitch, cam->roll);
    }
    else
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call GetActorDirection method for non-actor object");

    return res;
}

void CScriptGameObject::DisableHitMarks(bool disable)
{
    CActor* actor = smart_cast<CActor*>(&object());
    if (actor)
        actor->DisableHitMarks(disable);
    else
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call DisableHitMarks method for non-actor object");
}

bool CScriptGameObject::DisableHitMarks() const
{
    CActor* actor = smart_cast<CActor*>(&object());
    if (actor)
        return actor->DisableHitMarks();
    else
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call DisableHitMarks method for non-actor object");
        return false;
    }
}

Fvector CScriptGameObject::GetMovementSpeed() const
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (stalker)
    {
        return stalker->character_physics_support()->movement()->GetVelocity();
    }

    CActor* actor = smart_cast<CActor*>(&object());
    if (!actor)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call GetMovementSpeed method for non-stalker object");
        NODEFAULT;
    }
    return actor->character_physics_support()->movement()->GetVelocity();
}

// momopate: db.actor:set_movement_speed(vector vel)
void CScriptGameObject::SetMovementSpeed(Fvector vel)
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (stalker)
    {
        stalker->character_physics_support()->movement()->SetVelocity(vel.x, vel.y, vel.z);
        return;
    }

    CActor* actor = smart_cast<CActor*>(&object());
    if (!actor)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "ScriptGameObject : attempt to call SetMovementSpeed method for non-stalker object");
        return;
    }
    actor->character_physics_support()->movement()->SetVelocity(vel.x, vel.y, vel.z);
}

CHolderCustom* CScriptGameObject::get_current_holder()
{
#ifdef HOLDERCUSTOM_NEW
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (stalker)
    {
        return stalker->Holder();
    }
#endif

    CActor* actor = smart_cast<CActor*>(&object());

    if (actor)
        return actor->Holder();
    else
        return NULL;
}

void CScriptGameObject::set_ignore_monster_threshold(float ignore_monster_threshold)
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member set_ignore_monster_threshold!", object().cNameSect().c_str()).c_str());
        return;
    }
    clamp(ignore_monster_threshold, 0.f, 1.f);
    stalker->memory().enemy().ignore_monster_threshold(ignore_monster_threshold);
}

void CScriptGameObject::restore_ignore_monster_threshold()
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member restore_ignore_monster_threshold!", object().cNameSect().c_str()).c_str());
        return;
    }
    stalker->memory().enemy().restore_ignore_monster_threshold();
}

float CScriptGameObject::ignore_monster_threshold() const
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member ignore_monster_threshold!", object().cNameSect().c_str()).c_str());
        return (0.f);
    }
    return (stalker->memory().enemy().ignore_monster_threshold());
}

void CScriptGameObject::set_max_ignore_monster_distance(const float& max_ignore_monster_distance)
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member set_max_ignore_monster_distance!", object().cNameSect().c_str()).c_str());
        return;
    }
    stalker->memory().enemy().max_ignore_monster_distance(max_ignore_monster_distance);
}

void CScriptGameObject::restore_max_ignore_monster_distance()
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member restore_max_ignore_monster_distance!", object().cNameSect().c_str()).c_str());
        return;
    }
    stalker->memory().enemy().restore_max_ignore_monster_distance();
}

float CScriptGameObject::max_ignore_monster_distance() const
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member max_ignore_monster_distance!", object().cNameSect().c_str()).c_str());
        return (0.f);
    }
    return (stalker->memory().enemy().max_ignore_monster_distance());
}

CCar* CScriptGameObject::get_car()
{
    CCar* car = smart_cast<CCar*>(&object());
    if (!car)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CGameObject [%s]: cannot access class member get_car!", object().cNameSect().c_str()).c_str());
        NODEFAULT;
    }
    return car;
}

#ifdef STATIONARYMGUN_NEW
CWeaponStatMgun* CScriptGameObject::get_stmgun()
{
    CWeaponStatMgun* stm = smart_cast<CWeaponStatMgun*>(&object());
    if (!stm)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "CGameObject : cannot access class member get_stmgun!");
        NODEFAULT;
    }
    return stm;
}
#endif

#ifdef PROJECTOR_NEW
CProjector* CScriptGameObject::get_projector()
{
    return smart_cast<CProjector*>(&object());
}
#endif

#ifdef DEBUG
void CScriptGameObject::debug_planner(const script_planner* planner)
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, make_string("CAI_Stalker [%s]: cannot access class member debug_planner!", object().cNameSect().c_str()).c_str());
        return;
    }

    stalker->debug_planner(planner);
}
#endif

u32 CScriptGameObject::location_on_path(float distance, Fvector* location)
{
    if (!location)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CAI_Stalker : location_on_path -> specify destination location!");
        return (u32(-1));
    }

    CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
    if (!monster)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member location_on_path!", object().cNameSect().c_str()).c_str());
        return (u32(-1));
    }

    VERIFY(location);
    return (monster->movement().detail().location_on_path(monster, distance, *location));
}

bool CScriptGameObject::is_there_items_to_pickup() const
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        make_string("CAI_Stalker [%s]: cannot access class member is_there_items_to_pickup!", object().cNameSect().c_str()).c_str());
        return false;
    }
    return (!!stalker->memory().item().selected());
}

void CScriptGameObject::ResetBoneProtections(LPCSTR imm_sect, LPCSTR bone_sect)
{
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (!stalker)
        return;

    stalker->ResetBoneProtections(imm_sect, bone_sect);
}

#include "stalker_animation_manager.h"
#include "CharacterPhysicsSupport.h"
#include "PhysicsShellHolder.h"

void CScriptGameObject::set_visual_name(LPCSTR visual, bool bForce)
{
    if (!visual || !visual[0])
    {
        Msg("!set_visual_name: empty visual name");
        return;
    }

    if (strcmp(visual, object().cNameVisual().c_str()) == 0)
        return;

    string_path visual_file, fn;
    if (0 == strext(visual))
        strconcat(sizeof(visual_file), visual_file, visual, ".ogf");
    else
        xr_strcpy(visual_file, visual);

    if (!FS.exist(visual) && !FS.exist(fn, "$level$", visual_file) && !FS.exist(fn, "$game_meshes$", visual_file))
    {
        Msg("!set_visual_name: cannot find visual '%s'", visual);
        return;
    }

    IRenderVisual* visual_resource = ::Render->model_Create(visual);
    if (!visual_resource)
    {
        Msg("!set_visual_name: failed to load visual '%s'", visual);
        return;
    }

    const bool is_kinematics = smart_cast<IKinematics*>(visual_resource) != nullptr;
    ::Render->model_Delete(visual_resource);
    if (!is_kinematics)
    {
        Msg("!set_visual_name: visual '%s' is not a kinematics model", visual);
        return;
    }

    NET_Packet P;
    object().u_EventGen(P, GE_CHANGE_VISUAL, object().ID());
    P.w_stringZ(visual);
    object().u_EventSend(P);

    CActor* actor = smart_cast<CActor*>(&object());
    if (actor)
    {
        actor->ChangeVisual(visual);
        return;
    }

    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(&object());
    if (stalker)
    {
        stalker->ChangeVisual(visual);
        return;
    }

    object().cNameVisual_set(visual);
    object().Visual()->dcast_PKinematics()->CalculateBones_Invalidate();
    object().Visual()->dcast_PKinematics()->CalculateBones(TRUE);
}

float CScriptGameObject::get_current_weight()
{
    CInventoryOwner* inv_owner = smart_cast<CInventoryOwner*>(&object());

    if (inv_owner)
        return inv_owner->inventory().TotalWeight();

    return 0;
}

float CScriptGameObject::get_max_weight()
{
    CInventoryOwner* inv_owner = smart_cast<CInventoryOwner*>(&object());

    if (inv_owner)
        return inv_owner->inventory().GetMaxWeight();

    return 0;
}

LPCSTR CScriptGameObject::get_visual_name() const
{
    return object().cNameVisual().c_str();
}

#include <Inventory.h>
#include <Weapon.h>
#include <xr_level_controller.h>

void CScriptGameObject::reload_weapon()
{
    CActor* act = smart_cast<CActor*>(&object());
    if (act)
    {
        PIItem it = act->inventory().ActiveItem();
        if (it)
        {
            CWeapon* wpn = it->cast_weapon();
            if (wpn)
                wpn->Action(kWPN_RELOAD, CMD_START);
        }
    }
}

// demonized: get talking npc
CScriptGameObject* CScriptGameObject::get_talking_npc()
{
    CInventoryOwner* pInvOwner = smart_cast<CInventoryOwner*>(&object());
    if (!pInvOwner)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : get_talking_npc works only with CInventoryOwner!");
        return nullptr;
    }

    auto* tp = pInvOwner->GetTalkPartner();
    if (!tp)
        return nullptr;

    auto* g_obj = tp->cast_game_object();
    if (!g_obj)
        return nullptr;

    return g_obj->lua_game_object();
}

// demonized: get scope UI
::luabind::object CScriptGameObject::get_scope_ui()
{
    CWeapon* weapon = smart_cast<CWeapon*>(&object());
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());
    if (!weapon)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : get_scope_ui works only with CWeapon object!");
        return table;
    }

    auto& zoomTextureWndList = weapon->ZoomTexture()->GetChildWndList();
    if (zoomTextureWndList.empty())
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : get_scope_ui, no scope texture found for %s!", weapon->cNameSect().c_str());
        return table;
    }

    ::luabind::object staticChildren = ::luabind::newtable(ai().script_engine().lua());

    for (int i = 0; i < zoomTextureWndList.size(); i++)
    {
        CUIStatic* staticWnd = smart_cast<CUIStatic*>(zoomTextureWndList[i]);
        if (!staticWnd)
        {
            ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                            "CScriptGameObject : get_scope_ui, can't cast scope texture %d to CUIStatic for %s!", i, weapon->cNameSect().c_str());
        }
        else
        {
            staticChildren[i + 1] = staticWnd;
        }
    }

    table["name"] = weapon->m_scope_tex_name.c_str();
    table["uiWindow"] = weapon->ZoomTexture();
    table["statics"] = staticChildren;

    return table;
}

void CScriptGameObject::set_scope_ui(LPCSTR scope_texture)
{
    CWeapon* weapon = smart_cast<CWeapon*>(&object());
    if (!weapon)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : set_scope_ui works only with CWeapon object!");
        return;
    }

    /*auto wnd = weapon->ZoomTexture();
    if (!wnd) {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : set_scope_ui no scope found for %s!", weapon->cNameSect().c_str());
        return;
    }*/

    weapon->SetUIScope(scope_texture);
}

void CScriptGameObject::reset_scope_ui()
{
    CWeapon* weapon = smart_cast<CWeapon*>(&object());
    if (!weapon)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "CScriptGameObject : reset_scope_ui works only with CWeapon object!");
        return;
    }

    weapon->ResetUIScope();
}
