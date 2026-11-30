////////////////////////////////////////////////////////////////////////////
//	Module 		: weapon_parts.cpp
//	Description : Part placement data and model bind poses (WEAPON_ENGINE_PLAN.md 8.1, change 4a)
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "weapon_parts.h"
#include "../xrServerEntities/InstanceRecord.h"
#include "../xrServerEntities/clsid_game.h"
#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/bone.h"

namespace weapon_parts
{
	LPCSTR const PROP_BONE = "bone";
	LPCSTR const PROP_OFFSET = "offset";
	LPCSTR const PROP_HIDES = "hides";
	LPCSTR const PROP_VISUAL = "visual";
	LPCSTR const PROP_ROLE = "role";
	LPCSTR const PROP_RAIL_POS = "rail_pos";
	LPCSTR const PROP_MOUNT_ADJUST = "mount_adjust";
}

namespace
{
	bool parse_number(LPCSTR s, float& out)
	{
		while (*s == ' ' || *s == '\t')
			++s;
		if (!*s)
			return false;
		char* end = nullptr;
		const double d = strtod(s, &end);
		if (end == s)
			return false;
		while (*end == ' ' || *end == '\t')
			++end;
		if (*end)
			return false;
		out = float(d);
		return _valid(out);
	}

	// Comma-separated names, trimmed, empty items dropped
	void split_names(LPCSTR value, xr_vector<shared_str>& out)
	{
		out.clear();
		const int n = _GetItemCount(value);
		for (int i = 0; i < n; ++i)
		{
			string256 item;
			_GetItem(value, i, item);
			_Trim(item);
			if (*item && std::find(out.begin(), out.end(), shared_str(item)) == out.end())
				out.push_back(item);
		}
	}

	bool parse_offset(LPCSTR value, float (&v)[6], int& count)
	{
		count = _GetItemCount(value);
		if (count != 3 && count != 6)
			return false;
		for (int i = 0; i < 6; ++i)
			v[i] = 0.f;
		for (int i = 0; i < count; ++i)
		{
			string64 item;
			if (!parse_number(_GetItem(value, i, item), v[i]))
				return false;
		}
		return true;
	}

	xr_map<shared_str, weapon_parts::BindBones> g_bind_cache;
	xr_set<shared_str> g_bind_failed;
}

namespace weapon_parts
{
	bool is_placement_prop(LPCSTR key)
	{
		return key && (!xr_strcmp(key, PROP_BONE) || !xr_strcmp(key, PROP_OFFSET) || !xr_strcmp(key, PROP_HIDES) ||
			!xr_strcmp(key, PROP_VISUAL) || !xr_strcmp(key, PROP_RAIL_POS) || !xr_strcmp(key, PROP_MOUNT_ADJUST));
	}

	bool normalise_prop(LPCSTR key, LPCSTR value, xr_string& out, xr_string& error)
	{
		out = value ? value : "";
		if (key && !xr_strcmp(key, PROP_ROLE) && !out.empty())
		{
			xr_vector<shared_str> names;
			split_names(value, names);
			out.clear();
			xr_vector<xr_string> seen;
			for (const shared_str& n : names)
			{
				string256 low;
				xr_strcpy(low, n.c_str());
				xr_strlwr(low);
				if (std::find(seen.begin(), seen.end(), xr_string(low)) != seen.end())
					continue;
				seen.push_back(low);
				if (!out.empty())
					out += ", ";
				out += low;
			}
			if (out.empty())
			{
				error = "role must list role names";
				return false;
			}
			return true;
		}
		if (!is_placement_prop(key) || out.empty())
			return true;

		if (!xr_strcmp(key, PROP_BONE) || !xr_strcmp(key, PROP_VISUAL))
		{
			string_path name;
			xr_strcpy(name, value);
			_Trim(name);
			if (!*name || strchr(name, ','))
			{
				error = !xr_strcmp(key, PROP_BONE) ? "bone must be one bone name" : "visual must be one mesh path";
				return false;
			}
			out = name;
			return true;
		}
		if (!xr_strcmp(key, PROP_RAIL_POS))
		{
			float v;
			if (!parse_number(value, v))
			{
				error = "rail_pos must be a number (metres along the rail)";
				return false;
			}
			string64 buf;
			xr_sprintf(buf, "%g", v);
			out = buf;
			return true;
		}
		if (!xr_strcmp(key, PROP_OFFSET) || !xr_strcmp(key, PROP_MOUNT_ADJUST))
		{
			float v[6];
			int count;
			if (!parse_offset(value, v, count))
			{
				error = xr_string(key) + " must be x, y, z or x, y, z, h, p, b";
				return false;
			}
			string256 buf;
			xr_sprintf(buf, "%g, %g, %g, %g, %g, %g", v[0], v[1], v[2], v[3], v[4], v[5]);
			out = buf;
			return true;
		}
		xr_vector<shared_str> names;
		split_names(value, names);
		out.clear();
		for (const shared_str& n : names)
		{
			if (!out.empty())
				out += ", ";
			out += n.c_str();
		}
		if (out.empty())
		{
			error = "hides must list bone names";
			return false;
		}
		return true;
	}

