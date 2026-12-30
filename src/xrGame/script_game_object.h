////////////////////////////////////////////////////////////////////////////
//	Module 		: script_game_object.h
//	Created 	: 25.09.2003
//  Modified 	: 29.06.2004
//	Author		: Dmitriy Iassenev
//	Description : Script game object class
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "script_space_forward.h"
#include "script_bind_macroses.h"
#include "script_export_space.h"
#include "xr_time.h"
#include "character_info_defs.h"
#include "game_graph_space.h"
#include "game_location_selector.h"
#include "Actor.h"
#include "Car.h"
#include "helicopter.h"
#include "InventoryOwner.h"
#include "InventoryBox.h"
#include "CustomZone.h"
#include "TorridZone.h"
#include "MosquitoBald.h"
#include "ZoneCampfire.h"
#include "CustomOutfit.h"
#include "ActorHelmet.h"
#include "Artefact.h"
#include "Weapon.h"
#include "WeaponAmmo.h"
#include "WeaponMagazined.h"
#include "WeaponMagazinedWGrenade.h"
#include "eatable_item.h"
#include "FoodItem.h"
#include "medkit.h"
#include "antirad.h"
#include "BottleItem.h"
#include "Missile.h"
#include "WeaponKnife.h"

#ifdef PROJECTOR_NEW
#include "searchlight.h"
#endif

enum EPdaMsg;
enum ESoundTypes;
enum ETaskState;

namespace ALife
{
    enum ERelationType;
}
namespace ScriptEntity
{
    enum EActionType;
}
namespace MovementManager
{
    enum EPathType;
}
namespace DetailPathManager
{
    enum EDetailPathType;
}
namespace SightManager
{
    enum ESightType;
}
namespace smart_cover
{
    class object;
}
namespace doors
{
    class door;
}

class NET_Packet;
class CGameTask;

namespace PatrolPathManager
{
    enum EPatrolStartType;
    enum EPatrolRouteType;
};

namespace MemorySpace
{
    struct CMemoryInfo;
    struct CVisibleObject;
    struct CSoundObject;
    struct CHitObject;
    struct CNotYetVisibleObject;
};

namespace MonsterSpace
{
    enum EBodyState;
    enum EMovementType;
    enum EMovementDirection;
    enum EDirectionType;
    enum EPathState;
    enum EObjectAction;
    enum EMentalState;
    enum EScriptMonsterMoveAction;
    enum EScriptMonsterSpeedParam;
    enum EScriptMonsterAnimAction;
    enum EScriptMonsterGlobalAction;
    enum EScriptSoundAnim;
    enum EMonsterSounds;
    enum EMonsterHeadAnimType;
    struct SBoneRotation;
};

namespace GameObject
{
    enum ECallbackType;
};

class CGameObject;
class CScriptHit;
class CScriptEntityAction;
class CScriptTask;
class CScriptSoundInfo;
class CScriptMonsterHitInfo;
class CScriptMonsterEnemyInfo;
class CScriptMonsterHomeInfo;
class CScriptMonsterMovementInfo;
class CScriptBinderObject;
class CCoverPoint;
class CScriptIniFile;
class cphysics_shell_scripted;
class CHelicopter;
class CHangingLamp;
class CHolderCustom;
struct ScriptCallbackInfo;
struct STasks;
class CCar;
class CDangerObject;
class CScriptGameObject;
class CZoneCampfire;
class CPhysicObject;
class CArtefact;
class CWeaponBinoculars;
class script_attachment;

#ifdef STATIONARYMGUN_NEW
class CWeaponStatMgun;
#endif
#ifdef PROJECTOR_NEW
class CProjector;
#endif

#ifdef DEBUG
template <typename _object_type>
class CActionBase;

template <typename _object_type>
class CPropertyEvaluator;

template <
    typename _object_type,
    bool _reverse_search,
    typename _world_operator,
    typename _condition_evaluator,
    typename _world_operator_ptr,
    typename _condition_evaluator_ptr>
class CActionPlanner;

typedef CActionPlanner<
    CScriptGameObject,
    false,
    CActionBase<CScriptGameObject>,
    CPropertyEvaluator<CScriptGameObject>,
    CActionBase<CScriptGameObject>*,
    CPropertyEvaluator<CScriptGameObject>*>
    script_planner;
#endif // DEBUG

class CScriptGameObject;

namespace SightManager
{
    enum ESightType;
}

struct CSightParams
{
    SightManager::ESightType m_sight_type;
    CScriptGameObject* m_object;
    Fvector m_vector;
};

namespace luabind
{
    template <typename return_type>
    class functor;

    class object;
} // namespace luabind

class CScriptGameObject
{
    mutable CGameObject* m_game_object;
    CScriptGameObject(CScriptGameObject const& game_object);

public:
    CScriptGameObject(CGameObject* tpGameObject);
    virtual ~CScriptGameObject();
    operator CObject*();

    IC bool is_valid() const
    {
        // If the pointer was never set, it's obviously invalid.
        if (!m_game_object)
            return false;

        // Check lua game object pointer back-reference. If it doesn't point to this, then the object was likely deleted and the pointer is now dangling.
        if (m_game_object->lua_game_object() != this)
            return false;

        return true;
    }

    CGameObject& object() const;
    CScriptGameObject* Parent() const;
    void Hit(CScriptHit* tLuaHit);
    int clsid() const;
    void play_cycle(LPCSTR anim, bool mix_in);
    void play_cycle(LPCSTR anim);
    Fvector Center(bool bHud = false);
    Fmatrix Xform(bool bHud = false);
    Fbox bounding_box(bool bHud);
    _DECLARE_FUNCTION10(Position, Fvector);
    _DECLARE_FUNCTION10(Direction, Fvector);
    _DECLARE_FUNCTION10(Mass, float);
    _DECLARE_FUNCTION10(ID, xr_object_id);
    _DECLARE_FUNCTION10(getVisible, BOOL);
    _DECLARE_FUNCTION10(getEnabled, BOOL);
    _DECLARE_FUNCTION10(story_id, ALife::_STORY_ID);

    LPCSTR Name() const;
    shared_str cName() const;
    LPCSTR Section() const;
    // CInventoryItem
    u32 Cost() const;
    // Icon values use x1/y1 for position and x2/y2 for width/height.
    Frect GetInvGridRect() const;
    Frect GetUpgrIconRect() const;
    float GetCondition() const;
    void SetCondition(float val);
    float GetPowerCritical() const;
    float GetPsyFactor() const;
    void SetPsyFactor(float val);

    // Added by Ncenka - allow to change PDA brightness
    void SetPdaBrightness(float value);
    float GetPdaBrightness() const;
    void ResetPdaBrightness();

    // Added by Ncenka - allow turn on/off devices
    _DECLARE_FUNCTION10(IsDeviceEnabled, bool);
    _DECLARE_FUNCTION11(SetDeviceEnabled, void, bool);

    // CEntity
    xrTime GameDeathTime();
    _DECLARE_FUNCTION10(DeathTime, u32);
    _DECLARE_FUNCTION10(MaxHealth, float);
    _DECLARE_FUNCTION10(Accuracy, float);
    _DECLARE_FUNCTION10(Team, int);
    _DECLARE_FUNCTION10(Squad, int);
    _DECLARE_FUNCTION10(Group, int);

    void Kill(CScriptGameObject* who, bool bypass_actor_check = false /*AVO: added for actor before death callback*/);

    // CEntityAlive
    _DECLARE_FUNCTION10(GetFOV, float);
    _DECLARE_FUNCTION10(GetRange, float);

    _DECLARE_FUNCTION10(GetHealth, float);
    _DECLARE_FUNCTION11(SetHealth, void, float);
    _DECLARE_FUNCTION11(ChangeHealth, void, float);

    _DECLARE_FUNCTION10(GetPsyHealth, float);
    _DECLARE_FUNCTION11(SetPsyHealth, void, float);
    _DECLARE_FUNCTION11(ChangePsyHealth, void, float);

