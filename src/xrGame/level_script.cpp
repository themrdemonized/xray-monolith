////////////////////////////////////////////////////////////////////////////
//	Module 		: level_script.cpp
//	Created 	: 28.06.2004
//  Modified 	: 28.06.2004
//	Author		: Dmitriy Iassenev
//	Description : Level script export
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "../xrEngine/LightAnimLibrary.h"
#include "level.h"
#include "actor.h"
#include "script_game_object.h"
#include "patrol_path_storage.h"
#include "xrServer.h"
#include "client_spawn_manager.h"
#include "../xrEngine/igame_persistent.h"
#include "game_cl_base.h"
#include "UIGameCustom.h"
#include "UI/UIDialogWnd.h"
#include "date_time.h"
#include "ai_space.h"
#include "level_graph.h"
#include "PHCommander.h"
#include "PHScriptCall.h"
#include "script_engine.h"
#include "game_cl_single.h"
#include "game_sv_single.h"
#include "map_manager.h"
#include "map_spot.h"
#include "map_location.h"
#include "ui/xrUIXmlParser.h"
#include "../Include/xrRender/UIRender.h"
#include "physics_world_scripted.h"
#include "alife_simulator.h"
#include "alife_time_manager.h"
#include "UI/UIGameTutorial.h"
#include "string_table.h"
#include "ui/UIInventoryUtilities.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "hudmanager.h"
#include "ui\UIMainIngameWnd.h"
#include "ui\UIHudStatesWnd.h"
#include "ui\UIPdaWnd.h"
#include "ui\UITaskWnd.h"
#include "ui\UIMapWnd.h"
#include "raypick.h"
#include "../xrcdb/xr_collide_defs.h"
#include "../xrEngine/Rain.h"
#include "Level_Bullet_Manager.h"
#include "../xrEngine/xr_efflensflare.h"
#include "../xrEngine/thunderbolt.h"
#include "GametaskManager.h"
#include "xr_level_controller.h"
#include "../xrEngine/GameMtlLib.h"
#include "../xrEngine/xr_input.h"
#include "script_ini_file.h"
#include "EffectorBobbing.h"
#include "LevelDebugScript.h"
#include "script_attachment_manager.h"

#include "ui\UIPdaMsgListItem.h"
#include "ui\UILogsWnd.h"
#include "game_news.h"
#include "alife_registry_wrappers.h"
#include "cover_manager.h"
#include "cover_point.h"
#include "ActorCondition.h"

using namespace luabind;

extern ENGINE_API float ps_r2_sun_shafts_min;
extern ENGINE_API float ps_r2_sun_shafts_value;
bool g_block_all_except_movement;
bool g_actor_allow_ladder = true;

LPCSTR command_line()
{
    return (Core.Params);
}

bool IsDynamicMusic()
{
    return !!psActorFlags.test(AF_DYNAMIC_MUSIC);
}

bool IsImportantSave()
{
    return !!psActorFlags.test(AF_IMPORTANT_SAVE);
}

#ifdef DEBUG
void check_object(CScriptGameObject* object)
{
    try
    {
        Msg("check_object %s", object->Name());
    }
    catch (...)
    {
        object = object;
    }
}

CScriptGameObject* tpfGetActor()
{
    static bool first_time = true;
    if (first_time)
        ai().script_engine().script_log(eLuaMessageTypeError, "Do not use level.actor function!");
    first_time = false;

    CActor* l_tpActor = smart_cast<CActor*>(Level().CurrentEntity());
    if (l_tpActor)
        return (smart_cast<CGameObject*>(l_tpActor)->lua_game_object());
    else
        return (0);
}

CScriptGameObject* get_object_by_name(LPCSTR caObjectName)
{
    static bool first_time = true;
    if (first_time)
        ai().script_engine().script_log(eLuaMessageTypeError, "Do not use level.object function!");
    first_time = false;

    CGameObject* l_tpGameObject = smart_cast<CGameObject*>(Level().Objects.FindObjectByName(caObjectName));
    if (l_tpGameObject)
        return (l_tpGameObject->lua_game_object());
    else
        return (0);
}
#endif

// demonized: add u16 id version of function to improve performance
CScriptGameObject* get_object_by_id(u16 id)
{
    CGameObject* pGameObject = smart_cast<CGameObject*>(Level().Objects.net_Find(id));
    if (!pGameObject)
        return nullptr;

    return pGameObject->lua_game_object();
}

CScriptGameObject* get_object_by_id()
{
    Msg("!WARNING : level.object_by_id(nil) called!");
    ai().script_engine().print_stack();
    return nullptr;
}

CScriptGameObject* get_object_by_id(const ::luabind::object& ob)
{
    if (!ob || ob.type() == LUA_TNIL)
    {
        Msg("!WARNING : level.object_by_id(nil) called!");
        ai().script_engine().print_stack();
        return nullptr;
    }

    u16 id = ::luabind::object_cast<u16>(ob);
    return get_object_by_id(id);
}

LPCSTR get_weather()
{
    return (*g_pGamePersistent->Environment().GetWeather());
}

// demonized: get current weather interpolation
float get_weather_weight()
{
    return g_pGamePersistent->Environment().CurrentEnv->weight;
}

void set_weather_weight(float weight)
{
    g_pGamePersistent->Environment().set_lerp(weight);
}

void set_weather(LPCSTR weather_name, bool forced)
{
#ifdef INGAME_EDITOR
    if (!Device.editor())
#endif // #ifdef INGAME_EDITOR
        g_pGamePersistent->Environment().SetWeather(weather_name, forced);
}

// demonized: Sets weather and force updates next environment so the interpolation will happen between current environment and next weather's environment
void set_weather_smooth(LPCSTR weather_name)
{
#ifdef INGAME_EDITOR
    if (!Device.editor())
#endif // #ifdef INGAME_EDITOR
        g_pGamePersistent->Environment().SetWeather(weather_name, false);
    if (g_pGamePersistent->Environment().Current[1] && g_pGamePersistent->Environment().CurrentWeather)
    {
        g_pGamePersistent->Environment().SelectEnv(
            g_pGamePersistent->Environment().CurrentWeather,
            g_pGamePersistent->Environment().Current[1],
            g_pGamePersistent->Environment().GetGameTime());
    }
}

bool set_weather_fx(LPCSTR weather_name)
{
#ifdef INGAME_EDITOR
    if (!Device.editor())
#endif // #ifdef INGAME_EDITOR
        return (g_pGamePersistent->Environment().SetWeatherFX(weather_name));

#ifdef INGAME_EDITOR
    return (false);
#endif // #ifdef INGAME_EDITOR
}

bool start_weather_fx_from_time(LPCSTR weather_name, float time)
{
#ifdef INGAME_EDITOR
    if (!Device.editor())
#endif // #ifdef INGAME_EDITOR
        return (g_pGamePersistent->Environment().StartWeatherFXFromTime(weather_name, time));

#ifdef INGAME_EDITOR
    return (false);
#endif // #ifdef INGAME_EDITOR
}

bool is_wfx_playing()
{
    return (g_pGamePersistent->Environment().IsWFXPlaying());
}

float get_wfx_time()
{
    return (g_pGamePersistent->Environment().wfx_time);
}

void stop_weather_fx()
{
    g_pGamePersistent->Environment().StopWFX();
}

Fvector get_sun_pos()
{
    return Render->GetSunPosition();
}

Fcolor get_sun_color()
{
    return Render->GetSunColor();
}

float get_sun_intensity()
{
    return Render->GetSunIntensity();
}

bool is_sun_visible()
{
    //return Render().RImplementation->is_sun();
    return Render->IsSun();
}

void set_time_factor(float time_factor)
{
    if (!OnServer())
        return;

#ifdef INGAME_EDITOR
    if (Device.editor())
        return;
#endif // #ifdef INGAME_EDITOR

    Level().Server->game->SetGameTimeFactor(time_factor);
}

float get_time_factor()
{
    return (Level().GetGameTimeFactor());
}

void set_game_difficulty(ESingleGameDifficulty dif)
{
    g_SingleGameDifficulty = dif;
    game_cl_Single* game = smart_cast<game_cl_Single*>(Level().game);
    VERIFY(game);
    game->OnDifficultyChanged();
}

ESingleGameDifficulty get_game_difficulty()
{
    return g_SingleGameDifficulty;
}

u32 get_time_days()
{
    u32 year = 0, month = 0, day = 0, hours = 0, mins = 0, secs = 0, milisecs = 0;
    split_time((g_pGameLevel && Level().game) ? Level().GetGameTime() : ai().alife().time_manager().game_time(), year,
               month, day, hours, mins, secs, milisecs);
    return day;
}

u32 get_time_hours()
{
    u32 year = 0, month = 0, day = 0, hours = 0, mins = 0, secs = 0, milisecs = 0;
    split_time((g_pGameLevel && Level().game) ? Level().GetGameTime() : ai().alife().time_manager().game_time(), year,
               month, day, hours, mins, secs, milisecs);
    return hours;
}

u32 get_time_minutes()
{
    u32 year = 0, month = 0, day = 0, hours = 0, mins = 0, secs = 0, milisecs = 0;
    split_time((g_pGameLevel && Level().game) ? Level().GetGameTime() : ai().alife().time_manager().game_time(), year,
               month, day, hours, mins, secs, milisecs);
    return mins;
}

void change_game_time(u32 days, u32 hours, u32 mins)
{
    game_sv_Single* tpGame = smart_cast<game_sv_Single*>(Level().Server->game);
    if (tpGame && ai().get_alife())
    {
        u32 value = days * 86400 + hours * 3600 + mins * 60;
        float fValue = static_cast<float>(value);
        value *= 1000; //msec
        g_pGamePersistent->Environment().ChangeGameTime(fValue);
        tpGame->alife().time_manager().change_game_time(value);
    }
}

::luabind::object get_nearby_covers(const Fvector& pos, float radius)
{
    xr_vector<CCoverPoint*> nearby_covers;
    nearby_covers.clear();
    ai().cover_manager().covers().nearest(pos, radius, nearby_covers);
    ::luabind::object lua_table = ::luabind::newtable(ai().script_engine().lua());
    for (auto& I : nearby_covers)
    {
        lua_table[I->level_vertex_id()] = true;
    }
    return lua_table;
}

u32 vertex_link(u32 level_vertex_id, int index)
{
    if (!ai().level_graph().valid_vertex_id(level_vertex_id))
    {
        return u32(-1);
    }
    return ai().level_graph().vertex(level_vertex_id)->link(index);
}

float high_cover_in_direction(u32 level_vertex_id, const Fvector& direction)
{
    if (!ai().level_graph().valid_vertex_id(level_vertex_id))
    {
        return 0;
    }

    float y, p;
    direction.getHP(y, p);
    return (ai().level_graph().high_cover_in_direction(y, level_vertex_id));
}

float low_cover_in_direction(u32 level_vertex_id, const Fvector& direction)
{
    if (!ai().level_graph().valid_vertex_id(level_vertex_id))
    {
        return 0;
    }

    float y, p;
    direction.getHP(y, p);
    return (ai().level_graph().low_cover_in_direction(y, level_vertex_id));
}

float rain_factor()
{
    return (g_pGamePersistent->Environment().CurrentEnv->rain_density);
}

float rain_wetness()
{
    return (g_pGamePersistent->Environment().wetness_factor);
}

void set_rain_wetness(float val)
{
    clamp(val, 0.f, 1.f);
    g_pGamePersistent->Environment().wetness_factor = val;
}

float rain_hemi()
{
    CEffect_Rain* rain = g_pGamePersistent->pEnvironment->eff_Rain;

    if (rain)
    {
        return rain->GetRainHemi();
    }
    else
    {
        CObject* E = g_pGameLevel->CurrentViewEntity();
        if (E && E->renderable_ROS())
        {
            float* hemi_cube = E->renderable_ROS()->get_luminocity_hemi_cube();
            float hemi_val = _max(hemi_cube[0], hemi_cube[1]);
            hemi_val = _max(hemi_val, hemi_cube[2]);
            hemi_val = _max(hemi_val, hemi_cube[3]);
            hemi_val = _max(hemi_val, hemi_cube[5]);

            return hemi_val;
        }
        return 0;
    }
}

u32 vertex_in_direction(u32 level_vertex_id, Fvector direction, float max_distance)
{
    if (!ai().level_graph().valid_vertex_id(level_vertex_id))
    {
        return u32(-1);
    }
    direction.normalize_safe();
    direction.mul(max_distance);
    Fvector start_position = ai().level_graph().vertex_position(level_vertex_id);
    Fvector finish_position = Fvector(start_position).add(direction);
    u32 result = u32(-1);
    ai().level_graph().farthest_vertex_in_direction(level_vertex_id, start_position, finish_position, result, 0);
    return (ai().level_graph().valid_vertex_id(result) ? result : level_vertex_id);
}

Fvector vertex_position(u32 level_vertex_id)
{
    if (!ai().level_graph().valid_vertex_id(level_vertex_id))
    {
        return Fvector{};
    }
    return (ai().level_graph().vertex_position(level_vertex_id));
}

void map_add_object_spot(u16 id, LPCSTR spot_type, LPCSTR text)
{
    CMapLocation* ml = Level().MapManager().AddMapLocation(spot_type, id);
    if (xr_strlen(text))
    {
        ml->SetHint(text);
    }
}

void map_add_object_spot_ser(u16 id, LPCSTR spot_type, LPCSTR text)
{
    CMapLocation* ml = Level().MapManager().AddMapLocation(spot_type, id);
    if (xr_strlen(text))
        ml->SetHint(text);

    ml->SetSerializable(true);
}

void map_change_spot_hint(u16 id, LPCSTR spot_type, LPCSTR text)
{
    CMapLocation* ml = Level().MapManager().GetMapLocation(spot_type, id);
    if (!ml)
        return;
    ml->SetHint(text);
}

void map_remove_object_spot(u16 id, LPCSTR spot_type)
{
    Level().MapManager().RemoveMapLocation(spot_type, id);
}

// demonized: remove all map object spots by id
void map_remove_all_object_spots(u16 id)
{
    Level().MapManager().RemoveAllMapLocationsById(id);
}

CUIStatic* map_get_spot_static(u16 id, LPCSTR spot_type)
{
    CMapLocation* ml = Level().MapManager().GetMapLocation(spot_type, id);
    if (!ml)
        return nullptr;
    CUIStatic* map_spot_static = ml->LevelMapSpotNC();
    return map_spot_static;
}
CUIStatic* map_get_minimap_spot_static(u16 id, LPCSTR spot_type)
{
    CMapLocation* ml = Level().MapManager().GetMapLocation(spot_type, id);
    if (!ml)
        return nullptr;
    CUIStatic* map_spot_static = ml->MiniMapSpotNC();
    return map_spot_static;
}

::luabind::object map_get_object_spots_by_id(u16 id)
{
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());

    auto result = xr_vector<CMapLocation*>();
    Level().MapManager().GetMapLocations(id, result);

    int i = 1;
    for (CMapLocation* ml : result)
    {
        ::luabind::object spot = ::luabind::newtable(ai().script_engine().lua());
        spot["spot_type"] = ml->spot_type;
        spot["text"] = ml->GetHint();

        table[i] = spot;
        i++;
    }

    return table;
}

::luabind::object map_get_all_object_spots()
{
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());

    if (!g_pGameLevel)
        return table;

    Locations& locations = Level().MapManager().Locations();
    int i = 1;
    for (Locations_it it = locations.begin(); it != locations.end(); ++it)
    {
        CMapLocation* ml = (*it).location;
        if (!ml)
            continue;

        ::luabind::object spot = ::luabind::newtable(ai().script_engine().lua());
        spot["id"] = ml->ObjectID();
        spot["spot_type"] = ml->spot_type;
        spot["current_spot_type"] = ml->CurrentSpotType();
        spot["hint"] = ml->GetHint();
        spot["level_name"] = ml->GetLevelName().c_str();

        Fvector pos = ml->GetLastPosition();
        spot["x"] = pos.x;
        spot["y"] = pos.y;
        spot["z"] = pos.z;

        table[i] = spot;
        i++;
    }

    return table;
}

::luabind::object map_get_spot_declaration(LPCSTR spot_type)
{
    ::luabind::object declaration = ::luabind::newtable(ai().script_engine().lua());

    if (!spot_type || !spot_type[0])
    {
        Msg("!map_get_spot_declaration: empty spot type");
        return declaration;
    }

    CUIXml* xml = GetSpotXml();
    string512 path;
    strconcat(sizeof(path), path, spot_type, ":mini_map");
    if (!xml->NavigateToNode(path, 0))
        return declaration;

    LPCSTR spot = xml->ReadAttrib(path, 0, "spot", "");
    if (!xr_strlen(spot))
        return declaration;

    strconcat(sizeof(path), path, spot, ":texture");
    if (!xml->NavigateToNode(path, 0))
        return declaration;

    declaration["texture"] = xml->Read(path, 0, "");
    declaration["width"] = xml->ReadAttribFlt(spot, 0, "width", 0.0f);
    declaration["height"] = xml->ReadAttribFlt(spot, 0, "height", 0.0f);
    return declaration;
}