	void part_roles(const SInstancePart& part, xr_vector<shared_str>& out)
	{
		out.clear();
		LPCSTR value = nullptr;
		for (const SInstanceProp& p : part.props)
			if (!xr_strcmp(p.key, PROP_ROLE))
				value = p.value.c_str();
		if (!value && part.section.size() && pSettings->section_exist(part.section) && pSettings->line_exist(part.section, "role"))
			value = pSettings->r_string(part.section, "role");
		if (!value || !*value)
			return;
		xr_vector<shared_str> names;
		split_names(value, names);
		for (const shared_str& n : names)
		{
			string256 low;
			xr_strcpy(low, n.c_str());
			xr_strlwr(low);
			const shared_str s = low;
			if (std::find(out.begin(), out.end(), s) == out.end())
				out.push_back(s);
		}
	}

	bool has_role(const SInstancePart& part, LPCSTR role)
	{
		xr_vector<shared_str> roles;
		part_roles(part, roles);
		for (const shared_str& r : roles)
			if (!xr_strcmp(r, role))
				return true;
		return false;
	}

	u16 active_sight(const CSE_InstanceRecord& record)
	{
		if (record.is_opaque())
			return 0;
		auto depth = [&](const SInstancePart& part) {
			u32 d = 0;
			for (const SInstancePart* p = &part; p && p->parent; p = record.find_part(p->parent))
				++d;
			return d;
		};
		LPCSTR chosen = record.get_override("active_sight");
		const u16 chosen_id = chosen ? u16(atoi(chosen)) : 0;
		u16 best = 0;
		u32 best_depth = 0;
		for (const SInstancePart& p : record.parts)
		{
			if (!has_role(p, "sight"))
				continue;
			if (chosen_id && p.id == chosen_id)
				return p.id;
			const u32 d = depth(p);
			if (!best || d < best_depth)
			{
				best = p.id;
				best_depth = d;
			}
		}
		return best;
	}

	static shared_str data_section(const SInstancePart& part, LPCSTR key);
	shared_str sight_data_section(const SInstancePart& part) { return data_section(part, "sight_section"); }

	shared_str active_sight_data(const CSE_InstanceRecord& record)
	{
		const SInstancePart* p = record.find_part(active_sight(record));
		return p ? sight_data_section(*p) : shared_str();
	}

	static bool is_sight_key(LPCSTR k)
	{
		if (!xr_strcmp(k, "scope_status") || !xr_strcmp(k, "scope_name") || !xr_strcmp(k, "scope_x") || !xr_strcmp(k, "scope_y"))
			return false; // the gun's own: addon status, and the attachable scope's name and icon place
		if (!xr_strcmp(k, "scope_koef_section"))
			return false; // written by the layer
		return !strncmp(k, "scope_", 6) || !strncmp(k, "s3ds_", 5) || !strncmp(k, "part_aim_", 9) || !strncmp(k, "ms_", 3) ||
			!xr_strcmp(k, "min_scope_zoom_factor") || !xr_strcmp(k, "zoom_step_count") ||
			!xr_strcmp(k, "holder_range_modifier") || !xr_strcmp(k, "holder_fov_modifier") || !xr_strcmp(k, "zoom_enabled");
	}

	// Copies the keys of a data section that pass is_key, or are named in its extra_key list
	static void copy_keys(LPCSTR data_section, LPCSTR extra_key, bool (*is_key)(LPCSTR), CInifile::DynamicItems& out)
	{
		if (!data_section || !*data_section || !pSettings->section_exist(data_section))
			return;
		xr_vector<shared_str> extra;
		if (pSettings->line_exist(data_section, extra_key))
			split_names(pSettings->r_string(data_section, extra_key), extra);
		for (const CInifile::Item& it : pSettings->r_section(data_section).Data)
		{
			if (!it.first.size() || !it.second.size())
				continue;
			if (is_key(it.first.c_str()) || std::find(extra.begin(), extra.end(), it.first) != extra.end())
				out.push_back({ it.first, it.second });
		}
	}

