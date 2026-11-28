////////////////////////////////////////////////////////////////////////////
//	Module 		: xrServer_Objects_ALife_Items_script.cpp
//	Created 	: 19.09.2002
//  Modified 	: 04.06.2003
//	Author		: Dmitriy Iassenev
//	Description : Server items for ALife simulator, script export
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_script_macroses.h"
#include "../xrGame/instance_record_script.h"

void add_upgrade_script(CSE_ALifeInventoryItem* ta, LPCSTR str)
{
	ta->add_upgrade(str);
}

bool has_upgrade_script(CSE_ALifeInventoryItem* ta, LPCSTR str)
{
	return ta->has_upgrade(str);
}

float get_condition_script(CSE_ALifeInventoryItem* item)
{
	return item->m_fCondition;
}

// the net packet quantises condition over zero to one, anything else corrupts the stored value
void set_condition_script(CSE_ALifeInventoryItem* item, float value)
{
	if (value < 0.f || value > 1.f)
	{
		Msg("!cse_alife_inventory_item.condition set to %f, must be between 0 and 1", value);
		return;
	}

	item->m_fCondition = value;
}

using namespace luabind;

#pragma optimize("s",on)

// The inventory item methods, bound on cse_alife_inventory_item and again on cse_alife_item (5a). luabind finds
// methods of a class's second base only through the script classes of se_item.script, so a plain item with no
// script class (a bandage, for one) saw none of them: no condition, no upgrades, no record.
template <class C>
static C def_inventory_item(C&& c)
{
	return std::move(c)
		.def("has_upgrade", &CSE_ALifeInventoryItem::has_upgrade)
		.def("add_upgrade", &CSE_ALifeInventoryItem::add_upgrade)
		.property("condition", &get_condition_script, &set_condition_script)
		// WEAPON_ENGINE_PLAN.md 14 (2h): the instance record; edits go through the game object while there is one
		.def("get_override", &instance_record_script::se_get_override)
		.def("set_override", &instance_record_script::se_set_override)
		.def("set_override", &instance_record_script::se_set_override_reload)
		.def("set_override", &instance_record_script::se_clear_override) // set_override(key) clears
		.def("clear_override", &instance_record_script::se_clear_override)
		.def("get_overrides", &instance_record_script::se_get_overrides, raw<1>())
		.def("get_overrides", &instance_record_script::se_get_overrides_filter, raw<1>())
		.def("is_state_override", &instance_record_script::se_is_state_override)
		.def("get_parts", &instance_record_script::se_get_parts, raw<1>())
		.def("record_add_part", &instance_record_script::se_add_part)
		.def("record_add_part", &instance_record_script::se_add_part_pos)
		.def("record_remove_part", &instance_record_script::se_remove_part)
		.def("record_size", &instance_record_script::se_record_size)
		.def("add_modifier", &instance_record_script::se_add_modifier)
		.def("add_modifier", &instance_record_script::se_add_modifier_mode)
		.def("remove_modifier", &instance_record_script::se_remove_modifier)
		.def("remove_modifier", &instance_record_script::se_remove_modifier_key)
		.def("get_modifiers", &instance_record_script::se_get_modifiers, raw<1>())
		.def("get_modifiers", &instance_record_script::se_get_modifiers_key, raw<1>())
		.def("explain_stat", &instance_record_script::se_explain_stat, raw<1>())
		.def("get_part_prop", &instance_record_script::se_get_part_prop)
		.def("set_part_prop", &instance_record_script::se_set_part_prop)
		.def("set_paintjob", &instance_record_script::se_set_paintjob)
		.def("get_paintjob", &instance_record_script::se_get_paintjob)
		.def("set_part_paintjob", &instance_record_script::se_set_part_paintjob)
		.def("roll_parts", &instance_record_script::se_roll_parts)
		.def("roll_parts", &instance_record_script::se_roll_parts_tier)
		.def("set_part_condition", &instance_record_script::se_set_part_condition)
		.def("get_part_condition", &instance_record_script::se_get_part_condition)
		.def("fit_part", &instance_record_script::se_fit_part_item)
		.def("fit_part", &instance_record_script::se_fit_part_item_props)
		.def("fit_part", &instance_record_script::se_fit_part_section)
		.def("fit_part", &instance_record_script::se_fit_part_section_props)
		.def("remove_part", &instance_record_script::se_take_off_part, raw<1>())
		.def("remove_part", &instance_record_script::se_take_off_part_opts, raw<1>());
}

void CSE_ALifeInventoryItem::script_register(lua_State* L)
{
	module(L)[def_inventory_item(class_<CSE_ALifeInventoryItem>("cse_alife_inventory_item"))];
}

void CSE_ALifeItem::script_register(lua_State* L)
{
	module(L)[def_inventory_item(luabind_class_item2(
		CSE_ALifeItem,
		"cse_alife_item",
		CSE_ALifeDynamicObjectVisual,
		CSE_ALifeInventoryItem
	))];
}

void CSE_ALifeItemTorch::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemTorch,
			"cse_alife_item_torch",
			CSE_ALifeItem
		)
	];
}

void CSE_ALifeItemAmmo::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemAmmo,
			"cse_alife_item_ammo",
			CSE_ALifeItem
		)
	];
}

void CSE_ALifeItemWeapon::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemWeapon,
			"cse_alife_item_weapon",
			CSE_ALifeItem
		)
		.def("clone_addons", &CSE_ALifeItemWeapon::clone_addons)
		.def("set_ammo_elapsed", &CSE_ALifeItemWeapon::set_ammo_elapsed)
		.def("get_ammo_elapsed", &CSE_ALifeItemWeapon::get_ammo_elapsed)
		.def("get_ammo_magsize", &CSE_ALifeItemWeapon::get_ammo_magsize)
	];
}

void CSE_ALifeItemWeaponShotGun::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemWeaponShotGun,
			"cse_alife_item_weapon_shotgun",
			CSE_ALifeItemWeapon
		)
	];
}

void CSE_ALifeItemWeaponAutoShotGun::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemWeaponAutoShotGun,
			"cse_alife_item_weapon_auto_shotgun",
			CSE_ALifeItemWeapon
		)
	];
}

void CSE_ALifeItemDetector::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemDetector,
			"cse_alife_item_detector",
			CSE_ALifeItem
		)
	];
}

void CSE_ALifeItemArtefact::script_register(lua_State* L)
{
	module(L)[
		luabind_class_item1(
			CSE_ALifeItemArtefact,
			"cse_alife_item_artefact",
			CSE_ALifeItem
		)
	];
}