    _DECLARE_FUNCTION10(GetPower, float);
    _DECLARE_FUNCTION11(SetPower, void, float);
    _DECLARE_FUNCTION11(ChangePower, void, float);

    _DECLARE_FUNCTION10(GetSatiety, float);
    _DECLARE_FUNCTION11(SetSatiety, void, float);
    _DECLARE_FUNCTION11(ChangeSatiety, void, float);

    _DECLARE_FUNCTION10(GetRadiation, float);
    _DECLARE_FUNCTION11(SetRadiation, void, float);
    _DECLARE_FUNCTION11(ChangeRadiation, void, float);

    _DECLARE_FUNCTION10(GetMorale, float);
    _DECLARE_FUNCTION11(SetMorale, void, float);
    _DECLARE_FUNCTION11(ChangeMorale, void, float);

    _DECLARE_FUNCTION10(GetBleeding, float);
    _DECLARE_FUNCTION11(ChangeBleeding, void, float);

    _DECLARE_FUNCTION11(ChangeCircumspection, void, float);

    void set_fov(float new_fov);
    void set_range(float new_range);
    bool Alive() const;
    ALife::ERelationType GetRelationType(CScriptGameObject* who);

    // CScriptEntity

    _DECLARE_FUNCTION12(SetScriptControl, void, bool, LPCSTR);
    _DECLARE_FUNCTION10(GetScriptControl, bool);
    _DECLARE_FUNCTION10(GetScriptControlName, LPCSTR);
    _DECLARE_FUNCTION10(GetEnemyStrength, int);
    _DECLARE_FUNCTION10(can_script_capture, bool);

    CScriptEntityAction* GetCurrentAction() const;
    void AddAction(const CScriptEntityAction* tpEntityAction, bool bHighPriority = false);
    void ResetActionQueue();
    // Actor only
    void SetActorPosition(Fvector pos, bool bskip_collision_correct = false, bool bkeep_speed = false); // momopate: allow movespeed to be kept if bskip_collision_correct == true
    void SetActorDirection(float dir);
    void SetActorDirection(float dir, float pitch);
    void SetActorDirection(float dir, float pitch, float roll);
    void SetActorDirection(const Fvector& dir);
    Fvector GetActorDirection();
    void SetNpcPosition(Fvector pos);
    void DisableHitMarks(bool disable);
    bool DisableHitMarks() const;
    Fvector GetMovementSpeed() const;
    void SetMovementSpeed(Fvector vel); // momopate: db.actor:set_movement_speed(vector vel)

    // CCustomMonster
    bool CheckObjectVisibility(const CScriptGameObject* tpLuaGameObject);
    bool CheckTypeVisibility(const char* section_name);
    LPCSTR WhoHitName();
    LPCSTR WhoHitSectionName();

    void ChangeTeam(u8 team, u8 squad, u8 group);
    void SetVisualMemoryEnabled(bool enabled);
    float GetObjectVisibleDistance(const CScriptGameObject* obj);
    float GetObjectLuminocity(const CScriptGameObject* obj);

    // CAI_Stalker
    CScriptGameObject* GetCurrentWeapon() const;
    CScriptGameObject* GetFood() const;
    CScriptGameObject* GetMedikit() const;
    void SetPlayShHdRldSounds(bool val);

    void set_force_anti_aim(bool force);
    bool get_force_anti_aim();

    // Burer
    void burer_set_force_gravi_attack(bool force);
    bool burer_get_force_gravi_attack();
    void burer_set_request_gravi_attack(bool request);
    bool burer_get_request_gravi_attack();

    // Poltergeist
    void poltergeist_set_actor_ignore(bool ignore);
    bool poltergeist_get_actor_ignore();

    // CAI_Bloodsucker
    void force_visibility_state(int state);
    void bloodsucker_set_force_vampire(bool force);
    bool bloodsucker_get_force_vampire();
    void bloodsucker_set_veto_vampire(bool veto);
    bool bloodsucker_get_veto_vampire();
    int get_visibility_state();

    // CBaseMonster
    void set_override_animation(pcstr anim_name);
    void set_override_animation(u32 AnimType, u32 AnimIndex);
    void clear_override_animation();

    void force_stand_sleep_animation(u32 index);
    void release_stand_sleep_animation();

    void set_invisible(bool val);
    bool get_invisible();
    void set_manual_invisibility(bool val);
    void set_alien_control(bool val);
    void set_enemy(CScriptGameObject* e);
    void set_vis_state(float value);
    void off_collision(bool val);
    void bloodsucker_drag_jump(CScriptGameObject* e, LPCSTR e_str, const Fvector& position, float factor);

    // Zombie
    bool fake_death_fall_down();
    void fake_death_stand_up();

    // CBaseMonster
    void skip_transfer_enemy(bool val);
    void set_home(LPCSTR name, float r_min, float r_max, bool aggressive, float r_mid);
    void set_home(u32 lv_ID, float r_min, float r_max, bool aggressive, float r_mid);
    void remove_home();
    void berserk();
    void set_custom_panic_threshold(float value);
    void set_default_panic_threshold();
    void set_monster_melee_strike(LPCSTR anim_left, LPCSTR anim_right, float rear_arc_deg);
    void set_max_hear_dist(float value);
    void restore_max_hear_dist();

    // CAI_Trader
    void set_trader_global_anim(LPCSTR anim);
    void set_trader_head_anim(LPCSTR anim);
    void set_trader_sound(LPCSTR sound, LPCSTR anim);
    void external_sound_start(LPCSTR sound);
    void external_sound_stop();

    template <typename T>
    IC T* action_planner();

    // CProjector
    Fvector GetCurrentDirection();

    bool IsInvBoxEmpty();
    bool inv_box_closed(bool status, LPCSTR reason);
    bool inv_box_closed_status();
    bool inv_box_can_take(bool status);
    bool inv_box_can_take_status();

    //передача порции информации InventoryOwner
    bool GiveInfoPortion(LPCSTR info_id);
    bool DisableInfoPortion(LPCSTR info_id);
    void GiveGameNews(LPCSTR caption, LPCSTR news, LPCSTR texture_name, int delay, int show_time);
    void GiveGameNews(LPCSTR caption, LPCSTR news, LPCSTR texture_name, int delay, int show_time, int type);

    void AddIconedTalkMessage_old(LPCSTR text, LPCSTR texture_name, LPCSTR templ_name) {
    };
    void AddIconedTalkMessage(LPCSTR caption, LPCSTR text, LPCSTR texture_name, LPCSTR templ_name);
    //предикаты наличия/отсутствия порции информации у персонажа
    bool HasInfo(LPCSTR info_id);
    bool DontHasInfo(LPCSTR info_id);
    //работа с заданиями
    ETaskState GetGameTaskState(LPCSTR task_id);
    void SetGameTaskState(ETaskState state, LPCSTR task_id);
    void GiveTaskToActor(CGameTask* t, u32 dt, bool bCheckExisting, u32 t_timer);
    void SetActiveTask(CGameTask* t);
    bool IsActiveTask(CGameTask* t);
    CGameTask* GetTask(LPCSTR id, bool only_inprocess);

    bool IsTalking();
    void StopTalk();
    void EnableTalk();
    void DisableTalk();
    bool IsTalkEnabled();

    void EnableTrade();
    void DisableTrade();
    bool IsTradeEnabled();

    void EnableInvUpgrade();
    void DisableInvUpgrade();
    bool IsInvUpgradeEnabled();

    void ActorLookAtPoint(Fvector point);
    void ActorStopLookAtPoint();
    void IterateInventory(::luabind::functor<bool> functor, ::luabind::object object);
    void IterateRuck(::luabind::functor<bool> functor, ::luabind::object object);
    void IterateBelt(::luabind::functor<bool> functor, ::luabind::object object);
    void IterateInventoryBox(::luabind::functor<bool> functor, ::luabind::object object);
    void MarkItemDropped(CScriptGameObject* item, bool flag);
    bool MarkedDropped(CScriptGameObject* item);
    void UnloadMagazine(bool bKeepAmmo);
    void ForceUnloadMagazine(bool bKeepAmmo);

