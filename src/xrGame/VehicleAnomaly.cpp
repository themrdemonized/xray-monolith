#include "stdafx.h"
#include "VehicleAnomaly.h"
#include "CustomZone.h"
#include "Car.h"

// Vehicle anomaly events: see VehicleAnomaly.h. The registry holds only what a script registered; it is process-wide
// and emptied at every script engine start (reset), so a game started without the registering script runs stock.

namespace vehicle_anomaly
{
namespace
{
bool g_active = false;
float g_scale = 1.f;
u32 g_rearm_ms = 0;
u32 g_generation = 1;
xr_vector<SRule> g_rules;

SRule* rule_by_name(LPCSTR section)
{
	if (!section || !section[0]) return nullptr;
	for (SRule& r : g_rules)
		if (!xr_strcmp(*r.section, section)) return &r;
	return nullptr;
}

struct SKey
{
	LPCSTR name;
	float SRule::* member;
};

const SKey keys[] = {
	{"pull_dv", &SRule::pull_dv}, {"pull_up", &SRule::pull_up}, {"pull_from", &SRule::pull_from},
	{"core_dv", &SRule::core_dv}, {"core_up", &SRule::core_up}, {"core_from", &SRule::core_from},
	{"push_dv", &SRule::push_dv}, {"push_up", &SRule::push_up}, {"push_offset", &SRule::push_offset},
	{"push_from", &SRule::push_from}, {"throw_dv", &SRule::throw_dv}, {"throw_up", &SRule::throw_up},
	{"throw_from", &SRule::throw_from}, {"body_reach", &SRule::body_reach},
	{"mass_reference", &SRule::mass_reference}, {"mass_exponent", &SRule::mass_exponent},
	{"mass_response_min", &SRule::mass_response_min}, {"mass_response_max", &SRule::mass_response_max},
};

CCar* owned_car(CObject* obj)
{
	if (!g_active || !obj || obj->getDestroy()) return nullptr;
	CCar* car = smart_cast<CCar*>(obj);
	return car && car->IsHandlingEnabled() && car->PPhysicsShell() ? car : nullptr;
}

// the zone's centre and the car's relative power in it (0 at the edge of its effective radius .. 1 at the centre),
// from the car's centre of mass less body_reach of its radius
float relative_power(CCustomZone* zone, CCar* car, const SRule& r, Fvector& centre)
{
	zone->Center(centre);
	Fvector com = car->Position();
	car->HandlingMassCentre(com);
	float d = _max(com.distance_to(centre) - clampr(r.body_reach, 0.f, 1.f) * car->Radius(), 0.f);
	return zone->RelativePower(d, zone->Radius());
}

// fires kind once: marks it spent for the visit even when its strength is zero (the registry still owns it)
void fire(CCustomZone* zone, CCar* car, u8& done, const SRule& r, u8 kind, const Fvector& centre, float rel)
{
	done |= kind;
	car->HandlingAnomalyEvent(zone, r, kind, centre, rel);
}
} // namespace

bool owns(CObject* obj)
{
	return owned_car(obj) != nullptr;
}

const SRule* find(const shared_str& section)
{
	if (!g_active) return nullptr;
	for (const SRule& r : g_rules)
		if (r.section == section) return &r;
	return nullptr;
}

u32 generation() { return g_generation; }
float scale() { return g_scale; }
u32 rearm_delay_ms() { return g_rearm_ms; }

void field_event(CCustomZone* zone, CObject* obj, u8& done, const SRule& r)
{
	const u8 open = r.events & kField & ~done;
	if (!open) return;
	CCar* car = owned_car(obj);
	if (!car) return;
	Fvector centre;
	const float rel = relative_power(zone, car, r, centre);
	if (rel <= 0.f) return;
	if ((open & kPull) && rel >= r.pull_from) fire(zone, car, done, r, kPull, centre, rel);
	if ((open & kCore) && rel >= r.core_from) fire(zone, car, done, r, kCore, centre, rel);
}

void burst_event(CCustomZone* zone, CObject* obj, u8& done, const SRule& r)
{
	const u8 open = r.events & kBurst & ~done;
	if (!open) return;
	CCar* car = owned_car(obj);
	if (!car) return;
	Fvector centre;
	const float rel = relative_power(zone, car, r, centre);
	if (rel <= 0.f) return;
	if ((open & kPush) && rel >= r.push_from) fire(zone, car, done, r, kPush, centre, rel);
	if ((open & kThrow) && rel >= r.throw_from) fire(zone, car, done, r, kThrow, centre, rel);
}

bool fire_event(CCustomZone* zone, CObject* obj, u8& done, const SRule& r, u8 kind, float severity)
{
	if (!(r.events & kind) || (done & kind)) return false;
	CCar* car = owned_car(obj);
	if (!car) return false;
	Fvector centre;
	const float rel = relative_power(zone, car, r, centre);
	fire(zone, car, done, r, kind, centre, severity < 0.f ? rel : clampr(severity, 0.f, 1.f));
	return true;
}

void reset()
{
	g_active = false;
	g_scale = 1.f;
	g_rearm_ms = 0;
	g_rules.clear();
	++g_generation;
}

void clear()
{
	g_rules.clear();
	++g_generation;
}

bool add(LPCSTR section, LPCSTR profile)
{
	if (!section || !section[0]) return false;
	SRule* r = rule_by_name(section);
	if (!r)
	{
		g_rules.push_back(SRule());
		r = &g_rules.back();
	}
	*r = SRule();
	r->section = section;
	r->profile = profile ? profile : "";
	++g_generation;
	return true;
}

bool set(LPCSTR section, LPCSTR key, float value)
{
	SRule* r = rule_by_name(section);
	if (!r || !key || !_valid(value)) return false;
	if (!xr_strcmp(key, "events"))
	{
		r->events = u8(iFloor(value + 0.5f)) & (kField | kBurst);
		return true;
	}
	for (const SKey& k : keys)
		if (!xr_strcmp(key, k.name))
		{
			r->*k.member = value;
			return true;
		}
	return false;
}

bool remove(LPCSTR section)
{
	for (u32 i = 0; i < g_rules.size(); ++i)
		if (section && !xr_strcmp(*g_rules[i].section, section))
		{
			g_rules.erase(g_rules.begin() + i);
			++g_generation;
			return true;
		}
	return false;
}

void set_active(bool active)
{
	if (g_active == active) return;
	g_active = active;
	++g_generation;
}

bool is_active() { return g_active; }

bool set_global(LPCSTR key, float value)
{
	if (!key || !_valid(value) || value < 0.f) return false;
	if (!xr_strcmp(key, "scale"))
	{
		g_scale = value;
		return true;
	}
	if (!xr_strcmp(key, "rearm_delay"))
	{
		g_rearm_ms = iFloor(_min(value, 60.f) * 1000.f);
		return true;
	}
	return false;
}

u32 count() { return g_rules.size(); }

u8 kind_bit(LPCSTR name)
{
	if (!name) return 0;
	if (!xr_strcmp(name, "pull")) return kPull;
	if (!xr_strcmp(name, "core")) return kCore;
	if (!xr_strcmp(name, "push")) return kPush;
	if (!xr_strcmp(name, "throw")) return kThrow;
	return 0;
}
} // namespace vehicle_anomaly
