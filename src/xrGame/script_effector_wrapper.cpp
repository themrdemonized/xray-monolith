////////////////////////////////////////////////////////////////////////////
//	Module 		: script_effector_wrapper.cpp
//	Created 	: 06.02.2004
//  Modified 	: 06.02.2004
//	Author		: Dmitriy Iassenev
//	Description : XRay Script effector wrapper class
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "script_effector_wrapper.h"
#include "ai_space.h"
#include "script_engine.h"

CScriptEffectorWrapper::~CScriptEffectorWrapper()
{
}

bool CScriptEffectorWrapper::process(SPPInfo* pp)
{
    return (::luabind::call_member<bool>(this, "process", pp));
}

// start() took the ownership from the Lua object and made a strong reference to it, so that it lives as long as the
// effector runs. Undo both: the garbage collector deletes the effector when no script uses it any more.
bool CScriptEffectorWrapper::GiveBack()
{
    ::luabind::detail::lua_reference& reference = ::luabind::detail::wrap_access::ref(*this).m_strong_ref;
    if (!reference.is_valid())
        return false;

    lua_State* L = ai().script_engine().lua();
    reference.get(L);
    ::luabind::detail::object_rep* object = static_cast<::luabind::detail::object_rep*>(lua_touserdata(L, -1));
    object->set_flags(object->flags() | ::luabind::detail::object_rep::owner);
    reference.reset();
    lua_pop(L, 1);
    return true;
}

bool CScriptEffectorWrapper::process_static(CScriptEffector* tpLuaEffector, SPPInfo* pp)
{
    return (!!tpLuaEffector->CScriptEffector::process(pp));
}