    void SetCanBeHarmed(bool state);
    bool CanBeHarmed();

    void DropItem(CScriptGameObject* pItem);
    void DropItemAndTeleport(CScriptGameObject* pItem, Fvector position);
    void ForEachInventoryItems(const ::luabind::functor<bool>& functor);
    void TransferItem(CScriptGameObject* pItem, CScriptGameObject* pForWho);
    void TakeItem(CScriptGameObject* pItem);
    void TransferMoney(int money, CScriptGameObject* pForWho);
    void GiveMoney(int money);
    u32 Money();
    void MakeItemActive(CScriptGameObject* pItem);
    void MoveItemToRuck(CScriptGameObject* pItem);
    void MoveItemToSlot(CScriptGameObject* pItem, u16 slot_id, bool doNotActivate);
    void MoveItemToBelt(CScriptGameObject* pItem);
    void ItemAllowTrade(CScriptGameObject* pItem);
    void ItemDenyTrade(CScriptGameObject* pItem);

    void SetRelation(ALife::ERelationType relation, CScriptGameObject* pWhoToSet);

    float GetSympathy();
    void SetSympathy(float sympathy);

    int GetCommunityGoodwill_obj(LPCSTR community);
    void SetCommunityGoodwill_obj(LPCSTR community, int goodwill);

    int GetAttitude(CScriptGameObject* pToWho);

    int GetGoodwill(CScriptGameObject* pToWho);
    void SetGoodwill(int goodwill, CScriptGameObject* pWhoToSet);
    void ForceSetGoodwill(int goodwill, CScriptGameObject* pWhoToSet);
    void ChangeGoodwill(int delta_goodwill, CScriptGameObject* pWhoToSet);

    void SetStartDialog(LPCSTR dialog_id);
    void GetStartDialog();
    void RestoreDefaultStartDialog();

    void SwitchToTrade();
    void SwitchToUpgrade();
    void SwitchToTalk();
    void RunTalkDialog(CScriptGameObject* pToWho, bool disable_break);
    void AllowBreakTalkDialog(bool disable_break);

    void HideWeapon();
    void RestoreWeapon();
    void AllowSprint(bool b);

    bool Weapon_IsGrenadeLauncherAttached();
    bool Weapon_IsScopeAttached();
    bool Weapon_IsSilencerAttached();

    int Weapon_GrenadeLauncher_Status();
    int Weapon_Scope_Status();
    int Weapon_Silencer_Status();

    LPCSTR ProfileName();
    LPCSTR CharacterName();
    LPCSTR CharacterIcon();
    LPCSTR CharacterCommunity();
    ::luabind::object CharacterDialogs();
    int CharacterRank();
    int CharacterReputation();

    void SetCharacterRank(int);
    void ChangeCharacterRank(int);
    void ChangeCharacterReputation(int);
    void SetCharacterReputation(int);
    void SetCharacterCommunity(LPCSTR, int, int);

    u32 GetInventoryObjectCount() const;

    CScriptGameObject* GetActiveItem();

    CScriptGameObject* GetObjectByName(LPCSTR caObjectName) const;
    CScriptGameObject* GetObjectByIndex(int iIndex) const;
    CScriptGameObject* GetObjectById(xr_object_id id) const;

    // Callbacks
    void SetCallback(GameObject::ECallbackType type, const ::luabind::functor<void>& functor);
    void SetCallback(GameObject::ECallbackType type, const ::luabind::functor<void>& functor,
                     const ::luabind::object& object);
    void SetCallback(GameObject::ECallbackType type);

    void set_patrol_extrapolate_callback(const ::luabind::functor<bool>& functor);
    void set_patrol_extrapolate_callback(const ::luabind::functor<bool>& functor, const ::luabind::object& object);
    void set_patrol_extrapolate_callback();

    void set_enemy_callback(const ::luabind::functor<bool>& functor);
    void set_enemy_callback(const ::luabind::functor<bool>& functor, const ::luabind::object& object);
    void set_enemy_callback();

    //////////////////////////////////////////////////////////////////////////////////////
    ////////////////////////////use calback///////////////////////////////////////////////
    void SetTipText(LPCSTR tip_text);
    void SetTipTextDefault();
    void SetNonscriptUsable(bool nonscript_usable);
    ///////////////////////////////////////////////////////////////////////////////////////////
    void set_fastcall(const ::luabind::functor<bool>& functor, const ::luabind::object& object);
    void set_const_force(const Fvector& dir, float value, u32 time_interval);
    //////////////////////////////////////////////////////////////////////////

    LPCSTR GetPatrolPathName();
    u32 GetAmmoElapsed();
    void SetAmmoElapsed(int ammo_elapsed);
    u32 GetSuitableAmmoTotal() const;
    void SetQueueSize(u32 queue_size);
    CScriptGameObject* GetBestEnemy();
    const CDangerObject* GetBestDanger();
    CScriptGameObject* GetBestItem();

    _DECLARE_FUNCTION10(GetActionCount, u32);

    const CScriptEntityAction* GetActionByIndex(u32 action_index = 0);

    //////////////////////////////////////////////////////////////////////////
    // Inventory Owner
    //////////////////////////////////////////////////////////////////////////

    //////////////////////////////////////////////////////////////////////////
    Flags32 get_actor_relation_flags() const;
    void set_actor_relation_flags(Flags32);
    LPCSTR sound_voice_prefix() const;

    //////////////////////////////////////////////////////////////////////////
    u32 memory_time(const CScriptGameObject& lua_game_object);
    Fvector memory_position(const CScriptGameObject& lua_game_object);
    CScriptGameObject* best_weapon();
    void explode(u32 level_time);
    void set_initiator(xr_object_id id);
    CScriptGameObject* GetEnemy() const;
    CScriptGameObject* GetCorpse() const;
    CScriptSoundInfo GetSoundInfo();
    CScriptMonsterHitInfo GetMonsterHitInfo();
    CScriptMonsterEnemyInfo GetMonsterEnemyInfo();
    CScriptMonsterHomeInfo GetMonsterHomeInfo();
    CScriptMonsterMovementInfo GetMonsterMovementInfo();
    void bind_object(CScriptBinderObject* object);
    CScriptGameObject* GetCurrentOutfit() const;
    float GetCurrentOutfitProtection(int hit_type);

    bool IsOnBelt(CScriptGameObject* obj) const;
    CScriptGameObject* ItemOnBelt(u32 item_id) const;
    u32 BeltSize() const;

    void deadbody_closed(bool status);
    bool deadbody_closed_status();
    void deadbody_can_take(bool status);
    bool deadbody_can_take_status();

    void can_select_weapon(bool status);
    bool can_select_weapon() const;
    //////////////////////////////////////////////////////////////////////////
    //////////////////////////////////////////////////////////////////////////
    void set_body_state(MonsterSpace::EBodyState body_state);
    void set_movement_type(MonsterSpace::EMovementType movement_type);
    void set_mental_state(MonsterSpace::EMentalState mental_state);
    void set_path_type(MovementManager::EPathType path_type);
    void set_detail_path_type(DetailPathManager::EDetailPathType detail_path_type);

    MonsterSpace::EBodyState body_state() const;
    MonsterSpace::EBodyState target_body_state() const;
    MonsterSpace::EMovementType movement_type() const;
    MonsterSpace::EMovementType target_movement_type() const;
    MonsterSpace::EMentalState mental_state() const;
    MonsterSpace::EMentalState target_mental_state() const;
    MovementManager::EPathType path_type() const;
    DetailPathManager::EDetailPathType detail_path_type() const;