	static u32 part_depth(const CSE_InstanceRecord& record, const SInstancePart& part)
	{
		u32 d = 0;
		for (const SInstancePart* p = &part; p && p->parent; p = record.find_part(p->parent))
			++d;
		return d;
	}

	// The part section's `key` when it names a section, else the part section; empty when neither exists
	static shared_str data_section(const SInstancePart& part, LPCSTR key)
	{
		if (!part.section.size() || !pSettings->section_exist(part.section))
			return shared_str();
		if (pSettings->line_exist(part.section, key))
		{
			LPCSTR s = pSettings->r_string(part.section, key);
			if (s && *s && pSettings->section_exist(s))
				return shared_str(s);
			Msg("! [weapon parts] [%s] %s [%s] does not exist; its own keys are used", part.section.c_str(), key, s ? s : "");
		}
		return part.section;
	}

	static bool is_muzzle_key(LPCSTR k)
	{
		if (!xr_strcmp(k, "silencer_status") || !xr_strcmp(k, "silencer_name") || !xr_strcmp(k, "silencer_x") ||
			!xr_strcmp(k, "silencer_y") || !xr_strcmp(k, "silencer_koef_section"))
			return false;
		return !strncmp(k, "silencer_", 9) || !strncmp(k, "snd_silncer_", 12) || !xr_strcmp(k, "flame_particles") ||
			!xr_strcmp(k, "smoke_particles");
	}

	static bool is_launcher_key(LPCSTR k)
	{
		if (!xr_strcmp(k, "launcher_koef_section") || !xr_strcmp(k, "launcher_section") || !xr_strcmp(k, "launcher_keys"))
			return false;
		return !strncmp(k, "launcher_", 9) || !xr_strcmp(k, "grenade_vel") || !xr_strcmp(k, "grenade_class") ||
			!xr_strcmp(k, "grenade_flame_particles") || !xr_strcmp(k, "snd_shoot_grenade");
	}

	void muzzle_parts(const CSE_InstanceRecord& record, xr_vector<const SInstancePart*>& out)
	{
		out.clear();
		if (record.is_opaque())
			return;
		for (const SInstancePart& p : record.parts)
			if (has_role(p, "muzzle"))
				out.push_back(&p);
		std::stable_sort(out.begin(), out.end(), [&](const SInstancePart* a, const SInstancePart* b) {
			return part_depth(record, *a) < part_depth(record, *b);
		});
	}

	shared_str muzzle_data_section(const SInstancePart& part) { return data_section(part, "muzzle_section"); }

	bool is_silencer_data(LPCSTR sect)
	{
		if (!sect || !*sect || !pSettings->section_exist(sect))
			return false;
		if (pSettings->line_exist(sect, "silencer"))
			return !!pSettings->r_bool(sect, "silencer");
		if (!pSettings->line_exist(sect, "class"))
			return false;
		// Anomaly's configs name the script class (WP_SILEN); the engine clsid is W_SILENC
		LPCSTR cls = pSettings->r_string(sect, "class");
		return !xr_strcmp(cls, "WP_SILEN") || !xr_strcmp(cls, "W_SILENC");
	}

	u16 active_launcher(const CSE_InstanceRecord& record)
	{
		if (record.is_opaque())
			return 0;
		u16 best = 0;
		u32 best_depth = 0;
		for (const SInstancePart& p : record.parts)
		{
			if (!has_role(p, "launcher"))
				continue;
			const u32 d = part_depth(record, p);
			if (!best || d < best_depth)
			{
				best = p.id;
				best_depth = d;
			}
		}
		return best;
	}

	shared_str launcher_data_section(const SInstancePart& part) { return data_section(part, "launcher_section"); }

	bool launcher_capable(LPCSTR base)
	{
		if (!base || !pSettings->section_exist(base) || !pSettings->line_exist(base, "class"))
			return false;
		const CLASS_ID c = pSettings->r_clsid(base, "class");
		const bool cls = c == CLSID_OBJECT_W_MAGAZWGL || c == CLSID_OBJECT_W_FN2000 || c == CLSID_OBJECT_W_AK74 ||
			c == CLSID_OBJECT_W_GROZA || c == TEXT2CLSID("WP_AK74") || c == TEXT2CLSID("WP_GROZA");
		return cls && READ_IF_EXISTS(pSettings, r_s32, base, "grenade_launcher_status", 0) != 0;
	}

