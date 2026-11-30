////////////////////////////////////////////////////////////////////////////
//	Module 		: part_loadout.cpp
//	Description : Rolling the parts of a newly spawned item (WEAPON_ENGINE_PLAN.md 11, change 6a; tiers 11.2)
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "part_loadout.h"
#include "weapon_parts.h"
#include "../xrServerEntities/InstanceRecord.h"
#include "../xrServerEntities/character_info_defs.h"

int g_wpn_part_loadouts = 1;

namespace part_loadout
{
	// Tiers (11.2) ////////////////////////////////////////////////////////////////////////////////////////////
	struct STiers
	{
		xr_vector<std::pair<shared_str, int>> ranks;  // rank name -> tier, from [part_loadout_tiers]
		xr_vector<std::pair<shared_str, int>> rating; // rank name, threshold (the last one: type_max), from game_relations
		int stash = 2;
		int unknown = 1;
		bool loaded = false;
	};

	static STiers& tiers()
	{
		static STiers t;
		if (t.loaded)
			return t;
		t.loaded = true;
		// Anomaly's ranks: game_relations rating = novice, 3499, trainee, 6499, ..., master, 26999, legend
		if (pSettings->line_exist("game_relations", "rating"))
		{
			LPCSTR list = pSettings->r_string("game_relations", "rating");
			string128 item;
			const int n = _GetItemCount(list);
			for (int i = 0; i < n; i += 2)
			{
				_GetItem(list, i, item);
				shared_str name = _Trim(item);
				int threshold = type_max(int);
				if (i + 1 < n)
				{
					_GetItem(list, i + 1, item);
					threshold = atoi(item);
				}
				t.rating.push_back({ name, threshold });
			}
		}
		if (pSettings->section_exist("part_loadout_tiers"))
		{
			for (const CInifile::Item& it : pSettings->r_section("part_loadout_tiers").Data)
			{
				const int v = atoi(it.second.c_str());
				if (!xr_strcmp(it.first, "stash"))
					t.stash = v;
				else if (!xr_strcmp(it.first, "unknown"))
					t.unknown = v;
				else
					t.ranks.push_back({ it.first, v });
			}
		}
		return t;
	}

	int tier_of_rank(int rank)
	{
		STiers& t = tiers();
		if (rank == NO_RANK || t.rating.empty())
			return t.unknown;
		int index = int(t.rating.size()) - 1;
		for (int i = 0; i < int(t.rating.size()); ++i)
			if (rank < t.rating[i].second)
			{
				index = i;
				break;
			}
		const shared_str& name = t.rating[index].first;
		for (const auto& r : t.ranks)
			if (r.first == name)
				return r.second;
		return index / 2; // no [part_loadout_tiers] line for it: Anomaly's eight ranks, two per tier
	}

	int stash_tier() { return tiers().stash; }

	// The value of a per-tier list ("0, 1, 2, 3") for tier; the last value repeats; tier < 0: the last value
	static float tier_value(LPCSTR list, int tier, float def)
	{
		const int n = list ? _GetItemCount(list) : 0;
		if (!n)
			return def;
		string64 item;
		_GetItem(list, (tier < 0 || tier >= n) ? n - 1 : tier, item);
		return float(atof(item));
	}

	// Rolling /////////////////////////////////////////////////////////////////////////////////////////////////
	// Held by a part, or blocked by one on a mount that collides with it (the owner's <mount>_blocks)
	static bool mount_taken(const CSE_InstanceRecord& r, u16 parent, LPCSTR mount, LPCSTR item_section)
	{
		for (const SInstancePart& p : r.parts)
			if (p.parent == parent && !xr_strcmp(p.mount, mount))
				return true;
		return weapon_parts::mount_blocker(r, parent, mount, item_section) != 0;
	}

	struct SEntry
	{
		shared_str a; // section, or the mount of a slot option
		shared_str b; // the part section of a slot option
		float weight;
	};

