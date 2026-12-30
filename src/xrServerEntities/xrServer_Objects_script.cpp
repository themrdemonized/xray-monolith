////////////////////////////////////////////////////////////////////////////
//	Module 		: xrServer_Objects_script.cpp
//	Created 	: 19.09.2002
//  Modified 	: 23.06.2004
//	Author		: Dmitriy Iassenev
//	Description : Server objects script export
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "xrServer_Objects.h"
#include "xrServer_Objects_ALife_Items.h"
#include "phnetstate.h"
#include "xrServer_script_macroses.h"
#include "script_ini_file.h"

using namespace luabind;

LPCSTR get_section_name(const CSE_Abstract* abstract)
{
    return (abstract->name());
}

LPCSTR get_name(const CSE_Abstract* abstract)
{
    return (abstract->name_replace());
}

CScriptIniFile* get_spawn_ini(CSE_Abstract* abstract)
{
    return ((CScriptIniFile*)&abstract->spawn_ini());
}

// Minus one for objects that carry no condition
float get_item_condition(CSE_Abstract* abstract)
{
    CSE_ALifeInventoryItem* item = abstract->cast_inventory_item();
    return item ? item->m_fCondition : -1.f;
}

// The net packet quantises condition over zero to one, anything else corrupts the stored value
void set_item_condition(CSE_Abstract* abstract, float value)
{
    CSE_ALifeInventoryItem* item = abstract->cast_inventory_item();
    if (!item)
    {
        Msg("!cse_abstract.condition set on [%s], which has no condition", abstract->name_replace());
        return;
    }

    if (value < 0.f || value > 1.f)
    {
        Msg("!cse_abstract.condition set to %f on [%s], must be between 0 and 1", value, abstract->name_replace());
        return;
    }

    item->m_fCondition = value;
}

LPCSTR get_visual_name(CSE_Visual* visual)
{
    LPCSTR name = visual->get_visual();
    return name ? name : "";
}

void set_visual_name(CSE_Visual* visual, LPCSTR name)
{
    if (!name || !name[0])
    {
        Msg("!set_visual_name: empty visual name");
        return;
    }

    visual->set_visual(name);
}

template <typename T>
struct CWrapperBase : public T, public ::luabind::wrap_base
{
    typedef T inherited;
    typedef CWrapperBase<T> self_type;

    IC CWrapperBase(LPCSTR section) : T(section)
    {
    }

    virtual void STATE_Read(NET_Packet& p1)
    {
        call<void>("STATE_Read", &p1);
    }

    static void STATE_Read_static(inherited* ptr, NET_Packet* p1)
    {
        Log("Attempt to call pure virtual method STATE_Read in CSE_Abstract");
        //ptr->self_type::inherited::STATE_Read(*p1);
    }

    virtual void STATE_Write(NET_Packet& p1)
    {
        call<void>("STATE_Write", &p1);
    }

    static void STATE_Write_static(inherited* ptr, NET_Packet* p1)
    {
        Log("Attempt to call pure virtual method STATE_Write in CSE_Abstract");
        //ptr->self_type::inherited::STATE_Write(*p1);
    }

    virtual void UPDATE_Read(NET_Packet& p1)
    {
        call<void>("UPDATE_Read", &p1);
    }

    static void UPDATE_Read_static(inherited* ptr, NET_Packet* p1)
    {
        Log("Attempt to call pure virtual method UPDATE_Read in CSE_Abstract");
        //ptr->self_type::inherited::UPDATE_Read(*p1);
    }

    virtual void UPDATE_Write(NET_Packet& p1)
    {
        call<void>("UPDATE_Write", &p1);
    }

    static void UPDATE_Write_static(inherited* ptr, NET_Packet* p1)
    {
        Log("Attempt to call pure virtual method UPDATE_Write in CSE_Abstract");
        //ptr->self_type::inherited::UPDATE_Write(*p1);
    }
};

#pragma optimize("s", on)
void CPureServerObject::script_register(lua_State* L)
{
    module(L)[class_<IPureLoadableObject<IReader>>("ipure_alife_load_object"),
              class_<IPureSavableObject<IWriter>>("ipure_alife_save_object"),
              class_<IPureSerializeObject<IReader, IWriter>, bases<IPureLoadableObject<IReader>, IPureSavableObject<IWriter>>>("ipure_alife_load_save_object"),
              class_<IPureServerObject, IPureSerializeObject<IReader, IWriter>>("ipure_server_object"),
              class_<CPureServerObject, IPureServerObject>("cpure_server_object")
              //			.def(		constructor<>())
    ];
}

void CSE_Abstract::script_register(lua_State* L)
{
    typedef CWrapperBase<CSE_Abstract> WrapType;
    typedef CSE_Abstract BaseType;
    module(L)[class_<CSE_Abstract, WrapType, CPureServerObject>("cse_abstract")
                  .def_readonly("id", &BaseType::ID)
                  .def_readonly("parent_id", &BaseType::ID_Parent)
                  .def_readonly("script_version", &BaseType::m_script_version)
                  .def_readwrite("position", &BaseType::o_Position)
                  .def_readwrite("angle", &BaseType::o_Angle)
                  .def("section_name", &get_section_name)
                  .def("name", &get_name)
                  .def("clsid", &BaseType::script_clsid)
                  .def("spawn_ini", &get_spawn_ini)
                  .property("condition", &get_item_condition, &set_item_condition)
                  .def("STATE_Read", &BaseType::STATE_Read, &WrapType::STATE_Read_static)
                  .def("STATE_Write", &BaseType::STATE_Write, &WrapType::STATE_Write_static)
                  .def("UPDATE_Read", &BaseType::UPDATE_Read, &WrapType::UPDATE_Read_static)
                  .def("UPDATE_Write", &BaseType::UPDATE_Write, &WrapType::UPDATE_Write_static)
              //			.def(		constructor<LPCSTR>())
    ];
}

void CSE_Shape::script_register(lua_State* L)
{
    module(L)[class_<CSE_Shape>("cse_shape")
              //			.def(		constructor<>())
    ];
}

void CSE_Visual::script_register(lua_State* L)
{
    module(L)[class_<CSE_Visual>("cse_visual")
                  //			.def(		constructor<>())
                  //			.def(		constructor<LPCSTR>())
                  .def("visual_name", &get_visual_name)
                  .def("set_visual_name", &set_visual_name)];
}

void CSE_Motion::script_register(lua_State* L)
{
    module(L)[class_<CSE_Motion>("cse_motion")
              //			.def(		constructor<>())
              //			.def(		constructor<LPCSTR>())
    ];
}

void CSE_Spectator::script_register(lua_State* L)
{
    module(L)[luabind_class_abstract1(
        CSE_Spectator,
        "cse_spectator",
        CSE_Abstract)];
}

void CSE_Temporary::script_register(lua_State* L)
{
    module(L)[luabind_class_abstract1(
        CSE_Temporary,
        "cse_temporary",
        CSE_Abstract)];
}
