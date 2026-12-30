#include "pch_script.h"
#include "UIPropertiesBox.h"
#include "UIListBoxItem.h"

using namespace luabind;

#pragma optimize("s", on)
void CUIPropertiesBox::script_register(lua_State* L)
{
    module(L)
        [class_<CUIPropertiesBox, CUIFrameWindow>("CUIPropertiesBox")
             .def(constructor<>())
             //		.def("AddItem",					&CUIPropertiesBox::AddItem)
             .def("RemoveItem", &CUIPropertiesBox::RemoveItemByTAG)
             .def("RemoveAll", &CUIPropertiesBox::RemoveAll)
             .def("Show", (void (CUIPropertiesBox::*)(int, int))&CUIPropertiesBox::Show)
             .def("ShowAt", (void (CUIPropertiesBox::*)(const Frect&, const Fvector2&))&CUIPropertiesBox::Show)
             .def("Hide", &CUIPropertiesBox::Hide)
             .def("GetSelectedItem", &CUIPropertiesBox::GetClickedItem)
             .def("AutoUpdateSize", &CUIPropertiesBox::AutoUpdateSize)
             .def("AddItem", &CUIPropertiesBox::AddItem_script)
             .def("AddItem", &CUIPropertiesBox::AddItem_script_tag)
             .def("AddHeader", &CUIPropertiesBox::AddHeader_script)
             .def("AddSubmenu", &CUIPropertiesBox::AddSubmenu)
             .def("InitPropertiesBox", &CUIPropertiesBox::InitPropertiesBox)
         //		.def("",					&CUIPropertiesBox::)
    ];
}
