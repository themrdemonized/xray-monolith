////////////////////////////////////////////////////////////////////////////
//	Module 		: part_aim.cpp
//	Description : Aim from the mount chain (WEAPON_ENGINE_PLAN.md 9.2, W8)
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "part_aim.h"
#include "weapon_parts.h"
#include "../xrServerEntities/InstanceRecord.h"

namespace part_aim
{
	// Bones a sight's mesh is looked for in when its section names no aim_bone: a dot's aim point, else the glass
	static LPCSTR const AIM_BONES[] = { "aim_point", "lens" };
	static LPCSTR const SECONDARY_BONE = "secondary_aim";
	static const float CANT_EPS = 0.5f * PI / 180.f; // less lean than this is an upright sight

	static void parse3(LPCSTR s, Fvector& v)
	{
		v.set(0.f, 0.f, 0.f);
		if (s)
			sscanf(s, " %f , %f , %f", &v.x, &v.y, &v.z);
	}

	void parse_transform(LPCSTR value, Fvector& pos, Fvector& rot)
	{
		pos.set(0.f, 0.f, 0.f);
		rot.set(0.f, 0.f, 0.f);
		if (!value)
			return;
		const char* bar = strchr(value, '|');
		if (!bar)
		{
			parse3(value, pos);
			return;
		}
		xr_string a(value, bar - value);
		parse3(a.c_str(), pos);
		parse3(bar + 1, rot);
	}

	// A part's value: its prop, else its section's key
	static LPCSTR value_of(const CSE_InstanceRecord& r, const SInstancePart& p, LPCSTR key)
	{
		if (LPCSTR v = r.get_part_prop(p.id, key))
			return *v ? v : nullptr;
		if (p.section.size() && pSettings->section_exist(p.section) && pSettings->line_exist(p.section, key))
			return pSettings->r_string(p.section, key);
		return nullptr;
	}

	static Fmatrix offset_matrix(const Fvector& pos, const Fvector& hpb_deg)
	{
		Fvector r = hpb_deg;
		r.mul(PI / 180.f);
		Fmatrix m;
		m.setHPB(r.x, r.y, r.z);
		m.translate_over(pos);
		return m;
	}

	// The frame a drawn part sits in on the gun (gun model bind space), as the tree draws it in its bind pose
	static bool part_frame(const CWeaponPartTree& tree, const CWeaponPartTree::SNode& node, LPCSTR gun_model, Fmatrix& out)
	{
		xr_vector<const CWeaponPartTree::SNode*> chain;
		for (const CWeaponPartTree::SNode* n = &node; n;)
		{
			if (!n->att)
				return false;
			chain.push_back(n);
			const CWeaponPartTree::SNode* up = nullptr;
			if (n->parent)
				for (const CWeaponPartTree::SNode& c : tree.nodes())
					if (c.id == n->parent)
						up = &c;
			if (n->parent && !up)
				return false;
			n = up;
		}
		std::reverse(chain.begin(), chain.end());

		Fmatrix m;
		m.identity();
		LPCSTR model = gun_model;
		for (const CWeaponPartTree::SNode* n : chain)
		{
			const weapon_parts::BindBones* bones = weapon_parts::model_bones(model);
			const weapon_parts::SBindBone* b = bones ? weapon_parts::find_bone(*bones, n->bone.c_str()) : nullptr;
			if (!b)
				return false;
			m.mulB_43(b->xform);
			m.mulB_43(offset_matrix(n->pos, n->hpb));
			model = n->model.c_str();
		}
		out = m;
		return true;
	}

	// The aim bone of a sight's mesh: its aim_bone, else aim_point, else lens
	static const weapon_parts::SBindBone* aim_bone(const CSE_InstanceRecord& r, const SInstancePart& p, const weapon_parts::BindBones& bones)
	{
		if (LPCSTR named = value_of(r, p, "aim_bone"))
			return weapon_parts::find_bone(bones, named);
		for (LPCSTR name : AIM_BONES)
			if (const weapon_parts::SBindBone* b = weapon_parts::find_bone(bones, name))
				return b;
		return nullptr;
	}

	struct SFound
	{
		SSight s;
		u32 order = 0;
		u32 depth = 0;
	};

	static void place(const Fmatrix& frame, const weapon_parts::SBindBone& b, SSight& s)
	{
		frame.transform_tiny(s.point, b.pos);
		// The lean: the sight's up axis seen down the bore
		const float a = atan2f(frame.j.x, frame.j.y);
		s.lean = _abs(a) < CANT_EPS ? 0.f : a;
	}