	void role_items(LPCSTR base, const CSE_InstanceRecord& record, CInifile::DynamicItems& out)
	{
		if (record.is_opaque())
			return;
		// Sight
		const shared_str sight = active_sight_data(record);
		if (sight.size())
		{
			sight_items(sight.c_str(), out);
			out.push_back({ shared_str("scope_koef_section"), sight });
		}

		// Muzzle
		xr_vector<const SInstancePart*> muzzles;
		muzzle_parts(record, muzzles);
		shared_str silencer;
		for (const SInstancePart* p : muzzles)
		{
			const shared_str d = muzzle_data_section(*p);
			copy_keys(d.c_str(), "muzzle_keys", is_muzzle_key, out);
			if (is_silencer_data(d.c_str()))
				silencer = d;
		}
		if (silencer.size())
		{
			bool sound = base && pSettings->line_exist(base, "snd_silncer_shot");
			for (const CInifile::DynamicItem& it : out)
				sound = sound || !xr_strcmp(it.key, "snd_silncer_shot");
			if (sound)
			{
				out.push_back({ shared_str("silencer_status"), shared_str("1") });
				out.push_back({ shared_str("silencer_koef_section"), silencer });
			}
			else
				Msg("! [weapon parts] [%s] has no snd_silncer_shot and silencer [%s] gives none; the gun stays unsilenced", base, silencer.c_str());
		}

		// Launcher
		if (const SInstancePart* p = record.find_part(active_launcher(record)))
		{
			const shared_str d = launcher_data_section(*p);
			if (!launcher_capable(base))
				Msg("! [weapon parts] [%s] is not a launcher gun (class and grenade_launcher_status); launcher part [%s] does nothing",
					base, p->section.c_str());
			else if (d.size())
			{
				copy_keys(d.c_str(), "launcher_keys", is_launcher_key, out);
				out.push_back({ shared_str("grenade_launcher_status"), shared_str("1") });
				out.push_back({ shared_str("launcher_koef_section"), d });
			}
		}
	}

	shared_str role_signature(const CSE_InstanceRecord& record)
	{
		if (record.is_opaque())
			return shared_str();
		xr_string s;
		const shared_str sight = active_sight_data(record);
		if (sight.size())
			s.append("s:").append(sight.c_str()).append(";");
		xr_vector<const SInstancePart*> muzzles;
		muzzle_parts(record, muzzles);
		for (const SInstancePart* p : muzzles)
			s.append("m:").append(muzzle_data_section(*p).c_str()).append(";");
		if (const SInstancePart* p = record.find_part(active_launcher(record)))
			s.append("l:").append(launcher_data_section(*p).c_str()).append(";");
		return s.empty() ? shared_str() : shared_str(s.c_str());
	}

	void sight_items(LPCSTR data_section, CInifile::DynamicItems& out)
	{
		if (!data_section || !*data_section || !pSettings->section_exist(data_section))
			return;
		copy_keys(data_section, "sight_keys", is_sight_key, out);
		out.push_back({ shared_str("scope_status"), shared_str("1") });
	}

	bool read_placement(const SInstancePart& part, SPlacement& out)
	{
		out = SPlacement();
		for (const SInstanceProp& p : part.props)
		{
			if (!p.value.size())
				continue;
			if (!xr_strcmp(p.key, PROP_BONE))
				out.bone = p.value;
			else if (!xr_strcmp(p.key, PROP_OFFSET))
			{
				float v[6];
				int count;
				if (parse_offset(p.value.c_str(), v, count))
				{
					out.pos.set(v[0], v[1], v[2]);
					out.hpb.set(v[3], v[4], v[5]);
				}
			}
			else if (!xr_strcmp(p.key, PROP_HIDES))
				split_names(p.value.c_str(), out.hides);
			else if (!xr_strcmp(p.key, PROP_VISUAL))
				out.visual = p.value;
		}
		return out.bone.size() != 0;
	}

	// 8.4 mounts ////////////////////////////////////////////////////////////////////////////////////////////////
	const SMount* SMountSet::find(LPCSTR name) const
	{
		if (!name)
			return nullptr;
		for (const SMount& m : mounts)
			if (!xr_strcmp(m.name, name))
				return &m;
		return nullptr;
	}

