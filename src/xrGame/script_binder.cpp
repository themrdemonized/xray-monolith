////////////////////////////////////////////////////////////////////////////
//	Module 		: script_binder.cpp
//	Created 	: 26.03.2004
//  Modified 	: 26.03.2004
//	Author		: Dmitriy Iassenev
//	Description : Script objects binder
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "ai_space.h"
#include "script_engine.h"
#include "script_binder.h"
#include "xrServer_Objects_ALife.h"
#include "script_binder_object.h"
#include "script_game_object.h"
#include "gameobject.h"
#include "level.h"

// comment next string when commiting
//#define DBG_DISABLE_SCRIPTS

CScriptBinder::CScriptBinder()
{
    init();
}

CScriptBinder::~CScriptBinder()
{
    VERIFY(!m_object);
}

// A crash inside a script call ends up in one of the catch blocks below. Without this line the object just stops running its scripts.
static void log_fault(CScriptBinder* binder, LPCSTR method)
{
    CGameObject* object = smart_cast<CGameObject*>(binder);
    Msg("! [CScriptBinder] fault in %s of [%s], its script object is removed", method, object ? *object->cName() : "unknown");
}

void CScriptBinder::init()
{
    m_object = 0;
}

void CScriptBinder::clear()
{
    try
    {
        xr_delete(m_object);
    }
    catch (...)
    {
        m_object = 0;
    }
    init();
}

void CScriptBinder::reinit()
{
#ifdef DEBUG_MEMORY_MANAGER
    size_t start = 0;
    if (g_bMEMO)
        start = Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER
    if (m_object)
    {
        try
        {
            m_object->reinit();
        }
        catch (...)
        {
            log_fault(this, "reinit");
            clear();
        }
    }
#ifdef DEBUG_MEMORY_MANAGER
    if (g_bMEMO)
    {
        //		lua_gc				(ai().script_engine().lua(),LUA_GCCOLLECT,0);
        //		lua_gc				(ai().script_engine().lua(),LUA_GCCOLLECT,0);
        Msg("CScriptBinder::reinit() : %lld", Memory.mem_usage() - start);
    }
#endif // DEBUG_MEMORY_MANAGER
}

void CScriptBinder::Load(LPCSTR section)
{
}

void CScriptBinder::reload(LPCSTR section)
{
    PROF_EVENT("CScriptBinder::reload", PROF_CAT(Script));
#ifdef DEBUG_MEMORY_MANAGER
    size_t start = 0;
    if (g_bMEMO)
        start = Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER
#ifndef DBG_DISABLE_SCRIPTS
    VERIFY(!m_object);
    if (!pSettings->line_exist(section, "script_binding"))
        return;

    ::luabind::functor<void> lua_function;
    if (!ai().script_engine().functor(pSettings->r_string(section, "script_binding"), lua_function))
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "function %s is not loaded!",
                                        pSettings->r_string(section, "script_binding"));
        return;
    }

    CGameObject* game_object = smart_cast<CGameObject*>(this);

    try
    {
        lua_function(game_object ? game_object->lua_game_object() : 0);
    }
    catch (...)
    {
        log_fault(this, "reload");
        clear();
        return;
    }

    if (m_object)
    {
        try
        {
            m_object->reload(section);
        }
        catch (...)
        {
            log_fault(this, "reload");
            clear();
        }
    }
#endif
#ifdef DEBUG_MEMORY_MANAGER
    if (g_bMEMO)
    {
        //		lua_gc				(ai().script_engine().lua(),LUA_GCCOLLECT,0);
        //		lua_gc				(ai().script_engine().lua(),LUA_GCCOLLECT,0);
        Msg("CScriptBinder::reload() : %lld", Memory.mem_usage() - start);
    }
#endif // DEBUG_MEMORY_MANAGER
}