u16 map_has_object_spot(u16 id, LPCSTR spot_type)
{
    return Level().MapManager().HasMapLocation(spot_type, id);
}

void map_pan_to(LPCSTR level_name, float x, float z, bool zoom_in)
{
    CUIGameCustom* gameUI = CurrentGameUI();
    if (!gameUI || !gameUI->HasPdaMenu())
        return;
    CUITaskWnd* taskWnd = gameUI->GetPdaMenu().pUITaskWnd;
    if (!taskWnd)
        return;
    CUIMapWnd* mapWnd = taskWnd->GetMapWnd();
    if (!mapWnd)
        return;
    mapWnd->SetTargetMap(shared_str(level_name),
                         Fvector2().set(x, z),
                         zoom_in);
}

void map_pan_to_level(LPCSTR level_name, bool zoom_in)
{
    CUIGameCustom* gameUI = CurrentGameUI();
    if (!gameUI || !gameUI->HasPdaMenu())
        return;
    CUITaskWnd* taskWnd = gameUI->GetPdaMenu().pUITaskWnd;
    if (!taskWnd)
        return;
    CUIMapWnd* mapWnd = taskWnd->GetMapWnd();
    if (!mapWnd)
        return;
    mapWnd->SetTargetMap(shared_str(level_name), zoom_in);
}

CMapManager* get_map_manager()
{
    return &Level().MapManager();
}

bool patrol_path_exists(LPCSTR patrol_path)
{
    return (!!ai().patrol_paths().path(patrol_path, true));
}

LPCSTR get_name()
{
    return (*Level().name());
}

void prefetch_sound(LPCSTR name)
{
    Level().PrefetchSound(name);
}

CClientSpawnManager& get_client_spawn_manager()
{
    return (Level().client_spawn_manager());
}

/*
void start_stop_menu(CUIDialogWnd* pDialog, bool bDoHideIndicators)
{
    if(pDialog->IsShown())
        pDialog->HideDialog();
    else
        pDialog->ShowDialog(bDoHideIndicators);
}
*/

void add_dialog_to_render(CUIDialogWnd* pDialog)
{
    if (CurrentGameUI())
        CurrentGameUI()->AddDialogToRender(pDialog);
}

void remove_dialog_to_render(CUIDialogWnd* pDialog)
{
    if (CurrentGameUI())
        CurrentGameUI()->RemoveDialogToRender(pDialog);
}

void hide_indicators()
{
    if (CurrentGameUI())
    {
        CurrentGameUI()->HideShownDialogs();
        CurrentGameUI()->ShowGameIndicators(false);
        CurrentGameUI()->ShowCrosshair(false);
    }
    psActorFlags.set(AF_GODMODE_RT, TRUE);
}

void hide_indicators_safe()
{
    if (CurrentGameUI())
    {
        CurrentGameUI()->ShowGameIndicators(false);
        CurrentGameUI()->ShowCrosshair(false);

        CurrentGameUI()->OnExternalHideIndicators();
    }
    psActorFlags.set(AF_GODMODE_RT, TRUE);
}

void show_indicators()
{
    if (CurrentGameUI())
    {
        CurrentGameUI()->ShowGameIndicators(true);
        CurrentGameUI()->ShowCrosshair(true);
    }
    psActorFlags.set(AF_GODMODE_RT, FALSE);
}

void show_weapon(bool b)
{
    psHUD_Flags.set(HUD_WEAPON_RT2, b);
}

bool is_level_present()
{
    return (!!g_pGameLevel);
}

void scheduler_flush(bool b)
{
    g_pGameLevel->schedulerFlush = b;
}

void add_call(const ::luabind::functor<bool>& condition, const ::luabind::functor<void>& action)
{
    ::luabind::functor<bool> _condition = condition;
    ::luabind::functor<void> _action = action;
    CPHScriptCondition* c = xr_new<CPHScriptCondition>(_condition);
    CPHScriptAction* a = xr_new<CPHScriptAction>(_action);
    Level().ph_commander_scripts().add_call(c, a);
}

void remove_call(const ::luabind::functor<bool>& condition, const ::luabind::functor<void>& action)
{
    CPHScriptCondition c(condition);
    CPHScriptAction a(action);
    Level().ph_commander_scripts().remove_call(&c, &a);
}

void add_call(const ::luabind::object& lua_object, LPCSTR condition, LPCSTR action)
{
    //	try{
    //		CPHScriptObjectCondition	*c=xr_new<CPHScriptObjectCondition>(lua_object,condition);
    //		CPHScriptObjectAction		*a=xr_new<CPHScriptObjectAction>(lua_object,action);
    ::luabind::functor<bool> _condition = object_cast<::luabind::functor<bool>>(lua_object[condition]);
    ::luabind::functor<void> _action = object_cast<::luabind::functor<void>>(lua_object[action]);
    CPHScriptObjectConditionN* c = xr_new<CPHScriptObjectConditionN>(lua_object, _condition);
    CPHScriptObjectActionN* a = xr_new<CPHScriptObjectActionN>(lua_object, _action);
    Level().ph_commander_scripts().add_call_unique(c, c, a, a);
    //	}
    //	catch(...)
    //	{
    //		Msg("add_call excepted!!");
    //	}
}

void remove_call(const ::luabind::object& lua_object, LPCSTR condition, LPCSTR action)
{
    CPHScriptObjectCondition c(lua_object, condition);
    CPHScriptObjectAction a(lua_object, action);
    Level().ph_commander_scripts().remove_call(&c, &a);
}

void add_call(const ::luabind::object& lua_object, const ::luabind::functor<bool>& condition,
              const ::luabind::functor<void>& action)
{
    CPHScriptObjectConditionN* c = xr_new<CPHScriptObjectConditionN>(lua_object, condition);
    CPHScriptObjectActionN* a = xr_new<CPHScriptObjectActionN>(lua_object, action);
    Level().ph_commander_scripts().add_call(c, a);
}

void remove_call(const ::luabind::object& lua_object, const ::luabind::functor<bool>& condition,
                 const ::luabind::functor<void>& action)
{
    CPHScriptObjectConditionN c(lua_object, condition);
    CPHScriptObjectActionN a(lua_object, action);
    Level().ph_commander_scripts().remove_call(&c, &a);
}

void remove_calls_for_object(const ::luabind::object& lua_object)
{
    CPHSriptReqObjComparer c(lua_object);
    Level().ph_commander_scripts().remove_calls(&c);
}

cphysics_world_scripted* physics_world_scripted()
{
    return get_script_wrapper<cphysics_world_scripted>(*physics_world());
}

CEnvironment* environment()
{
    return (g_pGamePersistent->pEnvironment);
}

CEnvDescriptor* current_environment(CEnvironment* self)
{
    return (self->CurrentEnv);
}

extern bool g_bDisableAllInput;

void disable_input()
{
    // "unpress" all keys when we disable level input! (but keep input devices aquired)
    pInput->DeactivateSoft();
    g_bDisableAllInput = true;
#ifdef DEBUG
    Msg("input disabled");
#endif // #ifdef DEBUG
}

void enable_input()
{
    g_bDisableAllInput = false;
#ifdef DEBUG
    Msg("input enabled");
#endif // #ifdef DEBUG
}

bool is_input_captured()
{
    if (g_bDisableAllInput)
        return true;

    CUIGameCustom* ui = CurrentGameUI();
    return ui && ui->TopInputReceiver() != NULL;
}

void spawn_phantom(const Fvector& position)
{
    Level().spawn_item("m_phantom", position, u32(-1), u16(-1), false);
}

Fbox get_bounding_volume()
{
    return Level().ObjectSpace.GetBoundingVolume();
}

void iterate_sounds(LPCSTR prefix, u32 max_count, const CScriptCallbackEx<void>& callback)
{
    for (int j = 0, N = _GetItemCount(prefix); j < N; ++j)
    {
        string_path fn, s;
        LPSTR S = (LPSTR)&s;
        _GetItem(prefix, j, s);
        if (FS.exist(fn, "$game_sounds$", S, ".ogg"))
            callback(prefix);

        for (u32 i = 0; i < max_count; ++i)
        {
            string_path name;
            xr_sprintf(name, "%s%d", S, i);
            if (FS.exist(fn, "$game_sounds$", name, ".ogg"))
                callback(name);
        }
    }
}

void iterate_sounds1(LPCSTR prefix, u32 max_count, ::luabind::functor<void> functor)
{
    CScriptCallbackEx<void> temp;
    temp.set(functor);
    iterate_sounds(prefix, max_count, temp);
}

void iterate_sounds2(LPCSTR prefix, u32 max_count, ::luabind::object object, ::luabind::functor<void> functor)
{
    CScriptCallbackEx<void> temp;
    temp.set(functor, object);
    iterate_sounds(prefix, max_count, temp);
}

#include "actoreffector.h"

float add_cam_effector(LPCSTR fn, int id, bool cyclic, LPCSTR cb_func)
{
    CAnimatorCamEffectorScriptCB* e = xr_new<CAnimatorCamEffectorScriptCB>(cb_func);
    e->SetType((ECamEffectorType)id);
    e->SetCyclic(cyclic);
    e->Start(fn);
    Actor()->Cameras().AddCamEffector(e);
    return e->GetAnimatorLength();
}

float add_cam_effector(LPCSTR fn, int id, bool cyclic, LPCSTR cb_func, float cam_fov)
{
    CAnimatorCamEffectorScriptCB* e = xr_new<CAnimatorCamEffectorScriptCB>(cb_func);
    if (cam_fov)
    {
        e->m_bAbsolutePositioning = true;
        e->m_fov = cam_fov;
    }
    e->SetType((ECamEffectorType)id);
    e->SetCyclic(cyclic);
    e->Start(fn);
    Actor()->Cameras().AddCamEffector(e);
    return e->GetAnimatorLength();
}

float add_cam_effector(LPCSTR fn, int id, bool cyclic, LPCSTR cb_func, float cam_fov, bool b_hud)
{
    CAnimatorCamEffectorScriptCB* e = xr_new<CAnimatorCamEffectorScriptCB>(cb_func);
    if (cam_fov)
    {
        e->m_bAbsolutePositioning = true;
        e->m_fov = cam_fov;
    }
    e->SetHudAffect(b_hud);
    e->SetType((ECamEffectorType)id);
    e->SetCyclic(cyclic);
    e->Start(fn);
    Actor()->Cameras().AddCamEffector(e);
    return e->GetAnimatorLength();
}

float add_cam_effector(LPCSTR fn, int id, bool cyclic, LPCSTR cb_func, float cam_fov, bool b_hud, float power)
{
    CAnimatorCamEffectorScriptCB* e = xr_new<CAnimatorCamEffectorScriptCB>(cb_func);
    if (cam_fov)
    {
        e->m_bAbsolutePositioning = true;
        e->m_fov = cam_fov;
    }
    if (power)
    {
        e->SetPower(power);
    }
    e->SetHudAffect(b_hud);
    e->SetType((ECamEffectorType)id);
    e->SetCyclic(cyclic);
    e->Start(fn);
    Actor()->Cameras().AddCamEffector(e);
    return e->GetAnimatorLength();
}

float add_cam_effector(LPCSTR fn, int id, bool cyclic, LPCSTR cb_func, float cam_fov, bool b_hud, float power, float speed)
{
    CAnimatorCamEffectorScriptCB* e = xr_new<CAnimatorCamEffectorScriptCB>(cb_func);
    if (cam_fov)
    {
        e->m_bAbsolutePositioning = true;
        e->m_fov = cam_fov;
    }
    if (power)
    {
        e->SetPower(power);
    }
    if (speed)
    {
        e->SetSpeed(speed);
    }
    e->SetHudAffect(b_hud);
    e->SetType((ECamEffectorType)id);
    e->SetCyclic(cyclic);
    e->Start(fn);
    Actor()->Cameras().AddCamEffector(e);
    return e->GetAnimatorLength();
}

// demonized: Get cam effector transform data from "*.anm" file
#include "../xrEngine/motion.h"
#include "../xrEngine/envelope.h"
bool getCamEffectorTransformData(::luabind::object& t, LPCSTR animationFile)
{
    string_path full_path;
    if (!FS.exist(full_path, "$level$", animationFile))
        if (!FS.exist(full_path, "$game_anims$", animationFile))
        {
            Msg("![getCamEffectorTransformData] Can't find motion file '%s'.", animationFile);
            return false;
        }

    LPCSTR ext = strext(full_path);
    if (ext)
    {
        if (0 == xr_strcmp(ext, ".anm"))
        {
            COMotion M;
            if (M.LoadMotion(full_path))
            {
                xr_map<EChannelType, xr_string> mapOrder;
                mapOrder[EChannelType::ctPositionX] = "positionX";
                mapOrder[EChannelType::ctPositionY] = "positionY";
                mapOrder[EChannelType::ctPositionZ] = "positionZ";
                mapOrder[EChannelType::ctRotationH] = "positionH";
                mapOrder[EChannelType::ctRotationP] = "positionP";
                mapOrder[EChannelType::ctRotationB] = "positionB";

                for (const auto& p : mapOrder)
                {
                    auto k = p.first;
                    auto v = p.second;
                    xr_vector<st_Key*>& keys = M.envs[k]->keys;
                    ::luabind::object keyData = ::luabind::newtable(ai().script_engine().lua());
                    int i = 1;
                    for (KeyIt k_it = keys.begin(); k_it != keys.end(); k_it++)
                    {
                        ::luabind::object data = ::luabind::newtable(ai().script_engine().lua());
                        data["time"] = (*k_it)->time;
                        data["value"] = (*k_it)->value;
                        data["shape"] = (*k_it)->shape;
                        data["tension"] = (*k_it)->tension;
                        data["continuity"] = (*k_it)->continuity;
                        data["bias"] = (*k_it)->bias;
                        data["param0"] = (*k_it)->param[0];
                        data["param1"] = (*k_it)->param[1];
                        data["param2"] = (*k_it)->param[2];
                        data["param3"] = (*k_it)->param[3];
                        keyData[i] = data;
                        i++;
                    }
                    t[v] = keyData;
                }

                return true;
            }
            else
            {
                Msg("![getCamEffectorTransformData] failed to load file '%s'.", animationFile);
                return false;
            }
        }
        else
        {
            Msg("![getCamEffectorTransformData] file has incorrect extension '%s'.", animationFile);
            return false;
        }
    }
    Msg("![getCamEffectorTransformData] unknown error, file '%s'.", animationFile);
    return false;
}

// demonized: Set custom camera position and direction with movement smoothing (for cutscenes, etc)
void set_cam_position_direction(Fvector& position, Fvector& direction, unsigned int smoothing, bool hudEnabled, bool hudAffect)
{
    CActor* actor = Actor();
    actor->initFPCam();
    actor->m_FPCam->m_HPB.set(direction);
    actor->m_FPCam->m_Position.set(position);
    actor->m_FPCam->m_customSmoothing = _max(1, smoothing);
    actor->m_FPCam->hudEnabled = hudEnabled;
    actor->m_FPCam->SetHudAffect(hudAffect);
}

void set_cam_position_direction(Fvector& position, Fvector& direction)
{
    set_cam_position_direction(position, direction, 1, false, false);
}

void set_cam_position_direction(Fvector& position, Fvector& direction, unsigned int smoothing)
{
    set_cam_position_direction(position, direction, smoothing, false, false);
}

void set_cam_position_direction(Fvector& position, Fvector& direction, unsigned int smoothing, bool hudEnabled)
{
    set_cam_position_direction(position, direction, smoothing, hudEnabled, false);
}

void remove_cam_position_direction()
{
    CActor* actor = Actor();
    actor->removeFPCam();
}

void remove_cam_effector(int id)
{
    Actor()->Cameras().RemoveCamEffector((ECamEffectorType)id);
}

void set_cam_effector_factor(int id, float factor)
{
    CAnimatorCamEffectorScriptCB* e = smart_cast<CAnimatorCamEffectorScriptCB*>(Actor()->Cameras().GetCamEffector((ECamEffectorType)id));
    if (e)
        e->SetPower(factor);
}

float get_cam_effector_factor(int id)
{
    CAnimatorCamEffectorScriptCB* e = smart_cast<CAnimatorCamEffectorScriptCB*>(Actor()->Cameras().GetCamEffector((ECamEffectorType)id));
    return e ? e->GetPower() : 0.0f;
}