	void resolve(const CWeaponPartTree& tree, const CSE_InstanceRecord& record, LPCSTR gun_section, LPCSTR gun_model, SAim& out)
	{
		out = SAim();
		if (!gun_section || !gun_model || record.is_opaque())
			return;
		LPCSTR key = pSettings->line_exist(gun_section, "part_sight_line") ? "part_sight_line"
			: pSettings->line_exist(gun_section, "mw_sight_line") ? "mw_sight_line" : nullptr;
		if (!key)
			return;
		Fvector line;
		parse3(pSettings->r_string(gun_section, key), line);
		out.line.set(line.x, line.y);

		// The sights: parts with the sight role or an aim_bone of their own, drawn, whose mesh has an aim bone
		xr_vector<SFound> found;
		u32 order = 0;
		for (const CWeaponPartTree::SNode& n : tree.nodes())
		{
			++order;
			const SInstancePart* p = record.find_part(n.id);
			if (!n.att || !p || !(weapon_parts::has_role(*p, "sight") || value_of(record, *p, "aim_bone")))
				continue;
			const weapon_parts::BindBones* bones = weapon_parts::model_bones(n.model.c_str());
			const weapon_parts::SBindBone* b = bones ? aim_bone(record, *p, *bones) : nullptr;
			Fmatrix frame;
			if (!b || !part_frame(tree, n, gun_model, frame))
				continue;
			SFound f;
			f.s.valid = true;
			f.s.id = n.id;
			f.s.bone = b->name;
			place(frame, *b, f.s);
			parse_transform(value_of(record, *p, "aim_adjust"), f.s.adj_pos, f.s.adj_rot);
			f.order = order;
			for (u16 up = p->parent; up; ++f.depth)
			{
				const SInstancePart* q = record.find_part(up);
				up = q ? q->parent : 0;
			}
			found.push_back(f);
		}
		if (found.empty())
			return;

		// Upright sights first (a canted one is the alternative aim, as in 3DSS), then the fewest mounts deep, then
		// the tree's order. An active_sight set by script that names one of them is the main sight.
		std::stable_sort(found.begin(), found.end(), [](const SFound& a, const SFound& b) {
			const bool ca = a.s.lean != 0.f, cb = b.s.lean != 0.f;
			if (ca != cb)
				return !ca;
			if (a.depth != b.depth)
				return a.depth < b.depth;
			return a.order < b.order;
		});
		if (LPCSTR active = record.get_override("active_sight"))
		{
			const u16 want = u16(atoi(active));
			for (size_t i = 1; i < found.size(); ++i)
				if (found[i].s.id == want)
				{
					std::swap(found[0], found[i]);
					break;
				}
		}

		out.valid = true;
		out.main = found[0].s;
		if (found.size() > 1)
			out.alt = found[1].s;
		else
		{
			// The main sight's own secondary_aim bone: backup irons, or a dot on a scope body
			const CWeaponPartTree::SNode* node = nullptr;
			for (const CWeaponPartTree::SNode& n : tree.nodes())
				if (n.id == out.main.id)
					node = &n;
			const weapon_parts::BindBones* bones = node ? weapon_parts::model_bones(node->model.c_str()) : nullptr;
			const weapon_parts::SBindBone* b = bones ? weapon_parts::find_bone(*bones, SECONDARY_BONE) : nullptr;
			Fmatrix frame;
			const SInstancePart* p = record.find_part(out.main.id);
			if (b && p && part_frame(tree, *node, gun_model, frame))
			{
				out.alt.valid = true;
				out.alt.id = out.main.id;
				out.alt.bone = b->name;
				out.alt.secondary = true;
				place(frame, *b, out.alt);
				LPCSTR adj = value_of(record, *p, "secondary_aim_adjust");
				parse_transform(adj ? adj : value_of(record, *p, "aim_adjust"), out.alt.adj_pos, out.alt.adj_rot);
			}
			else
				out.alt = out.main;
		}
	}

	// The engine rolls the hands about the eye and then adds the aim position, so a gun point q shows at
	// R (q + t) + aim, where t is the gun's offset from the eye; the section's aim centres the sight line, so
	// t = -base - line. Centring the sight's point p rolled by its lean: aim = -R (p - line - base). Upright this is
	// base + line - p, the plain sideways and height shift. The forward value can't be worked out: it is the
	// section's, plus aim_adjust.
	void aim_of(const SAim& aim, const SSight& s, const Fvector& base_pos, const Fvector& base_rot, Fvector& pos, Fvector& rot)
	{
		const float c = _cos(s.lean), sn = _sin(s.lean);
		const float vx = s.point.x - aim.line.x - base_pos.x;
		const float vy = s.point.y - aim.line.y - base_pos.y;
		pos.x = -(vx * c - vy * sn) + s.adj_pos.x;
		pos.y = -(vx * sn + vy * c) + s.adj_pos.y;
		pos.z = base_pos.z + s.adj_pos.z;
		rot.set(base_rot.x + s.adj_rot.x, base_rot.y + s.adj_rot.y, base_rot.z + s.adj_rot.z + s.lean);
	}
}