    u32 add_sound(LPCSTR prefix, u32 max_count, ESoundTypes type, u32 priority, u32 mask, u32 internal_type,
                  LPCSTR bone_name);
    u32 add_sound(LPCSTR prefix, u32 max_count, ESoundTypes type, u32 priority, u32 mask, u32 internal_type);
    u32 add_sound(LPCSTR prefix, u32 max_count, ESoundTypes type, u32 priority, u32 mask, u32 internal_type,
                  LPCSTR bone_name, LPCSTR head_anim);
    u32 add_combat_sound(LPCSTR prefix, u32 max_count, ESoundTypes type, u32 priority, u32 mask, u32 internal_type,
                         LPCSTR bone_name);
    void remove_sound(u32 internal_type);
    void set_sound_mask(u32 sound_mask);
    void set_sight(SightManager::ESightType sight_type, Fvector* vector3d, u32 dwLookOverDelay);
    void set_sight(SightManager::ESightType sight_type, bool torso_look, bool path);
    void set_sight(SightManager::ESightType sight_type, Fvector& vector3d, bool torso_look);
    void set_sight(SightManager::ESightType sight_type, Fvector* vector3d);
    void set_sight(CScriptGameObject* object_to_look);
    void set_sight(CScriptGameObject* object_to_look, bool torso_look);
    void set_sight(CScriptGameObject* object_to_look, bool torso_look, bool fire_object);
    void set_sight(CScriptGameObject* object_to_look, bool torso_look, bool fire_object, bool no_pitch);
    void set_sight(const MemorySpace::CMemoryInfo* memory_object, bool torso_look);
    CHARACTER_RANK_VALUE GetRank();
    LPCSTR GetRankName();
    bool affect_cover() const;
    void best_cover_invalidate();
    LPCSTR GetCurrentSmartCoverName();
    LPCSTR GetCurrentLoopholeId();
    void play_sound(u32 internal_type);
    void play_sound(u32 internal_type, u32 max_start_time);
    void play_sound(u32 internal_type, u32 max_start_time, u32 min_start_time);
    void play_sound(u32 internal_type, u32 max_start_time, u32 min_start_time, u32 max_stop_time);
    void play_sound(u32 internal_type, u32 max_start_time, u32 min_start_time, u32 max_stop_time, u32 min_stop_time);
    void play_sound(u32 internal_type, u32 max_start_time, u32 min_start_time, u32 max_stop_time, u32 min_stop_time,
                    u32 id);

    void set_item(MonsterSpace::EObjectAction object_action);
    void set_item(MonsterSpace::EObjectAction object_action, CScriptGameObject* game_object);
    void set_item(MonsterSpace::EObjectAction object_action, CScriptGameObject* game_object, u32 queue_size);
    void set_item(MonsterSpace::EObjectAction object_action, CScriptGameObject* game_object, u32 queue_size,
                  u32 queue_interval);
    void set_desired_position();
    void set_desired_position(const Fvector* desired_position);
    void set_desired_direction();
    void set_desired_direction(const Fvector* desired_direction);
    void set_patrol_path(LPCSTR path_name, const PatrolPathManager::EPatrolStartType patrol_start_type,
                         const PatrolPathManager::EPatrolRouteType patrol_route_type, bool random);
    void inactualize_patrol_path();
    void set_dest_level_vertex_id(u32 level_vertex_id);
    void set_dest_game_vertex_id(GameGraph::_GRAPH_ID game_vertex_id);
    void set_movement_selection_type(ESelectionType selection_type);
    u32 level_vertex_id() const;
    u32 game_vertex_id() const;
    void add_animation(LPCSTR animation, bool hand_usage, bool use_movement_controller);
    void add_animation(LPCSTR animation, bool hand_usage, Fvector position, Fvector rotation, bool local_animation);
    void clear_animations();
    int animation_count() const;
    int animation_slot() const;
    u32 get_motion_length(LPCSTR name) const;
    CScriptBinderObject* binded_object();
    void set_previous_point(int point_index);
    void set_start_point(int point_index);
    u32 get_current_patrol_point_index();
    bool path_completed() const;
    void patrol_path_make_inactual();
    void extrapolate_length(float extrapolate_length);
    float extrapolate_length() const;
    void enable_memory_object(CScriptGameObject* object, bool enable);
    int active_sound_count();
    int active_sound_count(bool only_playing);
    const CCoverPoint* best_cover(const Fvector& position, const Fvector& enemy_position, float radius,
                                  float min_enemy_distance, float max_enemy_distance);
    const CCoverPoint* safe_cover(const Fvector& position, float radius, float min_distance);
    CScriptIniFile* spawn_ini() const;
    bool active_zone_contact(xr_object_id id);

    ///
    void add_restrictions(LPCSTR out, LPCSTR in);
    void remove_restrictions(LPCSTR out, LPCSTR in);
    void remove_all_restrictions();
    LPCSTR in_restrictions();
    LPCSTR out_restrictions();
    LPCSTR base_in_restrictions();
    LPCSTR base_out_restrictions();
    bool accessible_position(const Fvector& position);
    bool accessible_vertex_id(u32 level_vertex_id);
    u32 accessible_nearest(const Fvector& position, Fvector& result);

    const xr_vector<MemorySpace::CVisibleObject>& memory_visible_objects() const;
    const xr_vector<MemorySpace::CSoundObject>& memory_sound_objects() const;
    const xr_vector<MemorySpace::CHitObject>& memory_hit_objects() const;
    const xr_vector<MemorySpace::CNotYetVisibleObject>& not_yet_visible_objects() const;
    float visibility_threshold() const;
    void enable_vision(bool value);
    bool vision_enabled() const;
    void set_sound_threshold(float value);
    void restore_sound_threshold();
    void set_sound_threshold_floor(float value);
    void set_sound_factor(int sound_type, float value);
    void restore_hearing();
    float get_sound_threshold() const;
    //////////////////////////////////////////////////////////////////////////
    void enable_attachable_item(bool value);
    bool attachable_item_enabled() const;
    void enable_night_vision(bool value);
    void night_vision_allowed(bool value);
    bool night_vision_enabled() const;
    void enable_torch(bool value);
    bool torch_enabled() const;

    // VodoXleb: add force update for torch for npc
    void update_torch();

    void attachable_item_load_attach(LPCSTR section);
    // CustomZone
    void EnableAnomaly();
    void DisableAnomaly();
    bool IsEnabledAnomaly();
    void ChangeAnomalyIdlePart(LPCSTR name, bool bIdleLight);
    float GetAnomalyPower();
    void SetAnomalyPower(float p);
    float GetAnomalyRadius();
    void SetAnomalyRadius(float p);
    void MoveAnomaly(Fvector pos);

    // HELICOPTER
    CHelicopter* get_helicopter();
    //CAR
    CCar* get_car();
#ifdef STATIONARYMGUN_NEW
    CWeaponStatMgun* get_stmgun();
#endif
#ifdef PROJECTOR_NEW
    CProjector* get_projector();
#endif
    //LAMP
    CHangingLamp* get_hanging_lamp();

    //Torch
    void set_color_animator(LPCSTR name, bool bFlicker, int flickerChance, float flickerDelay, int framerate);
    void reset_color_animator();

    CHolderCustom* get_custom_holder();
    CHolderCustom* get_current_holder(); //actor only

    void start_particles(LPCSTR pname, LPCSTR bone);
    void stop_particles(LPCSTR pname, LPCSTR bone);

    bool is_body_turning() const;
    cphysics_shell_scripted* get_physics_shell() const;
    bool weapon_strapped() const;
    bool weapon_unstrapped() const;
    void eat(CScriptGameObject* item);
    bool inside(const Fvector& position, float epsilon) const;
    bool inside(const Fvector& position) const;

    Fvector head_orientation() const;
    u32 vertex_in_direction(u32 level_vertex_id, Fvector direction, float max_distance) const;

    void info_add(LPCSTR text);
    void info_clear();