float get_cam_effector_length(int id)
{
    CAnimatorCamEffectorScriptCB* e = smart_cast<CAnimatorCamEffectorScriptCB*>(Actor()->Cameras().GetCamEffector((ECamEffectorType)id));
    return e ? e->GetAnimatorLength() : 0.0f;
}

bool check_cam_effector(int id)
{
    CAnimatorCamEffectorScriptCB* e = smart_cast<CAnimatorCamEffectorScriptCB*>(Actor()->Cameras().GetCamEffector((ECamEffectorType)id));
    if (e)
    {
        return e->Valid();
    }
    return false;
}

void remove_hud_motion_cam_effectors()
{
    CActor* actor = Actor();
    if (actor)
        actor->Cameras().RemoveHudMotionEffectors();
}

bool is_demo_record()
{
    return g_pGameLevel->Cameras().GetCamEffector(ECamEffectorType::cefDemo);
}

float get_snd_volume()
{
    return psSoundVFactor;
}

float get_rain_volume()
{
    CEffect_Rain* rain = g_pGamePersistent->pEnvironment->eff_Rain;
    return rain ? rain->GetRainVolume() : 0.0f;
}

void set_snd_volume(float v)
{
    psSoundVFactor = v;
    clamp(psSoundVFactor, 0.0f, 1.0f);
}

float get_music_volume()
{
    return psSoundVMusicFactor;
}

void set_music_volume(float v)
{
    psSoundVMusicFactor = v;
    clamp(psSoundVMusicFactor, 0.0f, 1.0f);
}

// EBU R128 loudness of the final mix. Lua: local ok, momentary, short_term, peak = level.get_output_loudness()
bool get_output_loudness(float& momentary, float& short_term, float& peak)
{
    momentary = short_term = peak = -70.0f;
    return ::Sound && ::Sound->get_output_loudness(momentary, short_term, peak);
}

#include "actor_statistic_mgr.h"

void add_actor_points(LPCSTR sect, LPCSTR detail_key, int cnt, int pts)
{
    return Actor()->StatisticMgr().AddPoints(sect, detail_key, cnt, pts);
}

void add_actor_points_str(LPCSTR sect, LPCSTR detail_key, LPCSTR str_value)
{
    return Actor()->StatisticMgr().AddPoints(sect, detail_key, str_value);
}

int get_actor_points(LPCSTR sect)
{
    return Actor()->StatisticMgr().GetSectionPoints(sect);
}

#include "ActorEffector.h"

void add_complex_effector(LPCSTR section, int id)
{
    AddEffector(Actor(), id, section);
}

void remove_complex_effector(int id)
{
    RemoveEffector(Actor(), id);
}

#include "postprocessanimator.h"

void add_pp_effector(LPCSTR fn, int id, bool cyclic)
{
    CPostprocessAnimator* pp = xr_new<CPostprocessAnimator>(id, cyclic);
    pp->Load(fn);
    Actor()->Cameras().AddPPEffector(pp);
}

void remove_pp_effector(int id)
{
    CPostprocessAnimator* pp = smart_cast<CPostprocessAnimator*>(Actor()->Cameras().GetPPEffector((EEffectorPPType)id));

    if (pp)
        pp->Stop(1.0f);
}

void set_pp_effector_factor(int id, float f, float f_sp)
{
    CPostprocessAnimator* pp = smart_cast<CPostprocessAnimator*>(Actor()->Cameras().GetPPEffector((EEffectorPPType)id));

    if (pp)
        pp->SetDesiredFactor(f, f_sp);
}

void set_pp_effector_factor2(int id, float f)
{
    CPostprocessAnimator* pp = smart_cast<CPostprocessAnimator*>(Actor()->Cameras().GetPPEffector((EEffectorPPType)id));

    if (pp)
        pp->SetCurrentFactor(f);
}

bool check_pp_effector(int id)
{
    CPostprocessAnimator* pp = smart_cast<CPostprocessAnimator*>(Actor()->Cameras().GetPPEffector((EEffectorPPType)id));
    if (pp)
    {
        return pp->Valid();
    }
    return false;
}

float get_pp_effector_factor(int id)
{
    CPostprocessAnimator* pp = smart_cast<CPostprocessAnimator*>(Actor()->Cameras().GetPPEffector((EEffectorPPType)id));
    return pp ? pp->GetCurrentFactor() : 0.0f;
}

float get_pp_effector_length(int id)
{
    CPostprocessAnimator* pp = smart_cast<CPostprocessAnimator*>(Actor()->Cameras().GetPPEffector((EEffectorPPType)id));
    return pp ? pp->GetLength() : 0.0f;
}

#include "relation_registry.h"

int g_community_goodwill(LPCSTR _community, int _entity_id)
{
    CHARACTER_COMMUNITY c;
    c.set(_community);

    return RELATION_REGISTRY().GetCommunityGoodwill(c.index(), u16(_entity_id));
}

void g_set_community_goodwill(LPCSTR _community, int _entity_id, int val)
{
    CHARACTER_COMMUNITY c;
    c.set(_community);
    RELATION_REGISTRY().SetCommunityGoodwill(c.index(), u16(_entity_id), val);
}

void g_change_community_goodwill(LPCSTR _community, int _entity_id, int val)
{
    CHARACTER_COMMUNITY c;
    c.set(_community);
    RELATION_REGISTRY().ChangeCommunityGoodwill(c.index(), u16(_entity_id), val);
}

int g_get_community_relation(LPCSTR comm_from, LPCSTR comm_to)
{
    CHARACTER_COMMUNITY community_from;
    community_from.set(comm_from);
    CHARACTER_COMMUNITY community_to;
    community_to.set(comm_to);

    return RELATION_REGISTRY().GetCommunityRelation(community_from.index(), community_to.index());
}

void g_set_community_relation(LPCSTR comm_from, LPCSTR comm_to, int value)
{
    CHARACTER_COMMUNITY community_from;
    community_from.set(comm_from);
    CHARACTER_COMMUNITY community_to;
    community_to.set(comm_to);

    RELATION_REGISTRY().SetCommunityRelation(community_from.index(), community_to.index(), value);
}

int g_get_general_goodwill_between(u16 from, u16 to)
{
    CHARACTER_GOODWILL presonal_goodwill = RELATION_REGISTRY().GetGoodwill(from, to);
    VERIFY(presonal_goodwill != NO_GOODWILL);

    CSE_ALifeTraderAbstract* from_obj = smart_cast<CSE_ALifeTraderAbstract*>(ai().alife().objects().object(from));
    CSE_ALifeTraderAbstract* to_obj = smart_cast<CSE_ALifeTraderAbstract*>(ai().alife().objects().object(to));

    if (!from_obj || !to_obj)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
                                        "RELATION_REGISTRY::get_general_goodwill_between  : cannot convert obj to CSE_ALifeTraderAbstract!");
        return (0);
    }
    CHARACTER_GOODWILL community_to_obj_goodwill = RELATION_REGISTRY().GetCommunityGoodwill(from_obj->Community(), to);
    CHARACTER_GOODWILL community_to_community_goodwill = RELATION_REGISTRY().GetCommunityRelation(
        from_obj->Community(), to_obj->Community());

    return presonal_goodwill + community_to_obj_goodwill + community_to_community_goodwill;
}

void refresh_npc_names()
{
    CALifeObjectRegistry::OBJECT_REGISTRY alobjs = ai().alife().objects().objects();
    CALifeObjectRegistry::OBJECT_REGISTRY::iterator it = alobjs.begin();
    CALifeObjectRegistry::OBJECT_REGISTRY::iterator it_e = alobjs.end();

    for (; it != it_e; it++)
    {
        CSE_ALifeTraderAbstract* tr = smart_cast<CSE_ALifeTraderAbstract*>(it->second);
        if (tr)
        {
            tr->m_character_name = TranslateName(tr->m_character_name_str.c_str());

            if (g_pGameLevel)
            {
                CObject* obj = g_pGameLevel->Objects.net_Find(it->first);
                if (obj)
                {
                    CInventoryOwner* owner = smart_cast<CInventoryOwner*>(obj);
                    if (owner)
                    {
                        owner->refresh_npc_name();
                    }
                }
            }
        }
    }

    if (psDeviceFlags2.test(rsDiscord))
    {
        Actor()->RPC_UpdateFaction();
        Actor()->RPC_UpdateRank();
        Actor()->RPC_UpdateReputation();

        Level().GameTaskManager().RPC_UpdateTaskName();
    }
}

void LevelPressAction(int cmd)
{
    Level().IR_OnKeyboardPress(cmd);
}

void LevelReleaseAction(int cmd)
{
    Level().IR_OnKeyboardRelease(cmd);
}

void LevelHoldAction(int cmd)
{
    Level().IR_OnKeyboardHold(cmd);
}

u32 vertex_id(Fvector position)
{
    return (ai().level_graph().vertex_id(position));
}

::luabind::object get_nearby_vertices(const Fvector& pos, float radius)
{
    xr_vector<CLevelGraph::CVertex*> nearby_vertices;
    nearby_vertices.clear();
    ai().level_graph().nearby_vertices(pos, radius, nearby_vertices);
    ::luabind::object lua_table = ::luabind::newtable(ai().script_engine().lua());
    for (auto& I : nearby_vertices)
    {
        lua_table[ai().level_graph().vertex_id(I)] = true;
    }
    return lua_table;
}

u32 render_get_dx_level()
{
    return ::Render->get_dx_level();
}

CUISequencer* g_tutorial = NULL;
CUISequencer* g_tutorial2 = NULL;

void start_tutorial(LPCSTR name)
{
    if (g_tutorial)
    {
        VERIFY(!g_tutorial2);
        g_tutorial2 = g_tutorial;
    };

    g_tutorial = xr_new<CUISequencer>();
    g_tutorial->Start(name);
}

void stop_tutorial()
{
    if (g_tutorial)
        g_tutorial->Stop();
}

LPCSTR tutorial_name()
{
    if (g_tutorial)
        return g_tutorial->m_name;
    return "invalid";
}

LPCSTR translate_string(LPCSTR str)
{
    return *CStringTable().translate(str);
}

void patrol_path_add(LPCSTR patrol_path, CPatrolPath* path)
{
    ai().patrol_paths_raw().add_path(shared_str(patrol_path), path);
}

void patrol_path_remove(LPCSTR patrol_path)
{
    ai().patrol_paths_raw().remove_path(shared_str(patrol_path));
}

bool has_active_tutotial()
{
    return (g_tutorial != NULL);
}

float get_weather_value_numric(LPCSTR name)
{
    CEnvDescriptor& E = *environment()->CurrentEnv;

    if (0 == xr_strcmp(name, "sky_rotation"))
        return E.sky_rotation;
    else if (0 == xr_strcmp(name, "far_plane"))
        return E.far_plane;
    else if (0 == xr_strcmp(name, "fog_density"))
        return E.fog_density;
    else if (0 == xr_strcmp(name, "fog_distance"))
        return E.fog_distance;
    else if (0 == xr_strcmp(name, "rain_density"))
        return E.rain_density;
    else if (0 == xr_strcmp(name, "thunderbolt_period"))
        return E.bolt_period;
    else if (0 == xr_strcmp(name, "thunderbolt_duration"))
        return E.bolt_duration;
    else if (0 == xr_strcmp(name, "wind_velocity"))
        return E.wind_velocity;
    else if (0 == xr_strcmp(name, "wind_direction"))
        return E.wind_direction;
    else if (0 == xr_strcmp(name, "sun_shafts_intensity"))
        return E.m_fSunShaftsIntensity;
    else if (0 == xr_strcmp(name, "water_intensity"))
        return E.m_fWaterIntensity;
    else if (0 == xr_strcmp(name, "tree_amplitude_intensity"))
        return E.m_fTreeAmplitudeIntensity;
    else if (0 == xr_strcmp(name, "volumetric_intensity_factor"))
        return E.volumetric_intensity_factor;
    else if (0 == xr_strcmp(name, "volumetric_distance_factor"))
        return E.volumetric_distance_factor;
    else if (0 == xr_strcmp(name, "bloom_threshold"))
        return E.bloom_threshold;
    else if (0 == xr_strcmp(name, "bloom_exposure"))
        return E.bloom_exposure;
    else if (0 == xr_strcmp(name, "bloom_sky_intensity"))
        return E.bloom_sky_intensity;

    return (0);
}

void set_weather_value_numric(LPCSTR name, float val)
{
    CEnvDescriptorMixer& E = *environment()->CurrentEnv;

    if (0 == xr_strcmp(name, "sky_rotation"))
        E.sky_rotation = val;
    else if (0 == xr_strcmp(name, "far_plane"))
        E.far_plane = val * psVisDistance;
    else if (0 == xr_strcmp(name, "fog_density"))
    {
        E.fog_density = val;
        E.fog_near = (1.0f - E.fog_density) * 0.85f * E.fog_distance;
    }
    else if (0 == xr_strcmp(name, "fog_distance"))
    {
        E.fog_distance = val;
        clamp(E.fog_distance, 1.f, E.far_plane - 10);
        E.fog_near = (1.0f - E.fog_density) * 0.85f * E.fog_distance;
        E.fog_far = 0.99f * E.fog_distance;
    }
    else if (0 == xr_strcmp(name, "rain_density"))
        E.rain_density = val;
    else if (0 == xr_strcmp(name, "thunderbolt_period"))
        E.bolt_period = val;
    else if (0 == xr_strcmp(name, "thunderbolt_duration"))
        E.bolt_duration = val;
    else if (0 == xr_strcmp(name, "wind_velocity"))
        E.wind_velocity = val;
    else if (0 == xr_strcmp(name, "wind_direction"))
        E.wind_direction = deg2rad(val);
    else if (0 == xr_strcmp(name, "sun_shafts_intensity"))
    {
        E.m_fSunShaftsIntensity = val;
        E.m_fSunShaftsIntensity *= 1.0f - ps_r2_sun_shafts_min;
        E.m_fSunShaftsIntensity += ps_r2_sun_shafts_min;
        E.m_fSunShaftsIntensity *= ps_r2_sun_shafts_value;
        clamp(E.m_fSunShaftsIntensity, 0.0f, 1.0f);
    }
    else if (0 == xr_strcmp(name, "water_intensity"))
        E.m_fWaterIntensity = val;
    else if (0 == xr_strcmp(name, "tree_amplitude_intensity"))
        E.m_fTreeAmplitudeIntensity = val;
    else if (0 == xr_strcmp(name, "volumetric_intensity_factor"))
        E.volumetric_intensity_factor = val;
    else if (0 == xr_strcmp(name, "volumetric_distance_factor"))
        E.volumetric_distance_factor = val;
    else if (0 == xr_strcmp(name, "bloom_threshold"))
        E.bloom_threshold = clampr(val, 1.0f, 10.0f);
    else if (0 == xr_strcmp(name, "bloom_exposure"))
        E.bloom_exposure = val;
    else if (0 == xr_strcmp(name, "bloom_sky_intensity"))
        E.bloom_sky_intensity = val;
    else
        Msg("~xrGame\\level_script.cpp (set_weather_value_numric) | [%s] is not a valid numric weather parameter to set", name);
}

Fvector3 get_weather_value_vector(LPCSTR name)
{
    CEnvDescriptor& E = *environment()->CurrentEnv;

    if (0 == xr_strcmp(name, "sky_color"))
        return E.sky_color;
    else if (0 == xr_strcmp(name, "fog_color"))
        return E.fog_color;
    else if (0 == xr_strcmp(name, "rain_color"))
        return E.rain_color;
    else if (0 == xr_strcmp(name, "ambient_color"))
        return E.ambient;
    else if (0 == xr_strcmp(name, "sun_color"))
        return E.sun_color;
    else if (0 == xr_strcmp(name, "sun_dir"))
        return E.sun_dir;

    Fvector3 vec;
    vec.set(0, 0, 0);

    if (0 == xr_strcmp(name, "clouds_color"))
    {
        Fvector4 temp = E.clouds_color;
        vec.set(temp.x, temp.y, temp.z);
    }
    else if (0 == xr_strcmp(name, "hemisphere_color"))
    {
        Fvector4 temp = E.hemi_color;
        vec.set(temp.x, temp.y, temp.z);
    }

    return vec;
}

void set_weather_value_vector(LPCSTR name, float x, float y, float z, float w = 0)
{
    CEnvDescriptor& E = *environment()->CurrentEnv;

    if (0 == xr_strcmp(name, "sky_color"))
        E.sky_color.set(x, y, z);
    else if (0 == xr_strcmp(name, "fog_color"))
        E.fog_color.set(x, y, z);
    else if (0 == xr_strcmp(name, "rain_color"))
        E.rain_color.set(x, y, z);
    else if (0 == xr_strcmp(name, "ambient_color"))
        E.ambient.set(x, y, z);
    else if (0 == xr_strcmp(name, "sun_color"))
        E.sun_color.set(x, y, z);
    else if (0 == xr_strcmp(name, "clouds_color"))
        E.clouds_color.set(x, y, z, w);
    else if (0 == xr_strcmp(name, "hemisphere_color"))
        E.hemi_color.set(x, y, z, w);
    else
        Msg("~xrGame\\level_script.cpp (set_weather_value_vector) | [%s] is not a valid vector weather parameter to set", name);
}

