////////////////////////////////////////////////////////////////////////////
//	Module 		: xrServer_Factory.cpp
//	Created 	: 19.09.2002
//  Modified 	: 04.06.2003
//	Author		: Oles Shyshkovtsov, Alexander Maksimchuk, Victor Reutskiy and Dmitriy Iassenev
//	Description : Server objects factory
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "object_factory.h"
#include "ai_space.h"
#include "script_engine.h"

CSE_Abstract* F_entity_Create(LPCSTR section)
{
    // Lucy: callback to replace a section before spawning the object
    xr_string new_sect = section;
    ::luabind::functor<LPCSTR> funct;
    if (ai().script_engine().functor("callbacks_gameobject.alife_spawn_section", funct))
    {
        new_sect = funct(section);
        if (new_sect.empty())
            return nullptr;
    }

	if (!pSettings->section_exist(new_sect.c_str())) return nullptr;
    CSE_Abstract *res = (object_factory().server_object(pSettings->r_clsid(new_sect.c_str(), "class"), new_sect.c_str()));
    res->s_name = new_sect.c_str();
    return res;
}