    // Monster Jumper
    void jump(const Fvector& position, float factor);

    void set_ignore_monster_threshold(float ignore_monster_threshold);
    void restore_ignore_monster_threshold();
    float ignore_monster_threshold() const;
    void set_max_ignore_monster_distance(const float& max_ignore_monster_distance);
    void restore_max_ignore_monster_distance();
    float max_ignore_monster_distance() const;

    void make_object_visible_somewhen(CScriptGameObject* object);

    CScriptGameObject* item_in_slot(u32 slot_id) const;
    CScriptGameObject* active_device() const;
    void show_device(bool bFast);
    void hide_device(bool bFast);
    void force_hide_device();
    u32 active_slot();
    void activate_slot(u32 slot_id);
    void enable_level_changer(bool b);
    bool is_level_changer_enabled();
    void set_level_changer_invitation(LPCSTR str);
#ifdef DEBUG
    void debug_planner(const script_planner* planner);
#endif

    void sell_condition(CScriptIniFile* ini_file, LPCSTR section);
    void sell_condition(float friend_factor, float enemy_factor);
    void buy_condition(CScriptIniFile* ini_file, LPCSTR section);
    void buy_condition(float friend_factor, float enemy_factor);
    void show_condition(CScriptIniFile* ini_file, LPCSTR section);
    void buy_supplies(CScriptIniFile* ini_file, LPCSTR section);
    void buy_item_condition_factor(float factor);
    void buy_item_exponent(float factor);
    void sell_item_exponent(float factor);

    LPCSTR sound_prefix() const;
    void sound_prefix(LPCSTR sound_prefix);

    u32 location_on_path(float distance, Fvector* location);
    bool is_there_items_to_pickup() const;

    bool wounded() const;
    void wounded(bool value);

    void set_enable_movement_collision(bool value);

    CSightParams sight_params();

    void enable_movement(bool enable);
    bool movement_enabled();

    bool critically_wounded();

    bool invulnerable() const;
    void invulnerable(bool invulnerable);
    LPCSTR get_smart_cover_description() const;
    void set_visual_name(LPCSTR visual, bool bForce);
    float get_current_weight();
    float get_max_weight();
    LPCSTR get_visual_name() const;

    void reload_weapon();

    bool can_throw_grenades() const;
    void can_throw_grenades(bool can_throw_grenades);

    u32 throw_time_interval() const;
    void throw_time_interval(u32 throw_time_interval);

    u32 group_throw_time_interval() const;
    void group_throw_time_interval(u32 throw_time_interval);
    CArtefact* get_artefact();
    CZoneCampfire* get_campfire();
    CPhysicObject* get_physics_object();

    void aim_time(CScriptGameObject* weapon, u32 time);
    u32 aim_time(CScriptGameObject* weapon);

    void special_danger_move(bool value);
    bool special_danger_move();

    void sniper_update_rate(bool value);
    bool sniper_update_rate() const;

    void sniper_fire_mode(bool value);
    bool sniper_fire_mode() const;

    void set_aim_params(float max_angle, float min_angle, float min_speed, float predict_time);
    void set_fire_queue_scale(float size_k, float interval_k);
    void set_vision_speed(float value);
    void set_visible_enemy_bias(float actor_bias, float npc_bias);
    void set_hit_redirect(float max, float falloff);
    void set_view_distance_factor(float value);
    void set_health_restore_boost(float value);
    void set_movement_hold(bool value);
    void set_monster_attack_on_move_params(float max_go_close_time, float far_radius, float prepare_radius,
                                           float prepare_time, float attack_radius, float update_side_period,
                                           float prediction_factor);
    void set_monster_run_attack_params(float min_dist, float max_dist, float min_delay_ms, float max_delay_ms);
    void set_monster_jump_flags(bool auto_aim, bool prepare_in_move, bool ground_skip, float auto_aim_factor);
    void set_monster_aura_params(LPCSTR aura_name, float linear, float quadratic, float max_power,
                                 float max_distance);
    void set_bloodsucker_vis_timing(float min_delay_ms);
    void set_monster_turn_factor(float factor);
    void set_monster_dest(const Fvector& position);
    void clear_monster_dest();
    bool can_kill_enemy();
    bool can_kill_member();
    bool fire_make_sense();
    bool is_hit_anim_playing();

    int get_monster_state();
    bool is_monster_jumping();
    u32 get_monster_jump_flags();
    bool get_burer_shield_active();
    int get_chimera_attack_phase();
    bool get_poltergeist_hidden();
    int get_poltergeist_subtype();
    int get_monster_rank();
    bool ability_invisibility();
    bool ability_can_drag();
    bool ability_psi_attack();
    bool ability_earthquake();
    bool ability_can_jump();
    bool ability_distant_feel();
    bool ability_run_attack();
    bool ability_rotation_jump();
    bool ability_jump_over_physics();
    bool can_attack_on_move();
    float get_monster_morale();
    float get_psy_influence();
    float get_radiation_influence();
    float get_fire_influence();
    u32 get_monster_cover_vertex(const Fvector& enemy_position, float min_dist, float max_dist);

    void set_monster_attack_dist(float min_dist, float max_dist);
    void set_monster_jump_params(float min_dist, float max_dist, float max_angle, float max_height, float delay_ms);
    void set_chimera_attack_params(float attack_radius, float prepare_timeout_ms, float attack_timeout_ms,
                                   int num_prepare_jumps, int num_attack_jumps);
    void set_burer_gravi_params(float cooldown_ms, float min_dist, float max_dist, float speed, float radius,
                                float hit_power);
    void set_burer_tele_params(int max_objects, float find_radius, float min_dist, float max_dist,
                               float fly_velocity);
    void set_burer_shield_params(float cooldown_ms, float duration_ms);
    void set_controller_tube_params(float damage, float see_duration_ms, float min_delay_ms, float min_distance);
    void set_controller_stamina_hit(float value);
    void set_snork_roar_enabled(bool enabled);
    bool get_snork_roar_enabled();
    bool try_controller_tube();
    void controller_set_veto_tube(bool veto);
    bool controller_get_veto_tube();
    void set_poltergeist_detection_params(float near_factor, float far_factor, float far_range,
                                          float speed_factor, float loose_speed);
    void set_poltergeist_height_params(float height_min, float height_max, float change_velocity,
                                       float min_time_ms, float max_time_ms);

    bool try_monster_jump(const Fvector& position, float factor, bool skip_prepare);
    bool try_monster_rotation_jump();
    bool try_monster_run_attack();
    bool try_monster_threaten();
    bool monster_capture_control(int type);
    bool monster_release_control(int type);

    void aim_bone_id(LPCSTR value);
    LPCSTR aim_bone_id() const;

    void register_in_combat();
    void unregister_in_combat();
    void make_enemy_visible(CScriptGameObject* enemy);
    CCoverPoint const* find_best_cover(Fvector position_to_cover_from);

    // approved by Dima smart covers functions
    bool use_smart_covers_only() const;
    void use_smart_covers_only(bool value);

    bool in_smart_cover() const;

    void set_dest_smart_cover(LPCSTR cover_id);
    void set_dest_smart_cover();
    CCoverPoint const* get_dest_smart_cover();
    LPCSTR get_dest_smart_cover_name();

    void set_dest_loophole(LPCSTR loophole_id);
    void set_dest_loophole();

    void set_smart_cover_target(Fvector position);
    void set_smart_cover_target(CScriptGameObject* object);
    void set_smart_cover_target();

    void set_smart_cover_target_selector();
    void set_smart_cover_target_selector(::luabind::functor<void> functor);
    void set_smart_cover_target_selector(::luabind::functor<void> functor, ::luabind::object object);

    void set_smart_cover_target_idle();
    void set_smart_cover_target_lookout();
    void set_smart_cover_target_fire();
    void set_smart_cover_target_fire_no_lookout();
    void set_smart_cover_target_default(bool value);