	// Splits "a : b : c" into at most `max` trimmed fields
	static void split_fields(LPCSTR value, xr_vector<xr_string>& out, u32 max)
	{
		out.clear();
		xr_string cur;
		for (LPCSTR c = value; ; ++c)
		{
			if (!*c || (*c == ':' && out.size() + 1 < max))
			{
				string512 buf;
				xr_strcpy(buf, cur.c_str());
				out.push_back(_Trim(buf));
				cur.clear();
				if (!*c)
					break;
			}
			else
				cur += *c;
		}
	}

	static SMountSet* load_mount_set(LPCSTR set_section)
	{
		SMountSet* set = xr_new<SMountSet>();
		set->section = set_section;
		const CInifile::Sect& S = pSettings->r_section(set_section);
		for (const CInifile::Item& it : S.Data)
		{
			LPCSTR key = it.first.c_str();
			const u32 len = xr_strlen(key);
			if ((len > 6 && !xr_strcmp(key + len - 6, "_hides")) || (len > 7 && !xr_strcmp(key + len - 7, "_blocks")) ||
				(len > 5 && !xr_strcmp(key + len - 5, "_name")))
				continue;
			SMount m;
			m.name = key;
			xr_vector<xr_string> f;
			split_fields(it.second.c_str(), f, 4);
			if (f.size() < 3)
			{
				Msg("! [weapon parts] [%s] mount %s: expected bone : offset : accepts [: length], got '%s'", set_section, key, it.second.c_str());
				continue;
			}
			if (f[0].size() && _stricmp(f[0].c_str(), "none"))
				m.bone = f[0].c_str();
			if (f[1].size())
			{
				float v[6];
				int count;
				if (!parse_offset(f[1].c_str(), v, count))
				{
					Msg("! [weapon parts] [%s] mount %s: offset must be x, y, z or x, y, z, h, p, b: '%s'", set_section, key, f[1].c_str());
					continue;
				}
				m.pos.set(v[0], v[1], v[2]);
				m.hpb.set(v[3], v[4], v[5]);
			}
			split_names(f[2].c_str(), m.accepts);
			if (f.size() > 3 && f[3].size() && (!parse_number(f[3].c_str(), m.length) || m.length < 0.f))
			{
				Msg("! [weapon parts] [%s] mount %s: length must be a number >= 0: '%s'", set_section, key, f[3].c_str());
				m.length = 0.f;
			}
			string256 hk;
			xr_sprintf(hk, "%s_hides", key);
			if (pSettings->line_exist(set_section, hk))
				split_names(pSettings->r_string(set_section, hk), m.hides);
			xr_sprintf(hk, "%s_name", key);
			if (pSettings->line_exist(set_section, hk))
				m.label = pSettings->r_string(set_section, hk);
			set->mounts.push_back(m);
		}
		// <mount>_blocks: mounts that can't hold a part while this one does, and the other way round
		for (SMount& m : set->mounts)
		{
			string256 bk;
			xr_sprintf(bk, "%s_blocks", m.name.c_str());
			if (!pSettings->line_exist(set_section, bk))
				continue;
			xr_vector<shared_str> names;
			split_names(pSettings->r_string(set_section, bk), names);
			for (const shared_str& n : names)
			{
				SMount* other = nullptr;
				for (SMount& o : set->mounts)
					if (o.name == n)
						other = &o;
				if (!other || other == &m)
				{
					if (other)
						Msg("! [weapon parts] [%s] %s: a mount can't block itself", set_section, bk);
					else
						Msg("! [weapon parts] [%s] %s: no mount %s in the set", set_section, bk, n.c_str());
					continue;
				}
				if (std::find(m.blocks.begin(), m.blocks.end(), n) == m.blocks.end())
					m.blocks.push_back(n);
				if (std::find(other->blocks.begin(), other->blocks.end(), m.name) == other->blocks.end())
					other->blocks.push_back(m.name);
			}
		}
		return set;
	}