LPCSTR get_weather_value_string(LPCSTR name)
{
    CEnvDescriptor& E = *environment()->CurrentEnv;

    if (0 == xr_strcmp(name, "clouds_texture"))
        return E.clouds_texture_name.c_str();

    else if (0 == xr_strcmp(name, "sky_texture"))
        return E.sky_texture_name.c_str();

    else if (0 == xr_strcmp(name, "ambient"))
        return E.env_ambient->name().c_str();

    return "";
}

void set_weather_value_string(LPCSTR name, LPCSTR newval)
{
    CEnvDescriptor& E = *environment()->CurrentEnv;

    if (0 == xr_strcmp(name, "clouds_texture"))
    {
        if (E.clouds_texture_name._get() != shared_str(newval)._get())
        {
            E.m_pDescriptor->OnDeviceDestroy();
            E.clouds_texture_name = newval;
            E.m_pDescriptor->OnDeviceCreate(E);
        }
    }
    else if (0 == xr_strcmp(name, "sky_texture"))
    {
        if (E.sky_texture_name._get() != shared_str(newval)._get())
        {
            string_path st_env;
            strconcat(sizeof(st_env), st_env, newval, "#small");
            E.m_pDescriptor->OnDeviceDestroy();
            E.sky_texture_name = newval;
            E.sky_texture_env_name = st_env;
            E.m_pDescriptor->OnDeviceCreate(E);
        }
    }
    else if (0 == xr_strcmp(name, "sun"))
    {
        E.lens_flare_id = environment()->eff_LensFlare->AppendDef(*environment(), environment()->m_suns_config, newval);
    }
    else if (0 == xr_strcmp(name, "thunderbolt_collection"))
    {
        E.tb_id = environment()->eff_Thunderbolt->AppendDef(*environment(),
                                                            environment()->m_thunderbolt_collections_config,
                                                            environment()->m_thunderbolts_config, newval);
    }
    else if (0 == xr_strcmp(name, "ambient"))
    {
        E.env_ambient = environment()->AppendEnvAmb(newval);
    }
    else
        Msg("~xrGame\\level_script.cpp (set_weather_value_string) | [%s] is not a valid string weather parameter to set", name);
}

void pause_weather(bool b_pause)
{
    environment()->m_paused = b_pause;
}

bool is_weather_paused()
{
    return environment()->m_paused;
}

void reload_weather()
{
    environment()->Reload();
}

void boost_weather_value(LPCSTR name, float value)
{
    if (0 == xr_strcmp(name, "ambient_color"))
        environment()->env_boost.ambient = value;
    else if (0 == xr_strcmp(name, "hemisphere_color"))
        environment()->env_boost.hemi = value;
    else if (0 == xr_strcmp(name, "fog_color"))
        environment()->env_boost.fog_color = value;
    else if (0 == xr_strcmp(name, "rain_color"))
        environment()->env_boost.rain_color = value;
    else if (0 == xr_strcmp(name, "sky_color"))
        environment()->env_boost.sky_color = value;
    else if (0 == xr_strcmp(name, "clouds_color"))
        environment()->env_boost.clouds_color = value;
    else if (0 == xr_strcmp(name, "sun_color"))
        environment()->env_boost.sun_color = value;
    else
        Msg("~xrGame\\level_script.cpp (boost_weather_value)| [%s] is not a valid weather parameter to boost", name);
}

void boost_weather_reset()
{
    environment()->env_boost.ambient = 0.f;
    environment()->env_boost.hemi = 0.f;
    environment()->env_boost.fog_color = 0.f;
    environment()->env_boost.rain_color = 0.f;
    environment()->env_boost.sky_color = 0.f;
    environment()->env_boost.clouds_color = 0.f;
    environment()->env_boost.sun_color = 0.f;
}

bool weather_thunderbolt(LPCSTR collection, const Fvector& point, float height, float flash, float glow, float duration,
                         bool sound)
{
    CEnvironment* env = environment();
    if (!g_pGameLevel || !env->eff_Thunderbolt || !env->CurrentEnv)
        return false;
    return env->eff_Thunderbolt->RequestBolt(*env, collection, point, height, flash, glow, duration, sound);
}

void sun_time(int hour, int minute)
{
    float real_sun_alt, real_sun_long;
    float s_alt = environment()->sun_hp[hour].x;
    float s_long = environment()->sun_hp[hour].y;

    if (minute > 0)
    {
        float s_weight = minute / 60.f;
        int next_hour = hour == 23 ? 0 : hour + 1;
        float s_alt2 = environment()->sun_hp[next_hour].x;
        float s_long2 = environment()->sun_hp[next_hour].y;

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

    CEnvDescriptor& E = *environment()->CurrentEnv;
    E.sun_dir.setHP(
        deg2rad(real_sun_alt),
        deg2rad(real_sun_long));

    R_ASSERT(_valid(E.sun_dir));
}

void reload_language()
{
    // The main thread may be drawing the old strings and windows
    if (!Device.IsMainThread())
    {
        Engine.Event.Defer("Game:ReloadLanguage");
        return;
    }

    CStringTable().ReloadLanguage();
}

#include "player_hud.h"
#include "../xrEngine/CameraBase.h"

void hud_adj_offs(int off, int idx, float x, float y, float z)
{
    // Script UI
    if (idx == 20)
    {
        g_player_hud->m_adjust_ui_offset[off].set(x, y, z);

        if (off == 1)
            g_player_hud->m_adjust_ui_offset[1].mul(PI / 180.f);
    }

    // Fire point/dir ; shell point
    else if (idx == 10 || idx == 11)
    {
        g_player_hud->m_adjust_firepoint_shell[off][idx - 10].set(x, y, z);
    }

    // Object pos/dir
    else if (idx == 12)
    {
        g_player_hud->m_adjust_obj[off].set(x, y, z);
    }

    // Hud offsets
    else
        g_player_hud->m_adjust_offset[off][idx].set(x, y, z);
}

void set_hud_offset(int type, int idx, float x, float y, float z)
{
    attachable_hud_item* hi = g_player_hud->attached_item(0);
    if (hi)
        hi->m_measures.m_hands_offset[type][idx].set(x, y, z);
}

void set_hud_offset(int type, int idx, const Fvector& offs)
{
    set_hud_offset(type, idx, offs.x, offs.y, offs.z);
}

Fmatrix get_hud_transform()
{
    return g_player_hud->m_transform_2;
}

#include "Inventory.h"
#include "Weapon.h"

void hud_adj_value(LPCSTR name, float val)
{
    if (0 == xr_strcmp(name, "scope_zoom_factor"))
        g_player_hud->m_adjust_zoom_factor[0] = val;
    else if (0 == xr_strcmp(name, "gl_zoom_factor"))
        g_player_hud->m_adjust_zoom_factor[1] = val;
    else if (0 == xr_strcmp(name, "scope_zoom_factor_alt"))
        g_player_hud->m_adjust_zoom_factor[2] = val;
    else if (0 == xr_strcmp(name, "attach_scale"))
        g_player_hud->m_adjust_scale = val;
}

void hud_adj_state(bool state)
{
    g_player_hud->m_adjust_mode = state;
}

LPCSTR vid_modes_string()
{
    // Static: the returned pointer must outlive this call until luabind copies it.
    // A local would be freed on return, leaving luabind to read a freed buffer.
    static shared_str resolutions;
    if (resolutions.size() > 0)
        return resolutions.c_str();

    xr_string result;

    xr_token* tok = vid_mode_token;
    while (tok->name)
    {
        if (!result.empty())
            result.append(",");

        result.append(tok->name);
        tok++;
    }

    resolutions = result.c_str();
    return resolutions.c_str();
}

u32 PlayHudMotion(u8 hand, LPCSTR itm_name, LPCSTR anm_name, bool bMixIn = true, float speed = 1.f)
{
    return g_player_hud->script_anim_play(hand, itm_name, anm_name, bMixIn, speed);
}

// hand 0 is the right, 1 the left, 2 both
void SetHudMotionFreelook(u8 hand, bool keep)
{
    if (!g_player_hud)
        return;

    if (hand > 2)
    {
        Msg("!set_hud_motion_freelook called with part %d, must be 0, 1 or 2", hand);
        return;
    }

    g_player_hud->SetScriptAnimFreelook(hand, keep);
}

// weights for the hands hud, held item and own section sway values of a kept hand
void SetHudSway(u8 hand, float hands, float item, float own)
{
    if (!g_player_hud)
        return;

    if (hand > 2 || hands < 0.f || item < 0.f || own < 0.f || !_valid(hands + item + own))
    {
        Msg("!set_hud_sway called with part %d and weights %.3f %.3f %.3f, part must be 0, 1 or 2 and weights finite and not negative", hand, hands, item, own);
        return;
    }

    g_player_hud->SetHudSway(hand, hands, item, own);
}

void SetHudSwaySection(u8 hand, LPCSTR section)
{
    if (!g_player_hud)
        return;

    if (hand > 2)
    {
        Msg("!set_hud_sway_section called with part %d, must be 0, 1 or 2", hand);
        return;
    }

    if (!section || !section[0] || !pSettings->section_exist(section))
    {
        Msg("!set_hud_sway_section called with missing section [%s]", section ? section : "");
        return;
    }

    g_player_hud->SetHudSwaySection(hand, section);
}

void ClearHudSway(u8 hand)
{
    if (!g_player_hud)
        return;

    if (hand > 2)
    {
        Msg("!clear_hud_sway called with part %d, must be 0, 1 or 2", hand);
        return;
    }

    g_player_hud->ClearHudSway(hand);
}

void StopHudMotion()
{
    g_player_hud->StopScriptAnim(true);
}

void SetHudMotionLock(float target, float time)
{
    g_player_hud->script_anim_lock_camera_target = clampr(target, 0.f, 1.f);
    g_player_hud->script_anim_lock_camera_time = time;
}

float MotionLength(LPCSTR section, LPCSTR name, float speed)
{
    return g_player_hud->motion_length_script(section, name, speed);
}

bool AllowHudMotion()
{
    return g_player_hud->allow_script_anim();
}

bool HudMotionExists(LPCSTR section, LPCSTR anm_name)
{
    if (!g_player_hud || !g_player_hud->m_model)
        return false;

    if (!section || !section[0] || !anm_name || !anm_name[0])
    {
        Msg("!hud_motion_exists called with an empty section or motion name");
        return false;
    }

    if (!pSettings->section_exist(section))
    {
        Msg("!hud_motion_exists section [%s] does not exist", section);
        return false;
    }

    player_hud_motion_container* pm = g_player_hud->get_hand_motions(section);
    player_hud_motion* phm = pm ? pm->find_motion(anm_name) : nullptr;

    return phm && !phm->m_animations.empty() && g_player_hud->m_model->ID_Cycle_Safe(phm->m_base_name).valid();
}

int HudMotionBlockedReason()
{
    if (!g_player_hud)
        return 0;

    return g_player_hud->script_anim_blocked_reason();
}

::luabind::object HudMotionPart()
{
    lua_State* L = ai().script_engine().lua();

    if (g_player_hud && g_player_hud->script_anim_part < 3)
        return ::luabind::object(L, int(g_player_hud->script_anim_part));

    ::luabind::object none(L);
    lua_pushnil(L);
    none.set();

    return none;
}

bool HudNeedsBlend(u8 part)
{
    if (!g_player_hud)
        return false;

    if (part > 1)
    {
        Msg("!hud_needs_blend called with part %d, must be 0 or 1", part);
        return false;
    }

    return g_player_hud->need_blend_anm(part);
}

bool MotionExists(LPCSTR model_path, LPCSTR motion_name)
{
    ::Render->hud_loading = true;
    IRenderVisual* vis = ::Render->model_Create(model_path);
    ::Render->hud_loading = false;
    if (!vis)
        return false;
    IKinematicsAnimated* ka = smart_cast<IKinematicsAnimated*>(vis);
    bool found = ka && ka->ID_Cycle_Safe(motion_name).valid();
    ::Render->model_Delete(vis);
    return found;
}

void PlayBlendAnm(LPCSTR name, u8 part, float speed, float power, bool bLooped, bool no_restart, LPCSTR pivot_bone)
{
    g_player_hud->PlayBlendAnm(name, part, speed, power, bLooped, no_restart, pivot_bone);
}

void StopBlendAnm(LPCSTR name, bool bForce)
{
    g_player_hud->StopBlendAnm(name, bForce);
}

void StopAllBlendAnms(bool bForce)
{
    g_player_hud->StopAllBlendAnms(bForce);
}

float SetBlendAnmTime(LPCSTR name, float time)
{
    return g_player_hud->SetBlendAnmTime(name, time);
}

void StopBlendAnmFade(LPCSTR name, bool bForce, float fade_ms)
{
    if (!g_player_hud)
        return;

    g_player_hud->StopBlendAnmFade(name, bForce, fade_ms / 1000.f);
}

bool BlendAnmState(LPCSTR name, bool& active, float& blend)
{
    if (!g_player_hud)
    {
        active = false;
        blend = 0.f;
        return false;
    }

    return g_player_hud->BlendAnmState(name, active, blend);
}

bool BlendAnmExists(LPCSTR name)
{
    if (!name || !name[0])
    {
        Msg("!hud_anm_exists called with an empty name");
        return false;
    }

    string_path full_path;

    return !!FS.exist(full_path, "$level$", name) || !!FS.exist(full_path, "$game_anims$", name);
}

void SetBlendMoveAnimsOverride(const ::luabind::object& mode)
{
    if (!mode || mode.type() != LUA_TBOOLEAN)
        g_blend_move_anims_override = -1;
    else
        g_blend_move_anims_override = ::luabind::object_cast<bool>(mode) ? 1 : 0;

    if (g_player_hud)
        g_player_hud->updateMovementLayerState();
}

bool GetBlendMoveAnims()
{
    return blend_move_anims_enabled();
}

bool SetBareHands(const ::luabind::object& section)
{
    if (!g_player_hud)
        return false;

    if (!section || section.type() != LUA_TSTRING)
        return g_player_hud->SetBareHands(nullptr);

    return g_player_hud->SetBareHands(::luabind::object_cast<LPCSTR>(section));
}

::luabind::object GetBareHands()
{
    lua_State* L = ai().script_engine().lua();

    if (g_player_hud && g_player_hud->bare_hands_section().size())
        return ::luabind::object(L, g_player_hud->bare_hands_section().c_str());

    ::luabind::object none(L);
    lua_pushnil(L);
    none.set();

    return none;
}

// part 0 is the right hand, 1 the left hand, 2 both, angles in degrees and position in metres
void SetHudOffset(u8 part, float x, float y, float z, float pitch, float yaw, float roll, float blend_ms)
{
    if (!g_player_hud)
        return;

    if (part > 2)
    {
        Msg("!set_hud_offset called with part %d, must be 0, 1 or 2", part);
        return;
    }

    Fvector pos = {x, y, z};
    Fvector rot = {yaw, pitch, roll};

    g_player_hud->SetHudOffset(part, pos, rot, blend_ms / 1000.f);
}

void ClearHudOffset(u8 part, float blend_ms)
{
    if (!g_player_hud)
        return;

    if (part > 2)
    {
        Msg("!clear_hud_offset called with part %d, must be 0, 1 or 2", part);
        return;
    }

    g_player_hud->ClearHudOffset(part, blend_ms / 1000.f);
}

// 0 = disabled, 1 = enabling, 2 = enabled, 3 = disabling
int ActorFreelookState()
{
    CActor* actor = g_actor;
    if (!actor)
        return 0;

    switch (actor->cam_freelook)
    {
    case eflEnabling:
        return 1;
    case eflEnabled:
        return 2;
    case eflDisabling:
        return 3;
    default:
        return 0;
    }
}

// signed radians between the body yaw and the camera yaw
float ActorFreelookYawSplit()
{
    CActor* actor = g_actor;
    if (!actor || !actor->cam_FirstEye())
        return 0.f;

    float body_yaw = -angle_normalize_signed(actor->old_torso_yaw);
    float cam_yaw = -angle_normalize_signed(actor->cam_FirstEye()->yaw);

    return angle_difference_signed(body_yaw, cam_yaw);
}

// slot 0 is the right hand, 1 the left hand, 2 the scope
CScriptGameObject* HudAttachedItem(u16 slot)
{
    if (!g_player_hud)
        return nullptr;

    if (slot > SCOPE_ATTACH_IDX)
    {
        Msg("!hud_attached_item called with slot %d, must be 0, 1 or 2", slot);
        return nullptr;
    }

    attachable_hud_item* item = g_player_hud->attached_item(slot);
    if (!item || !item->m_parent_hud_item || !item->m_parent_hud_item->has_object())
        return nullptr;

    return item->m_parent_hud_item->object().lua_game_object();
}

void block_all_except_movement(bool b)
{
    g_block_all_except_movement = b;
}

bool only_movement_allowed()
{
    return g_block_all_except_movement;
}

void set_actor_allow_ladder(bool b)
{
    g_actor_allow_ladder = b;
}

void set_nv_lumfactor(float factor)
{
    g_pGamePersistent->nv_shader_data.lum_factor = factor;
}

void remove_hud_model(LPCSTR section)
{
    attachable_hud_item* itm0 = g_player_hud->attached_item(0);
    attachable_hud_item* itm1 = g_player_hud->attached_item(1);

    if (itm0 && itm0->m_parent_hud_item->object().cNameSect().equal(section))
    {
        CHudItem* itm = itm0->m_parent_hud_item;
        g_player_hud->detach_item_idx(0);
        itm0->m_parent_hud_item->DeleteHudItemData();
        g_player_hud->attach_item(itm);
        itm->PlayAnimIdle();
    }

    if (itm1 && itm1->m_parent_hud_item->object().cNameSect().equal(section))
    {
        CHudItem* itm = itm1->m_parent_hud_item;
        g_player_hud->detach_item_idx(1);
        itm1->m_parent_hud_item->DeleteHudItemData();
        g_player_hud->attach_item(itm);
        itm->PlayAnimIdle();
    }
}

const u32 ActorMovingState()
{
    return g_actor->MovingState();
}

void AddBullet(Fvector pos, Fvector dir, float speed, float power, float impulse, u16 sender, ALife::EHitType hit_type, float max_dist, LPCSTR ammo_sect, float air_resistance)
{
    CCartridge* _temp = xr_new<CCartridge>();
    _temp->Load(ammo_sect, 0);
    Level().BulletManager().AddBullet(pos, dir, speed, power, impulse, sender, sender, hit_type, max_dist, *_temp, air_resistance, true);
    delete_data(_temp);
}

// demonized: AddBullet with lua table as argument
void AddBullet(::luabind::object t)
{
    if (t && t.type() == LUA_TTABLE)
    {
        Fvector pos = ::luabind::object_cast<Fvector>(t["pos"]);
        Fvector dir = ::luabind::object_cast<Fvector>(t["dir"]);
        float speed = ::luabind::object_cast<float>(t["speed"]);
        float power = ::luabind::object_cast<float>(t["power"]);
        float impulse = ::luabind::object_cast<float>(t["impulse"]);
        u16 sender = ::luabind::object_cast<u16>(t["sender"]);
        ALife::EHitType hit_type = ::luabind::object_cast<ALife::EHitType>(t["hit_type"]);
        float max_dist = ::luabind::object_cast<float>(t["max_dist"]);
        LPCSTR ammo_sect = ::luabind::object_cast<LPCSTR>(t["ammo_sect"]);
        float air_resistance = ::luabind::object_cast<float>(t["air_resistance"]);

        // momopate: add senderweapon id to the table as to not break most damage mods, defaults to sender
        u16 senderweapon = sender;
        if (::luabind::object_cast<u16>(t["senderweapon"]))
            senderweapon = ::luabind::object_cast<u16>(t["senderweapon"]);

        CCartridge* _temp = xr_new<CCartridge>();
        _temp->Load(ammo_sect, 0);
        Level().BulletManager().AddBullet(pos, dir, speed, power, impulse, sender, senderweapon, hit_type, max_dist, *_temp, air_resistance, true);
        delete_data(_temp);
    }
    else
    {
        Msg("!AddBullet(::luabind::object t): argument is not a table");
        ai().script_engine().print_stack();
    }
}

const Fvector3 world2ui_with_depth(Fvector pos, bool hud = false, bool allow_offscreen = false)
{
    Fmatrix world, res;
    world.identity();
    world.c = pos;

    if (hud)
        res.mul(Device.mFullTransformHud, world);
    else
        res.mul(Device.mFullTransform, world);

    Fvector4 v_res;

    v_res.w = res._44;
    v_res.x = res._41 / v_res.w;
    v_res.y = res._42 / v_res.w;
    v_res.z = res._43 / v_res.w;

    if (!allow_offscreen)
    {
        if (v_res.z < 0 || v_res.w < 0)
            return {-9999, 0};
        if (abs(v_res.x) > 1.f || abs(v_res.y) > 1.f)
            return {-9999, 0};
    }

    float x = (1.f + v_res.x) / 2.f * (Device.dwWidth);
    float y = (1.f - v_res.y) / 2.f * (Device.dwHeight);

    float width_fk = Device.dwWidth / UI_BASE_WIDTH;
    float height_fk = Device.dwHeight / UI_BASE_HEIGHT;

    x /= width_fk;
    y /= height_fk;

    // post projection w, negative behind the camera, its magnitude is the view distance
    return {x, y, v_res.w};
}

const Fvector2 world2ui(Fvector pos, bool hud = false, bool allow_offscreen = false)
{
    Fvector3 res = world2ui_with_depth(pos, hud, allow_offscreen);
    return {res.x, res.y};
}

::luabind::object world2ui_many(::luabind::object points, bool hud, bool allow_offscreen)
{
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());

    if (!points || points.type() != LUA_TTABLE)
    {
        Msg("!world2ui_many: argument is not a table");
        return table;
    }

    for (int i = 1;; ++i)
    {
        std::optional<Fvector> pos = ::luabind::object_cast_nothrow<Fvector>(points[i]);
        if (!pos)
            break;

        table[i] = world2ui_with_depth(*pos, hud, allow_offscreen);
    }

    return table;
}

