////////////////////////////////////////////////////////////////////////////
//	Module 		: part_paint.h
//	Description : Paintjobs: texture replacement on a gun, its parts and loose
//	              part items (WEAPON_ENGINE_PLAN.md 13, change 6b)
////////////////////////////////////////////////////////////////////////////

#pragma once

class IRenderVisual;

namespace part_paint
{
	// A paintjob section:
	//   textures = default_texture:replacement, ...   ; by the texture the model file names, not the sub-mesh
	//   default  = replacement                        ; optional: every other sub-mesh of the object it is put on
	//   shader   = models\weapons                     ; optional: the shader for replaced sub-meshes
	// Replacements whose .dds is missing are dropped (logged once).
	struct SPaint
	{
		xr_vector<std::pair<shared_str, shared_str>> map; // normalised default -> replacement
		shared_str all;                                  // the `default` key
		shared_str shader;
		LPCSTR find(const shared_str& def) const;
	};

	// Cached per section; nullptr when the section is empty or missing (logged once)
	const SPaint* get(const shared_str& section);

	// Lower case, backslashes, no .dds
	shared_str normalise(LPCSTR texture);

	// Paints every sub-mesh of v (13.4): own paintjob (its list, then its `default`), then the holder's list
	// (inherited; its `default` doesn't spread to parts), then the model's own texture. Only changes what differs.
	void apply(IRenderVisual* v, const SPaint* own, const SPaint* inherited);

	// (default texture, current texture) of each sub-mesh, visible ones first
	void textures(IRenderVisual* v, xr_vector<std::pair<shared_str, shared_str>>& out);
}