	u16 mount_blocker(const CSE_InstanceRecord& r, u16 parent, LPCSTR mount, LPCSTR item_section, u16 ignore)
	{
		if (!mount || !*mount)
			return 0;
		const SInstancePart* owner = parent ? r.find_part(parent) : nullptr;
		if (parent && !owner)
			return 0;
		const SMountSet* set = mount_set(owner ? owner->section.c_str() : item_section);
		const SMount* m = set ? set->find(mount) : nullptr;
		if (!m || m->blocks.empty())
			return 0;
		for (const SInstancePart& p : r.parts)
			if (p.parent == parent && p.id != ignore && p.mount.size() &&
				std::find(m->blocks.begin(), m->blocks.end(), p.mount) != m->blocks.end())
				return p.id;
		return 0;
	}

	const SMountSet* mount_set(LPCSTR owner_section)
	{
		static xr_map<shared_str, SMountSet*> cache; // by mount set section
		if (!owner_section || !*owner_section || !pSettings->section_exist(owner_section) || !pSettings->line_exist(owner_section, "part_mounts"))
			return nullptr;
		LPCSTR set_section = pSettings->r_string(owner_section, "part_mounts");
		if (!set_section || !*set_section)
			return nullptr;
		const shared_str key = set_section;
		auto it = cache.find(key);
		if (it != cache.end())
			return it->second;
		SMountSet* set = nullptr;
		if (!pSettings->section_exist(set_section))
			Msg("! [weapon parts] [%s] part_mounts: no section [%s]", owner_section, set_section);
		else
			set = load_mount_set(set_section);
		cache[key] = set;
		return set;
	}

	const SMountSet* owner_mount_set(const CSE_InstanceRecord& r, const SInstancePart& part, LPCSTR item_section)
	{
		if (!part.parent)
			return mount_set(item_section);
		const SInstancePart* parent = r.find_part(part.parent);
		return parent ? mount_set(parent->section.c_str()) : nullptr;
	}

	bool mount_accepts(const SMount& m, LPCSTR part_section)
	{
		if (!part_section || !pSettings->section_exist(part_section) || !pSettings->line_exist(part_section, "mount_type"))
			return false;
		xr_vector<shared_str> types;
		split_names(pSettings->r_string(part_section, "mount_type"), types);
		for (const shared_str& t : types)
			if (std::find(m.accepts.begin(), m.accepts.end(), t) != m.accepts.end())
				return true;
		return false;
	}

	// A part's value for key: its prop, else its section's key, else null
	LPCSTR part_value(const SInstancePart& part, LPCSTR key)
	{
		for (const SInstanceProp& p : part.props)
			if (!xr_strcmp(p.key, key) && p.value.size())
				return p.value.c_str();
		if (part.section.size() && pSettings->section_exist(part.section) && pSettings->line_exist(part.section, key))
			return pSettings->r_string(part.section, key);
		return nullptr;
	}

	void aim_hides(const SInstancePart& part, xr_vector<shared_str>& out, float& delay)
	{
		out.clear();
		delay = 0.f;
		if (LPCSTR v = part_value(part, "aim_hides"))
			split_names(v, out);
		if (LPCSTR v = part_value(part, "aim_hide_delay"))
			delay = _max(0.f, (float)atof(v));
	}

	bool resolve_placement(const CSE_InstanceRecord& r, const SInstancePart& part, LPCSTR item_section, SPlacement& out,
		bool* from_mount, xr_string* why, bool* quiet)
	{
		if (from_mount)
			*from_mount = false;
		if (quiet)
			*quiet = false;
		if (read_placement(part, out))
			return true; // placed by a script or the bench

		const SMountSet* set = owner_mount_set(r, part, item_section);
		const SMount* m = set ? set->find(part.mount.c_str()) : nullptr;
		if (!m)
		{
			if (why)
				*why = set ? xr_string("no bone prop, and mount ") + part.mount.c_str() + " isn't in [" + set->section.c_str() + "]"
				           : xr_string("no bone prop, and its owner has no part_mounts");
			return false;
		}
		if (!m->bone.size())
		{
			if (why)
				*why = xr_string("mount ") + m->name.c_str() + " has no place (data only)";
			if (quiet)
				*quiet = true;
			return false;
		}

		// Without a rail_pos (prop or section) a part sits in the middle of its rail: a part's origin is its clamp,
		// and a sight dropped on a receiver rail belongs over the middle of it, not at its rear end
		float rail = m->length * 0.5f;
		if (LPCSTR v = part_value(part, PROP_RAIL_POS))
			parse_number(v, rail);
		clamp(rail, 0.f, m->length);

		Fvector rot;
		Fmatrix M;
		rot.mul(m->hpb, PI / 180.f);
		M.setHPB(rot.x, rot.y, rot.z);
		M.translate_over(m->pos);
		if (rail != 0.f)
			M.mulB_43(Fmatrix().translate(0.f, 0.f, rail));
		if (LPCSTR v = part_value(part, PROP_MOUNT_ADJUST))
		{
			float a[6];
			int count;
			if (parse_offset(v, a, count))
			{
				Fmatrix A;
				A.setHPB(a[3] * PI / 180.f, a[4] * PI / 180.f, a[5] * PI / 180.f);
				A.translate_over(Fvector().set(a[0], a[1], a[2]));
				M.mulB_43(A);
			}
		}
		out.bone = m->bone;
		out.pos.set(M.c);
		M.getHPB(out.hpb);
		out.hpb.mul(180.f / PI);
		for (Fvector* v : { &out.pos, &out.hpb })
			for (int i = 0; i < 3; ++i)
				if (_abs((*v)[i]) < 1e-5f)
					(*v)[i] = 0.f; // keep -0 and float dust out of logs and comparisons
		for (const shared_str& h : m->hides)
			if (std::find(out.hides.begin(), out.hides.end(), h) == out.hides.end())
				out.hides.push_back(h);
		if (from_mount)
			*from_mount = true;
		return true;
	}