    float const idle_min_time() const;
    void idle_min_time(float value);
    float const idle_max_time() const;
    void idle_max_time(float value);
    float const lookout_min_time() const;
    void lookout_min_time(float value);
    float const lookout_max_time() const;
    void lookout_max_time(float value);

    bool in_loophole_fov(LPCSTR cover_id, LPCSTR loophole_id, Fvector object_position) const;
    bool in_current_loophole_fov(Fvector object_position) const;
    bool in_loophole_range(LPCSTR cover_id, LPCSTR loophole_id, Fvector object_position) const;
    bool in_current_loophole_range(Fvector object_position) const;

    float apply_loophole_direction_distance() const;
    void apply_loophole_direction_distance(float value);

    bool movement_target_reached();
    bool suitable_smart_cover(CScriptGameObject* object);

    void take_items_enabled(bool value);
    bool take_items_enabled() const;

    void death_sound_enabled(bool value);
    bool death_sound_enabled() const;

    void register_door();
    void unregister_door();
    void on_door_is_open();
    void on_door_is_closed();
    bool is_door_locked_for_npc() const;
    void lock_door_for_npc();
    void unlock_door_for_npc();
    bool is_door_blocked_by_npc() const;
    bool is_weapon_going_to_be_strapped(CScriptGameObject const* object) const;

    ::luabind::object g_fireParams();

#ifdef GAME_OBJECT_TESTING_EXPORTS
    //AVO: functions for object testing
    //_DECLARE_FUNCTION10(IsGameObject, bool);
    //_DECLARE_FUNCTION10(IsCar, bool);
    //_DECLARE_FUNCTION10(IsHeli, bool);
    //_DECLARE_FUNCTION10(IsHolderCustom, bool);
    _DECLARE_FUNCTION10(IsEntityAlive, bool);
    _DECLARE_FUNCTION10(IsInventoryItem, bool);
    _DECLARE_FUNCTION10(IsInventoryOwner, bool);
    _DECLARE_FUNCTION10(IsActor, bool);
    _DECLARE_FUNCTION10(IsCustomMonster, bool);
    _DECLARE_FUNCTION10(IsWeapon, bool);
    //_DECLARE_FUNCTION10(IsMedkit, bool);
    //_DECLARE_FUNCTION10(IsEatableItem, bool);
    //_DECLARE_FUNCTION10(IsAntirad, bool);
    _DECLARE_FUNCTION10(IsCustomOutfit, bool);
    _DECLARE_FUNCTION10(IsHelmet, bool);
    _DECLARE_FUNCTION10(IsScope, bool);
    _DECLARE_FUNCTION10(IsSilencer, bool);
    _DECLARE_FUNCTION10(IsGrenadeLauncher, bool);
    _DECLARE_FUNCTION10(IsWeaponMagazined, bool);
    _DECLARE_FUNCTION10(IsSpaceRestrictor, bool);
    _DECLARE_FUNCTION10(IsStalker, bool);
    _DECLARE_FUNCTION10(IsAnomaly, bool);
    _DECLARE_FUNCTION10(IsMonster, bool);
    //_DECLARE_FUNCTION10(IsExplosive, bool);
    //_DECLARE_FUNCTION10(IsScriptZone, bool);
    //_DECLARE_FUNCTION10(IsProjector, bool);
    _DECLARE_FUNCTION10(IsTrader, bool);
    _DECLARE_FUNCTION10(IsHudItem, bool);
    //_DECLARE_FUNCTION10(IsFoodItem, bool);
    _DECLARE_FUNCTION10(IsArtefact, bool);
    _DECLARE_FUNCTION10(IsAmmo, bool);
    //_DECLARE_FUNCTION10(IsMissile, bool);
    //_DECLARE_FUNCTION10(IsPhysicsShellHolder, bool);
    //_DECLARE_FUNCTION10(IsGrenade, bool);
    //_DECLARE_FUNCTION10(IsBottleItem, bool);
    //_DECLARE_FUNCTION10(IsTorch, bool);
    _DECLARE_FUNCTION10(IsWeaponGL, bool);
    _DECLARE_FUNCTION10(IsInventoryBox, bool);
#endif
    //Alundaio
#ifdef GAME_OBJECT_EXTENDED_EXPORTS
    _DECLARE_FUNCTION14(cast_Actor, CActor);
    _DECLARE_FUNCTION14(cast_Car, CCar);
    _DECLARE_FUNCTION14(cast_Heli, CHelicopter);
    _DECLARE_FUNCTION14(cast_InventoryOwner, CInventoryOwner);
    _DECLARE_FUNCTION14(cast_InventoryBox, CInventoryBox);
    _DECLARE_FUNCTION14(cast_CustomZone, CCustomZone);
    _DECLARE_FUNCTION14(cast_TorridZone, CTorridZone);
    _DECLARE_FUNCTION14(cast_MosquitoBald, CMosquitoBald);
    _DECLARE_FUNCTION14(cast_ZoneCampfire, CZoneCampfire);
    _DECLARE_FUNCTION14(cast_InventoryItem, CInventoryItem);
    _DECLARE_FUNCTION14(cast_CustomOutfit, CCustomOutfit);
    _DECLARE_FUNCTION14(cast_Helmet, CHelmet);
    _DECLARE_FUNCTION14(cast_Artefact, CArtefact);
    _DECLARE_FUNCTION14(cast_Ammo, CWeaponAmmo);
    _DECLARE_FUNCTION14(cast_Weapon, CWeapon);
    _DECLARE_FUNCTION14(cast_Knife, CWeaponKnife);
    _DECLARE_FUNCTION14(cast_Binoculars, CWeaponBinoculars);
    _DECLARE_FUNCTION14(cast_WeaponMagazined, CWeaponMagazined);
    _DECLARE_FUNCTION14(cast_WeaponMagazinedWGrenade, CWeaponMagazinedWGrenade);
    _DECLARE_FUNCTION14(cast_EatableItem, CEatableItem);
    _DECLARE_FUNCTION14(cast_Medkit, CMedkit);
    _DECLARE_FUNCTION14(cast_Antirad, CAntirad);
    _DECLARE_FUNCTION14(cast_FoodItem, CFoodItem);
    _DECLARE_FUNCTION14(cast_BottleItem, CBottleItem);
    _DECLARE_FUNCTION14(cast_Missile, CMissile);
    _DECLARE_FUNCTION14(cast_Explosive, CExplosive);

    void SetHealthEx(float hp); //AVO
    float GetLuminocityHemi();
    float GetLuminocity();
    bool Use(CScriptGameObject* obj);
    void StartTrade(CScriptGameObject* obj);
    void StartUpgrade(CScriptGameObject* obj);
    void SetWeight(float w);
    void IterateFeelTouch(::luabind::functor<void> functor);
    u32 GetSpatialType();
    void DestroyObject();
    void SetSpatialType(u32 sptype);
    u8 GetRestrictionType();
    void SetRestrictionType(u8 typ);

    // demonized: SetRestrictionType with unregistering restrictor if type is 0
    void ForceSetRestrictionType(u8 typ);
    void InvalidateRestrictions();

    // demonized: add getters and setters for pathfinding for npcs around anomalies and damage for npcs
    bool get_enable_anomalies_pathfinding();
    void set_enable_anomalies_pathfinding(bool v);
    bool get_enable_anomalies_damage();
    void set_enable_anomalies_damage(bool v);

    // priler: returns true if a non-radioactive restrictor zone is currently touching this character
    bool inside_anomaly();

    //Weapon
    void Weapon_AddonAttach(CScriptGameObject* item);
    void Weapon_AddonDetach(LPCSTR item_section, bool b_spawn_item = true);
    bool HasAmmoType(u8 type);
    int GetAmmoCount(u8 type);
    void SetAmmoType(u8 type);
    void SetMainWeaponType(u32 type);
    void SetWeaponType(u32 type);
    u32 GetMainWeaponType();
    u32 GetWeaponType();
    u8 GetWeaponSubstate();
    u8 GetAmmoType();

