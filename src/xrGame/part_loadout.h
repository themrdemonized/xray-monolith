////////////////////////////////////////////////////////////////////////////
//	Module 		: part_loadout.h
//	Description : Rolling the parts of a newly spawned item from loadout data
//	              (WEAPON_ENGINE_PLAN.md 11, change 6a)
////////////////////////////////////////////////////////////////////////////

#pragma once

class CSE_InstanceRecord;

// Console wpn_part_loadouts: 1 = guns spawned for NPCs, traders and stashes roll their parts_loadout; 0 = never
extern int g_wpn_part_loadouts;

namespace part_loadout
{
	// A loadout section:
	//   chance    = 0.6           ; the loadout rolls at all with this chance (default 1)
	//   condition = 0.5, 1.0      ; condition range of the rolled parts (default 1)
	//   mount_<mount> = part_a:3, part_b:1, none:2   ; one pick per mount, by weight (default 1); none = empty
	//   paintjob  = pj_a:1, pj_b:1  ; optional, picked like a mount, for the item the loadout rolls into
	//   paintjob_chance = 0.05      ; how often it paints (default 0: paintjobs are the player's, NPC guns stay plain)
	// A mount that already holds a part is left alone. A rolled part whose section has parts_loadout rolls its
	// own children the same way (three levels deep at most). Placement comes from the place_parts hooks (8.1).
	//
	// Tiers (11.2), for NPC gear by rank:
	//   tier_max    = 0, 1, 2, 3          ; most parts the loadout adds itself, per tier (the last value repeats)
	//   tier_chance = 0, 0.5, 0.6, 0.7    ; chance of each slot, per tier
	//   slot_1      = top/sight_a:3, top/sight_b:1   ; mount/part:weight, rolled in order; the first miss ends them
	//   slot_2      = grip/grip_a
	//   slot_3      = side/light:2, side/laser:1, underbarrel/gl:1
	// A slot whose mounts are taken or not on the item is passed over without a roll. mount_ lines roll after the
	// slots, within the same cap. tier: 0 (novice) to 3 (master); -1 = unknown, which uses the last values.
	// item_section: the item the loadout rolls into, to check slots against its part_mounts (8.4); null skips it.
	// Returns the number of parts added (a paintjob alone adds none; compare the record to see it).
	u32 roll(CSE_InstanceRecord& record, LPCSTR loadout, int tier = -1, LPCSTR item_section = nullptr, u16 parent = 0, int depth = 0);

	// Rolls every loadout in the item section's parts_loadout (a comma separated list)
	u32 roll_item(CSE_InstanceRecord& record, LPCSTR item_section, int tier = -1);

	// The tier of an NPC rank value: its rank name (game_relations rating) looked up in [part_loadout_tiers]
	// (novice = 0, ...), else two ranks per tier in Anomaly's order. NO_RANK: [part_loadout_tiers] unknown (1).
	int tier_of_rank(int rank);
	// The tier of a stash or box: [part_loadout_tiers] stash (2)
	int stash_tier();
}