	bool resolve_model(LPCSTR model_or_section, xr_string& out)
	{
		out.clear();
		if (!model_or_section || !*model_or_section)
			return false;
		LPCSTR path = model_or_section;
		if (pSettings->section_exist(model_or_section))
		{
			if (pSettings->line_exist(model_or_section, "visual"))
				path = pSettings->r_string(model_or_section, "visual");
			else if (pSettings->line_exist(model_or_section, "item_visual"))
				path = pSettings->r_string(model_or_section, "item_visual");
			else
				return false;
		}
		string_path buf;
		xr_strcpy(buf, path);
		for (char* c = buf; *c; ++c)
			if (*c == '/')
				*c = '\\';
		const u32 len = xr_strlen(buf);
		if (len > 4 && !stricmp(buf + len - 4, ".ogf"))
			buf[len - 4] = 0;
		string_path file;
		xr_strconcat(file, buf, ".ogf");
		if (!FS.exist("$game_meshes$", file))
			return false;
		out = buf;
		return true;
	}

	const BindBones* model_bones(LPCSTR model_or_section)
	{
		xr_string model;
		if (!resolve_model(model_or_section, model))
		{
			const shared_str key = model_or_section ? model_or_section : "";
			if (g_bind_failed.insert(key).second)
				Msg("! [weapon parts] no model for [%s]: not a mesh path, or a section without visual / item_visual",
					key.c_str());
			return nullptr;
		}
		const shared_str key = model.c_str();
		auto it = g_bind_cache.find(key);
		if (it != g_bind_cache.end())
			return &it->second;
		if (g_bind_failed.find(key) != g_bind_failed.end())
			return nullptr;

		// No HUD flag: the model pool keys on the file name only (see MotionExists, level_script.cpp)
		IRenderVisual* vis = ::Render->model_Create(model.c_str());
		IKinematics* K = vis ? vis->dcast_PKinematics() : nullptr;
		if (!K)
		{
			if (vis)
				::Render->model_Delete(vis);
			g_bind_failed.insert(key);
			Msg("! [weapon parts] [%s] has no skeleton; bind poses need a skinned model", model.c_str());
			return nullptr;
		}

		xr_vector<Fmatrix> matrices;
		K->LL_GetBindTransform(matrices);
		BindBones& bones = g_bind_cache[key];
		bones.reserve(matrices.size());
		for (u16 id = 0; id < u16(matrices.size()); ++id)
		{
			SBindBone b;
			b.name = K->LL_BoneName_dbg(id);
			const u16 parent = K->LL_GetData(id).GetParentID();
			b.parent = parent != BI_NONE ? K->LL_BoneName_dbg(parent) : "";
			b.xform = matrices[id];
			b.pos = b.xform.c;
			b.xform.getHPB(b.hpb);
			b.hpb.mul(180.f / PI);
			bones.push_back(b);
		}
		::Render->model_Delete(vis);
		return &bones;
	}

	const SBindBone* find_bone(const BindBones& bones, LPCSTR name)
	{
		for (const SBindBone& b : bones)
			if (!xr_strcmp(b.name, name))
				return &b;
		return nullptr;
	}
}