#include "spawn_overlays.h"

::luabind::object game_level_names()
{
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());
    int index = 0;
    for (const shared_str& name : spawn_overlays::level_names())
        table[++index] = *name;
    return table;
}

// demonized: unproject ui coordinates (ie mouse cursor coordinates) to world coordinates
// returns position and underlying object id if found. If there is no object, obj_id will be 65535
void ui2world(Fvector2 pos, bool allow_offscreen, Fvector& res, u16& obj_id)
{
    res.set(0, 0, 0);
    if (!allow_offscreen && (pos.x < 0 || pos.x > UI_BASE_WIDTH || pos.y < 0 || pos.y > UI_BASE_HEIGHT))
    {
        return;
    }

    // Convert to [-1; 1] NDC space
    pos.x = 2 * pos.x / UI_BASE_WIDTH - 1;
    pos.y = 1 - 2 * pos.y / UI_BASE_HEIGHT;

    Fmatrix mProject = Device.mFullTransform;

    // 4x4 invert of camera matrix
    {
        Fmatrix& m = mProject;

        float mProjectDet = m._11 * (m._22 * m._33 * m._44 + m._23 * m._34 * m._42 + m._24 * m._32 * m._43 - m._24 * m._33 * m._42 - m._23 * m._32 * m._44 - m._22 * m._34 * m._43) - m._21 * (m._12 * m._33 * m._44 + m._13 * m._34 * m._42 + m._14 * m._32 * m._43 - m._14 * m._33 * m._42 - m._13 * m._32 * m._44 - m._12 * m._34 * m._43) + m._31 * (m._12 * m._23 * m._44 + m._13 * m._24 * m._42 + m._14 * m._22 * m._43 - m._14 * m._23 * m._42 - m._13 * m._22 * m._44 - m._12 * m._24 * m._43) - m._41 * (m._12 * m._23 * m._34 + m._13 * m._24 * m._32 + m._14 * m._22 * m._33 - m._14 * m._23 * m._32 - m._13 * m._22 * m._34 - m._12 * m._24 * m._33);

        Fmatrix mProjectAdjugate;
        mProjectAdjugate._11 = m._22 * m._33 * m._44 + m._23 * m._34 * m._42 + m._24 * m._32 * m._43 - m._24 * m._33 * m._42 - m._23 * m._32 * m._44 - m._22 * m._34 * m._43;
        mProjectAdjugate._12 = -m._12 * m._33 * m._44 - m._13 * m._34 * m._42 - m._14 * m._32 * m._43 + m._14 * m._33 * m._42 + m._13 * m._32 * m._44 + m._12 * m._34 * m._43;
        mProjectAdjugate._13 = m._12 * m._23 * m._44 + m._13 * m._24 * m._42 + m._14 * m._22 * m._43 - m._14 * m._23 * m._42 - m._13 * m._22 * m._44 - m._12 * m._24 * m._43;
        mProjectAdjugate._14 = -m._12 * m._23 * m._34 - m._13 * m._24 * m._32 - m._14 * m._22 * m._33 + m._14 * m._23 * m._32 + m._13 * m._22 * m._34 + m._12 * m._24 * m._33;

        mProjectAdjugate._21 = -m._21 * m._33 * m._44 - m._23 * m._34 * m._41 - m._24 * m._31 * m._43 + m._24 * m._33 * m._41 + m._23 * m._31 * m._44 + m._21 * m._34 * m._43;
        mProjectAdjugate._22 = m._11 * m._33 * m._44 + m._13 * m._34 * m._41 + m._14 * m._31 * m._43 - m._14 * m._33 * m._41 - m._13 * m._31 * m._44 - m._11 * m._34 * m._43;
        mProjectAdjugate._23 = -m._11 * m._23 * m._44 - m._13 * m._24 * m._41 - m._14 * m._21 * m._43 + m._14 * m._23 * m._41 + m._13 * m._21 * m._44 + m._11 * m._24 * m._43;
        mProjectAdjugate._24 = m._11 * m._23 * m._34 + m._13 * m._24 * m._31 + m._14 * m._21 * m._33 - m._14 * m._23 * m._31 - m._13 * m._21 * m._34 - m._11 * m._24 * m._33;

        mProjectAdjugate._31 = m._21 * m._32 * m._44 + m._22 * m._34 * m._41 + m._24 * m._31 * m._42 - m._24 * m._32 * m._41 - m._22 * m._31 * m._44 - m._21 * m._34 * m._42;
        mProjectAdjugate._32 = -m._11 * m._32 * m._44 - m._12 * m._34 * m._41 - m._14 * m._31 * m._42 + m._14 * m._32 * m._41 + m._12 * m._31 * m._44 + m._11 * m._34 * m._42;
        mProjectAdjugate._33 = m._11 * m._22 * m._44 + m._12 * m._24 * m._41 + m._14 * m._21 * m._42 - m._14 * m._22 * m._41 - m._12 * m._21 * m._44 - m._11 * m._24 * m._42;
        mProjectAdjugate._34 = -m._11 * m._22 * m._34 - m._12 * m._24 * m._31 - m._14 * m._21 * m._32 + m._14 * m._22 * m._31 + m._12 * m._21 * m._34 + m._11 * m._24 * m._32;

        mProjectAdjugate._41 = -m._21 * m._32 * m._43 - m._22 * m._33 * m._41 - m._23 * m._31 * m._42 + m._23 * m._32 * m._41 + m._22 * m._31 * m._43 + m._21 * m._33 * m._42;
        mProjectAdjugate._42 = m._11 * m._32 * m._43 + m._12 * m._33 * m._41 + m._13 * m._31 * m._42 - m._13 * m._32 * m._41 - m._12 * m._31 * m._43 - m._11 * m._33 * m._42;
        mProjectAdjugate._43 = -m._11 * m._22 * m._43 - m._12 * m._23 * m._41 - m._13 * m._21 * m._42 + m._13 * m._22 * m._41 + m._12 * m._21 * m._43 + m._11 * m._23 * m._42;
        mProjectAdjugate._44 = m._11 * m._22 * m._33 + m._12 * m._23 * m._31 + m._13 * m._21 * m._32 - m._13 * m._22 * m._31 - m._12 * m._21 * m._33 - m._11 * m._23 * m._32;

        mProjectDet = 1.0 / mProjectDet;
        mProjectAdjugate.mul(mProjectDet);
        mProject.set(mProjectAdjugate);
    }

    // get position at arbitrary depth
    res.set(pos.x, pos.y, 1);
    {
        auto& e = mProject.m;
        auto x = res.x;
        auto y = res.y;
        auto z = res.z;
        float w = 1.0 / (e[0][3] * x + e[1][3] * y + e[2][3] * z + e[3][3]);

        res.x = (e[0][0] * x + e[1][0] * y + e[2][0] * z + e[3][0]) * w;
        res.y = (e[0][1] * x + e[1][1] * y + e[2][1] * z + e[3][1]) * w;
        res.z = (e[0][2] * x + e[1][2] * y + e[2][2] * z + e[3][2]) * w;
    }

    // perform ray cast to get actual position
    collide::rq_result R;
    CObject* ignore = Actor();
    Fvector start = Device.vCameraPosition;
    Fvector dir;
    dir.set(res).sub(start).normalize();
    start.mad(dir, R_VIEWPORT_NEAR);
    float range = g_pGamePersistent->Environment().CurrentEnv->far_plane;

    obj_id = 65535;
    if (Level().ObjectSpace.RayPick(start, dir, range, collide::rqtBoth, R, ignore))
    {
        res.mad(start, dir, R.range);

        if (R.O)
        {
            CGameObject* o = smart_cast<CGameObject*>(R.O);
            if (o)
            {
                obj_id = o->ID();
            }
        }
    }
}

void ui2world(Fvector2 pos, Fvector& res, u16& obj_id)
{
    ui2world(pos, false, res, obj_id);
}

void ui2world(Fvector& pos, Fvector& res, u16& obj_id)
{
    ui2world(Fvector2().set(pos.x, pos.y), res, obj_id);
}

void ui2world_offscreen(Fvector2 pos, Fvector& res, u16& obj_id)
{
    ui2world(pos, true, res, obj_id);
}

void ui2world_offscreen(Fvector& pos, Fvector& res, u16& obj_id)
{
    ui2world_offscreen(Fvector2().set(pos.x, pos.y), res, obj_id);
}

Fvector2 get_texture_size(LPCSTR name)
{
    Fvector2 size;
    size.set(0.f, 0.f);

    if (!name || !name[0])
    {
        Msg("!get_texture_size: empty texture name");
        return size;
    }

    UIRender->GetTextureResolution(name, size);
    return size;
}

const float get_env_rads()
{
    if (!CurrentGameUI() || !CurrentGameUI()->UIMainIngameWnd || !CurrentGameUI()->UIMainIngameWnd->get_hud_states())
        return 0.f;

    return CurrentGameUI()->UIMainIngameWnd->get_hud_states()->get_main_sensor_value();
}

//Alundaio: namespace level exports extension
#ifdef NAMESPACE_LEVEL_EXPORTS
//ability to update level netpacket
void g_send(NET_Packet& P, bool bReliable = 0, bool bSequential = 1, bool bHighPriority = 0, bool bSendImmediately = 0)
{
    Level().Send(P, net_flags(bReliable, bSequential, bHighPriority, bSendImmediately));
}

//can spawn entities like bolts, phantoms, ammo, etc. which normally crash when using alife():create()
void spawn_section(LPCSTR sSection, Fvector3 vPosition, u32 LevelVertexID, u16 ParentID, bool bReturnItem = false)
{
    Level().spawn_item(sSection, vPosition, LevelVertexID, ParentID, bReturnItem);
}

enum ETraceTarget
{
    TT_CAMERA = 0,
    TT_WEAPON,
    TT_DEVICE,
    TT_ACTOR,
    TT_MAX
};

static SPickParam* get_pick(ETraceTarget tt)
{
    R_ASSERT(tt >= 0 && tt < TT_MAX);

    const attachable_hud_item* item = NULL;
    switch (tt)
    {
    case TT_CAMERA:
        return &HUD().GetPick();
    case TT_WEAPON:
        item = g_player_hud->attached_item(0);
        break;
    case TT_DEVICE:
        item = g_player_hud->attached_item(1);
        break;
    case TT_ACTOR:
        return &Actor()->GetPick();
    }

    if (!item)
        return (0);

    return &item->m_parent_hud_item->GetPick();
}

static collide::rq_result* get_rq(ETraceTarget tt)
{
    SPickParam* pp = get_pick(tt);
    if (pp)
        return &pp->result;

    return NULL;
}

//ability to get the target game_object at crosshair
CScriptGameObject* g_get_target_obj(ETraceTarget tt)
{
    collide::rq_result* RQ = get_rq(tt);
    if (RQ && RQ->O)
    {
        CGameObject* game_object = static_cast<CGameObject*>(RQ->O);
        if (game_object)
            return game_object->lua_game_object();
    }
    return (0);
}

