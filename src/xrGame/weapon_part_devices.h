////////////////////////////////////////////////////////////////////////////
//	Module 		: weapon_part_devices.h
//	Description : Lights, lasers and batteries on weapon parts, run by the engine
//	              from section data (WEAPON_ENGINE_PLAN.md 9.1a, change 5d)
////////////////////////////////////////////////////////////////////////////

#pragma once

class CWeapon;
class AttachmentScriptLight;
struct SInstancePart;
class CSE_InstanceRecord;

// Console wpn_part_power: 1 = light and laser parts with needs_power run on their batteries; 0 = always powered
extern int g_wpn_part_power;

// The devices of one gun: every part with the role light or laser, unless its prop script_light = 1 (a script
// drives it through the 4c hooks). On and off are part props, saved with the part: light_on and laser_on, each
// falling back to `on` (both; what older saves and toggle(KIND_ALL) write). A part with both roles switches them
// separately. An NPC's gun follows a rule instead. A part with needs_power = true works while a battery part inside
// it has charge, and drains it while either role is lit.
class CWeaponPartDevices
{
public:
	~CWeaponPartDevices();

	// After the part tree was built or the parts changed: creates, configures and drops devices
	void sync(CWeapon& w);
	// Every frame while the gun is online: on state, power, battery drain, laser beam and dot
	void update(CWeapon& w);
	bool empty() const { return m_devices.empty(); }

	enum EKind { KIND_ALL = 0, KIND_LIGHT = 1, KIND_LASER = 2 };

	// Lit now: switched on (prop or NPC rule) and powered; KIND_ALL: either role. false for a part that isn't a device.
	bool is_lit(u16 id, EKind kind = KIND_ALL) const;
	bool is_powered(u16 id) const;

	// The part is a light or laser the engine runs
	static bool is_device(const SInstancePart& p);
	// The switch for one kind (KIND_ALL: lights and lasers together): every part of the gun with it on when any is
	// off, else all off. Returns the new state; false also when the gun has none.
	static bool toggle(CWeapon& w, EKind kind = KIND_ALL);
	// One part; KIND_ALL: both its roles. false: not a device, or it hasn't the role
	static bool set_on(CWeapon& w, u16 id, bool on, EKind kind = KIND_ALL);
	// Switched on (the prop, not power); KIND_ALL: either role
	static bool switched_on(const SInstancePart& p, EKind kind = KIND_ALL);

private:
	struct SDevice
	{
		u16 id = 0;
		bool light = false;
		bool laser = false;
		bool needs_power = false;
		bool lit = false;              // light lit, applied last frame
		bool laser_lit = false;        // laser lit, applied last frame
		bool powered = true;
		AttachmentScriptLight* lamp = nullptr;
		shared_str light_bone;
		shared_str laser_bone;
		xr_vector<shared_str> beam_bones;
		float laser_range = 100.f;
		Fcolor laser_color;
		bool laser_dot = true;
		bool beam_world = false;      // laser_beam_world: beam surfaces also in third person and on dropped guns
		ref_light dot;
		float drain = 0.f;             // battery charge used and not yet written
	};
	SDevice* find(u16 id);
	const SDevice* find(u16 id) const;
	void release(CWeapon& w, SDevice& d);
	bool owner_rule(CWeapon& w, bool laser); // an NPC's gun: the script rule, else night and combat
	u16 battery_of(const CSE_InstanceRecord& r, u16 id) const;

	xr_vector<SDevice> m_devices;
	u32 m_rule_time = 0;
	int m_rule[2] = { -1, -1 };      // the NPC rule's last answer for lights, lasers; -1: none
};
