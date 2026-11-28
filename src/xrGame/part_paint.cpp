////////////////////////////////////////////////////////////////////////////
//	Module 		: part_paint.cpp
//	Description : Paintjobs (WEAPON_ENGINE_PLAN.md 13, change 6b)
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "part_paint.h"
#include "../Include/xrRender/RenderVisual.h"

namespace part_paint
{
	shared_str normalise(LPCSTR texture)
	{
		if (!texture || !*texture)
			return shared_str();
		string_path buf;
		xr_strcpy(buf, texture);
		for (char* c = buf; *c; ++c)
			*c = *c == '/' ? '\\' : char(tolower(*c));
		const size_t n = xr_strlen(buf);
		if (n > 4 && !xr_strcmp(buf + n - 4, ".dds"))
			buf[n - 4] = 0;
		return shared_str(_Trim(buf));
	}

	LPCSTR SPaint::find(const shared_str& def) const
	{
		for (const auto& e : map)
			if (e.first == def)
				return e.second.c_str();
		return nullptr;
	}

	static bool texture_exists(const shared_str& t)
	{
		string_path fn;
		return t.size() && FS.exist(fn, "$game_textures$", t.c_str(), ".dds");
	}

	const SPaint* get(const shared_str& section)
	{
		static xr_map<shared_str, SPaint*> cache;
		if (!section.size())
			return nullptr;
		auto it = cache.find(section);
		if (it != cache.end())
			return it->second;

		SPaint* p = nullptr;
		if (!pSettings->section_exist(section))
			Msg("! [paintjob] no paintjob section [%s]", section.c_str());
		else
		{
			p = xr_new<SPaint>();
			if (pSettings->line_exist(section, "textures"))
			{
				LPCSTR list = pSettings->r_string(section, "textures");
				string_path item;
				for (int i = 0, n = _GetItemCount(list); i < n; ++i)
				{
					_GetItem(list, i, item);
					char* colon = strchr(item, ':');
					if (!colon)
					{
						Msg("! [paintjob] [%s] textures: '%s' is not default:replacement", section.c_str(), item);
						continue;
					}
					*colon = 0;
					const shared_str from = normalise(item), to = normalise(colon + 1);
					if (!texture_exists(to))
					{
						Msg("! [paintjob] [%s] texture %s.dds not found; %s keeps its own", section.c_str(), to.c_str(), from.c_str());
						continue;
					}
					p->map.push_back({ from, to });
				}
			}
			if (pSettings->line_exist(section, "default"))
			{
				p->all = normalise(pSettings->r_string(section, "default"));
				if (!texture_exists(p->all))
				{
					Msg("! [paintjob] [%s] default texture %s.dds not found", section.c_str(), p->all.c_str());
					p->all = nullptr;
				}
			}
			if (pSettings->line_exist(section, "shader"))
				p->shader = pSettings->r_string(section, "shader");
		}
		cache[section] = p;
		return p;
	}

	template <typename F>
	static void for_each_mesh(IRenderVisual* v, F&& f)
	{
		if (!v)
			return;
		xr_vector<IRenderVisual*>* vis = v->get_children();
		xr_vector<IRenderVisual*>* hidden = v->get_children_invisible();
		if (!vis && !hidden)
		{
			f(v);
			return;
		}
		if (vis)
			for (IRenderVisual* c : *vis)
				f(c);
		if (hidden)
			for (IRenderVisual* c : *hidden)
				f(c);
	}

	void apply(IRenderVisual* v, const SPaint* own, const SPaint* inherited)
	{
		if (!own && !inherited)
		{
			for_each_mesh(v, [](IRenderVisual* m) { m->ResetShaderTexture(); }); // cheap when nothing was painted
			return;
		}
		for_each_mesh(v, [&](IRenderVisual* m) {
			const shared_str def = normalise(m->getDebugTextureDef());
			if (!def.size())
				return;
			LPCSTR target = nullptr;
			const SPaint* by = nullptr;
			if (own && (target = own->find(def)) != nullptr)
				by = own;
			else if (own && own->all.size())
			{
				target = own->all.c_str();
				by = own;
			}
			else if (inherited && (target = inherited->find(def)) != nullptr)
				by = inherited;

			if (!target)
			{
				m->ResetShaderTexture(); // does nothing when the defaults are on
				return;
			}
			LPCSTR shader = by->shader.size() ? by->shader.c_str() : m->getDebugShaderDef();
			const bool same_tex = normalise(m->getDebugTexture()) == shared_str(target);
			const bool same_shader = !xr_strcmp(m->getDebugShader(), shader);
			if (!same_tex || !same_shader)
				m->SetShaderTexture(shader, target);
		});
	}

	void textures(IRenderVisual* v, xr_vector<std::pair<shared_str, shared_str>>& out)
	{
		out.clear();
		for_each_mesh(v, [&](IRenderVisual* m) {
			out.push_back({ normalise(m->getDebugTextureDef()), normalise(m->getDebugTexture()) });
		});
	}
}