BOOL CScriptBinder::net_Spawn(CSE_Abstract* DC)
{
    PROF_EVENT("CScriptBinder::net_Spawn", PROF_CAT(Script));
#ifdef DEBUG_MEMORY_MANAGER
    size_t start = 0;
    if (g_bMEMO)
        start = Memory.mem_usage();
#endif // DEBUG_MEMORY_MANAGER
    CSE_Abstract* abstract = (CSE_Abstract*)DC;
    CSE_ALifeObject* object = smart_cast<CSE_ALifeObject*>(abstract);
    if (object && m_object)
    {
        try
        {
            return ((BOOL)m_object->net_Spawn(object));
        }
        catch (...)
        {
            log_fault(this, "net_Spawn");
            clear();
        }
    }

#ifdef DEBUG_MEMORY_MANAGER
    if (g_bMEMO)
    {
        //		lua_gc				(ai().script_engine().lua(),LUA_GCCOLLECT,0);
        //		lua_gc				(ai().script_engine().lua(),LUA_GCCOLLECT,0);
        Msg("CScriptBinder::net_Spawn() : %lld", Memory.mem_usage() - start);
    }
#endif // DEBUG_MEMORY_MANAGER

    return (TRUE);
}

void CScriptBinder::net_Destroy()
{
    PROF_EVENT("CScriptBinder::net_Destroy", PROF_CAT(Script));
    if (m_object)
    {
#ifdef _DEBUG
        Msg("* Core object %s is UNbinded from the script object", smart_cast<CGameObject*>(this) ? *smart_cast<CGameObject*>(this)->cName() : "");
#endif // _DEBUG
        try
        {
            m_object->net_Destroy();
        }
        catch (...)
        {
            log_fault(this, "net_Destroy");
            clear();
        }
    }
    xr_delete(m_object);
}

void CScriptBinder::set_object(CScriptBinderObject* object)
{
    if (IsGameTypeSingle())
    {
        VERIFY2(!m_object, "Cannot bind to the object twice!");
#ifdef _DEBUG
        Msg("* Core object %s is binded with the script object", smart_cast<CGameObject*>(this) ? *smart_cast<CGameObject*>(this)->cName() : "");
#endif // _DEBUG
        m_object = object;
    }
    else
    {
        xr_delete(object);
    }
}

#if XRCORE_PROFILER == PROFILER_OPTICK
// Binder updates since the level last tagged the count
xr_atomic_u32 g_prof_binder_updates = 0;
#endif

void CScriptBinder::shedule_Update(u32 time_delta)
{
    PROF_EVENT("CScriptBinder::shedule_Update", PROF_CAT(Script));
#if XRCORE_PROFILER == PROFILER_OPTICK
    ++g_prof_binder_updates;
#endif
    if (m_object)
    {
        try
        {
            m_object->shedule_Update(time_delta);
        }
        catch (...)
        {
            log_fault(this, "shedule_Update");
            clear();
        }
    }
}

void CScriptBinder::save(NET_Packet& output_packet)
{
    PROF_EVENT("CScriptBinder::save", PROF_CAT(Script));
    if (m_object)
    {
        try
        {
            m_object->save(&output_packet);
        }
        catch (...)
        {
            log_fault(this, "save");
            clear();
        }
    }
}

void CScriptBinder::load(IReader& input_packet)
{
    PROF_EVENT("CScriptBinder::load", PROF_CAT(Script));
    if (m_object)
    {
        try
        {
            m_object->load(&input_packet);
        }
        catch (...)
        {
            log_fault(this, "load");
            clear();
        }
    }
}

BOOL CScriptBinder::net_SaveRelevant()
{
    if (m_object)
    {
        try
        {
            return (m_object->net_SaveRelevant());
        }
        catch (...)
        {
            log_fault(this, "net_SaveRelevant");
            clear();
        }
    }
    return (FALSE);
}

void CScriptBinder::net_Relcase(CObject* object)
{
    PROF_EVENT("CScriptBinder::net_Relcase", PROF_CAT(Script));
    CGameObject* game_object = smart_cast<CGameObject*>(object);
    if (m_object && game_object)
    {
        try
        {
            m_object->net_Relcase(game_object->lua_game_object());
        }
        catch (...)
        {
            log_fault(this, "net_Relcase");
            clear();
        }
    }
}
