////////////////////////////////////////////////////////////////////////////
//	Module 		: weapon_part_tree.h
//	Description : The parts of one weapon, drawn by the engine from the placement
//	              the script resolver stores in the record (WEAPON_ENGINE_PLAN.md 8.2, change 4b)
////////////////////////////////////////////////////////////////////////////

#pragma once

class CSE_InstanceRecord;
class script_attachment;
class IKinematics;
class CGameObject;
class AttachmentScriptLight;

// One tree per weapon, built from the record's parts. Each part is a script_attachment owned by the tree (not
// in the object's script attachment list, so scripts can't remove it). The same tree is drawn in the world
// pass (the gun's XFORM) and in the HUD pass (the HUD item transform): the transform is set again right
// before each draw, and the renderer copies it at insert time, so both views in one frame are correct.
class CWeaponPartTree
{
public:
	struct SNode
	{
		u16 id = 0;
		u16 parent = 0;                // part id, 0 = the gun
		shared_str section;
		shared_str model;
		shared_str bone;               // on the parent model
		script_attachment* att = nullptr; // nullptr: not drawn, see reason
		xr_vector<shared_str> hides;   // gun bones hidden while this part is drawn (4c)
		xr_string reason;
		xr_string key;                 // the placement props it was built from (4d)
		xr_string visual_prop;         // the visual prop it was built with (4d)
		Fvector pos = { 0.f, 0.f, 0.f }; // where it is drawn, in its bone's frame (8.4: worked out from its mount)
		Fvector hpb = { 0.f, 0.f, 0.f }; // degrees
		bool from_mount = false;       // placed by its mount (8.4), not by bone props
	};

	~CWeaponPartTree();

	// Rebuilds every attachment from the record. gun: the gun's kinematics, to check root bones. owner: for log lines.
	// holder: the weapon, whose physics shell takes the parts' collision while the gun lies in the world (4c).
	// item_section: the gun's section, whose part_mounts place parts without bone props (8.4)
	void build(const CSE_InstanceRecord& record, IKinematics* gun, LPCSTR owner, CGameObject* holder, LPCSTR item_section);
	void clear();

	// The holder's physics shell was created (true) or is about to go (false): add or remove the parts' collision
	void shell(bool create);

	// The gun bones that drawn parts hide, sorted, no repeats
	void hidden_bones(xr_vector<shared_str>& out) const;

	// Draws the parts on a model drawn with xform (the world visual, or the shared model in the HUD pass)
	void render(IKinematics* model, const Fmatrix& xform);

	const xr_vector<SNode>& nodes() const { return m_nodes; }
	u32 drawn() const;

	// 4d: the placement-only short path. When the record has the same parts as the tree (ids, parents,
	// sections) and only placement props of drawn parts changed (bone, offset, hides; not visual), moves the
	// attachments in place and returns true. Anything else returns false and changes nothing: rebuild.
	bool update_placement(const CSE_InstanceRecord& record, IKinematics* gun, LPCSTR item_section);

	u32 builds() const { return m_builds; }
	u32 moves() const { return m_moves; }

	// ---- script hooks (4c, WEAPON_ENGINE_PLAN.md 8.2). Kept per part id across rebuilds, dropped with the tree
	// and when the part leaves the record. Not saved: scripts set them again after a load.
	enum EView { VIEW_BOTH = 0, VIEW_HUD = 1, VIEW_WORLD = 2 };

	// Hides or shows a bone of a part while the gun is in the given view (HUD = first person). false: no such part
	bool set_bone_visible(u16 id, LPCSTR bone, bool visible, EView view);
	// Applies the bone visibility of the current view; cheap when nothing changed
	void apply_view(bool hud);
	// W8 aim hides: bones of one part hidden in the HUD view while the player aims through it, on top of the
	// script hides. id 0 or no bones: none. Cheap when nothing changed.
	void set_aim_hidden(u16 id, const xr_vector<shared_str>& bones);

	// Hands a light to a part. lua_ref is a registry reference that keeps the script's light alive; the tree
	// releases it when the light is detached or replaced, the part goes, or the tree is destroyed.
	// lua_ref > 0: the light is a script's, kept alive in registry[PART_LIGHTS_KEY][light] until released here
	bool attach_light(u16 id, AttachmentScriptLight* light, int lua_ref, LPCSTR bone);
	static LPCSTR const PART_LIGHTS_KEY;
	bool detach_light(u16 id);
	// 5d: the light given to a part (by a script or the engine's devices), and whether its attachment carries it now
	AttachmentScriptLight* light_of(u16 id) const;
	bool light_attached(u16 id) const;
	bool has_node(u16 id) const { return find(id) != nullptr; }

	// A drawn part's bone (or its origin when bone is empty) in world space, for a gun model drawn with gun_xform
	bool part_xform(u16 id, LPCSTR bone, IKinematics* gun, const Fmatrix& gun_xform, Fmatrix& out) const;

private:
	struct SOverride
	{
		xr_vector<shared_str> hidden[3]; // by EView
		xr_vector<shared_str> touched;   // every bone ever named, shown again when no list hides it
		xr_vector<shared_str> aim;       // hidden in the HUD view while aiming through the part (set_aim_hidden)
		AttachmentScriptLight* light = nullptr;
		int light_ref = -2;              // LUA_NOREF
		shared_str light_bone;
	};

	const SNode* find(u16 id) const;
	void release_light(SOverride& o);
	void hook_up(SNode& n);               // gives a freshly built part its light

	xr_vector<SNode> m_nodes;      // parents before children
	u32 m_last_update_frame = 0;
	xr_map<u16, SOverride> m_overrides;
	int m_view = -1;               // the view whose bone visibility is applied; -1: apply again
	u32 m_builds = 0;              // full builds and in-place moves, for tests and debugging
	u32 m_moves = 0;
};