CScriptGameObject* g_get_target_obj()
{
    return g_get_target_obj(TT_CAMERA);
}

float g_get_target_dist(ETraceTarget tt)
{
    collide::rq_result* RQ = get_rq(tt);
    if (RQ && RQ->range)
        return RQ->range;
    return (0);
}

float g_get_target_dist()
{
    return g_get_target_dist(TT_CAMERA);
}

u32 g_get_target_element(ETraceTarget tt)
{
    collide::rq_result* RQ = get_rq(tt);
    if (RQ && RQ->element)
    {
        return RQ->element;
    }
    return (0);
}

u32 g_get_target_element()
{
    return g_get_target_element(TT_CAMERA);
}

// demonized: get world position under crosshair
Fvector g_get_target_pos(ETraceTarget tt)
{
    SPickParam* pp = get_pick(tt);
    if (pp)
    {
        CActor* pActor = Actor();
        Fmatrix mat = pp->barrel_matrix;
        if (pActor && pActor->HUDview())
            Device.hud_to_world(mat);
        return Fvector().mad(mat.c, mat.k, pp->result.range);
    }
    return Fvector().set(0, 0, 0);
}

Fvector g_get_target_pos()
{
    return g_get_target_pos(TT_CAMERA);
}

// demonized: get result of crosshair ray query
script_rq_result g_get_target_result(ETraceTarget tt)
{
    collide::rq_result* RQ = get_rq(tt);
    auto script_rq = script_rq_result();
    if (RQ && RQ->range)
    {
        script_rq.set(*RQ);
    }
    return script_rq;
}

script_rq_result g_get_target_result()
{
    return g_get_target_result(TT_CAMERA);
}

u8 get_active_cam()
{
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (actor)
        return (u8)actor->active_cam();

    return 255;
}

void set_active_cam(u8 mode)
{
    CActor* actor = smart_cast<CActor*>(Level().CurrentViewEntity());
    if (actor && mode <= ACTOR_DEFS::EActorCameras::eacMaxCam)
        actor->cam_Set((ACTOR_DEFS::EActorCameras)mode);
}

void reload_hud_xml()
{
    // The main thread may be drawing the old windows
    if (!Device.IsMainThread())
    {
        Engine.Event.Defer("Game:ReloadHud");
        return;
    }

    HUD().OnScreenResolutionChanged();
}

bool actor_safemode()
{
    return Actor()->is_safemode();
}

void actor_set_safemode(bool status)
{
    if (Actor()->is_safemode() != status)
    {
        CWeapon* wep = smart_cast<CWeapon*>(Actor()->inventory().ActiveItem());
        if (wep && wep->m_bCanBeLowered)
        {
            wep->Action(kSAFEMODE, CMD_START);
            Actor()->set_safemode(status);
        }
    }
}

void prefetch_texture(LPCSTR name)
{
    Device.m_pRender->ResourcesPrefetchCreateTexture(name);
}

void prefetch_model(LPCSTR name)
{
    ::Render->models_PrefetchOne(name);
}

bool model_prefetched(LPCSTR name)
{
    return ::Render->models_Exists(name, true);
}
#endif
//-Alundaio

// KD: raypick
bool ray_pick(const Fvector& start, const Fvector& dir, float range, collide::rq_target tgt, script_rq_result& script_R,
              CScriptGameObject* ignore_object)
{
    collide::rq_result R;
    CObject* ignore = NULL;
    if (ignore_object)
        ignore = smart_cast<CObject*>(&(ignore_object->object()));
    if (Level().ObjectSpace.RayPick(start, dir, range, tgt, R, ignore))
    {
        script_R.set(R);
        return true;
    }
    else
        return false;
}

CScriptGameObject* get_view_entity_script()
{
    CGameObject* pGameObject = smart_cast<CGameObject*>(Level().CurrentViewEntity());
    if (!pGameObject)
        return (0);

    return pGameObject->lua_game_object();
}

void set_view_entity_script(CScriptGameObject* go)
{
    CObject* o = smart_cast<CObject*>(&go->object());
    if (o)
        Level().SetViewEntity(o);
}

xrTime get_start_time()
{
    return (xrTime(Level().GetStartGameTime()));
}

void iterate_nearest(const Fvector& pos, float radius, const ::luabind::functor<bool>& functor)
{
    xr_vector<CObject*> m_nearest;
    Level().ObjectSpace.GetNearest(m_nearest, pos, radius, NULL);

    if (!m_nearest.size())
        return;

    // demonized: sort nearest by distance first
    std::sort(m_nearest.begin(), m_nearest.end(), [&pos](CObject* o1, CObject* o2)
              {
                  return o1->Position().distance_to_sqr(pos) < o2->Position().distance_to_sqr(pos);
              });

    xr_vector<CObject*>::iterator it = m_nearest.begin();
    xr_vector<CObject*>::iterator it_e = m_nearest.end();
    for (; it != it_e; it++)
    {
        CGameObject* obj = smart_cast<CGameObject*>(*it);
        if (!obj)
            continue;
        if (functor(obj->lua_game_object()))
            break;
    }
}

CScriptGameObject* nearest_object_of_class(const Fvector& pos, float radius, int clsid, float& distance)
{
    distance = 0.f;

    if (!g_pGameLevel)
        return nullptr;

    if (radius <= 0.f)
    {
        Msg("!nearest_object: bad radius %f", radius);
        return nullptr;
    }

    xr_vector<CObject*> nearest;
    Level().ObjectSpace.GetNearest(nearest, pos, radius, NULL);

    CGameObject* best = nullptr;
    float best_dist = flt_max;
    for (CObject* o : nearest)
    {
        CGameObject* obj = smart_cast<CGameObject*>(o);
        if (!obj)
            continue;
        if (clsid >= 0 && obj->clsid() != clsid)
            continue;

        float d = obj->Position().distance_to_sqr(pos);
        if (d < best_dist)
        {
            best_dist = d;
            best = obj;
        }
    }

    if (!best)
        return nullptr;

    distance = _sqrt(best_dist);
    return best->lua_game_object();
}

CScriptGameObject* nearest_object(const Fvector& pos, float radius, float& distance)
{
    return nearest_object_of_class(pos, radius, -1, distance);
}

LPCSTR PickMaterial(const Fvector& start_pos, const Fvector& dir, float trace_dist, CScriptGameObject* ignore_obj)
{
    collide::rq_result result;
    BOOL reach_wall =
        Level().ObjectSpace.RayPick(
            start_pos,
            dir,
            trace_dist,
            collide::rqtStatic,
            result,
            ignore_obj ? &ignore_obj->object() : nullptr) &&
        !result.O;

    if (reach_wall)
    {
        CDB::TRI* pTri = Level().ObjectSpace.GetStaticTris() + result.element;
        SGameMtl* pMaterial = GMLib.GetMaterialByIdx(pTri->material);

        if (pMaterial)
        {
            return *pMaterial->m_Name;
        }
    }

    return "$null";
}

CScriptIniFile* GetVisualUserdata(LPCSTR visual)
{
    string_path low_name, fn;

    VERIFY(xr_strlen(visual) < sizeof(low_name));
    xr_strcpy(low_name, visual);
    strlwr(low_name);

    if (strext(low_name))
        *strext(low_name) = 0;
    xr_strcat(low_name, sizeof(low_name), ".ogf");

    if (!FS.exist(low_name))
    {
        if (!FS.exist(fn, "$level$", low_name))
        {
            if (!FS.exist(fn, "$game_meshes$", low_name))
            {
                Msg("!Can't find model file '%s'.", low_name);
                return nullptr;
            }
        }
    }
    else
    {
        xr_strcpy(fn, low_name);
    }

    IReader* data = FS.r_open(fn);
    if (!data)
        return nullptr;

    IReader* UD = data->open_chunk(17); //OGF_S_USERDATA
    if (!UD)
        return nullptr;

    CScriptIniFile* ini = xr_new<CScriptIniFile>(UD, FS.get_path("$game_config$")->m_Path);
    FS.r_close(data);
    UD->close();

    return ini;
}

DBG_ScriptObject* get_object(LPCSTR s)
{
    shared_str id(s);
    auto it = Level().getScriptRenderQueue()->find(id);
    if (it == Level().getScriptRenderQueue()->end())
        return nullptr;

    return it->second;
}
DBG_ScriptObject* get_object(u32 id)
{
    auto s = std::to_string(id);
    return get_object(s.c_str());
}

void remove_object(LPCSTR s)
{
    shared_str id(s);
    DBG_ScriptObject* dbg_obj = get_object(id.c_str());
    if (!dbg_obj)
        return;

    xr_delete(dbg_obj);
    Level().getScriptRenderQueue()->erase(id);
}
void remove_object(u32 id)
{
    auto s = std::to_string(id);
    remove_object(s.c_str());
}

DBG_ScriptObject* add_object(LPCSTR s, DebugRenderType type)
{
    shared_str id(s);
    remove_object(id.c_str());
    DBG_ScriptObject* dbg_obj = nullptr;

    switch (type)
    {
    case eDBGSphere:
        dbg_obj = xr_new<DBG_ScriptSphere>();
        break;
    case eDBGBox:
        dbg_obj = xr_new<DBG_ScriptBox>();
        break;
    case eDBGLine:
        dbg_obj = xr_new<DBG_ScriptLine>();
        break;
    case eDBGCylinder:
        dbg_obj = xr_new<DBG_ScriptCylinder>();
        break;
    default:
        R_ASSERT2(false, "Wrong debug object type used!");
    }

    R_ASSERT(dbg_obj);
    Level().getScriptRenderQueue()->emplace(mk_pair(id, dbg_obj));

    return dbg_obj;
}
DBG_ScriptObject* add_object(u32 id, DebugRenderType type)
{
    auto s = std::to_string(id);
    return add_object(s.c_str(), type);
}

void dbg_draw_line(Fvector& a, Fvector& b, Fcolor& color, bool hud)
{
    DBG_ScriptLine* dbg_obj = xr_new<DBG_ScriptLine>();
    dbg_obj->m_point_a = a;
    dbg_obj->m_point_b = b;
    dbg_obj->m_color = color;
    dbg_obj->m_hud = hud;

    Level().getImmediateScriptRenderQueue()->push_back(dbg_obj->cast_dbg_obj());
}

void dbg_draw_box(Fmatrix& mat, Fvector& halfsize, Fcolor& color, bool hud)
{
    DBG_ScriptBox* dbg_obj = xr_new<DBG_ScriptBox>();
    dbg_obj->m_mat = mat;
    dbg_obj->m_size = halfsize;
    dbg_obj->m_color = color;
    dbg_obj->m_hud = hud;

    Level().getImmediateScriptRenderQueue()->push_back(dbg_obj->cast_dbg_obj());
}

void dbg_draw_sphere(Fmatrix& mat, Fcolor& color, bool hud)
{
    DBG_ScriptSphere* dbg_obj = xr_new<DBG_ScriptSphere>();
    dbg_obj->m_mat = mat;
    dbg_obj->m_color = color;
    dbg_obj->m_hud = hud;

    Level().getImmediateScriptRenderQueue()->push_back(dbg_obj->cast_dbg_obj());
}

void dbg_draw_cylinder(Fmatrix& mat, float length, float radius, Fcolor& color, bool hud)
{
    DBG_ScriptCylinder* dbg_obj = xr_new<DBG_ScriptCylinder>();
    dbg_obj->m_mat = mat;
    dbg_obj->m_length = length;
    dbg_obj->m_radius = radius;
    dbg_obj->m_color = color;
    dbg_obj->m_hud = hud;

    Level().getImmediateScriptRenderQueue()->push_back(dbg_obj->cast_dbg_obj());
}

u32 get_flags()
{
    return Level().m_debug_render_flags.get();
}

void set_flags(u32 flags)
{
    Level().m_debug_render_flags.assign(flags);
}

// demonized: adjust game news time
void change_game_news_show_time(CUIWindow* CUIWindowPItem, float show_time)
{
    if (!CUIWindowPItem)
        return;

    auto pItem = smart_cast<CUIPdaMsgListItem*>(CUIWindowPItem);
    if (!pItem)
        return;

    pItem->ResetColorAnimation();
    pItem->SetColorAnimation("ui_main_msgs_short", LA_ONLYALPHA | LA_TEXTCOLOR | LA_TEXTURECOLOR, show_time);
}

void update_pda_news_from_uiwindow(CUIWindow* CUIWindowPItem)
{
    if (!CUIWindowPItem)
        return;

    auto pItem = smart_cast<CUIPdaMsgListItem*>(CUIWindowPItem);
    if (!pItem)
        return;

    auto news = pItem->getNews();
    if (!news)
    {
        Msg("![update_pda_news_from_uiwindow] cannot get news from pItem");
        return;
    }

    GAME_NEWS_VECTOR& news_vector = Actor()->game_news_registry->registry().objects();
    GAME_NEWS_IT newsVectorRes = std::find_if(news_vector.begin(), news_vector.end(), [&news](const GAME_NEWS_DATA& d)
                                              {
                                                  return d.receive_time == news->receive_time;
                                              });
    if (newsVectorRes != news_vector.end())
    {
        newsVectorRes->news_caption = pItem->UICaptionText.GetText();
        newsVectorRes->news_text = pItem->UIMsgText.GetText();
        newsVectorRes->texture_name = pItem->UIIcon.m_TextureName.c_str();
        CurrentGameUI()->UpdatePda();
    }
    else
    {
        Msg("![update_pda_news_from_uiwindow] cannot find news by text %s", news->news_text.c_str());
    }
}

float GetActorAlcohol()
{
    if (Actor())
    {
        return Actor()->conditions().GetAlcohol();
    }

    return 0.0f;
}

script_attachment* AddAttachment(LPCSTR name, LPCSTR model_name)
{
    script_attachment* att = xr_new<script_attachment>(name, model_name);
    R_ASSERT(att);
    att->SetParentLevel();
    return att;
}

script_attachment* GetAttachment(LPCSTR name)
{
    return Level().get_attachment(name);
}

void RemoveAttachment(LPCSTR name)
{
    Level().remove_attachment(name);
}

void RemoveAttachment(script_attachment* child)
{
    Level().remove_attachment(child);
}

void IterateAttachments(::luabind::functor<bool> functor)
{
    Level().iterate_attachments(functor);
}

// Antglobes: Export Screenshot Func + variable resolution & encoding
void take_screenshot(LPCSTR path, Fvector2 dimensions, IRender_interface::DxEncoding dx_encoding)
{
    Render->TakeScreenshot(path, dimensions, dx_encoding);
}

bool TopInputReceiver()
{
    return CurrentGameUI() && CurrentGameUI()->TopInputReceiver();
}

#pragma optimize("s", on)

extern void open_originals_link();

// 0 = right hand, 1 = left hand, 2 = both
void set_hand_pose(u8 hand, LPCSTR sect, LPCSTR anm, float accrue = 0.f, float falloff = 0.f)
{
    g_player_hud->set_hand_pose(hand, sect, anm, accrue, falloff);
}

void force_set_hand_pose(u8 hand, LPCSTR sect, LPCSTR anm)
{
    g_player_hud->set_hand_pose(hand, sect, anm, 1, 1, false);
}

// 0 = right hand, 1 = left hand, 2 = both
void clear_hand_pose(u8 hand, float accrue = 0.f, float falloff = 0.f)
{
    g_player_hud->clear_hand_pose(hand, accrue, falloff);
}

::luabind::object list_hand_motions(LPCSTR section)
{
    const player_hud_motion_container* motions = g_player_hud->get_hand_motions(section);
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());
    if (!motions)
        return table;

    for (const player_hud_motion& motion : motions->m_anims)
    {
        ::luabind::object motion_table = ::luabind::newtable(ai().script_engine().lua());
        motion_table["base"] = *motion.m_base_name;
        motion_table["item"] = *motion.m_additional_name;
        motion_table["speed"] = motion.m_anim_speed;

        CMotionDef* md = g_player_hud->m_model->LL_GetMotionDef(motion.m_animations.front().mid);
        motion_table["base_speed"] = md->Dequantize(md->speed);

        table[*motion.m_alias_name] = motion_table;
    }

    return table;
}

::luabind::object list_hand_motions_total()
{
    xr_vector<shared_str> ret = g_player_hud->m_model->ListCycles();
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());
    xr_vector<shared_str>::iterator I = ret.begin();
    xr_vector<shared_str>::iterator E = ret.end();
    int i = 0;
    for (; I != E; I++)
    {
        LPCSTR ret = (*I).c_str();
        table[i] = ret;
        i++;
    }

    return table;
}

