////////////////////////////////////////////////////////////////////////////
//	Module 		: script_effector.cpp
//	Created 	: 06.02.2004
//  Modified 	: 06.02.2004
//	Author		: Dmitriy Iassenev
//	Description : XRay Script effector class
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "script_effector.h"
#include "actor.h"
#include "ActorEffector.h"

CScriptEffector::~CScriptEffector()
{
    Msg("CScriptEffector::~CScriptEffector() called");
}

BOOL CScriptEffector::Process(SPPInfo& pp)
{
    return (!!process(&pp));
}

bool CScriptEffector::process(SPPInfo* pp)
{
    return (!!inherited::Process(*pp));
}

void CScriptEffector::Add()
{
    // it runs already: adding it again would remove it first, and that gives it back to Lua while it still runs
    if (Actor()->Cameras().GetPPEffector(m_tEffectorType) == this)
        return;

    Actor()->Cameras().AddPPEffector(this);
}

void CScriptEffector::Remove()
{
    // a script can keep the effector longer than the level
    if (!g_actor)
        return;

    Actor()->Cameras().RemovePPEffector(m_tEffectorType);
}
