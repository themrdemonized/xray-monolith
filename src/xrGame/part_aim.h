////////////////////////////////////////////////////////////////////////////
//	Module 		: part_aim.h
//	Description : Aim from the mount chain (WEAPON_ENGINE_PLAN.md 9.2, W8): where the eye goes when aiming
//	              through a fitted sight, worked out from where the sight sits on the gun. A port of Part_bench's
//	              mw_aim.script.
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "weapon_part_tree.h"

class CSE_InstanceRecord;

namespace part_aim
{
	// One sight to aim through
	struct SSight
	{
		bool valid = false;
		u16 id = 0;                    // its part
		shared_str bone;               // its aim bone
		bool secondary = false;        // the part's secondary_aim bone, not its main sight line
		Fvector point = { 0.f, 0.f, 0.f }; // the aim bone on the gun, in the gun model's bind space
		float lean = 0.f;              // radians, its top toward +x; 0 for an upright sight
		Fvector adj_pos = { 0.f, 0.f, 0.f }; // aim_adjust (secondary_aim_adjust for a secondary bone)
		Fvector adj_rot = { 0.f, 0.f, 0.f };
	};

	struct SAim
	{
		bool valid = false;            // the gun has a sight line and a sight to aim through
		Fvector2 line = { 0.f, 0.f };  // the gun's sight line (x, y): the point its own aim centres on
		SSight main, alt;              // alt: the second sight, or main's secondary_aim bone, or main again
	};

	// Works the aim out from the drawn tree. gun_section: the gun's (generated) section, for its sight line;
	// gun_model: the gun's model (its bind pose). active: the active_sight state value (0: none).
	void resolve(const CWeaponPartTree& tree, const CSE_InstanceRecord& record, LPCSTR gun_section, LPCSTR gun_model,
		SAim& out);

	// The aim one sight gives, from the HUD section's normal aim (base_pos, base_rot)
	void aim_of(const SAim& aim, const SSight& s, const Fvector& base_pos, const Fvector& base_rot, Fvector& pos, Fvector& rot);

	// "x, y, z | x, y, z" (either half may be missing)
	void parse_transform(LPCSTR value, Fvector& pos, Fvector& rot);
}