::luabind::object get_hand_motion_marks(LPCSTR name)
{
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());

    MotionID mid = g_player_hud->m_model->ID_Cycle_Safe(name);

    if (!mid)
    {
        Msg("[get_hand_motion_marks] animation %s does not exist!", name);
        return table;
    }

    CMotionDef* md = g_player_hud->m_model->LL_GetMotionDef(mid);
    const xr_vector<motion_marks>* anm_marks = &md->marks;

    if (!anm_marks || anm_marks->empty())
        return table;

    xr_vector<motion_marks>::const_iterator it = anm_marks->begin();
    xr_vector<motion_marks>::const_iterator it_e = anm_marks->end();
    for (; it != it_e; ++it)
    {
        const motion_marks& M = (*it);
        if (M.is_empty())
            continue;

        ::luabind::object mark_table = ::luabind::newtable(ai().script_engine().lua());
        const auto intervals = M.get_intervals();

        int i = 1;
        for (const motion_marks::interval& interval : intervals)
        {
            ::luabind::object interval_table = ::luabind::newtable(ai().script_engine().lua());
            interval_table["begin"] = interval.first;
            interval_table["end"] = interval.second;
            mark_table[i] = interval_table;
            ++i;
        }

        table[*M.name] = mark_table;
    }

    return table;
}

void set_hand_motion_marks(LPCSTR name, ::luabind::object table)
{
    if (table.type() != LUA_TTABLE)
        return;

    MotionID mid = g_player_hud->m_model->ID_Cycle_Safe(name);

    if (!mid)
    {
        Msg("[set_hand_motion_marks] animation %s does not exist!", name);
        return;
    }

    CMotionDef* md = g_player_hud->m_model->LL_GetMotionDef(mid);
    xr_vector<motion_marks>* anm_marks = &md->marks;

    if (!anm_marks)
        return;

    anm_marks->clear();

    for (auto i = table.begin(); i != table.end(); ++i)
    {
        ::luabind::object mark_table = *i;
        if (mark_table.type() != LUA_TTABLE)
            continue;

        motion_marks mark;
        mark.name = ::luabind::object_cast<LPCSTR>(i.key());

        for (auto k = mark_table.begin(); k != mark_table.end(); ++k)
        {
            ::luabind::object interval_table = *k;
            if (interval_table.type() != LUA_TTABLE)
                continue;

            mark.intervals.push_back(motion_marks::interval(::luabind::object_cast<float>(interval_table["begin"]), ::luabind::object_cast<float>(interval_table["end"])));
        }

        if (mark.intervals.size())
            anm_marks->push_back(mark);
    }
}

// verdatim: getter and setter for motion flags of hands
u16 get_hand_motion_flags(LPCSTR name)
{

    MotionID mid = g_player_hud->m_model->ID_Cycle_Safe(name);

    if (!mid)
    {
        Msg("[get_hand_motion_flags] animation %s does not exist!", name);
        return 65535;
    }

    CMotionDef* md = g_player_hud->m_model->LL_GetMotionDef(mid);

    u16 fl = md->flags;
    return fl;
}

bool load_motion(LPCSTR sect_name, LPCSTR alias, LPCSTR hand_anim, LPCSTR item_anim)
{
    return g_player_hud->create_hand_motion(sect_name, alias, hand_anim, item_anim);
}

bool set_hand_motion_flags(LPCSTR name, u16 flags, bool Override)
{
    MotionID mid = g_player_hud->m_model->ID_Cycle_Safe(name);

    if (!mid)
    {
        Msg("[get_hand_motion_flags] animation %s does not exist!", name);
        return FALSE;
    }

    CMotionDef* md = g_player_hud->m_model->LL_GetMotionDef(mid);
    if (Override)
        md->flags = flags;
    else
        md->flags |= flags;
    return TRUE;
}

void set_part_cycle_time(u8 part, float time, float set_time)
{
    g_player_hud->set_part_cycle_time(part, time, set_time);
}

// lucy: getters and setters for first person hands IK
// Bone IDs 0-20 use the left-hand skeleton; higher IDs use the right-hand skeleton.
Fmatrix hands_bone_anim_pos(u16 bone_id)
{
    Fmatrix res;
    res.identity();
    if (!g_player_hud)
        return res;

    IKinematicsAnimated* model = bone_id > 20 ? g_player_hud->m_model : g_player_hud->m_model_2;
    if (model)
    {
        IKinematics* skeleton = model->dcast_PKinematics();
        if (skeleton && bone_id < skeleton->LL_BoneCount())
            skeleton->Bone_GetAnimPos(res, bone_id, u8(-1), true);
    }

    return res;
}

// 0 = right hand, 1 = left hand
void set_hand_target_transform(u8 hand, Fmatrix transform)
{
    if (!g_player_hud || hand > 1)
        return;
    const u8 ik_id = hand == 0 ? 7 : 3;

    g_player_hud->m_ik_transforms[ik_id].first = transform;
    g_player_hud->m_ik_transforms[ik_id].second = true;
}

// 0 = right hand, 1 = left hand
void set_hand_target_enabled(u8 hand, bool state)
{
    if (!g_player_hud || hand > 1)
        return;
    const u8 ik_id = hand == 0 ? 7 : 3;

    g_player_hud->m_ik_transforms[ik_id].second = state;
}

// 0 = right hand, 1 = left hand
bool get_hand_target_enabled(u8 hand)
{
    if (!g_player_hud || hand > 1)
        return false;
    const u8 ik_id = hand == 0 ? 7 : 3;

    return g_player_hud->m_ik_transforms[ik_id].second;
}

// 0 = right hand, 1 = left hand, 2 = both
void set_arm_ik_enabled(u8 hand, bool enabled)
{
    if (g_player_hud)
        g_player_hud->set_arm_ik_enabled(hand, enabled);
}

// 0 = right hand, 1 = left hand
bool get_arm_ik_enabled(u8 hand)
{
    return g_player_hud && hand < 2 && g_player_hud->m_arm_ik[1 - hand].enabled;
}

::luabind::object list_lanims()
{
    ::luabind::object table = ::luabind::newtable(ai().script_engine().lua());

    int i = 1;
    for (auto& item : LALib.Items)
    {
        table[i] = *item->cName;
        ++i;
    }

    return table;
}