	// "a:3, b:1" or, for slots, "mount/part:3"; entries with a weight <= 0 are dropped
	static void parse_entries(LPCSTR list, xr_vector<SEntry>& out, bool slot)
	{
		out.clear();
		string256 item;
		for (int i = 0, n = _GetItemCount(list); i < n; ++i)
		{
			_GetItem(list, i, item);
			xr_string s = _Trim(item);
			if (s.empty())
				continue;
			float w = 1.f;
			const size_t colon = s.find(':');
			if (colon != xr_string::npos)
			{
				w = float(atof(s.c_str() + colon + 1));
				s.erase(colon);
			}
			if (w <= 0.f)
				continue;
			SEntry e;
			e.weight = w;
			if (slot)
			{
				const size_t slash = s.find('/');
				if (slash == xr_string::npos)
				{
					if (s != "none")
						Msg("! [part loadout] slot option '%s' must be mount/part", s.c_str());
					e.a = "none";
				}
				else
				{
					string256 mb, pb;
					xr_strcpy(mb, s.substr(0, slash).c_str());
					xr_strcpy(pb, s.substr(slash + 1).c_str());
					e.a = _Trim(mb);
					e.b = _Trim(pb);
				}
			}
			else
				e.a = s.c_str();
			out.push_back(e);
		}
	}

	static const SEntry* pick_entry(const xr_vector<SEntry>& entries)
	{
		float total = 0.f;
		for (const SEntry& e : entries)
			total += e.weight;
		if (entries.empty() || total <= 0.f)
			return nullptr;
		float r = ::Random.randF(0.f, total);
		for (const SEntry& e : entries)
		{
			if (r < e.weight)
				return &e;
			r -= e.weight;
		}
		return &entries.back();
	}

	// Picks one entry of "a:3, b:1, none:2" by weight; empty for none or a bad list
	static shared_str pick(LPCSTR list)
	{
		xr_vector<SEntry> entries;
		parse_entries(list, entries, false);
		const SEntry* e = pick_entry(entries);
		return e && xr_strcmp(e->a, "none") ? e->a : shared_str();
	}

	// Whether part can go on mount of the item (parent 0) or of part parent: when the owner has a mount set (8.4) the
	// mount must be in it and take the part; without one anything goes (scripts place the parts)
	static bool mount_ok(const CSE_InstanceRecord& r, u16 parent, LPCSTR item_section, LPCSTR mount, LPCSTR part)
	{
		const SInstancePart* owner = parent ? r.find_part(parent) : nullptr;
		LPCSTR owner_section = owner ? owner->section.c_str() : item_section;
		const weapon_parts::SMountSet* set = owner_section ? weapon_parts::mount_set(owner_section) : nullptr;
		if (!set)
			return true;
		const weapon_parts::SMount* m = set->find(mount);
		return m && weapon_parts::mount_accepts(*m, part);
	}

	// Adds one rolled part, then what its own parts_loadout rolls into it
	static u32 add(CSE_InstanceRecord& record, LPCSTR loadout, u16 parent, LPCSTR mount, const shared_str& part, float c_lo,
		float c_hi, int tier, int depth)
	{
		if (!pSettings->section_exist(part))
		{
			Msg("! [part loadout] [%s] %s: no part section [%s]", loadout, mount, part.c_str());
			return 0;
		}
		const u16 id = record.add_part(parent, mount, part.c_str());
		if (!id)
			return 0; // a cap of the record
		if (SInstancePart* p = record.find_part(id))
			p->set_condition(c_lo + (c_hi - c_lo) * ::Random.randF());
		u32 added = 1;
		if (pSettings->line_exist(part, "parts_loadout"))
		{
			LPCSTR inner = pSettings->r_string(part, "parts_loadout");
			string256 one;
			for (int i = 0, n = _GetItemCount(inner); i < n; ++i)
				added += roll(record, _Trim(_GetItem(inner, i, one)), tier, nullptr, id, depth + 1);
		}
		return added;
	}