    //Scope
    void Weapon_SetCurrentScope(u8 type);
    u8 Weapon_GetCurrentScope();

    //CWeaponAmmo
    u16 AmmoGetCount();
    void AmmoSetCount(u16 count);
    u16 AmmoBoxSize();

    //Weapon & Outfit
    bool InstallUpgrade(LPCSTR upgrade);
    bool HasUpgrade(LPCSTR upgrade);
    void IterateInstalledUpgrades(const ::luabind::functor<bool>& functor);
    bool WeaponInGrenadeMode();
    float GetLaunchSpeed();

    //Car
    CScriptGameObject* GetAttachedVehicle();
    void AttachVehicle(CScriptGameObject* veh, bool bForce = false);
    void DetachVehicle(bool bForce = false);

    //Any class that is derived from CHudItem
    u32 PlayHudMotion(LPCSTR M, bool bMixIn, u32 state, float speed = 0.f, float end = 0.f);
    // additive anims
    ::luabind::object PlayHUDMotion_Add(LPCSTR M, bool bMixIn, float speed = 0.f, u16 mode = 1);
    void ClearSpecificAddBlends(::luabind::object table = ::luabind::newtable(ai().script_engine().lua()));
    void ClearAddBlends();
    bool load_motion(LPCSTR alias, LPCSTR hand_anim, LPCSTR item_anim);
    u16 get_motion_flag_script(LPCSTR anm_name_b);
    bool set_motion_flag_script(LPCSTR anm_name_b, u16 fl, bool override);
    ::luabind::object ListMotions();

    void SwitchState(u32 state);
    u32 GetState();
    ::luabind::object GetCurrentMotion();
    bool IsPending();
    void SetPending(bool pending = false);
    Fvector hud_fire_point();
    Fvector hud_fire_point2();
    Fvector hud_fire_point_silencer();
    void set_hud_fire_point(Fvector value);
    void set_hud_fire_point2(Fvector value);
    void set_hud_fire_point_silencer(Fvector value);
    u16 hud_fire_bone();
    u16 hud_fire_bone2();
    u16 hud_fire_bone_silencer();
    LPCSTR hud_fire_bone_name();
    LPCSTR hud_fire_bone2_name();
    LPCSTR hud_fire_bone_silencer_name();
    void set_hud_fire_bone(u16 bone_id);
    void set_hud_fire_bone(LPCSTR bone_name);
    void set_hud_fire_bone2(u16 bone_id);
    void set_hud_fire_bone2(LPCSTR bone_name);
    void set_hud_fire_bone_silencer(u16 bone_id);
    void set_hud_fire_bone_silencer(LPCSTR bone_name);
    bool hud_inertion_enabled() const;
    void set_hud_inertion_enabled(bool value);
    //Works for anything with visual
    u16 bone_id(LPCSTR bone_name, bool bHud);
    u16 bone_id(LPCSTR bone_name)
    {
        return bone_id(bone_name, false);
    }
    LPCSTR bone_name(u16 bone_id, bool bHud);
    LPCSTR bone_name(u16 bone_id)
    {
        return bone_name(bone_id, false);
    }

    bool is_bone_visible(u16 bone_id, bool bHud);
    bool is_bone_visible(u16 bone_id)
    {
        return is_bone_visible(bone_id, false);
    }
    bool is_bone_visible(LPCSTR bone_name, bool bHud)
    {
        return is_bone_visible(bone_id(bone_name, bHud), bHud);
    }
    bool is_bone_visible(LPCSTR bone_name)
    {
        return is_bone_visible(bone_id(bone_name), false);
    }

    void set_bone_visible(u16 bone_id, bool bVisibility, bool bRecursive, bool bHud);
    void set_bone_visible(u16 bone_id, bool bVisibility, bool bRecursive)
    {
        set_bone_visible(bone_id, bVisibility, bRecursive, false);
    }
    void set_bone_visible(LPCSTR bone_name, bool bVisibility, bool bRecursive, bool bHud)
    {
        set_bone_visible(bone_id(bone_name, bHud), bVisibility, bRecursive, bHud);
    }
    void set_bone_visible(LPCSTR bone_name, bool bVisibility, bool bRecursive)
    {
        set_bone_visible(bone_id(bone_name), bVisibility, bRecursive, false);
    }

    Fmatrix bone_transform(u16 bone_id, bool bHud, bool bPrev);
    Fmatrix bone_transform(u16 bone_id, bool bHud)
    {
        return bone_transform(bone_id, bHud, false);
    }
    Fmatrix bone_transform(u16 bone_id)
    {
        return bone_transform(bone_id, false, false);
    }
    Fmatrix bone_transform(LPCSTR bone_name, bool bHud, bool bPrev)
    {
        return bone_transform(bone_id(bone_name, bHud), bHud, bPrev);
    }
    Fmatrix bone_transform(LPCSTR bone_name, bool bHud)
    {
        return bone_transform(bone_id(bone_name, bHud), bHud, false);
    }
    Fmatrix bone_transform(LPCSTR bone_name)
    {
        return bone_transform(bone_id(bone_name), false, false);
    }

    Fvector bone_position(u16 bone_id, bool bHud);
    Fvector bone_position(u16 bone_id)
    {
        return bone_position(bone_id, false);
    }
    Fvector bone_position(LPCSTR bone_name, bool bHud)
    {
        return bone_position(bone_id(bone_name, bHud), bHud);
    }
    Fvector bone_position(LPCSTR bone_name)
    {
        return bone_position(bone_id(bone_name), false);
    }

    Fvector bone_direction(u16 bone_id, bool bHud);
    Fvector bone_direction(u16 bone_id)
    {
        return bone_direction(bone_id, false);
    }
    Fvector bone_direction(LPCSTR bone_name, bool bHud)
    {
        return bone_direction(bone_id(bone_name, bHud), bHud);
    }
    Fvector bone_direction(LPCSTR bone_name)
    {
        return bone_direction(bone_id(bone_name), false);
    }

    u16 bone_parent(u16 bone_id, bool bHud);
    u16 bone_parent(u16 bone_id)
    {
        return bone_parent(bone_id, false);
    }
    u16 bone_parent(LPCSTR bone_name, bool bHud)
    {
        return bone_parent(bone_id(bone_name, bHud), bHud);
    }
    u16 bone_parent(LPCSTR bone_name)
    {
        return bone_parent(bone_id(bone_name), false);
    }

    ::luabind::object list_bones(bool bHud = false);

#ifdef CBULLETMANAGER_EX
    bool GetBulletCheckVisual();
    void SetBulletCheckVisual(bool value);
#endif

    bool IsBoneVisible(LPCSTR bone_name, bool bHud = false);
    void SetBoneVisible(LPCSTR bone_name, bool bVisibility, bool bRecursive = true, bool bHud = false);
    //CAI_Stalker
    void ResetBoneProtections(LPCSTR imm_sect, LPCSTR bone_sect);
    //Anything with PPhysicShell (ie. car, actor, stalker, monster, heli)
    void ForceSetPosition(Fvector pos, bool enable = true);
    void ForceSetRotation(Fvector rot, bool enable = true);
    void ForceSetAngle(Fvector ang, bool bActivate);
    Fvector Angle();

    //Artifacts
    float GetArtefactHealthRestoreSpeed();
    float GetArtefactRadiationRestoreSpeed();
    float GetArtefactSatietyRestoreSpeed();
    float GetArtefactPowerRestoreSpeed();
    float GetArtefactBleedingRestoreSpeed();
    float GetArtefactImmunity(ALife::EHitType hit_type);

    void SetArtefactHealthRestoreSpeed(float value);
    void SetArtefactRadiationRestoreSpeed(float value);
    void SetArtefactSatietyRestoreSpeed(float value);
    void SetArtefactPowerRestoreSpeed(float value);
    void SetArtefactBleedingRestoreSpeed(float value);
    void SetArtefactImmunity(ALife::EHitType hit_type, float value);

