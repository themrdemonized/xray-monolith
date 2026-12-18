#pragma once

// Vehicle anomaly events (S9.3): an engine capability that scripts switch on. The engine knows zones, cars, zone
// membership and physics; which anomaly sections may move a car, and how, is registered by a script (Vehicle Handling
// Overhaul's vho_anomalies.script reads it from vho_anomalies.ltx). Without such a script nothing changes.
//
// Inactive (the default, and again at every script engine start): every anomaly treats every car as stock.
// Active: anomalies give a car with the handling overhaul no momentum of their own. Their hits keep their damage but
// carry no impulse, gravitational pulls, telekinetic lifting and gravity removal skip it. Only a zone whose exact
// section is registered moves it, by impulse events, each kind at most once per visit (a visit is the zone's own
// membership of the car, from its collision shape; a car back in within rearm_delay of leaving continues its visit).
// A registered section with zero strength gives zero impulse; it never falls back to the stock force. Explosion hits
// (minefields) are explosions and stay physical.
//
// Event kinds and their triggers, the same for every zone class:
//   pull  - the car's centre of mass (less body_reach of its radius) reaches relative power pull_from: toward the
//           centre, pull_dv x (0.5 + 0.5 x relative power);
//   core  - it reaches core_from: toward the centre, core_dv;
//   push  - the zone bursts (its blowout explosion time) with the car inside at relative power push_from or more: away
//           from the centre, push_dv x relative power, applied off the centre of mass (push_offset);
//   throw - the same moment and test with throw_from: away from the centre, throw_dv x relative power.
// A burst skips a car the zone ignores, as its own hit would. Each velocity change is in m/s for a car of
// mass_reference kg, x clamp((mass_reference / mass) ^ mass_exponent, mass_response_min, mass_response_max) for this
// one (mass: the car's real_mass, else its physics mass), x the global scale. The impulse is that velocity change x
// the physics mass, added to the car's motion; the car's speed plays no part.
// Zones that do not use the stock blowout timing (CCustomZone::UpdateBlowout) give no push or throw by themselves; a
// script can fire any kind for a car inside a zone with vehicle_anomaly.fire.

class CObject;
class CCustomZone;

namespace vehicle_anomaly
{
enum : u8
{
	kPull = 1,
	kCore = 2,
	kPush = 4,
	kThrow = 8,
	kField = kPull | kCore,
	kBurst = kPush | kThrow
};

// one registered anomaly section. Every value is set by script; nothing has a gameplay default here.
struct SRule
{
	shared_str section; // the exact anomaly section
	shared_str profile; // the script's name for its behaviour (logged)
	u8 events = 0; // k* bits
	float pull_dv = 0.f, pull_up = 0.f, pull_from = 0.f;
	float core_dv = 0.f, core_up = 0.f, core_from = 0.f;
	float push_dv = 0.f, push_up = 0.f, push_offset = 0.f, push_from = 0.f;
	float throw_dv = 0.f, throw_up = 0.f, throw_from = 0.f;
	float body_reach = 0.f; // share of the car's radius taken off its distance to the centre
	float mass_reference = 0.f, mass_exponent = 0.f, mass_response_min = 0.f, mass_response_max = 0.f;
};

// active, and obj is a car with the handling overhaul on: anomalies give it no momentum but registered events
bool owns(CObject* obj);
// the registered rule for a zone section, nullptr when inactive or not registered
const SRule* find(const shared_str& section);
// changes with every change of the registry or its state (zones cache their rule against it)
u32 generation();
float scale(); // global multiplier of every velocity change
u32 rearm_delay_ms(); // a car back in a zone within this long of leaving continues its visit

// zone side: the events a car inside zone may get now. done: the visit's spent k* bits
void field_event(CCustomZone* zone, CObject* obj, u8& done, const SRule& r);
void burst_event(CCustomZone* zone, CObject* obj, u8& done, const SRule& r);
// one kind for a car inside zone, from script; severity below 0 = from the car's distance. True when it fired.
bool fire_event(CCustomZone* zone, CObject* obj, u8& done, const SRule& r, u8 kind, float severity);

// script interface (exported as the vehicle_anomaly namespace in CarScript.cpp)
void reset(); // inactive, no rules: called at every script engine start, so no state outlives the scripts that set it
void clear();
bool add(LPCSTR section, LPCSTR profile);
bool set(LPCSTR section, LPCSTR key, float value);
bool remove(LPCSTR section);
void set_active(bool active);
bool is_active();
bool set_global(LPCSTR key, float value);
u32 count();
u8 kind_bit(LPCSTR name); // "pull", "core", "push", "throw"; 0 otherwise
}