	u32 roll(CSE_InstanceRecord& record, LPCSTR loadout, int tier, LPCSTR item_section, u16 parent, int depth)
	{
		if (!loadout || !*loadout || record.is_opaque() || depth > 3)
			return 0;
		if (!pSettings->section_exist(loadout))
		{
			Msg("! [part loadout] no loadout section [%s]", loadout);
			return 0;
		}
		const float chance = READ_IF_EXISTS(pSettings, r_float, loadout, "chance", 1.f);
		if (chance < 1.f && ::Random.randF() >= chance)
			return 0;
		float c_lo = 1.f, c_hi = 1.f;
		if (pSettings->line_exist(loadout, "condition"))
		{
			const Fvector2 c = pSettings->r_fvector2(loadout, "condition");
			c_lo = _min(c.x, c.y);
			c_hi = _max(c.x, c.y);
			clamp(c_lo, 0.f, 1.f);
			clamp(c_hi, 0.f, 1.f);
		}

		// W14: paintjobs belong to the player (painted at a bench or with a kit). A loadout paints what it rolls into
		// only where content asks for it: paintjob_chance defaults to 0, so NPC and trader guns keep their textures.
		const float pj_chance = READ_IF_EXISTS(pSettings, r_float, loadout, "paintjob_chance", 0.f);
		if (pj_chance > 0.f && pSettings->line_exist(loadout, "paintjob") && ::Random.randF() < pj_chance)
		{
			const shared_str pj = pick(pSettings->r_string(loadout, "paintjob"));
			if (pj.size() && !pSettings->section_exist(pj))
				Msg("! [part loadout] [%s] paintjob: no paintjob section [%s]", loadout, pj.c_str());
			else if (pj.size())
			{
				shared_str* target = parent ? nullptr : &record.self_paintjob;
				if (parent)
					if (SInstancePart* p = record.find_part(parent))
						target = &p->paintjob;
				if (target && !target->size())
					*target = pj; // paint already there (the player's) stays
			}
		}

		// 11.2 tiers: tier_max caps the parts this loadout adds itself (not what they roll inside them); tier_chance
		// is the chance of each slot, in order
		LPCSTR max_list = pSettings->line_exist(loadout, "tier_max") ? pSettings->r_string(loadout, "tier_max") : nullptr;
		LPCSTR chance_list = pSettings->line_exist(loadout, "tier_chance") ? pSettings->r_string(loadout, "tier_chance") : nullptr;
		const int cap = max_list ? iFloor(tier_value(max_list, tier, 0.f) + .5f) : type_max(int);
		const float slot_chance = tier_value(chance_list, tier, 1.f);
		int own = 0;
		u32 added = 0;

		// Slots, in order: slot_1, slot_2, ... Each puts one part on one of its mounts. A slot whose mounts are all
		// taken (or that the item can't take) is passed over; otherwise it rolls tier_chance, and the first miss ends
		// the slots, so a later slot never fills without the ones before it.
		for (int i = 1; i <= 32 && own < cap; ++i)
		{
			string32 key;
			xr_sprintf(key, "slot_%d", i);
			if (!pSettings->line_exist(loadout, key))
				break;
			xr_vector<SEntry> options, usable;
			parse_entries(pSettings->r_string(loadout, key), options, true);
			for (const SEntry& e : options)
				if (!xr_strcmp(e.a, "none") || (!mount_taken(record, parent, e.a.c_str(), item_section) &&
					mount_ok(record, parent, item_section, e.a.c_str(), e.b.c_str())))
					usable.push_back(e);
			if (usable.empty())
				continue;
			if (::Random.randF() >= slot_chance)
				break;
			const SEntry* e = pick_entry(usable);
			if (!e || !xr_strcmp(e->a, "none"))
				break; // none counts as a miss
			const u32 n = add(record, loadout, parent, e->a.c_str(), e->b, c_lo, c_hi, tier, depth);
			if (n)
			{
				added += n;
				++own;
			}
		}

		// Mount lines: one pick per mount, in name order, within what the tier cap leaves
		for (const CInifile::Item& it : pSettings->r_section(loadout).Data)
		{
			if (own >= cap)
				break;
			if (strncmp(it.first.c_str(), "mount_", 6) || !it.second.size())
				continue;
			LPCSTR mount = it.first.c_str() + 6;
			if (!*mount || mount_taken(record, parent, mount, item_section))
				continue;
			const shared_str part = pick(it.second.c_str());
			if (!part.size())
				continue;
			const u32 n = add(record, loadout, parent, mount, part, c_lo, c_hi, tier, depth);
			if (n)
			{
				added += n;
				++own;
			}
		}
		return added;
	}

	u32 roll_item(CSE_InstanceRecord& record, LPCSTR item_section, int tier)
	{
		if (!item_section || !pSettings->section_exist(item_section) || !pSettings->line_exist(item_section, "parts_loadout"))
			return 0;
		LPCSTR list = pSettings->r_string(item_section, "parts_loadout");
		string256 one;
		u32 added = 0;
		for (int i = 0, n = _GetItemCount(list); i < n; ++i)
			added += roll(record, _Trim(_GetItem(list, i, one)), tier, item_section, 0, 0);
		return added;
	}
}