    float GetArtefactAdditionalInventoryWeight();
    void SetArtefactAdditionalInventoryWeight(float value);

    //Eatable items
    void SetRemainingUses(u8 value);
    u8 GetRemainingUses();
    u8 GetMaxUses();

    //Phantom
    void PhantomSetEnemy(CScriptGameObject*);

    //Actor

    float GetActorMaxWeight() const;
    void SetActorMaxWeight(float max_weight);
    float GetActorMaxWalkWeight() const;
    void SetActorMaxWalkWeight(float max_walk_weight);
    float GetAdditionalMaxWeight() const;
    void SetAdditionalMaxWeight(float add_max_weight);
    float GetAdditionalMaxWalkWeight() const;
    void SetAdditionalMaxWalkWeight(float add_max_walk_weight);
    float GetTotalWeight() const;

    // demonized: force update of weight
    float GetTotalWeightForceUpdate() const;
    void UpdateWeight() const;

    float Weight() const;

    float GetActorVisibility();

    float GetActorJumpSpeed() const;
    void SetActorJumpSpeed(float jump_speed);
    float GetActorSprintKoef() const;
    void SetActorSprintKoef(float sprint_koef);
    float GetActorRunCoef() const;
    void SetActorRunCoef(float run_coef);
    float GetActorRunBackCoef() const;
    void SetActorRunBackCoef(float run_back_coef);
    void SetActorCamBoxYOffset(u32 box_num, float offset);
    float GetActorWalkAccel() const;
    void SetActorWalkAccel(float val);
    float GetActorWalkBackCoef() const;
    void SetActorWalkBackCoef(float val);

    // demonized: Adjust Lookout coeff
    float GetActorLookoutCoef() const;
    void SetActorLookoutCoef(float val);

    // verdatim: adjust damage stagger time factor
    float GetActorDamageStaggerTimeFactor() const;
    void SetActorDamageStaggerTimeFactor(float val);

    // Boeker: adjust zoom inertia factor
    void SetZoomInertionFactor(float factor);

    float GetActorCrouchCoef() const;
    void SetActorCrouchCoef(float val);
    float GetActorClimbCoef() const;
    void SetActorClimbCoef(float val);
    float GetActorWalkStrafeCoef() const;
    void SetActorWalkStrafeCoef(float val);
    float GetActorRunStrafeCoef() const;
    void SetActorRunStrafeCoef(float val);
    float GetActorSprintStrafeCoef() const;
    void SetActorSprintStrafeCoef(float val);

    CScriptGameObject* GetActorObjectLookingAt();
    CScriptGameObject* GetActorPersonLookingAt();
    LPCSTR GetActorDefaultActionForObject();

    void SetCharacterIcon(LPCSTR iconName);

    // demonized: get talking npc
    CScriptGameObject* get_talking_npc();

    // demonized: get and set scope UI
    ::luabind::object get_scope_ui();
    void set_scope_ui(LPCSTR scope_texture);
    void reset_scope_ui();
#endif
    //-Alundaio

    ::luabind::object GetShaders(bool bHud = false);
    ::luabind::object GetDefaultShaders(bool bHud = false);
    void SetShaderTexture(int id, LPCSTR shader, LPCSTR texture, bool bHud = false);
    void ResetShaderTexture(int id, bool bHud = false);
    ::luabind::object GetHudMotionItemShaders();
    void SetHudMotionItemShader(int id, LPCSTR shader, LPCSTR texture);
    void ResetHudMotionItemShader(int id);
    ::luabind::object GetLegsShaders();
    void SetLegsShader(int id, LPCSTR shader, LPCSTR texture);
    void ResetLegsShader(int id);

    script_attachment* AddAttachment(LPCSTR name, LPCSTR model_name);
    script_attachment* GetAttachment(LPCSTR name);
    void RemoveAttachment(LPCSTR name);
    void RemoveAttachment(script_attachment* child);
    void IterateAttachments(::luabind::functor<bool> functor);
    void memory_remove_links(const CScriptGameObject* tpLuaGameObject);

    doors::door* m_door;

    DECLARE_SCRIPT_REGISTER_FUNCTION
};

extern BOOL lua_busy_hands_debug;
extern xr_vector<xr_string> get_lua_stack(lua_State* L);

// Default: Assume the class DOES NOT have is_valid()
template <typename T, typename = void>
struct has_is_valid : std::false_type
{
};

// Specialization: If T->is_valid() compiles, this becomes true
template <typename T>
struct has_is_valid<T, std::void_t<decltype(std::declval<T>()->is_valid())>> : std::true_type
{
};

struct SafeWrapBase
{
    template <typename Ret>
    static Ret handle_invalid()
    {
        // This part is never reached because we crash the game,
        // but we need to satisfy the compiler.
        if constexpr (std::is_reference_v<Ret>)
        {
            return *static_cast<std::remove_reference_t<Ret>*>(nullptr);
        }
        else
        {
            return Ret();
        }
    }

    static void log(LPCSTR error)
    {
        Msg("! [BusyHandsDebug] Error: %s", error);
        ai().script_engine().print_stack();
    }

    static void log_and_callback(LPCSTR error)
    {
        log(error);
        ai().script_engine().lua_error_not_crash(ai().script_engine().lua());
    }

    // This generic function accepts ANY instance type (const or non-const)
    // and ANY member function pointer type.
    template <typename InstanceT, typename FuncT, typename... Args>
    static auto execute(InstanceT instance, FuncT memFunc, Args&&... args)
        -> decltype((instance->*memFunc)(std::forward<Args>(args)...))
    {
        if (lua_busy_hands_debug)
        {
            bool is_valid = false;

            if (instance != nullptr)
            {
                if constexpr (has_is_valid<InstanceT>::value)
                    // The class has is_valid(), so we use it
                    is_valid = instance->is_valid();
                else
                    // The class does NOT have is_valid(), so being non-null is good enough
                    is_valid = true;
            }

            // Send one last call to Lua to warn users that Lua is about to die
            if (!is_valid)
                log_and_callback("Accessing destroyed object");
        }

        // Sayonara
        return (instance->*memFunc)(std::forward<Args>(args)...);
    }
};

// The primary template (just a declaration)
template <typename FuncSignature, FuncSignature MemFunc>
struct SafeWrap;

// 1. Generalized specialization for NON-CONST methods
template <typename T, typename Ret, typename... Args, Ret (T::*MemFunc)(Args...)>
struct SafeWrap<Ret (T::*)(Args...), MemFunc> : SafeWrapBase
{
    // T is deduced as the class (e.g., CScriptGameObject)
    using type = Ret (*)(T*, Args...);

    static Ret call(T* instance, Args... args)
    {
        return execute(instance, MemFunc, std::forward<Args>(args)...);
    }
};

// 2. Generalized specialization for CONST methods
template <typename T, typename Ret, typename... Args, Ret (T::*MemFunc)(Args...) const>
struct SafeWrap<Ret (T::*)(Args...) const, MemFunc> : SafeWrapBase
{
    // T is deduced as the class, but we use const T* for the instance
    using type = Ret (*)(const T*, Args...);

    static Ret call(const T* instance, Args... args)
    {
        return execute(instance, MemFunc, std::forward<Args>(args)...);
    }
};

#define SAFE_WRAP(func) static_cast<typename SafeWrap<decltype(func), func>::type>(SafeWrap<decltype(func), func>::call)

extern void sell_condition(CScriptIniFile* ini_file, LPCSTR section);
extern void sell_condition(float friend_factor, float enemy_factor);
extern void buy_condition(CScriptIniFile* ini_file, LPCSTR section);
extern void buy_condition(float friend_factor, float enemy_factor);
extern void show_condition(CScriptIniFile* ini_file, LPCSTR section);