void CLevel::script_register(lua_State* L)
{
    module(L)
        [class_<CEnvDescriptor>("CEnvDescriptor")
             .def_readonly("fog_density", &CEnvDescriptor::fog_density)
             .def_readonly("far_plane", &CEnvDescriptor::far_plane),

         class_<CEnvironment>("CEnvironment")
             .def("current", current_environment),

         class_<DBG_ScriptObject>("DBG_ScriptObject")
             .enum_("dbg_type")
                 [value("line", (int)DebugRenderType::eDBGLine),
                  value("sphere", (int)DebugRenderType::eDBGSphere),
                  value("box", (int)DebugRenderType::eDBGBox),
                  value("cylinder", (int)DebugRenderType::eDBGCylinder)]
             .def("cast_dbg_sphere", &DBG_ScriptObject::cast_dbg_sphere)
             .def("cast_dbg_box", &DBG_ScriptObject::cast_dbg_box)
             .def("cast_dbg_cylinder", &DBG_ScriptObject::cast_dbg_cyl)
             .def("cast_dbg_line", &DBG_ScriptObject::cast_dbg_line)
             .def_readwrite("color", &DBG_ScriptObject::m_color)
             .def_readwrite("hud", &DBG_ScriptObject::m_hud)
             .def_readwrite("visible", &DBG_ScriptObject::m_visible),

         class_<DBG_ScriptSphere, DBG_ScriptObject>("DBG_ScriptSphere")
             .def_readwrite("matrix", &DBG_ScriptSphere::m_mat),

         class_<DBG_ScriptBox, DBG_ScriptObject>("DBG_ScriptBox")
             .def_readwrite("matrix", &DBG_ScriptBox::m_mat)
             .def_readwrite("size", &DBG_ScriptBox::m_size),

         class_<DBG_ScriptCylinder, DBG_ScriptObject>("DBG_ScriptCylinder")
             .def_readwrite("matrix", &DBG_ScriptCylinder::m_mat)
             .def_readwrite("length", &DBG_ScriptCylinder::m_length)
             .def_readwrite("radius", &DBG_ScriptCylinder::m_radius),

         class_<DBG_ScriptLine, DBG_ScriptObject>("DBG_ScriptLine")
             .def_readwrite("point_a", &DBG_ScriptLine::m_point_a)
             .def_readwrite("point_b", &DBG_ScriptLine::m_point_b)];

    module(L, "debug_render")
        [def("add_object", ((DBG_ScriptObject * (*)(u32, DebugRenderType)) & add_object)),
         def("add_object", ((DBG_ScriptObject * (*)(LPCSTR, DebugRenderType)) & add_object)),
         def("remove_object", ((void (*)(u32))&remove_object)),
         def("remove_object", ((void (*)(LPCSTR))&remove_object)),
         def("get_object", ((DBG_ScriptObject * (*)(u32)) & get_object)),
         def("get_object", ((DBG_ScriptObject * (*)(LPCSTR)) & get_object)),
         def("get_flags", get_flags),
         def("set_flags", set_flags),
         def("draw_line", dbg_draw_line),
         def("draw_box", dbg_draw_box),
         def("draw_sphere", dbg_draw_sphere),
         def("draw_cylinder", dbg_draw_cylinder)];

    module(L)
        [class_<enum_exporter<ETraceTarget>>("ETraceTarget")
             .enum_("trace_targets")
                 [value("Actor", int(ETraceTarget::TT_ACTOR)),
                  value("Camera", int(ETraceTarget::TT_CAMERA)),
                  value("Weapon", int(ETraceTarget::TT_WEAPON)),
                  value("Device", int(ETraceTarget::TT_DEVICE))]];
    // Antglobes: DirectX Encodings (Parsed as DX10/11 equivalent if renderer 3+ used)
    module(L)
        [class_<enum_exporter<IRender_interface::DxEncoding>>("DxEncoding")
             .enum_("DxEncoding")
                 [value("A8R8G8B8", int(IRender_interface::eDXE_A8R8G8B8)),
                  value("DXT1", int(IRender_interface::eDXE_DXT1)),
                  value("DXT5", int(IRender_interface::eDXE_DXT5)),
                  value("BC7", int(IRender_interface::eDXE_BC7))]];

    module(L, "level").doc(
        "The level the actor is on: its online objects (object_by_id, nearest_object), game time and weather,\n"
        "AI graph vertices and covers, camera and post-process effectors, map spots, input and HUD indicators,\n"
        "delayed calls (add_call). level.present() tells whether a level is loaded.")
        [
    //Alundaio: Extend level namespace exports
#ifdef NAMESPACE_LEVEL_EXPORTS
            def("send", &g_send), //allow the ability to send netpacket to level

            def("get_target_obj", ((CScriptGameObject * (*)()) & g_get_target_obj)),             //intentionally named to what is in xray extensions
            def("get_target_obj", ((CScriptGameObject * (*)(ETraceTarget)) & g_get_target_obj)), //intentionally named to what is in xray extensions

            def("get_target_dist", ((float (*)())&g_get_target_dist)),
            def("get_target_dist", ((float (*)(ETraceTarget))&g_get_target_dist)),

            def("get_target_element", ((u32 (*)())&g_get_target_element)),             //Can get bone cursor is targetting
            def("get_target_element", ((u32 (*)(ETraceTarget))&g_get_target_element)), //Can get bone cursor is targetting

            // demonized: get world position under crosshair
            def("get_target_pos", ((Fvector (*)())&g_get_target_pos)),
            def("get_target_pos", ((Fvector (*)(ETraceTarget))&g_get_target_pos)),
            // antglobes: Get Sun Position in World Space
            def("get_sun_pos", ((Fvector (*)())&get_sun_pos)),
            // antglobes: Get the float represenation of the sun's color in rgb format
            def("get_sun_color", ((Fcolor (*)())&get_sun_color)),
            // antglobes: Get the sun's brightness
            def("get_sun_intensity", ((float (*)())&get_sun_intensity)),
            // antglobes: Check if the weather is clear
            def("is_sun_visible", ((bool (*)())&is_sun_visible)),
            // Antglobes: Export Screenshot Func + variable resolution & encoding
            def("take_screenshot", ((void (*)(LPCSTR, Fvector2, IRender_interface::DxEncoding))&take_screenshot)),
            // def("add_cam_effector", ((float (*)(LPCSTR, int, bool, LPCSTR))&add_cam_effector)),

            // demonized: get result of crosshair ray query
            def("get_target_result", ((script_rq_result (*)())&g_get_target_result)),
            def("get_target_result", ((script_rq_result (*)(ETraceTarget))&g_get_target_result)),

            def("spawn_item", &spawn_section),
            def("get_active_cam", &get_active_cam),
            def("set_active_cam", &set_active_cam),
            def("get_start_time", &get_start_time),
            def("get_view_entity", &get_view_entity_script),
            def("set_view_entity", &set_view_entity_script),
#endif
            //Alundaio: END
            // obsolete\deprecated
            // demonized: add u16 override for better performance
            def("object_by_id", ((CScriptGameObject * (*)(u16)) & get_object_by_id)).args("id")
                .doc("The online object with this id, or nil when there is none on the level (offline or no such id)."),
            def("object_by_id", ((CScriptGameObject * (*)()) & get_object_by_id)),
            def("object_by_id", ((CScriptGameObject * (*)(const ::luabind::object&)) & get_object_by_id)),
#ifdef DEBUG
            def("debug_object", get_object_by_name),
            def("debug_actor", tpfGetActor),
            def("check_object", check_object),
#endif

            def("get_weather", get_weather),
            def("set_weather", set_weather),
            def("set_weather_fx", set_weather_fx),
            def("start_weather_fx_from_time", start_weather_fx_from_time),
            def("is_wfx_playing", is_wfx_playing),
            def("get_wfx_time", get_wfx_time),
            def("stop_weather_fx", stop_weather_fx),

            def("get_weather_weight", get_weather_weight),
            def("set_weather_weight", set_weather_weight),
            def("set_weather_smooth", set_weather_smooth),

            def("environment", environment),

            def("set_time_factor", set_time_factor),
            def("get_time_factor", get_time_factor),

            def("set_game_difficulty", set_game_difficulty),
            def("get_game_difficulty", get_game_difficulty),

            def("get_time_days", get_time_days),
            def("get_time_hours", get_time_hours),
            def("get_time_minutes", get_time_minutes),
            def("change_game_time", change_game_time),

            def("get_nearby_covers", get_nearby_covers),
            def("vertex_link", vertex_link),
            def("high_cover_in_direction", high_cover_in_direction),
            def("low_cover_in_direction", low_cover_in_direction),
            def("vertex_in_direction", vertex_in_direction),
            def("rain_factor", rain_factor),
            def("rain_wetness", rain_wetness),
            def("set_rain_wetness", set_rain_wetness),
            def("rain_hemi", rain_hemi),
            def("patrol_path_exists", patrol_path_exists),
            def("vertex_position", vertex_position),
            def("name", get_name),
            def("prefetch_sound", prefetch_sound),

            def("client_spawn_manager", get_client_spawn_manager),

            def("map_add_object_spot_ser", map_add_object_spot_ser),
            def("map_add_object_spot", map_add_object_spot),
            def("map_remove_object_spot", map_remove_object_spot),
            def("map_has_object_spot", map_has_object_spot),
            def("map_change_spot_hint", map_change_spot_hint),
            def("map_manager", get_map_manager),

            // demonized: remove all map object spots by id
            def("map_remove_all_object_spots", map_remove_all_object_spots),
            def("map_get_object_spot_static", map_get_spot_static),
            def("map_get_object_minimap_spot_static", map_get_minimap_spot_static),
            def("map_get_object_spots_by_id", map_get_object_spots_by_id),
            def("map_get_all_object_spots", map_get_all_object_spots),
            def("map_get_spot_declaration", map_get_spot_declaration),

            def("map_pan_to", &map_pan_to),
            def("map_pan_to_level", &map_pan_to_level),

            def("add_dialog_to_render", add_dialog_to_render),
            def("remove_dialog_to_render", remove_dialog_to_render),
            def("hide_indicators", hide_indicators),
            def("hide_indicators_safe", hide_indicators_safe),

            def("show_indicators", show_indicators),
            def("show_weapon", show_weapon),
            def("add_call", ((void (*)(const ::luabind::functor<bool>&, const ::luabind::functor<void>&))&add_call)),
            def("add_call", ((void (*)(const ::luabind::object&, const ::luabind::functor<bool>&, const ::luabind::functor<void>&))&add_call)),
            def("add_call", ((void (*)(const ::luabind::object&, LPCSTR, LPCSTR))&add_call)),
            def("remove_call", ((void (*)(const ::luabind::functor<bool>&, const ::luabind::functor<void>&))&remove_call)),
            def("remove_call", ((void (*)(const ::luabind::object&, const ::luabind::functor<bool>&, const ::luabind::functor<void>&))&remove_call)),
            def("remove_call", ((void (*)(const ::luabind::object&, LPCSTR, LPCSTR))&remove_call)),
            def("remove_calls_for_object", remove_calls_for_object),
            def("present", is_level_present),
            def("disable_input", disable_input),
            def("enable_input", enable_input),
            def("is_input_captured", is_input_captured),
            def("spawn_phantom", spawn_phantom),

            def("scheduler_flush", scheduler_flush),

            def("get_bounding_volume", get_bounding_volume),

            def("iterate_sounds", &iterate_sounds1),
            def("iterate_sounds", &iterate_sounds2),
            def("physics_world", &physics_world_scripted),
            def("get_snd_volume", &get_snd_volume),
            def("get_rain_volume", &get_rain_volume),
            def("set_snd_volume", &set_snd_volume),
            def("get_music_volume", &get_music_volume),
            def("set_music_volume", &set_music_volume),
            def("get_output_loudness", &get_output_loudness, pure_out_value<1>() + pure_out_value<2>() + pure_out_value<3>()),

            // demonized: Set custom camera position and direction with movement smoothing (for cutscenes, etc)
            def("set_cam_custom_position_direction", ((void (*)(Fvector&, Fvector&, unsigned int, bool, bool))&set_cam_position_direction)),
            def("remove_hud_motion_cam_effectors", &remove_hud_motion_cam_effectors),
            def("set_cam_custom_position_direction", ((void (*)(Fvector&, Fvector&, unsigned int, bool))&set_cam_position_direction)),
            def("set_cam_custom_position_direction", ((void (*)(Fvector&, Fvector&, unsigned int))&set_cam_position_direction)),
            def("set_cam_custom_position_direction", ((void (*)(Fvector&, Fvector&))&set_cam_position_direction)),
            def("remove_cam_custom_position_direction", &remove_cam_position_direction),

            def("add_cam_effector", ((float (*)(LPCSTR, int, bool, LPCSTR))&add_cam_effector)),
            def("add_cam_effector", ((float (*)(LPCSTR, int, bool, LPCSTR, float))&add_cam_effector)),
            def("add_cam_effector", ((float (*)(LPCSTR, int, bool, LPCSTR, float, bool))&add_cam_effector)),
            def("add_cam_effector", ((float (*)(LPCSTR, int, bool, LPCSTR, float, bool, float))&add_cam_effector)),
            // ver; allow changing the speed of cam effectors
            def("add_cam_effector", ((float (*)(LPCSTR, int, bool, LPCSTR, float, bool, float, float))&add_cam_effector)),
            def("remove_cam_effector", &remove_cam_effector),
            def("set_cam_effector_factor", &set_cam_effector_factor),
            def("get_cam_effector_factor", &get_cam_effector_factor),
            def("get_cam_effector_length", &get_cam_effector_length),
            def("check_cam_effector", &check_cam_effector),

            def("add_pp_effector", &add_pp_effector),
            def("remove_pp_effector", &remove_pp_effector),
            def("set_pp_effector_factor", &set_pp_effector_factor),
            def("set_pp_effector_factor", &set_pp_effector_factor2),
            def("get_pp_effector_factor", &get_pp_effector_factor),
            def("get_pp_effector_length", &get_pp_effector_length),
            def("check_pp_effector", &check_pp_effector),
            def("is_demo_record", &is_demo_record),

            def("add_complex_effector", &add_complex_effector),
            def("remove_complex_effector", &remove_complex_effector),

            def("vertex_id", &vertex_id),
            def("get_nearby_vertices", &get_nearby_vertices),

            def("game_id", &GameID),
            def("ray_pick", &ray_pick),

            def("press_action", &LevelPressAction),
            def("release_action", &LevelReleaseAction),
            def("hold_action", &LevelHoldAction),

            def("actor_moving_state", &ActorMovingState),
            def("actor_freelook_state", &ActorFreelookState),
            def("actor_freelook_yaw_split", &ActorFreelookYawSplit),
            def("get_env_rads", &get_env_rads),
            def("get_texture_size", &get_texture_size),
            def("iterate_nearest", &iterate_nearest),
            def("nearest_object", &nearest_object, pure_out_value<3>()),
            def("nearest_object", &nearest_object_of_class, pure_out_value<4>()),
            def("pick_material", &PickMaterial),
            def("add_bullet", ((void (*)(Fvector, Fvector, float, float, float, u16, ALife::EHitType, float, LPCSTR, float))&AddBullet)),
            def("add_bullet", ((void (*)(::luabind::object))&AddBullet)),

            // Lucy: Script Attachments
            def("add_attachment", &AddAttachment),
            def("get_attachment", &GetAttachment),
            def("remove_attachment", (void (*)(LPCSTR))&RemoveAttachment),
            def("remove_attachment", (void (*)(script_attachment*))&RemoveAttachment),
            def("iterate_attachments", &IterateAttachments),

            def("patrol_path_add", &patrol_path_add),
            def("patrol_path_remove", &patrol_path_remove)],

        module(L, "actor_stats")
            [def("add_points", &add_actor_points),
             def("add_points_str", &add_actor_points_str),
             def("get_points", &get_actor_points)];
    module(L)
        [class_<CRayPick>("ray_pick")
             .def(constructor<>())
             .def(constructor<Fvector&, Fvector&, float, collide::rq_target, CScriptGameObject*>())
             .def("set_position", &CRayPick::set_position)
             .def("set_direction", &CRayPick::set_direction)
             .def("set_range", &CRayPick::set_range)
             .def("set_flags", &CRayPick::set_flags)
             .def("set_ignore_object", &CRayPick::set_ignore_object)
             .def("query", &CRayPick::query)
             .def("get_result", &CRayPick::get_result)
             .def("get_object", &CRayPick::get_object)
             .def("get_distance", &CRayPick::get_distance)
             .def("get_element", &CRayPick::get_element)
             .def("get_multiply_add", &CRayPick::get_multiply_add)
             .def("get_normal", &CRayPick::get_normal),
         class_<script_rq_result>("rq_result")
             .def_readonly("object", &script_rq_result::O)
             .def_readonly("range", &script_rq_result::range)
             .def_readonly("element", &script_rq_result::element)
             .def_readonly("material_name", &script_rq_result::pMaterialName)
             .def_readonly("material_flags", &script_rq_result::pMaterialFlags)
             .def_readonly("material_phfriction", &script_rq_result::fPHFriction)
             .def_readonly("material_phdamping", &script_rq_result::fPHDamping)
             .def_readonly("material_phspring", &script_rq_result::fPHSpring)
             .def_readonly("material_phbounce_start_velocity", &script_rq_result::fPHBounceStartVelocity)
             .def_readonly("material_phbouncing", &script_rq_result::fPHBouncing)
             .def_readonly("material_flotation_factor", &script_rq_result::fFlotationFactor)
             .def_readonly("material_shoot_factor", &script_rq_result::fShootFactor)
             .def_readonly("material_shoot_factor_mp", &script_rq_result::fShootFactorMP)
             .def_readonly("material_bounce_damage_factor", &script_rq_result::fBounceDamageFactor)
             .def_readonly("material_injurious_speed", &script_rq_result::fInjuriousSpeed)
             .def_readonly("material_vis_transparency_factor", &script_rq_result::fVisTransparencyFactor)
             .def_readonly("material_snd_occlusion_factor", &script_rq_result::fSndOcclusionFactor)
             .def_readonly("material_density_factor", &script_rq_result::fDensityFactor)
             .def(constructor<>()),
         class_<enum_exporter<collide::rq_target>>("rq_target")
             .enum_("targets")
                 [value("rqtNone", int(collide::rqtNone)),
                  value("rqtObject", int(collide::rqtObject)),
                  value("rqtStatic", int(collide::rqtStatic)),
                  value("rqtShape", int(collide::rqtShape)),
                  value("rqtObstacle", int(collide::rqtObstacle)),
                  value("rqtBoth", int(collide::rqtBoth)),
                  value("rqtDyn", int(collide::rqtDyn))]];

    module(L)
        [def("command_line", &command_line),
         def("IsGameTypeSingle", &IsGameTypeSingle),
         def("IsDynamicMusic", &IsDynamicMusic),
         def("render_get_dx_level", &render_get_dx_level),
         def("IsImportantSave", &IsImportantSave)];

    module(L, "weather")
        [def("get_value_numric", get_weather_value_numric),
         def("get_value_vector", get_weather_value_vector),
         def("get_value_string", get_weather_value_string),
         def("pause", pause_weather),
         def("is_paused", is_weather_paused),
         def("set_value_numric", set_weather_value_numric),
         def("set_value_vector", set_weather_value_vector),
         def("set_value_string", set_weather_value_string),
         def("reload", reload_weather),
         def("boost_value", boost_weather_value),
         def("boost_reset", boost_weather_reset),
         def("sun_time", sun_time),
         def("thunderbolt", weather_thunderbolt)];

    module(L, "hud_adjust")
        [def("enabled", hud_adj_state),
         def("set_vector", hud_adj_offs),
         def("set_value", hud_adj_value),
         def("remove_hud_model", remove_hud_model),
         def("hands_bone_anim_pos", hands_bone_anim_pos),
         def("set_hand_target_transform", set_hand_target_transform),
         def("set_hand_target_enabled", set_hand_target_enabled),
         def("get_hand_target_enabled", get_hand_target_enabled),
         def("set_arm_ik_enabled", set_arm_ik_enabled),
         def("get_arm_ik_enabled", get_arm_ik_enabled),
         def("set_hud_offset", (void (*)(int, int, float, float, float))(set_hud_offset)),
         def("set_hud_offset", (void (*)(int, int, const Fvector&))(set_hud_offset)),
         def("get_hud_transform", get_hud_transform)];

    module(L, "relation_registry")
        [def("community_goodwill", &g_community_goodwill),
         def("set_community_goodwill", &g_set_community_goodwill),
         def("change_community_goodwill", &g_change_community_goodwill),

         def("community_relation", &g_get_community_relation),
         def("set_community_relation", &g_set_community_relation),
         def("get_general_goodwill_between", &g_get_general_goodwill_between)];
    module(L, "game").doc(
        "Game-wide functions: game time (get_game_time, time; the CTime class), string table texts (translate_string),\n"
        "tutorials, HUD animations and motions, hand poses, world/UI coordinate conversion, resource prefetching.")
        [class_<xrTime>("CTime")
             .enum_("date_format")
                 [value("DateToDay", int(InventoryUtilities::edpDateToDay)),
                  value("DateToMonth", int(InventoryUtilities::edpDateToMonth)),
                  value("DateToYear", int(InventoryUtilities::edpDateToYear))]
             .enum_("time_format")
                 [value("TimeToHours", int(InventoryUtilities::etpTimeToHours)),
                  value("TimeToMinutes", int(InventoryUtilities::etpTimeToMinutes)),
                  value("TimeToSeconds", int(InventoryUtilities::etpTimeToSeconds)),
                  value("TimeToMilisecs", int(InventoryUtilities::etpTimeToMilisecs))]
             .def(constructor<>())
             .def(constructor<const xrTime&>())
             .def(const_self < xrTime())
             .def(const_self <= xrTime())
             .def(const_self > xrTime())
             .def(const_self >= xrTime())
             .def(const_self == xrTime())
             .def(self + xrTime())
             .def(self - xrTime())

             .def("diffSec", &xrTime::diffSec_script)
             .def("add", &xrTime::add_script)
             .def("sub", &xrTime::sub_script)

             .def("setHMS", &xrTime::setHMS)
             .def("setHMSms", &xrTime::setHMSms)
             .def("set", &xrTime::set)
             .def("get", &xrTime::get,
                  out_value<2>() + out_value<3>() + out_value<4>() + out_value<5>() + out_value<6>() + out_value<7>() +
                      out_value<8>())
             .def("dateToString", &xrTime::dateToString)
             .def("timeToString", &xrTime::timeToString),
         // declarations
         def("time", get_time),
         def("get_game_time", get_time_struct),
         //		def("get_surge_time",	Game::get_surge_time),
         //		def("get_object_by_name",Game::get_object_by_name),

         def("open_originals_link", &open_originals_link),
         def("start_tutorial", &start_tutorial),
         def("stop_tutorial", &stop_tutorial),
         def("has_active_tutorial", &has_active_tutotial),
         def("active_tutorial_name", &tutorial_name),
         def("translate_string", &translate_string).args("string_id")
             .doc("The string table's text for an id in the current language. Without an entry there, the English text\n"
                  "when use_english_text_for_missing_translations was on (default) as the table was loaded (English\n"
                  "files are loaded first, then the current language's over them); the id itself when no entry exists."),
         def("reload_language", &reload_language),
         def("get_resolutions", &vid_modes_string),
         def("set_hand_pose", set_hand_pose),
         def("force_set_hand_pose", force_set_hand_pose),
         def("clear_hand_pose", clear_hand_pose),
         def("list_hand_motions", list_hand_motions),
         def("list_hand_motions_total", list_hand_motions_total),
         def("get_hand_motion_marks", get_hand_motion_marks),
         def("set_hand_motion_marks", set_hand_motion_marks),
         def("get_hand_motion_flags", get_hand_motion_flags),
         def("set_hand_motion_flags", set_hand_motion_flags),
         def("load_motion", load_motion),
         def("set_part_cycle_time", set_part_cycle_time),
         def("play_hud_motion", PlayHudMotion),
         def("set_hud_motion_freelook", SetHudMotionFreelook),
         def("set_hud_sway", SetHudSway),
         def("set_hud_sway_section", SetHudSwaySection),
         def("clear_hud_sway", ClearHudSway),
         def("stop_hud_motion", StopHudMotion),
         def("set_hud_motion_lock", SetHudMotionLock),
         def("get_motion_length", MotionLength),
         def("hud_motion_allowed", AllowHudMotion),
         def("motion_exists", MotionExists),
         def("hud_motion_exists", HudMotionExists),
         def("hud_motion_blocked_reason", HudMotionBlockedReason),
         def("hud_motion_part", HudMotionPart),
         def("hud_needs_blend", HudNeedsBlend),
         def("play_hud_anm", PlayBlendAnm),
         def("stop_hud_anm", StopBlendAnm),
         def("stop_hud_anm_fade", StopBlendAnmFade),
         def("stop_all_hud_anms", StopAllBlendAnms),
         def("set_hud_anm_time", SetBlendAnmTime),
         def("hud_anm_state", BlendAnmState, pure_out_value<2>() + pure_out_value<3>()),
         def("hud_anm_exists", BlendAnmExists),
         def("hud_attached_item", HudAttachedItem),
         def("set_blend_move_anims_override", SetBlendMoveAnimsOverride),
         def("get_blend_move_anims", GetBlendMoveAnims),
         def("set_bare_hands", SetBareHands),
         def("get_bare_hands", GetBareHands),
         def("set_hud_offset", SetHudOffset),
         def("clear_hud_offset", ClearHudOffset),
         def("only_allow_movekeys", block_all_except_movement),
         def("only_movekeys_allowed", only_movement_allowed),
         def("set_actor_allow_ladder", set_actor_allow_ladder),
         def("set_nv_lumfactor", set_nv_lumfactor),
         def("reload_ui_xml", reload_hud_xml),
         def("actor_weapon_lowered", actor_safemode),
         def("actor_lower_weapon", actor_set_safemode),
         def("prefetch_texture", prefetch_texture),
         def("prefetch_model", prefetch_model),
         def("model_prefetched", model_prefetched),
         def("get_visual_userdata", GetVisualUserdata),
         def("list_lanims", list_lanims),
         def("world2ui", world2ui),
         def("world2ui_with_depth", world2ui_with_depth),
         def("world2ui_many", world2ui_many),
         def("level_names", game_level_names),
         def("ui2world", (void (*)(Fvector2, Fvector&, u16&))&ui2world, pure_out_value<2>() + pure_out_value<3>()),
         def("ui2world", (void (*)(Fvector&, Fvector&, u16&))&ui2world, pure_out_value<2>() + pure_out_value<3>()),
         def("ui2world_offscreen", (void (*)(Fvector2, Fvector&, u16&))&ui2world_offscreen, pure_out_value<2>() + pure_out_value<3>()),
         def("ui2world_offscreen", (void (*)(Fvector&, Fvector&, u16&))&ui2world_offscreen, pure_out_value<2>() + pure_out_value<3>()),
         def("top_input_receiver", TopInputReceiver),
         // demonized: adjust game news time
         def("change_game_news_show_time", &change_game_news_show_time),
         def("update_pda_news_from_uiwindow", &update_pda_news_from_uiwindow),

         def("get_actor_alcohol", &GetActorAlcohol)];
}
