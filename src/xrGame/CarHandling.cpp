#include "stdafx.h"
#include "alife_space.h"
#include "hit.h"
#include "PHDestroyable.h"
#include "car.h"
#include "Actor.h"
#include "xr_level_controller.h"
#include "../xrEngine/xr_input.h"
#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/bone.h"
#include "../xrphysics/ExtendedGeom.h"
#include "../xrEngine/gamemtllib.h"
#include "CustomZone.h"
#include "CarPush.h"
#include "VehicleAnomaly.h"
#include "level.h"
#include "../3rd party/ode/include/ode/mass.h"
#include "../xrPhysics/Geometry.h"
#include "ai/stalker/ai_stalker.h"
#include "CharacterPhysicsSupport.h"
#include "PHMovementControl.h"
#include "ai_space.h"
#include "script_engine.h"
#include "script_game_object.h"
#include "UIGameCustom.h"
#include <ctime>

// Vehicle Handling Overhaul. Replaces the stock velocity-motor drive with an engine -> auto clutch -> gearbox ->
// wheels torque model, plus speed-sensitive steering, tuned suspension, tyre slip and surface grip.
// Everything here is inactive unless m_vho.enabled; the stock code paths stay untouched otherwise.
// Design and parameter reference: docs/vehicles/03-vehicle-handling-overhaul.md

// the physics island this shell was stepped in: solver used (1 dWorldStep, 0 dWorldQuickStep), joints and bodies
void ph_island_debug(CPhysicsShell* shell, int& exact, int& nj, int& nb);

namespace
{
const float RPM_TO_RAD = 2.f * PI / 60.f;
// hinge2 suspension constants from xrPhysics/PHJoint.cpp; joint SD factors are relative to these
const float HINGE2_SPRING = 20000.f;
const float HINGE2_DAMPING = 1000.f;
const float BRAKE_UNIT = 100000.f; // stock brake torque scale (SWheelBreak::Break)

// Handling trace file format. Raise it whenever a column is added, removed, renamed or changes meaning, so a
// parser can tell traces apart.
const u32 VHO_TRACE_SCHEMA = 5; // 2: the test input and its mode column are gone; 3: w*_mu2 (friction across the tyre), yaw_assist flag;
                                // 4: solver and island, position, yaw assist detail, per-wheel patch velocity, solved contact force, slip1, normal
// 5: steering demand, limits, feedback and last rendered wheel and hands.
const u32 TRACE_COOLDOWN_STEPS = 500; // per event type, after an automatic trace was latched
const u32 TRACE_LOCK_CLEAR_STEPS = 50; // a wheel lock must clear this long before it can latch another trace
const u32 TRACE_MAX_AUTO = 40; // automatic traces per car and session

// handling trace: state of one step (SHandlingState::dbg_flags)
enum
{
	TF_LOCKED = 1 << 0, TF_STRICT = 1 << 1, TF_BRAKING = 1 << 2, TF_OPEN = 1 << 3, TF_SHIFTING = 1 << 4,
	TF_REV_FREE = 1 << 5, TF_LUGGING = 1 << 6, TF_DECLUTCHED = 1 << 7, TF_NEUTRAL = 1 << 8, TF_PEDAL = 1 << 9,
	TF_ENGINE_ON = 1 << 10, TF_CLUTCH_MODE = 1 << 11, TF_AUTOMATIC = 1 << 12, TF_HAND = 1 << 13,
	TF_GROUNDED = 1 << 14, TF_LOCK_CENTRE = 1 << 15, TF_LOCK_AXLES = 1 << 16, TF_ENGAGING = 1 << 17,
	TF_HIGH_GEAR = 1 << 18, TF_AGAINST = 1 << 19, TF_CENTRE_HELD = 1 << 20, TF_YAW_ASSIST = 1 << 21, TF_PARK = 1 << 22
};
const LPCSTR g_trace_flag_names[] = { "locked", "strict", "braking", "open", "shifting", "rev_free", "lugging",
	"declutched", "neutral", "pedal", "engine_on", "clutch_mode", "automatic", "hand", "grounded", "lock_centre",
	"lock_axles", "engaging", "high_gear", "against", "centre_held", "yaw_assist", "park" };

struct SHandlingParamInfo
{
	LPCSTR name;
	float CCar::SHandlingParams::* member;
};

const SHandlingParamInfo g_vho_params[] = {
#define VHO_INFO(name, def) {#name, &CCar::SHandlingParams::name},
	VHO_PARAM_LIST(VHO_INFO)
#undef VHO_INFO
};

const SHandlingParamInfo* find_param(LPCSTR name)
{
	if (!name) return NULL;
	for (const SHandlingParamInfo& i : g_vho_params)
		if (!xr_strcmp(i.name, name)) return &i;
	return NULL;
}

IC float approach(float cur, float target, float up_rate, float down_rate, float dt)
{
	if (target > cur) return _min(target, cur + up_rate * dt);
	return _max(target, cur - down_rate * dt);
}

IC float smoothstep01(float x)
{
	clamp(x, 0.f, 1.f);
	return x * x * (3.f - 2.f * x);
}
}

bool vho_lua_allows(LPCSTR section)
{
	if (!section || !*section) return false;
	lua_State* L = ai().script_engine().lua();
	if (!L) return false;

	// Read the registered hook directly. A vehicle spawn must not auto-load the mod.
	lua_pushliteral(L, "CCar__VHOAllows");
	lua_rawget(L, LUA_GLOBALSINDEX);
	bool allowed = false;
	if (lua_isfunction(L, -1))
	{
		lua_pushstring(L, section);
		if (lua_pcall(L, 1, 1, 0) == 0)
			allowed = lua_isboolean(L, -1) && lua_toboolean(L, -1);
	}
	lua_pop(L, 1);
	return allowed;
}

LPCSTR vho_engine_stage()
{
	static const bool reported = [] {
		string_path exe = "?";
		GetModuleFileNameA(nullptr, exe, sizeof(exe));
		WIN32_FILE_ATTRIBUTE_DATA file = {};
		SYSTEMTIME stamp = {};
		u64 size = 0;
		if (GetFileAttributesExA(exe, GetFileExInfoStandard, &file))
		{
			FileTimeToSystemTime(&file.ftLastWriteTime, &stamp);
			size = (u64(file.nFileSizeHigh) << 32) | file.nFileSizeLow;
		}
		Msg("[VHO] engine_stage=S17 wheel_mass_api=yes suspension_travel_api=yes manual_parking=yes water_drag=yes low_steps=yes; exe %s, %llu bytes, written "
			"%04u-%02u-%02u %02u:%02u:%02u UTC; CarHandling.cpp compiled %s %s",
			exe, size, stamp.wYear, stamp.wMonth, stamp.wDay, stamp.wHour, stamp.wMinute, stamp.wSecond, __DATE__, __TIME__);
		return true;
	}();
	return "S17";
}

CCar::SHandlingParams::SHandlingParams()
{
#define VHO_DEFAULT(name, def) name = def;
	VHO_PARAM_LIST(VHO_DEFAULT)
#undef VHO_DEFAULT
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// setup

void CCar::HandlingResetState()
{
	SHandlingState& S = m_vho.s;
	S.throttle = S.brake = S.steer = S.speed = S.ground_speed = S.clutch = 0.f;
	S.rpm = b_engine_on ? m_min_rpm : 0.f;
	S.shift_timer = S.auto_timer = S.pending_damage = S.script_steer = 0.f;
	S.brake_hold = S.stall_timer = 0.f;
	S.ground_w = S.shift_throttle = S.hand_slide = S.steer_open = S.clutch_engage = 0.f;
	S.steer_vis = S.steer_vis_rad = S.steer_lock = 0.f;
	S.steering = {};
	S.crank_timer = S.flip_timer = S.flip_sign = S.water_depth = S.water_check = 0.f;
	S.crank_ok = S.seized = S.start_blocked = false;
	S.wheel_dist = 0.f;
	S.engine_temp = b_engine_on ? 88.f : 15.f;
	S.heat_k = 1.f;
	S.prev_vel.set(0.f, 0.f, 0.f);
	S.crash_dv = S.last_crash_speed = 0.f;
	S.crash_cooldown = 1.f; // no crash from the first velocity sample
	S.rebound_dir.set(0.f, 0.f, 0.f);
	S.rebound_lost = S.rebound_timer = S.spun_timer = 0.f;
	S.zone_hit_time = 0;
	S.ground_mu = 1.f;
	S.ground_wheels = 0;
	S.dbg_yaw_assist = 0.f;
	S.dbg_ya_excess = S.dbg_ya_limit = S.dbg_ya_fade = 0.f;
	S.dbg_ya_reason = 0;
	S.dbg_body_contacts = 0;
	S.test_on = false;
	S.test_keys = 0;
	S.script_steer_on = S.locked = S.overrev = S.last_hit_explosive = S.declutched = false;
	// The parking latch is set explicitly by the driver or restored by Lua.
	S.hand_latched = false;
	S.flood_timer = 0.f;
	S.water_area = S.water_body = S.flood_exposure = 0.f;
	S.hand_tap = 0;
	S.hold_brake = false;
	S.park_hold = false;
	S.neutral = !Owner();
	S.sprint = S.clutch_held = false;
	S.cog_acc.set(0.f, 0.f, 0.f);
	if (m_pPhysicsShell) m_pPhysicsShell->get_LinearVel(S.cog_prev_v);
	else S.cog_prev_v.set(0.f, 0.f, 0.f);
	S.dbg_air_k = -1.f; // read from the model when the trace first needs it
	S.dbg_prev_step = 0;
}

// Snapshot the stock vehicle on its first Lua-authorized activation.
void CCar::HandlingInit()
{
	SHandlingStock& st = m_vho.stock;
	st.max_power = m_max_power;
	st.max_rpm = m_max_rpm;
	st.min_rpm = m_min_rpm;
	st.power_rpm = m_power_rpm;
	st.torque_rpm = m_torque_rpm;
	st.gears = m_gear_ratious;

	SHandlingState& S = m_vho.s;
	S.step_count = 0;
	S.bush_hit = 0;
	S.lvl_v.set(0.f, 0.f, 0.f);
	S.lvl_a = 0.f;
	S.mass_k = 1.f;
	S.cog_h = 0.f;
	S.chassis_inertia_k = 1.f;
	S.inertia_add.set(0.f, 0.f, 0.f);
	S.hand_k = 0.f;
	IKinematics* K = smart_cast<IKinematics*>(Visual());
	S.chassis = m_pPhysicsShell->get_Element(K->LL_GetBoneRoot());
	{
		xr_vector<Fmatrix> bind;
		K->LL_GetBindTransform(bind);
		Fmatrix inv;
		inv.invert(bind[K->LL_GetBoneRoot()]);
		inv.transform_dir(S.ax_right, Fvector().set(1.f, 0.f, 0.f));
		inv.transform_dir(S.ax_up, Fvector().set(0.f, 1.f, 0.f));
		inv.transform_dir(S.ax_fwd, Fvector().set(0.f, 0.f, 1.f));
		S.ax_right.normalize_safe();
		S.ax_up.normalize_safe();
		S.ax_fwd.normalize_safe();
	}

	// geometry for steering and suspension sizing. "u" is the distance along the car from the middle of the
	// wheels, positive toward the front (the side the steering wheels are on; +z when every wheel steers).
	float wheel_mass = 0.f, steer_z = 0.f, free_z = 0.f, all_z = 0.f, all_x = 0.f;
	int steer_n = 0, free_n = 0;
	auto is_steering = [&](const SWheel* w) {
		for (SWheelSteer& sw : m_steering_wheels)
			if (sw.pwheel == w) return true;
		return false;
	};
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (w.element) wheel_mass += w.element->getMass();
		all_z += w.pos.z;
		all_x += w.pos.x;
		if (is_steering(&w)) { steer_z += w.pos.z; ++steer_n; }
		else { free_z += w.pos.z; ++free_n; }
	}
	S.axle_mid_z = m_wheels_map.empty() ? 0.f : all_z / m_wheels_map.size();
	S.axle_mid_x = m_wheels_map.empty() ? 0.f : all_x / m_wheels_map.size(); // models are not always centred
	S.front_sign = (steer_n && free_n && steer_z / steer_n < free_z / free_n) ? -1.f : 1.f;
	float rear_sum = 0.f, x_min = 0.f, x_max = 0.f;
	int rear_n = 0;
	S.front_u = 0.f;
	S.rear_steering = false;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		float u = (w.pos.z - S.axle_mid_z) * S.front_sign;
		if (u < 0.f) { rear_sum += u; ++rear_n; }
		if (is_steering(&w))
		{
			S.front_u = _max(S.front_u, u);
			if (u < -0.1f) S.rear_steering = true;
		}
	}
	S.rear_u = rear_n ? rear_sum / rear_n : 0.f;
	S.wheelbase = S.front_u - S.rear_u;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if ((w.pos.z - S.axle_mid_z) * S.front_sign > S.front_u - 0.3f)
		{
			x_min = _min(x_min, w.pos.x);
			x_max = _max(x_max, w.pos.x);
		}
	}
	S.track = x_max - x_min;

	// Steer joint orientation per wheel. Hinge2 motor speed and joint angle are (chassis - wheel) about the
	// steering axis, so with the axis pointing up a negative angle turns right, the stock convention. Models
	// with the axis pointing down on some wheels (UAZ-452 front left) steer those the other way.
	{
		Fvector up = HandlingDir(S.ax_up);
		for (SWheelSteer& sw : m_steering_wheels)
		{
			SWheel& w = *sw.pwheel;
			if (!w.joint) continue;
			Fvector a;
			w.joint->GetAxisDirDynamic(0, a);
			w.vho_steer_dir = a.dotproduct(up) >= 0.f ? 1.f : -1.f;
		}
	}

	// the model bounding box is often not centred on the car (it made the chase camera orbit the bonnet),
	// so the camera orbits the middle of the wheels, at 80 % of the body height
	S.chase_pivot_ok = false;
	if (!m_wheels_map.empty())
	{
		Fvector c = {0.f, 0.f, 0.f};
		for (auto& it : m_wheels_map)
			c.add(it.second.pos);
		c.div(float(m_wheels_map.size()));
		const Fbox& box = BoundingBox();
		c.y = box.min.y + (box.max.y - box.min.y) * 0.8f;
		S.chase_pivot = c;
		S.chase_pivot_ok = true;
	}

	// wheel rest positions in the chassis (root bone) frame, from the bind pose: a car loaded from a save may
	// spawn with its suspension compressed
	{
		xr_vector<Fmatrix> bind;
		K->LL_GetBindTransform(bind);
		Fmatrix inv;
		inv.invert(bind[K->LL_GetBoneRoot()]);
		for (auto& it : m_wheels_map)
		{
			SWheel& w = it.second;
			inv.transform_tiny(w.rest_local, bind[w.bone_id].c);
		}
	}

	// anti-roll bar partners: the nearest wheel on the other side of the same axle
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		w.vho_arb = NULL;
		float best = 0.4f;
		for (auto& jt : m_wheels_map)
		{
			SWheel& o = jt.second;
			if (&o == &w || (o.pos.x - S.axle_mid_x) * (w.pos.x - S.axle_mid_x) >= 0.f) continue;
			float dz = _abs(o.pos.z - w.pos.z);
			if (dz < best) { best = dz; w.vho_arb = &o; }
		}
	}

	u32 n = _max(u32(m_wheels_map.size()), u32(1));
	if (S.sprung_corner_mass <= 0.f)
		S.sprung_corner_mass = _max(m_pPhysicsShell->getMass() - wheel_mass, 1.f) / n;
}

bool CCar::LoadHandling(LPCSTR section)
{
	if (!vho_lua_allows(*cNameSect())) return false;
	if (!section || !pSettings->section_exist(section))
	{
		Msg("! [VHO] %s: handling section [%s] not found", *cName(), section ? section : "");
		return false;
	}

	m_vho.section = section;
	SHandlingParams& P = m_vho.p;
	P = SHandlingParams();
	for (const SHandlingParamInfo& i : g_vho_params)
		if (pSettings->line_exist(section, i.name))
			P.*i.member = pSettings->r_float(section, i.name);

	m_vho.gears.clear();
	if (pSettings->line_exist(section, "gears"))
	{
		LPCSTR str = pSettings->r_string(section, "gears");
		string32 tmp;
		for (int i = 0, cnt = _GetItemCount(str); i < cnt; ++i)
		{
			float g = (float)atof(_GetItem(str, i, tmp));
			if (g > 0.f) m_vho.gears.push_back(g);
		}
	}

	HandlingLoadSurfaces(READ_IF_EXISTS(pSettings, r_string, section, "surfaces", "vho_surfaces"));

	SetHandlingEnabled(!!READ_IF_EXISTS(pSettings, r_bool, section, "enabled", TRUE));
	return true;
}

void CCar::HandlingLoadSurfaces(LPCSTR section)
{
	m_vho.surfaces.clear();
	if (!section || !pSettings->section_exist(section)) return;
	CInifile::Sect& S = pSettings->r_section(section);
	for (const CInifile::Item& item : S.Data)
	{
		string32 tmp;
		LPCSTR v = *item.second;
		int cnt = v ? _GetItemCount(v) : 0;
		float grip = cnt > 0 ? (float)atof(_GetItem(v, 0, tmp)) : 1.f;
		float rolling = cnt > 1 ? (float)atof(_GetItem(v, 1, tmp)) : 1.f;
		float slip = cnt > 2 ? (float)atof(_GetItem(v, 2, tmp)) : 1.f;
		SetHandlingSurface(*item.first, grip, rolling, slip);
	}
}

// material: full name ("materials\\asphalt") or short name ("asphalt")
bool CCar::SetHandlingSurface(LPCSTR material, float grip, float rolling, float slip)
{
	if (!material || !material[0]) return false;
	string_path name;
	if (strchr(material, '\\')) xr_strcpy(name, material);
	else xr_sprintf(name, "materials\\%s", material);
	GameMtlIt it = GMLib.GetMaterialIt(name);
	if (it == GMLib.LastMaterial())
	{
		Msg("! [VHO] unknown surface material '%s'", name);
		return false;
	}
	SHandlingSurface s;
	s.material = *it;
	s.grip = grip;
	s.rolling = rolling;
	s.slip = slip;
	for (SHandlingSurface& e : m_vho.surfaces)
		if (e.material == s.material)
		{
			e = s;
			return true;
		}
	m_vho.surfaces.push_back(s);
	return true;
}

const CCar::SHandlingSurface* CCar::HandlingSurface(SGameMtl* m) const
{
	if (!m) return NULL;
	for (const SHandlingSurface& s : m_vho.surfaces)
		if (s.material == m) return &s;
	return NULL;
}

// Surface factors for this car. offroad > 1 (knobby tyres, locking axles, high clearance) shrinks how much a
// loose surface takes away; < 1 (road tyres, low car) makes it worse. Surfaces at full grip are unchanged.
void CCar::HandlingSurfaceFactors(const SHandlingSurface* s, float& grip, float& rolling, float& slip) const
{
	grip = rolling = slip = 1.f;
	if (!s) return;
	grip = s->grip;
	rolling = s->rolling;
	slip = s->slip;
	float k = _max(m_vho.p.offroad, 0.2f);
	if (k == 1.f || (grip >= 1.f && rolling <= 1.f)) return;
	grip = 1.f - (1.f - grip) / k;
	clamp(grip, 0.1f, 1.f);
	rolling = _max(1.f + (rolling - 1.f) / k, 0.5f);
	slip = _max(1.f + (slip - 1.f) / k, 0.5f);
}

void CCar::SetHandlingEnabled(bool val)
{
	if (val && !vho_lua_allows(*cNameSect())) val = false;
	if (val)
	{
		if (!m_pPhysicsShell || m_gear_ratious.empty()) return;
		if (m_vho.stock.gears.empty()) HandlingInit();
		const bool was = m_vho.enabled;
		m_vho.enabled = true;
		if (!was)
		{
			++IRenderable::rain_occluders;
			static bool reported_missing_wheel_hook = false;
			if (!reported_missing_wheel_hook)
			{
				::luabind::functor<void> spawn, wheel_mass;
				auto& engine = ai().script_engine();
				if (engine.functor("_G.CCar__OnSpawn", spawn) && !engine.functor("_G.CCar__WheelMass", wheel_mass))
				{
					reported_missing_wheel_hook = true;
					Msg("! [VHO] engine_stage=%s script_stage=unmarked data_stage=unverified wheel_mass_api=yes; "
						"CCar__WheelMass was not registered; preserving original wheel bodies", vho_engine_stage());
				}
			}
			// taking over from the stock drive, which reverses with the back key: start in 1st (afterwards reverse is
			// a gear like the others and stays selected through any re-apply of the parameters)
			if (m_current_transmission_num == 0 && m_gear_ratious.size() > 1) m_current_transmission_num = 1;
			HandlingResetState();
			ReleaseHandBreak();
			if (m_vho.s.cog_h <= 0.f) HandlingMeasureCog();
			const SHandlingState& S = m_vho.s;
			Msg("[VHO] %s (%s): handling on, physics mass %.0f kg (real_mass %.0f), %d wheels (%d driven), wheelbase %.2f m, track %.2f m, centre of gravity %.2f m (cog_height %.2f), lua_authorized=yes",
			    *cName(), *cNameSect(), m_pPhysicsShell->getMass(), m_vho.p.real_mass, int(m_wheels_map.size()),
			    int(m_driving_wheels.size()), S.wheelbase, S.track, S.cog_h, m_vho.p.cog_height);
		}
		HandlingApply();
	}
	else
	{
		if (!m_vho.enabled) return;
		ClearDriverPose();
		if (CActor* driver = OwnerActor())
		{
			driver->steer_Vehicle_pose(0.f);
			driver->steer_Vehicle_pose_reset();
		}
		m_vho.enabled = false;
		--IRenderable::rain_occluders;
		if (m_pPhysicsShell && !m_gear_ratious.empty()) HandlingRestore();
	}
	HandlingSightUpdate();
}

void CCar::HandlingApply()
{
	m_vho.s.apply_pending = false;
	const SHandlingParams& P = m_vho.p;
	const SHandlingStock& st = m_vho.stock;

	m_max_power = P.engine_power > 0.f ? P.engine_power * 0.8f * 1000.f : st.max_power;
	m_max_rpm = P.max_rpm > 0.f ? P.max_rpm * RPM_TO_RAD : st.max_rpm;
	m_min_rpm = P.idle_rpm > 0.f ? P.idle_rpm * RPM_TO_RAD : st.min_rpm;
	m_power_rpm = P.max_power_rpm > 0.f ? P.max_power_rpm * RPM_TO_RAD : st.power_rpm;
	m_torque_rpm = P.max_torque_rpm > 0.f ? P.max_torque_rpm * RPM_TO_RAD : st.torque_rpm;
	clamp(m_power_rpm, m_min_rpm + 1.f, m_max_rpm);
	clamp(m_torque_rpm, m_min_rpm, m_power_rpm - 1.f);
	InitParabola();
	auto& curve = m_vho.s;
	curve.torque_drop = 0.f;
	curve.torque_tail = m_a;
	if (P.peak_torque_nm > 0.f && m_power_rpm > EPS && m_max_power > EPS)
	{
		// Match both rated points with a horizontal power tangent at the power peak.
		const float rated = m_max_power / m_power_rpm;
		const float span = (m_power_rpm - m_b) / m_power_rpm;
		curve.torque_drop = clampr(logf(P.peak_torque_nm / rated), span / 32.f, span / 1.05f);
		curve.torque_shape = span / curve.torque_drop;
		m_a = rated * expf(curve.torque_drop);
	}

	// Model physics masses are often several times the real vehicle's; scale the forces instead of the mass
	// so engines, brakes and drag act like on the real car while collisions keep the model's weight.
	float& mass_k = m_vho.s.mass_k;
	mass_k = P.real_mass > 0.f ? m_pPhysicsShell->getMass() / P.real_mass : 1.f;
	clamp(mass_k, 0.2f, 20.f);

	if (P.final_drive > 0.f && !m_vho.gears.empty())
	{
		m_gear_ratious.clear();
		m_gear_ratious.push_back(Fvector().set(-P.reverse_ratio * P.final_drive, 0.f, 0.f));
		for (float g : m_vho.gears)
			m_gear_ratious.push_back(Fvector().set(g * P.final_drive, 0.f, 0.f));
	}
	else
		m_gear_ratious = st.gears;
	// rolling_radius: the real tyre's rolling radius where the model's wheels are another size (the VAZ-2108's are 15 %
	// larger than its sister 2109's on the same tyres). Every ratio is scaled so the engine turns as fast per km/h and pulls
	// as hard per N m as through wheels of that size; the wheels themselves keep their size, and with it the speed and the
	// brake and tyre forces at the ground
	if (P.rolling_radius > 0.f && m_ref_radius > 0.01f)
	{
		const float k = clampr(m_ref_radius / P.rolling_radius, 0.5f, 2.f);
		for (Fvector& g : m_gear_ratious)
			g.x *= k;
	}
	if (m_vho.s.low_range_on && P.low_range > 1.f)
		for (Fvector& g : m_gear_ratious)
			g.x *= P.low_range;
	if (m_current_transmission_num >= m_gear_ratious.size())
		m_current_transmission_num = m_gear_ratious.size() - 1;
	m_current_gear_ratio = m_gear_ratious[m_current_transmission_num][0];
	b_transmission_switching = false;

	for (SWheelDrive& old : m_vho.drive)
		if (old.pwheel->vho_inertia > 0.f) HandlingSetWheelInertia(*old.pwheel, 0.f);
	m_vho.drive.clear();
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		w.vho_driven = false;
		if (!w.joint) continue;
		const SWheelDrive* model = NULL;
		for (const SWheelDrive& d : m_driving_wheels)
			if (d.pwheel == &w) model = &d;
		if (model)
		{
			if (P.rear_drive_only <= 0.f || HandlingIsRear(w)) m_vho.drive.push_back(*model);
		}
		else if (P.all_wheel_drive > 0.f)
		{
			SWheelDrive d;
			d.pwheel = &w;
			d.pos_fvd = -1.f; // same convention as SWheelDrive::Init
			d.gear_factor = w.radius / _max(m_ref_radius, 0.01f);
			m_vho.drive.push_back(d);
		}
	}
	if (m_vho.drive.empty()) m_vho.drive = m_driving_wheels;
	for (SWheelDrive& d : m_vho.drive)
		d.pwheel->vho_driven = true;

	// Suspension axis. Hinge2 springs act along the steering axis (the wheel bone's local X); a model with it
	// lying flat on some wheels (buggy rear) springs those fore and aft with no vertical travel, so they get
	// the car's up axis. HandlingRestore puts the model's back.
	SHandlingState& S = m_vho.s;
	if (S.chassis)
	{
		Fvector up = HandlingDir(S.ax_up);
		Fmatrix inv;
		inv.invert(S.chassis->XFORM());
		int fixed = 0;
		for (auto& it : m_wheels_map)
		{
			SWheel& w = it.second;
			if (!w.joint || w.vho_axis_fixed) continue;
			Fvector a;
			w.joint->GetAxisDirDynamic(0, a);
			if (_abs(a.dotproduct(up)) > 0.7f) continue;
			inv.transform_dir(w.vho_axis_stock, a);
			w.joint->SetAxisDir(up, 0);
			w.vho_axis_fixed = true;
			++fixed;
		}
		if (fixed)
			Msg("[VHO] %s (%s): %d wheels have a flat suspension axis in the model; set to the car's up axis",
			    *cName(), *cNameSect(), fixed);
	}

	// Which way each driven wheel turns for "forward". The stock code assumes one axle direction for every
	// model (pos_fvd = -1), so a model built with its axles the other way (or mirrored on one side) drives
	// backwards. Motor speed and joint rate are (chassis - wheel) about the axle, so a positive motor speed
	// rolls the car along -(axle x up): pick the sign that drives toward the front (the steering side).
	// Models that work with the stock code get -1 as before.
	if (S.chassis)
	{
		Fvector up = HandlingDir(S.ax_up), front = HandlingDir(S.ax_fwd);
		front.mul(S.front_sign);
		int flipped = 0;
		for (SWheelDrive& d : m_vho.drive)
		{
			if (!d.pwheel->joint) continue;
			Fvector axle, roll;
			d.pwheel->joint->GetAxisDirDynamic(1, axle);
			roll.crossproduct(axle, up);
			d.pos_fvd = roll.dotproduct(front) >= 0.f ? -1.f : 1.f;
			if (d.pos_fvd > 0.f) ++flipped;
		}
		if (flipped)
			Msg("[VHO] %s (%s): %d of %d driven wheels have reversed axles in the model; driven toward the front",
			    *cName(), *cNameSect(), flipped, int(m_vho.drive.size()));
	}

	// differentials: each driven wheel's partner across its axle, and which side of the centre (or inter-axle)
	// differential its axle is on: the front or the rear half of the driven axles
	{
		float u_min = flt_max, u_max = -flt_max;
		for (SWheelDrive& d : m_vho.drive)
		{
			float u = (d.pwheel->pos.z - S.axle_mid_z) * S.front_sign;
			u_min = _min(u_min, u);
			u_max = _max(u_max, u);
		}
		float u_mid = (u_min + u_max) * 0.5f;
		for (SWheelDrive& d : m_vho.drive)
		{
			SWheel& w = *d.pwheel;
			w.vho_diff_k = 1.f;
			w.vho_diff_mate = NULL;
			for (SWheelDrive& o : m_vho.drive)
				if (o.pwheel == w.vho_arb) w.vho_diff_mate = o.pwheel;
			float u = (w.pos.z - S.axle_mid_z) * S.front_sign;
			w.vho_diff_group = (u_max - u_min > 0.5f && u < u_mid) ? 1 : 0;
		}
	}

	HandlingApplySuspension(false);
	// a fixed preload follows the parameters; a levelling one keeps what it has settled on
	for (auto& it : m_wheels_map)
		if (P.susp_level <= 0.f || it.second.vho_preload <= 0.f)
			it.second.vho_preload = P.susp_preload * S.sprung_corner_mass * EffectiveGravity();
	HandlingSizeBrakes();
	// tip_margin: a tyre grips sideways at most this share of what would tip the car (half its width over the height of
	// its centre of gravity), so on a flat road it slides on its wheels instead of rolling over. Nothing holds it up:
	// only its weight and width do. A wheel catching a ledge, a ditch or a rock pushes through its contact, not its
	// friction, and still tips it, as does a slope it cannot slide down.
	{
		float cog = P.cog_height > 0.f ? P.cog_height : HandlingRestCog();
		float half = 0.f;
		for (auto& it : m_wheels_map)
			half = _max(half, _abs(it.second.pos.x - S.axle_mid_x));
		S.tip_mu = P.tip_margin > 0.f && half > 0.15f ? P.tip_margin * half / cog : 0.f;
	}
	// Tyre contact stiffness in proportion to the weight each wheel carries standing (tyre_spring and tyre_damping
	// are for a wheel carrying up to TYRE_REF_LOAD): with one stiffness for all, a bus or truck wheel pressed several
	// times deeper into the ground than a car's, more over every bump, and could pass under it. Every tyre now gives
	// alike under its load; the softness of the ride is the springs' and dampers' work.
	{
		const float TYRE_REF_LOAD = 5000.f; // N at physics scale: a car of about 2 t (the ZoneCars cars are 1.7 t)
		int n_f = 0, n_r = 0;
		for (auto& it : m_wheels_map)
			(HandlingIsRear(it.second) ? n_r : n_f)++;
		float mg = m_pPhysicsShell->getMass() * EffectiveGravity();
		for (auto& it : m_wheels_map)
		{
			SWheel& w = it.second;
			float share = !n_f || !n_r ? 1.f / float(m_wheels_map.size()) :
				(HandlingIsRear(w) ? (1.f - S.static_front_share) / n_r : S.static_front_share / n_f);
			w.vho_tyre_k = _max(1.f, mg * share / TYRE_REF_LOAD);
		}
	}
	// yaw_inertia: the body turns no easier than a uniform box of the car's size and mass (times yaw_inertia).
	// Models often carry their mass in one small root shape, which lets a car spin round on the spot.
	if (S.chassis)
	{
		Fvector added_before = S.inertia_add;
		HandlingInertiaAdd(Fvector().set(S.inertia_add).invert()); // back to the scaled model tensor
		float k_cur = S.chassis_inertia_k > 0.f ? S.chassis_inertia_k : 1.f;
		float want = 1.f;
		dMass* dm = S.chassis->getMassTensor();
		// size from the wheel layout (cars are about 1.7 wheelbases long and 1.15 tracks wide, and stand about 2.5
		// times their centre of gravity high): the visual's box is unreliable (the Niva's spans 9.4 m) and follows the
		// bones once the car is simulated
		float len = HandlingWheelbase() * 1.7f, wid = _max(HandlingTrack(), 0.8f) * 1.15f;
		float hgt = clampr(2.5f * (P.cog_height > 0.f ? P.cog_height : HandlingRestCog()), 1.f, 3.5f);
		float mass = m_pPhysicsShell->getMass();
		// inertia_repair: a sanity repair for broken models, not a common value for every car. Only an axis below this share
		// of the box counts as broken (its mass in one small part); a model at or above it keeps its own inertia, so a short
		// light car still turns more readily than a long one. 0 = every axis is raised to yaw_inertia x the box, as before S7
		const float broken = P.inertia_repair > 0.f ? clampr(P.inertia_repair, 0.f, P.yaw_inertia) : P.yaw_inertia;
		if (P.yaw_inertia > 0.f && dm && S.wheelbase > 0.5f)
		{
			float box = mass * (len * len + wid * wid) / 12.f;
			float base = HandlingInertiaAbout(S.ax_up) / k_cur;
			if (base > EPS && base < broken * box) want = clampr(P.yaw_inertia * box / base, 1.f, 4.f);
		}
		if (dm && _abs(want / k_cur - 1.f) > 0.01f)
		{
			dMass m = *dm;
			for (int i = 0; i < 12; ++i) m.I[i] *= want / k_cur;
			S.chassis->setInertia(m);
			S.chassis_inertia_k = want;
			Msg("[VHO] %s: body inertia x%.2f (yaw_inertia %.2f)", *cName(), want, P.yaw_inertia);
		}
		// Then each axis at least yaw_inertia x that box: models with their mass in one small part (ZIL-130, ZAZ-968)
		// pitched like a short, light car, and the scaling above stops at 4 x. Raising one axis leaves the moments
		// about the other two as they are.
		if (P.yaw_inertia > 0.f && dm && S.wheelbase > 0.5f)
		{
			Fvector need;
			need.set(mass * (len * len + hgt * hgt), mass * (len * len + wid * wid), mass * (wid * wid + hgt * hgt));
			need.mul(P.yaw_inertia / 12.f);
			// only the axes that are broken (below inertia_repair of the box) are raised; the others stay the model's
			const float k_broken = broken / P.yaw_inertia;
			Fvector have, add;
			have.set(HandlingInertiaAbout(S.ax_right), HandlingInertiaAbout(S.ax_up), HandlingInertiaAbout(S.ax_fwd));
			add.set(have.x < need.x * k_broken ? need.x - have.x : 0.f, have.y < need.y * k_broken ? need.y - have.y : 0.f,
			        have.z < need.z * k_broken ? need.z - have.z : 0.f);
			HandlingInertiaAdd(add);
			// logged when it changes, not on every re-apply of the parameters
			if (add.x + add.y + add.z > 0.f && !add.similar(added_before, 1.f))
				Msg("[VHO] %s: body inertia raised by %.0f (pitch) %.0f (yaw) %.0f (roll) kg m2", *cName(), add.x, add.y, add.z);
		}
	}
	// model_air_drag: the model's own [air_resistance] damps the body's movement and rotation underneath the overhaul's drag.
	// It is kept only x this (0 in the data): drag is the overhaul's alone, and nothing hidden and different on every model
	// slows a car's rotation, so how it spins and recovers is decided by its tyres, inertia and steering.
	HandlingModelAir(P.model_air_drag);
	m_pPhysicsShell->remove_ObjectContactCallback(HandlingCreatureContact);
	m_pPhysicsShell->add_ObjectContactCallback(HandlingCreatureContact);
	m_pPhysicsShell->remove_ObjectContactCallback(HandlingBodyContact);
	m_pPhysicsShell->add_ObjectContactCallback(HandlingBodyContact);
	// A bumper can hit a seam on its very first scrape, before any body contact callback.
	for (u16 i = 0; i < m_pPhysicsShell->get_ElementsNumber(); ++i)
	{
		CPhysicsElement* element = m_pPhysicsShell->get_ElementByStoreOrder(i);
		for (u16 j = 0; j < element->numberOfGeoms(); ++j)
		{
			const dGeomID geom = element->geometry(j)->geometry();
			if (!geom || dGeomGetClass(geom) != dBoxClass) continue;
			if (auto* data = PHRetrieveGeomUserData(geom)) data->ground_face = P.ground_face;
		}
	}
	if (S.fresh_spawn)
	{
		S.fresh_spawn = false;
		if (P.spawn_lift > 0.f) HandlingSpawnLift();
	}
	m_pPhysicsShell->Enable();
}

// centre of gravity of the whole shell above the plane the wheels stand on, along the car's up axis
void CCar::HandlingMeasureCog()
{
	SHandlingState& S = m_vho.s;
	if (!S.chassis || m_wheels_map.empty()) return;
	Fvector c = {0.f, 0.f, 0.f};
	float m = 0.f;
	for (u16 i = 0; i < m_pPhysicsShell->get_ElementsNumber(); ++i)
	{
		CPhysicsElement* e = m_pPhysicsShell->get_ElementByStoreOrder(i);
		float em = e->getMass();
		c.mad(e->mass_Center(), em);
		m += em;
	}
	Fvector up = HandlingDir(S.ax_up);
	// in the model's pose: the wheels where the bind pose has them, not where a loaded save left them
	float ground = 0.f;
	int n = 0;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (!w.element) continue;
		Fvector rest;
		S.chassis->XFORM().transform_tiny(rest, w.rest_local);
		ground += rest.dotproduct(up) - w.radius;
		++n;
	}
	if (m <= 0.f || !n) return;
	c.mul(1.f / m);
	float h = c.dotproduct(up) - ground / n;
	if (h < 0.05f)
		Msg("! [VHO] %s (%s): the model's centre of mass is %.2f m above the ground its wheels stand on; give the car a "
		    "cog_height, or it hangs under its wheels like a pendulum", *cName(), *cNameSect(), h);
	S.cog_h = _max(h, 0.01f);
}

// the height the centre of gravity rests at, m: the model's pose moved by how the suspension settles (a negative
// ride_height sinks the body onto its wheels, and its weight with it)
float CCar::HandlingRestCog() const
{
	const SHandlingParams& P = m_vho.p;
	return _max(m_vho.s.cog_h + (P.droop_travel > 0.f || P.susp_level > 0.f ? P.ride_height : 0.f), 0.05f);
}

// the spring rate a wheel has now, N/m: the model's (susp_frequency 0) or the one susp_frequency gave it; bump stops
// not counted
float CCar::HandlingSpringRate(const SWheel& w) const
{
	float k = w.stock_spring * w.vho_spring_mul * HINGE2_SPRING;
	if (k > EPS) return k;
	float omega = 2.f * PI * _max(m_vho.p.susp_frequency, 0.5f);
	return m_vho.s.sprung_corner_mass * omega * omega;
}

// The road carries both the spring reaction and the wheel's own weight.
// Damping and acceleration still belong to the contact solver.
float CCar::HandlingWheelLoad(SWheel& w, float standing)
{
	float comp, speed;
	if (!w.joint || !w.vho_axis_sign || !w.joint->GetSuspensionTravel(comp, speed)) return standing;
	float cs, cd;
	w.joint->GetJointSDfactors(cs, cd);
	const float wheelWeight = w.element ? w.element->getMass() * EffectiveGravity() : 0.f;
	return clampr(cs * HINGE2_SPRING * comp * w.vho_axis_sign + w.vho_spring_bias + w.vho_dbg_arb + wheelWeight,
	              0.25f * standing, 4.f * standing);
}

// Size the service brakes for the axle loads under deceleration and the handbrake for the rear static load.
void CCar::HandlingSizeBrakes()
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	S.static_front_share = S.brake_front_share = 0.5f;
	for (auto& it : m_wheels_map)
		it.second.vho_load_k = 1.f / float(m_wheels_map.size());
	if (m_wheels_map.empty()) return;
	float mass = m_pPhysicsShell->getMass(), g = EffectiveGravity();

	// centre of mass along the car, in model space like the wheel positions
	Fvector c = {0.f, 0.f, 0.f};
	float m = 0.f;
	for (u16 i = 0; i < m_pPhysicsShell->get_ElementsNumber(); ++i)
	{
		CPhysicsElement* e = m_pPhysicsShell->get_ElementByStoreOrder(i);
		c.mad(e->mass_Center(), e->getMass());
		m += e->getMass();
	}
	float u_f = 0.f, u_r = 0.f;
	int n_f = 0, n_r = 0;
	for (auto& it : m_wheels_map)
	{
		float u = (it.second.pos.z - S.axle_mid_z) * S.front_sign;
		if (HandlingIsRear(it.second)) { u_r += u; ++n_r; }
		else { u_f += u; ++n_f; }
	}
	if (n_f && n_r && m > 0.f)
	{
		u_f /= n_f;
		u_r /= n_r;
		Fmatrix inv;
		inv.invert(XFORM());
		Fvector cl;
		inv.transform_tiny(cl, c.mul(1.f / m));
		float L = _max(u_f - u_r, 0.5f);
		float u_cg = (cl.z - S.axle_mid_z) * S.front_sign;
		float h = P.cog_height > 0.f ? P.cog_height : HandlingRestCog();
		S.static_front_share = clampr((u_cg - u_r) / L, 0.25f, 0.75f);
		S.brake_front_share = P.brake_front > 0.f ? clampr(P.brake_front, 0.f, 1.f) :
			clampr(S.static_front_share + P.brake_g * h / L + 0.03f, 0.4f, 0.85f);
	}
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		bool rear = n_f && n_r && HandlingIsRear(w);
		float brake_k = !n_f || !n_r ? 1.f / m_wheels_map.size() : (rear ? (1.f - S.brake_front_share) / n_r : S.brake_front_share / n_f);
		float load_k = !n_f || !n_r ? 1.f / m_wheels_map.size() : (rear ? (1.f - S.static_front_share) / n_r : S.static_front_share / n_f);
		w.vho_load_k = load_k;
		w.vho_brake_full = P.brake_g * g * mass * brake_k * w.radius;
		w.vho_hand_full = P.handbrake_lock * g * mass * load_k * w.radius;
	}
	Msg("[VHO] %s: brakes %.2f g, front share %.2f (weight on the front %.2f)", *cName(), P.brake_g,
	    S.brake_front_share, S.static_front_share);
}

// A new car is placed by its origin, so on uneven ground, or with a model whose wheels hang below that point,
// its wheels can start inside the terrain and the solver throws it into the air. Lift it until every wheel is
// spawn_lift above the static ground under it.
// Adds (or takes back) the rotational inertia of the drivetrain part turning with a wheel. Added alike about every
// axis: only the spin matters, and a wheel whose inertia differs a lot between axes turns gyroscopic when it steers
// at speed, which unsettles the solver.
void CCar::HandlingSetWheelInertia(SWheel& w, float extra)
{
	if (!w.element) return;
	float d = extra - w.vho_inertia;
	if (_abs(d) < 1e-4f) return;
	dMass m = *w.element->getMassTensor();
	for (int i = 0; i < 3; ++i)
		m.I[i * 4 + i] += d;
	w.element->setInertia(m);
	w.vho_inertia = extra;
}

namespace
{
CPhysicsElement* wheel_body(CPhysicsJoint* joint)
{
	return joint && joint->eType == CPhysicsJoint::hinge2 ? joint->PSecond_element() : nullptr;
}

struct SActiveWheelMass
{
	float wheel_mass = 0.f;
	float shell_mass = 0.f;
	u16 wheels = 0;

	float sprung() const { return shell_mass - wheel_mass; }
	float share() const { return shell_mass > 0.f ? wheel_mass / shell_mass : 0.f; }
	float corner() const { return wheels ? sprung() / wheels : 0.f; }
};

SActiveWheelMass active_wheel_mass(CPhysicsShell& shell)
{
	SActiveWheelMass mass;
	mass.shell_mass = shell.getMass();
	xr_vector<CPhysicsElement*> seen;
	for (u16 i = 0; i < shell.get_JointsNumber(); ++i)
	{
		auto* body = wheel_body(shell.get_JointByStoreOrder(i));
		if (!body || body->PhysicsShell() != &shell || std::find(seen.begin(), seen.end(), body) != seen.end()) continue;
		seen.push_back(body);
		mass.wheel_mass += body->getMass();
		++mass.wheels;
	}
	return mass;
}

struct SShellMass
{
	float mass;
	Fvector cog; // model space, in the same bind pose for both measurements
};

SShellMass measure_shell_mass(CPhysicsShell& shell)
{
	SShellMass result{shell.getMass(), {0.f, 0.f, 0.f}};
	for (u16 i = 0; i < shell.get_ElementsNumber(); ++i)
	{
		auto& element = *shell.get_ElementByStoreOrder(i);
		Fvector center;
		element.XFORM().transform_tiny(center, element.local_mass_Center());
		result.cog.mad(center, element.getMass());
	}
	if (result.mass > 0.f) result.cog.div(result.mass);
	return result;
}

Fvector measure_shell_inertia(CPhysicsShell& shell, const Fvector& cog)
{
	Fvector inertia{0.f, 0.f, 0.f};
	for (u16 i = 0; i < shell.get_ElementsNumber(); ++i)
	{
		auto& element = *shell.get_ElementByStoreOrder(i);
		const Fmatrix& pose = element.XFORM();
		const dMass& mass = *element.getMassTensor();
		Fvector offset;
		pose.transform_tiny(offset, element.local_mass_Center());
		offset.sub(cog);
		for (int axis = 0; axis < 3; ++axis)
		{
			const float v[] = {pose.i[axis], pose.j[axis], pose.k[axis]};
			float moment = mass.mass * _max(0.f, offset.square_magnitude() - offset[axis] * offset[axis]);
			for (int row = 0; row < 3; ++row)
				for (int col = 0; col < 3; ++col)
					moment += v[row] * mass.I[row * 4 + col] * v[col];
			inertia[axis] += moment;
		}
	}
	return inertia;
}
}

namespace
{
CPhysicsShell* assemble_car_shell(IPhysicsShellHolder& holder, BONE_P_MAP& bones)
{
	CPhysicsShell* shell = P_create_Shell();
#ifdef DEBUG
	shell->dbg_obj = &holder;
#endif
	shell->build_FromKinematics(holder.ObjectKinematics(), &bones);
	return shell;
}

// Bone data is shared between copies of the model. Let the stock builder consume the temporary
// masses, including the mass tensors it keeps for any breakable shapes.
struct SWheelMassModelEdit
{
	struct SBone
	{
		CBoneData* bone;
		float mass;
		Fvector center;
	};
	xr_vector<SBone> saved;

	void set(CBoneData& bone, float mass, const Fvector& center)
	{
		saved.push_back({&bone, bone.mass, bone.center_of_mass});
		bone.mass = mass;
		bone.center_of_mass = center;
	}

	~SWheelMassModelEdit()
	{
		for (const SBone& old : saved)
		{
			old.bone->mass = old.mass;
			old.bone->center_of_mass = old.center;
		}
	}
};
}

CPhysicsShell* CCar::HandlingBuildShell()
{
	m_vho.s.sprung_corner_mass = 0.f;
	::luabind::functor<::luabind::object> config;
	if (!ai().script_engine().functor("_G.CCar__WheelMass", config))
		return P_build_Shell(this, false, &bone_map);
	const ::luabind::object options = config(*cNameSect());
	if (!options || options.type() != LUA_TTABLE)
		return P_build_Shell(this, false, &bone_map);

	const auto script_stage = ::luabind::object_cast_nothrow<LPCSTR>(options["script_stage"]).value_or("unmarked");
	const auto data_stage = ::luabind::object_cast_nothrow<LPCSTR>(options["data_stage"]).value_or("unmarked");
	const LPCSTR engine_stage = vho_engine_stage();
	if (xr_strcmp(script_stage, engine_stage) || xr_strcmp(data_stage, engine_stage))
	{
		static bool reported = false;
		if (!reported)
		{
			reported = true;
			Msg("! [VHO] engine_stage=%s script_stage=%s data_stage=%s wheel_mass_api=yes; preserving original wheel bodies",
				engine_stage, script_stage, data_stage);
		}
		return P_build_Shell(this, false, &bone_map);
	}

	const float share = ::luabind::object_cast_nothrow<float>(options["share"]).value_or(0.f);
	if (share == 0.f) return P_build_Shell(this, false, &bone_map);
	if (!(share > 0.f && share < 1.f))
	{
		Msg("! [VHO] %s (%s): invalid wheel_mass_share %.6g", *cName(), *cNameSect(), share);
		return P_build_Shell(this, false, &bone_map);
	}

	// Measure the actual shell after the existing CoG correction, before any bodies or joints are active.
	IPhysicsShellHolder& holder = *this;
	const bool log = ::luabind::object_cast_nothrow<bool>(options["log"]).value_or(false);
	CPhysicsShell* shell = HandlingNormalizeWheelMass(assemble_car_shell(holder, bone_map), share,
		::luabind::object_cast_nothrow<float>(options["frequency"]).value_or(0.f), log);
	shell->set_PhysicsRefObject(this);
	shell->mXFORM.set(holder.ObjectXFORM());
	shell->Activate(false);
	shell->SetAirResistance();
	if (log && m_vho.s.sprung_corner_mass > 0.f)
	{
		const auto active = active_wheel_mass(*shell);
		Msg("[VHO] %s (%s): S17 active shell %.3f kg, %u physical wheels %.3f kg, share %.5f (target %.5f), sprung %.3f kg",
			*cName(), *cNameSect(), active.shell_mass, unsigned(active.wheels), active.wheel_mass, active.share(), share, active.sprung());
	}
	return shell;
}

CPhysicsShell* CCar::HandlingNormalizeWheelMass(CPhysicsShell* original, float share, float frequency, bool log)
{
	auto skip = [&](LPCSTR reason) {
		Msg("! [VHO] %s (%s): wheel_mass_share %.6g skipped: %s", *cName(), *cNameSect(), share, reason);
		return original;
	};
	IKinematics& model = *original->PKinematics();
	CPhysicsElement* chassis = original->get_Element(model.LL_GetBoneRoot());
	if (!chassis || !chassis->has_geoms())
		return skip("no main chassis body");

	u16 chassis_bone = BI_NONE;
	float chassis_bone_mass = 0.f;
	for (u16 i = 0; i < chassis->numberOfGeoms(); ++i)
	{
		const u16 id = chassis->geometry(i)->bone_id();
		if (id == BI_NONE) continue;
		const float mass = model.LL_GetData(id).mass;
		if (mass <= chassis_bone_mass) continue;
		chassis_bone = id;
		chassis_bone_mass = mass;
	}
	if (chassis_bone == BI_NONE) return skip("no suitable mass on the main chassis");

	struct SWheelMass
	{
		CPhysicsElement* body;
		CPhysicsJoint* joint;
		float before, after;
		bool steers;
	};
	xr_vector<SWheelMass> wheels;
	float wheel_mass = 0.f;
	for (u16 i = 0; i < original->get_JointsNumber(); ++i)
	{
		CPhysicsJoint* joint = original->get_JointByStoreOrder(i);
		// IsWheelJoint() needs a live ODE joint.
		if (joint->eType != CPhysicsJoint::hinge2) continue;
		CPhysicsElement* wheel = joint->PSecond_element();
		if (!wheel || wheel == chassis || !wheel->has_geoms() || !(wheel->getMass() > 0.f))
			return skip("unsupported wheel body");
		if (std::any_of(wheels.begin(), wheels.end(), [wheel](const SWheelMass& w) { return w.body == wheel; }))
			continue;
		for (u16 i = 0; i < wheel->numberOfGeoms(); ++i)
			if (wheel->geometry(i)->bone_id() == BI_NONE)
				return skip("missing wheel shape bone");
		const bool steers = std::any_of(m_steering_wheels.begin(), m_steering_wheels.end(),
			[joint](const SWheelSteer& w) { return w.pwheel->bone_id == joint->BoneID(); });
		wheels.push_back({wheel, joint, wheel->getMass(), 0.f, steers});
		wheel_mass += wheel->getMass();
	}

	const SShellMass before = measure_shell_mass(*original);
	const float target_wheel_mass = before.mass * share;
	const float new_chassis_bone_mass = chassis_bone_mass + wheel_mass - target_wheel_mass;
	if (wheels.empty() || !(new_chassis_bone_mass > EPS && target_wheel_mass > EPS) || !_valid(before.cog))
		return skip("invalid shell mass, CoG or wheel count");

	const float each = target_wheel_mass / wheels.size();
	xr_vector<Fmatrix> bind;
	model.LL_GetBindTransform(bind);
	CBoneData& counterweight = model.LL_GetData(chassis_bone);
	Fmatrix chassis_inv;
	chassis_inv.invert(bind[chassis_bone]);
	Fvector shift{0.f, 0.f, 0.f};
	float z_all = 0.f, z_steer = 0.f;
	size_t n_steer = 0;
	for (const SWheelMass& w : wheels)
	{
		Fvector center;
		w.body->XFORM().transform_tiny(center, w.body->local_mass_Center());
		chassis_inv.transform_tiny(center);
		center.sub(counterweight.center_of_mass);
		shift.mad(center, (w.before - each) / new_chassis_bone_mass);
		const float z = w.body->XFORM().c.z;
		z_all += z;
		if (w.steers) { z_steer += z; ++n_steer; }
	}
	if (!_valid(shift))
		return skip("invalid chassis CoG compensation");

	const float mid = z_all / wheels.size();
	const float sign = n_steer && z_steer / n_steer < mid ? -1.f : 1.f;
	float front = 0.f, rear = 0.f;
	size_t n_front = 0, n_rear = 0;
	for (const SWheelMass& w : wheels)
	{
		const float z = w.body->XFORM().c.z;
		if ((z - mid) * sign >= 0.f) { front += z; ++n_front; }
		else { rear += z; ++n_rear; }
	}
	if (!n_front || !n_rear)
		return skip("no front/rear axle separation");
	front /= n_front;
	rear /= n_rear;
	auto front_share = [front, rear](const Fvector& cog) { return (cog.z - rear) / (front - rear); };

	BONE_P_MAP adjusted_bones;
	for (const auto& entry : bone_map)
		adjusted_bones.emplace(entry.first, physicsBone());
	CPhysicsShell* adjusted;
	{
		SWheelMassModelEdit edit;
		edit.set(counterweight, new_chassis_bone_mass, Fvector().add(counterweight.center_of_mass, shift));
		for (const SWheelMass& w : wheels)
		{
			const float scale = each / w.before;
			for (u16 i = 0; i < w.body->numberOfGeoms(); ++i)
			{
				CBoneData& bone = model.LL_GetData(w.body->geometry(i)->bone_id());
				edit.set(bone, bone.mass * scale, bone.center_of_mass);
			}
		}
		adjusted = assemble_car_shell(*this, adjusted_bones);
	}

	float wheel_mass_after = 0.f;
	for (SWheelMass& w : wheels)
	{
		CPhysicsJoint* joint = adjusted->get_Joint(w.joint->BoneID());
		if (joint && joint->eType == CPhysicsJoint::hinge2 && joint->PSecond_element())
			w.after = joint->PSecond_element()->getMass();
		if (!(_abs(w.after - each) <= each * 1e-5f))
		{
			xr_delete(adjusted);
			return skip("rebuilt wheel mass outside tolerance");
		}
		wheel_mass_after += w.after;
	}
	const SShellMass after = measure_shell_mass(*adjusted);
	if (!(_abs(after.mass - before.mass) <= before.mass * 1e-5f &&
		after.cog.distance_to_sqr(before.cog) <= 1e-8f &&
		_abs(front_share(after.cog) - front_share(before.cog)) <= 1e-5f &&
		_abs(wheel_mass_after / after.mass - share) <= 1e-5f))
	{
		xr_delete(adjusted);
		return skip("shell mass, physical CoG, front share or wheel share outside tolerance");
	}

	const float sprung_before = before.mass - wheel_mass, sprung_after = after.mass - wheel_mass_after;
	m_vho.s.sprung_corner_mass = _max(sprung_after, 1.f) / wheels.size();
	if (log)
	{
		auto report = [&](LPCSTR stage, CPhysicsShell& shell, const SShellMass& s, float wheel, float sprung) {
			const Fvector inertia = measure_shell_inertia(shell, s.cog);
			Msg("[VHO] %s (%s): S17 %s: shell %.3f kg, CoG model (%.5f %.5f %.5f) m, front share %.5f, "
				"wheels %.3f kg (share %.5f), sprung %.3f kg, roll/pitch/yaw inertia %.3f/%.3f/%.3f kg*m^2",
				*cName(), *cNameSect(), stage, s.mass, s.cog.x, s.cog.y, s.cog.z, front_share(s.cog),
				wheel, wheel / s.mass, sprung, inertia.z, inertia.x, inertia.y);
		};
		report("before", *original, before, wheel_mass, sprung_before);
		report("after", *adjusted, after, wheel_mass_after, sprung_after);
		const float corner_before = _max(sprung_before, 1.f) / wheels.size(), corner_after = m_vho.s.sprung_corner_mass;
		for (const SWheelMass& w : wheels)
		{
			float spring, damping;
			w.joint->GetJointSDfactors(spring, damping);
			const u16 id = w.joint->BoneID();
			const bool frequency_owned = frequency > 0.f && !fis_zero(spring) && !fis_zero(damping) &&
				m_wheels_map.find(id) != m_wheels_map.end();
			const float rate = spring * HINGE2_SPRING;
			const float hz_before = frequency_owned ? frequency : _sqrt(_max(rate, 0.f) / corner_before) / (2.f * PI);
			const float hz_after = frequency_owned ? frequency : _sqrt(_max(rate, 0.f) / corner_after) / (2.f * PI);
			Msg("[VHO] %s (%s): S17 wheel %s %.3f -> %.3f kg, %s suspension, nominal %.3f -> %.3f Hz",
				*cName(), *cNameSect(), model.LL_BoneName_dbg(id), w.before, w.after,
				frequency_owned ? "VHO frequency-owned" : "model-rate-owned", hz_before, hz_after);
		}
	}
	xr_delete(original);
	bone_map.swap(adjusted_bones);
	return adjusted;
}

// Some models put their centre of mass far from the vehicle's: the LAZ's 3.8 m under the ground, the GAZ-66's,
// ZIL-130's, KAvZ's and ZAZ-968's below it too. The stock springs are stiff enough to hide that; on real springs such a
// body swings under its wheels like a pendulum, pitches nose up under braking, and its roll inertia is many times a
// real one's (the model's shapes sit metres from that point). Smaller errors matter too: 0.1-0.2 m changes roll, load
// transfer and breakaway. When the handling profile gives a cog_height (the script hook CCar__CogHeight; none without
// the overhaul or with it switched off), the physics is built with the heaviest body part's centre of mass moved
// straight up or down so the whole car's sits there; without one the model's is kept. A front_weight moves it along
// the car in the same step. Called just before the shell is built.
// Returns the bone changed (BI_NONE: none); HandlingCogRestore puts it back once the shell exists, as every car of
// the model shares the bone data.
u16 CCar::HandlingCogFix(Fvector& saved)
{
	IKinematics* K = smart_cast<IKinematics*>(Visual());
	if (!K || m_wheels_map.empty()) return BI_NONE;
	float target = 0.f, front_w = 0.f;
	::luabind::functor<float> cog_funct, front_funct;
	if (ai().script_engine().functor("_G.CCar__CogHeight", cog_funct)) target = cog_funct(*cNameSect());
	if (ai().script_engine().functor("_G.CCar__FrontWeight", front_funct)) front_w = front_funct(*cNameSect());
	if (target <= 0.f && front_w <= 0.f) return BI_NONE;

	xr_vector<Fmatrix> bind;
	K->LL_GetBindTransform(bind);
	auto physical = [](const CBoneData& b) {
		return b.mass > 0.f && b.shape.type != SBoneShape::stNone && !b.shape.flags.test(SBoneShape::sfNoPhysics);
	};
	Fvector com = {0.f, 0.f, 0.f};
	float mass = 0.f;
	for (u16 i = 0; i < K->LL_BoneCount(); ++i)
	{
		const CBoneData& b = K->LL_GetData(i);
		if (!physical(b)) continue;
		Fvector c;
		bind[i].transform_tiny(c, b.center_of_mass);
		com.mad(c, b.mass);
		mass += b.mass;
	}
	float ground = 0.f;
	int n = 0;
	for (auto& it : m_wheels_map)
	{
		const SBoneShape& s = K->LL_GetData(it.first).shape;
		Fvector c;
		float r;
		if (s.type == SBoneShape::stCylinder) { c = s.cylinder.m_center; r = s.cylinder.m_radius; }
		else if (s.type == SBoneShape::stSphere) { c = s.sphere.P; r = s.sphere.R; }
		else continue;
		bind[it.first].transform_tiny(c);
		ground += c.y - r;
		++n;
	}
	if (mass <= 0.f || !n) return BI_NONE;
	com.mul(1.f / mass);
	ground /= float(n);
	float h = com.y - ground;
	float dy = target > 0.f && _abs(target - h) > 0.005f ? ground + target - com.y : 0.f;

	// front_weight: the share of the car's weight on its front axle standing (0 = as modelled). Some models put the centre
	// of mass well behind the real car's (the Niva's carries 40 % on the front, the real one over half), and every load
	// the tyres, brakes and springs carry follows from it, so the body is built with it where that share puts it: from
	// the rear axle, the share times the wheelbase. Axles as the handling finds them later: the front is the side the
	// steering wheels are on, a wheel behind the middle of all wheels is a rear one, and each axle group sits at the mean
	// of its wheels.
	float dz = 0.f, du = 0.f, share = 0.f;
	if (front_w > 0.f)
	{
		auto steers = [&](const SWheel* w) {
			for (SWheelSteer& sw : m_steering_wheels)
				if (sw.pwheel == w) return true;
			return false;
		};
		float z_all = 0.f, z_steer = 0.f, z_free = 0.f;
		int n_all = 0, n_steer = 0, n_free = 0;
		for (auto& it : m_wheels_map)
		{
			float z = bind[it.first].c.z;
			z_all += z;
			++n_all;
			if (steers(&it.second)) { z_steer += z; ++n_steer; }
			else { z_free += z; ++n_free; }
		}
		float sign = (n_steer && n_free && z_steer / n_steer < z_free / n_free) ? -1.f : 1.f, mid = z_all / n_all;
		float u_f = 0.f, u_r = 0.f;
		int n_f = 0, n_r = 0;
		for (auto& it : m_wheels_map)
		{
			float u = (bind[it.first].c.z - mid) * sign;
			if (u < 0.f) { u_r += u; ++n_r; }
			else { u_f += u; ++n_f; }
		}
		if (n_f && n_r)
		{
			u_f /= n_f;
			u_r /= n_r;
			float L = u_f - u_r;
			if (L > 0.5f)
			{
				share = clampr(front_w, 0.25f, 0.75f);
				float u_cg = (com.z - mid) * sign;
				float want = u_r + share * L;
				if (_abs(want - u_cg) > 0.005f) { du = want - u_cg; dz = du * sign; }
				else share = 0.f;
			}
		}
	}
	if (dy == 0.f && dz == 0.f) return BI_NONE;

	// the heaviest part of the body: the root bone or one fixed rigidly to it (together they make one physics element)
	u16 best = BI_NONE;
	float best_m = 0.f;
	xr_vector<u16> open;
	open.push_back(K->LL_GetBoneRoot());
	while (!open.empty())
	{
		u16 id = open.back();
		open.pop_back();
		const CBoneData& b = K->LL_GetData(id);
		if (physical(b) && b.mass > best_m)
		{
			best_m = b.mass;
			best = id;
		}
		for (CBoneData* ch : b.children)
			if (ch->IK_data.type == jtRigid) open.push_back(ch->GetSelfID());
	}
	if (best == BI_NONE || best_m < 0.25f * mass) return BI_NONE;
	Fmatrix inv;
	inv.invert(bind[best]);
	Fvector d;
	inv.transform_dir(d, Fvector().set(0.f, dy * mass / best_m, dz * mass / best_m));
	CBoneData& b = K->LL_GetData(best);
	saved = b.center_of_mass;
	b.center_of_mass.add(d);
	if (dy != 0.f)
		Msg("[VHO] %s (%s): the model's centre of mass is %.2f m above the ground; its physics is built with it at %.2f m "
		    "(cog_height)", *cName(), *cNameSect(), h, target);
	if (dz != 0.f)
		Msg("[VHO] %s (%s): centre of mass moved %+.2f m toward the front, to %.0f %% of the weight on the front axle "
		    "(front_weight)", *cName(), *cNameSect(), du, share * 100.f);
	return best;
}

void CCar::HandlingCogRestore(u16 bone, const Fvector& saved)
{
	IKinematics* K = smart_cast<IKinematics*>(Visual());
	if (K && bone != BI_NONE) K->LL_GetData(bone).center_of_mass = saved;
}

// the chassis' moment of inertia about one of its own axes (chassis frame), kg m2 at physics scale
float CCar::HandlingInertiaAbout(const Fvector& axis) const
{
	const SHandlingState& S = m_vho.s;
	dMass* dm = S.chassis ? S.chassis->getMassTensor() : NULL;
	if (!dm) return 0.f;
	float v[3] = { axis.x, axis.y, axis.z }, I = 0.f;
	for (int i = 0; i < 3; ++i)
		for (int j = 0; j < 3; ++j)
			I += v[i] * dm->I[i * 4 + j] * v[j];
	return I;
}

// k.x, k.y, k.z kg m2 more about the car's right, up and forward axes; each leaves the moments about the two axes
// perpendicular to it as they are. Kept in inertia_add, so it can be taken back.
void CCar::HandlingInertiaAdd(const Fvector& k)
{
	SHandlingState& S = m_vho.s;
	if (!S.chassis || (k.x == 0.f && k.y == 0.f && k.z == 0.f)) return;
	dMass m = *S.chassis->getMassTensor();
	const Fvector* ax[3] = { &S.ax_right, &S.ax_up, &S.ax_fwd };
	float kk[3] = { k.x, k.y, k.z };
	for (int n = 0; n < 3; ++n)
	{
		float v[3] = { ax[n]->x, ax[n]->y, ax[n]->z };
		for (int i = 0; i < 3; ++i)
			for (int j = 0; j < 3; ++j)
				m.I[i * 4 + j] += kk[n] * v[i] * v[j];
	}
	S.chassis->setInertia(m);
	S.inertia_add.add(k);
}

void CCar::HandlingSpawnLift()
{
	float need = -flt_max;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (!w.element) continue;
		const Fvector& c = w.element->XFORM().c;
		Fvector start = c;
		start.y += w.radius + 0.5f;
		collide::rq_result R;
		if (Level().ObjectSpace.RayPick(start, Fvector().set(0.f, -1.f, 0.f), 2.f * w.radius + 1.5f, collide::rqtStatic, R, this))
			need = _max(need, (start.y - R.range) - (c.y - w.radius));
	}
	if (need <= -flt_max) return;
	float lift = _min(need + m_vho.p.spawn_lift, 2.f);
	if (lift <= 0.005f) return;
	Fmatrix m;
	m.translate(0.f, lift, 0.f);
	m_pPhysicsShell->TransformPosition(m, mh_clear);
	m_pPhysicsShell->set_LinearVel(Fvector().set(0.f, 0.f, 0.f));
	m_pPhysicsShell->set_AngularVel(Fvector().set(0.f, 0.f, 0.f));
	m_pPhysicsShell->GetGlobalTransformDynamic(&XFORM());
	Msg("[VHO] %s: wheels %.2f m into the ground at spawn; lifted %.2f m", *cName(), _max(need, 0.f), lift);
}

// The model's [air_resistance] on the body, x k (1 = as the stock car has it); the wheels have none, as in stock
void CCar::HandlingModelAir(float k)
{
	if (!m_pPhysicsShell) return;
	IKinematics* K = smart_cast<IKinematics*>(Visual());
	CInifile* ini = K ? K->LL_UserData() : NULL;
	float lf = 0.f, af = 0.f;
	if (ini && ini->section_exist("air_resistance"))
	{
		lf = READ_IF_EXISTS(ini, r_float, "air_resistance", "linear_factor", 0.f);
		af = READ_IF_EXISTS(ini, r_float, "air_resistance", "angular_factor", 0.f);
	}
	k = _max(k, 0.f);
	m_pPhysicsShell->SetAirResistance(default_k_l * lf * k, default_k_w * af * k);
	for (auto& it : m_wheels_map)
		if (it.second.element) it.second.element->SetAirResistance(0.f, 0.f);
	m_vho.s.dbg_air_k = default_k_l * lf * k; // the trace's momentum balance takes it out
}

void CCar::HandlingRestore()
{
	HandlingModelAir(1.f);
	m_pPhysicsShell->remove_ObjectContactCallback(HandlingCreatureContact);
	m_pPhysicsShell->remove_ObjectContactCallback(HandlingBodyContact);
	for (auto& it : m_wheels_map)
		HandlingSetWheelInertia(it.second, 0.f);
	HandlingInertiaAdd(Fvector().set(m_vho.s.inertia_add).invert());
	if (m_vho.s.chassis && m_vho.s.chassis_inertia_k > 0.f && m_vho.s.chassis_inertia_k != 1.f)
	{
		dMass m = *m_vho.s.chassis->getMassTensor();
		for (int i = 0; i < 12; ++i) m.I[i] /= m_vho.s.chassis_inertia_k;
		m_vho.s.chassis->setInertia(m);
		m_vho.s.chassis_inertia_k = 1.f;
	}
	m_vho.run_overs.clear();
	m_vho.s.apply_pending = false;
	m_vho.s.test_on = false;
	m_vho.s.flip_timer = 0.f;
	m_vho.dump_count = 0; // HandlingUpdateCL, which writes it, no longer runs
	for (u16 i = 0; i < m_pPhysicsShell->get_ElementsNumber(); ++i)
	{
		CPhysicsElement* element = m_pPhysicsShell->get_ElementByStoreOrder(i);
		for (u16 j = 0; j < element->numberOfGeoms(); ++j)
		{
			const dGeomID geom = element->geometry(j)->geometry();
			dxGeomUserData* data = geom ? PHRetrieveGeomUserData(geom) : nullptr;
			if (!data) continue;
			data->ground_face = 0.f;
			data->push_keeps_mu = false;
			data->contact_fb = nullptr;
		}
	}
	HandlingTraceFree();
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (!w.joint) continue;
		w.joint->SetSuspensionForce(0.f);
		w.vho_spring_bias = w.vho_dbg_arb = w.vho_level_trim = 0.f;
		if (w.vho_bump_s == 1.f && w.vho_bump_d == 1.f) continue;
		float cs, cd;
		w.joint->GetJointSDfactors(cs, cd);
		w.joint->SetJointSDfactors(cs / w.vho_bump_s, cd / w.vho_bump_d);
		w.vho_bump_s = w.vho_bump_d = 1.f;
	}
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (!w.vho_axis_fixed) continue;
		w.vho_axis_fixed = false;
		if (!w.joint || !m_vho.s.chassis) continue;
		Fvector a;
		m_vho.s.chassis->XFORM().transform_dir(a, w.vho_axis_stock);
		w.joint->SetAxisDir(a, 0);
	}
	// free the motors of wheels the stock code does not drive (it rebuilds its own)
	for (SWheelDrive& d : m_vho.drive)
	{
		bool stock = false;
		for (SWheelDrive& s : m_driving_wheels)
			if (s.pwheel == d.pwheel) stock = true;
		if (!stock) d.pwheel->ApplyDriveAxisVelTorque(0.f, 0.f);
	}
	m_vho.drive.clear();
	for (auto& it : m_wheels_map)
		it.second.vho_driven = false;
	const SHandlingStock& st = m_vho.stock;
	m_max_power = st.max_power;
	m_max_rpm = st.max_rpm;
	m_min_rpm = st.min_rpm;
	m_power_rpm = st.power_rpm;
	m_torque_rpm = st.torque_rpm;
	InitParabola();
	m_gear_ratious = st.gears;
	if (m_current_transmission_num >= m_gear_ratious.size())
		m_current_transmission_num = m_gear_ratious.size() - 1;
	m_current_gear_ratio = m_gear_ratious[m_current_transmission_num][0];

	HandlingApplySuspension(true);
	for (SWheelSteer& sw : m_steering_wheels)
		sw.pwheel->SetSteerLimits(sw.hi_limit, sw.lo_limit);
	SteerIdle();
	Unclutch();
	NeutralDrive();
	if (m_vho.s.hold_brake) HandBreak();
	m_car_sound->snd_engine.set_volume(m_car_sound->volume);
}

void CCar::HandlingApplySuspension(bool stock)
{
	const SHandlingParams& P = m_vho.p;
	float m = m_vho.s.sprung_corner_mass;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (!w.joint || fis_zero(w.stock_spring) || fis_zero(w.stock_damping)) continue;
		float sf = 1.f, df = 1.f;
		if (!stock && P.susp_frequency > 0.f)
		{
			float omega = 2.f * PI * P.susp_frequency;
			float k = m * omega * omega;
			float c = 2.f * P.susp_damping * _sqrt(k * m);
			sf = (k / HINGE2_SPRING) / w.stock_spring;
			df = (c / HINGE2_DAMPING) / w.stock_damping;
		}
		// multiplicative, so wheel damage effects already applied to the joint are kept
		float cs, cd;
		w.joint->GetJointSDfactors(cs, cd);
		w.joint->SetJointSDfactors(cs * sf / w.vho_spring_mul, cd * df / w.vho_damping_mul);
		w.vho_spring_mul = sf;
		w.vho_damping_mul = df;
	}
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// script parameters

float CCar::GetHandlingParam(LPCSTR name)
{
	const SHandlingParamInfo* i = find_param(name);
	if (!i)
	{
		Msg("! [VHO] unknown handling parameter '%s'", name ? name : "");
		return 0.f;
	}
	return m_vho.p.*i->member;
}

bool CCar::SetHandlingParam(LPCSTR name, float value)
{
	const SHandlingParamInfo* i = find_param(name);
	if (!i || !_valid(value))
	{
		Msg("! [VHO] cannot set handling parameter '%s'", name ? name : "");
		return false;
	}
	m_vho.p.*i->member = value;
	if (value <= 0.f && !xr_strcmp(name, "wade_depth"))
		m_vho.s.flood_exposure = m_vho.s.flood_timer = 0.f;
	if (value <= 0.f && !xr_strcmp(name, "diff_lock")) m_vho.s.diff_locked = false;
	if (value <= 1.f && !xr_strcmp(name, "low_range")) m_vho.s.low_range_on = false;
	// A script sets dozens of values in a row; apply them together on the next frame. The ones read live every
	// step need no apply at all (weather_grip changes every few seconds).
	static const LPCSTR live[] = { "weather_grip", "throttle_calm", "clutch_pedal", "slide_grip", "slide_speed", "tyre_knee", "bush_drag",
		"slide_keep", "slide_long_keep", "steer_return_park", "steer_return_rate", "steer_rate", "steer_counter_rate", "steer_counter_slip", "steer_reversal_rate", "idle_creep",
		"steer_env_g", "steer_env_slip", "park_hold_speed", "flip_speed", "spawn_lift", "bump_ramp", "inertia_cap",
		"slip_rpm", "tc_stall_rpm", "tc_multiply", "auto_up_reserve", "hill_shift", "handbrake_rise", "diff_recovery", "calm_hill", "brake_calm", "brake_build", "brake_bite",
		"stall_time", "idle_hold", "clutch_assist", "temp_warmup", "contact_max_vel",
		"water_drag", "water_clearance", "flood_body", "flood_delay", "rear_intake", "step_height", "body_friction", "wheel_climb", "roll_front", "steer_slip", "steer_slip_rate", "run_over_mass", "ram_mass", "ram_damage", "ram_player_damage", "shock_recharge",
		"anomaly_fire_damage",
		"anomaly_push_damage", "see_through", "dodge", "dodge_see", "dodge_hear", "dodge_time",
		"temp_thermostat", "temp_derate", "temp_damage", "temp_seize", "temp_restart", "debug_trace",
		"reverse_corner_g", "yaw_assist", "yaw_limit", "yaw_assist_max",
		"yaw_assist_fade", "crash_rebound", "anomaly_shock_damage", "anomaly_acid_damage", "anomaly_hit_cap",
		"anomaly_burn_rate", "steer_speed_half", "steer_wheel_ratio", "handbrake_counter_boost", "slide_combine" };
	for (LPCSTR l : live)
		if (!xr_strcmp(l, name)) return true;
	if (m_vho.enabled && m_pPhysicsShell) m_vho.s.apply_pending = true;
	return true;
}

bool CCar::SetHandlingGears(LPCSTR gears, float reverse, float final_drive)
{
	m_vho.gears.clear();
	if (gears)
	{
		string32 tmp;
		for (int i = 0, cnt = _GetItemCount(gears); i < cnt; ++i)
		{
			float g = (float)atof(_GetItem(gears, i, tmp));
			if (g > 0.f) m_vho.gears.push_back(g);
		}
	}
	if (reverse > 0.f) m_vho.p.reverse_ratio = reverse;
	m_vho.p.final_drive = (m_vho.gears.empty()) ? 0.f : final_drive;
	if (m_vho.enabled && m_pPhysicsShell) m_vho.s.apply_pending = true;
	return !m_vho.gears.empty() || final_drive <= 0.f;
}

float CCar::GetEngineRPM()
{
	return (m_vho.enabled ? m_vho.s.rpm : m_current_rpm) / RPM_TO_RAD;
}

LPCSTR CCar::GetSurface()
{
	u32 now = m_vho.s.step_count;
	for (SWheelDrive& d : m_driving_wheels)
		if (d.pwheel->contact_mtl && now - d.pwheel->contact_step < 4 && d.pwheel->contact_mtl->m_Name.size())
			return *d.pwheel->contact_mtl->m_Name;
	return "";
}

LPCSTR CCar::GetWheelDebug()
{
	static string1024 buf;
	buf[0] = 0;
	IKinematics* K = smart_cast<IKinematics*>(Visual());
	u32 now = m_vho.s.step_count;
	for (SWheelDrive& d : m_vho.drive)
	{
		string128 item;
		xr_sprintf(item, "%s %.0f%s  ", K ? K->LL_BoneName_dbg(d.pwheel->bone_id) : "?",
		           d.ASpeed() * d.pwheel->radius * 3.6f, now - d.pwheel->contact_step < 4 ? "*" : "");
		xr_strcat(buf, item);
	}
	return buf;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// input

bool CCar::HandlingInput(int cmd, bool pressed)
{
	switch (cmd)
	{
	case kFWD: fwp = pressed;
		break;
	case kBACK: bkp = pressed;
		break;
	// the driver's steering pose follows the wheels' achieved angle (CCar::UpdateCL), not the keys
	case kL_STRAFE: lsp = pressed;
		break;
	case kR_STRAFE: rsp = pressed;
		break;
	case kJUMP: brp = pressed;
		if (pressed) HandlingHandBrakeTap();
		break;
	case kACCEL: if (pressed && m_vho.p.engine_shift_keys > 0.f) HandlingShiftRequest(1);
		break;
	case kSPRINT_TOGGLE: m_vho.s.sprint = pressed; // held: full throttle (throttle_calm without it)
		break;
	case kCROUCH: if (pressed && m_vho.p.engine_shift_keys > 0.f) HandlingShiftRequest(-1);
		break;
	default: return false;
	}
	if (pressed) m_pPhysicsShell->Enable();
	return true;
}

// a quick second pull while (nearly) stopped leaves the hand brake on; the next pull releases it
void CCar::HandlingHandBrakeTap()
{
	SHandlingState& S = m_vho.s;
	if (!S.hand_latched && m_vho.p.handbrake_double_tap <= 0.f) return;
	u32 now = Device.dwTimeGlobal;
	if (S.hand_latched)
	{
		S.hand_latched = false;
		S.hand_tap = 0;
	}
	else
	{
		if (S.hand_tap && now - S.hand_tap < u32(m_vho.p.handbrake_double_tap * 1000.f) && S.ground_speed < 2.f)
			S.hand_latched = true;
		S.hand_tap = now;
	}
}

void CCar::HandlingShiftRequest(int dir)
{
	// clutch pedal mode: no shifting without the clutch down; below 1st is reverse
	bool clutch_mode = HandlingClutchMode();
	if (clutch_mode && !m_vho.s.clutch_held) return;
	size_t gear = CurrentTransmission();
	size_t top = m_gear_ratious.size() - 1;
	if (top < 1) return;
	if (m_vho.s.neutral)
		gear = dir > 0 ? 1 : 0; // out of neutral: up into 1st, down into reverse
	else if (gear == 0)
	{
		if (dir <= 0) return; // already in reverse
		gear = 1;
	}
	else if (dir > 0 && gear < top) ++gear;
	else if (dir < 0 && gear > 1) --gear;
	else if (dir < 0 && gear == 1) gear = 0; // below 1st is reverse
	else return;
	HandlingSelectGear(gear);
}

// Into a gear (0 = reverse), also out of neutral. Reverse only while the car is not still rolling forward faster
// than reverse_switch_speed; out of reverse into a forward gear always (rocking a stuck car, pulling away while it
// still rolls back: the clutch takes it). False when refused.
bool CCar::HandlingSelectGear(size_t gear)
{
	SHandlingState& S = m_vho.s;
	if (gear == 0 && (CurrentTransmission() != 0 || S.neutral) && S.speed > _max(m_vho.p.reverse_switch_speed, 0.5f))
		return false;
	S.neutral = false;
	HandlingShift(gear);
	S.auto_timer = 2.5f; // let a manual shift stand before the automatic box reconsiders
	return true;
}

void CCar::SetGear(int gear)
{
	if (!HandlingActive())
	{
		if (gear >= 0) Transmission(size_t(gear));
		return;
	}
	int top = int(m_gear_ratious.size()) - 1;
	if (top < 1) return;
	bool clutch_mode = HandlingClutchMode();
	if (clutch_mode && !m_vho.s.clutch_held) return;
	clamp(gear, 0, top); // 0 = reverse
	HandlingSelectGear(size_t(gear));
}

void CCar::ShiftGear(int dir)
{
	if (!HandlingActive())
	{
		if (dir > 0) TransmissionUp();
		else if (dir < 0) TransmissionDown();
		return;
	}
	HandlingShiftRequest(dir);
}

void CCar::HandlingShift(size_t gear)
{
	if (gear >= m_gear_ratious.size() || gear == m_current_transmission_num) return;
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (P.shift_damage > 0.f && b_engine_on && gear > 0 && gear < m_current_transmission_num)
	{
		// a downshift that forces the engine past its limit hurts it once, more the faster the car goes
		float rpm_new = _abs(S.speed) / _max(m_ref_radius, 0.1f) * m_gear_ratious[gear][0];
		float overrev = P.overrev_rpm > 0.f ? P.overrev_rpm * RPM_TO_RAD : m_max_rpm * 1.05f;
		float excess = (rpm_new / overrev - 1.f) / 0.25f;
		if (excess > 0.f)
			S.pending_damage += P.shift_damage * _min(excess, 2.f) * clampr(_abs(S.speed) / 20.f, 0.25f, 1.5f);
	}
	m_current_transmission_num = gear;
	m_current_gear_ratio = m_gear_ratious[gear][0];
	S.shift_timer = P.shift_time;
	S.auto_timer = _max(S.auto_timer, P.shift_cooldown);
	S.locked = false;
	AscCall(ascSndTransmission);
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// physics step

float CCar::HandlingEngineTorque(float rpm)
{
	// Parabola() is power; this is the same curve as torque (power / rpm), finite at 0 rpm
	float ex = (rpm - m_b) / m_c;
	// real engines are weak around idle and fade out below it (the curve alone would give most of peak torque
	// there): nothing at 20 % of idle, a quarter at half, nearly all at idle, full from 1.1 x idle. Below idle
	// the engine struggles but still pulls, so a little throttle or the clutch saves it; a too-high gear lugs and
	// stalls only when the load wins.
	float low = smoothstep01((rpm - m_min_rpm * 0.2f) / (m_min_rpm * 0.9f));
	const auto& curve = m_vho.s;
	if (curve.torque_drop > 0.f && rpm > m_b)
	{
		if (rpm >= m_power_rpm) return curve.torque_tail * expf(-ex * ex) * low;
		const float t = (rpm - m_b) / (m_power_rpm - m_b);
		return m_a * expf(-curve.torque_drop * powf(t, curve.torque_shape)) * low;
	}
	return m_a * expf(-ex * ex) * low;
}

void CCar::HandlingPhTune(float step)
{
	// nothing while the physics sleeps: these forces would wake it every step, and a parked car never slept
	m_vho.s.dbg_ext_force.set(0.f, 0.f, 0.f);
	if (!m_pPhysicsShell->isEnabled())
	{
		m_vho.s.cog_prev_v.set(0.f, 0.f, 0.f); // asleep is at rest
		return;
	}
	const SHandlingParams& P = m_vho.p;
	HandlingContactCount();
	if (P.drag > 0.f)
	{
		Fvector v;
		m_pPhysicsShell->get_LinearVel(v);
		float sp = v.magnitude();
		if (sp > 0.5f)
		{
			float f = P.drag * m_vho.s.mass_k * sp * sp;
			m_pPhysicsShell->applyForce(Fvector().set(v).mul(-1.f / sp), f);
			m_vho.s.dbg_ext_force.mad(v, -f / sp);
		}
	}
	// bush_drag: a car pushing through a bush (HandlingBushPass dropped a side contact with it this step or the last) is
	// slowed in proportion to its speed, as branches slow it: bush_drag x speed m/s2, along the ground only
	if (P.bush_drag > 0.f && m_vho.s.bush_hit && m_vho.s.step_count <= m_vho.s.bush_hit)
	{
		Fvector v;
		m_pPhysicsShell->get_LinearVel(v);
		v.y = 0.f;
		float sp = v.magnitude();
		if (sp > 0.5f)
		{
			float f = P.bush_drag * m_pPhysicsShell->getMass() * sp;
			m_pPhysicsShell->applyForce(Fvector().set(v).mul(-1.f / sp), f);
			m_vho.s.dbg_ext_force.mad(v, -f / sp);
		}
	}

	// Oppose horizontal motion only. A drag impulse cannot reverse the shell in one step.
	if (P.water_drag > 0.f && m_vho.s.water_area > 0.f && step > 0.f)
	{
		Fvector velocity;
		m_pPhysicsShell->get_LinearVel(velocity);
		velocity.y = 0.f;
		const float speed = velocity.magnitude();
		if (speed > EPS_L)
		{
			const float drag = 500.f * P.water_drag * m_vho.s.water_area * m_vho.s.mass_k * speed * speed;
			const float force = _min(drag, m_pPhysicsShell->getMass() * speed / step);
			velocity.mul(-1.f / speed);
			m_pPhysicsShell->applyForce(velocity, force);
			m_vho.s.dbg_ext_force.mad(velocity, force);
		}
	}

	HandlingSuspension(step);
	// tyre_load_sens: what each tyre carries now, for HandlingContact. Smoothed over about 0.05 s, so a bump does not flicker the grip
	if (P.tyre_load_sens > 0.f || P.tyre_knee > 0.f)
	{
		float mg = m_pPhysicsShell->getMass() * EffectiveGravity();
		for (auto& it : m_wheels_map)
		{
			SWheel& w = it.second;
			if (!w.joint || !w.element) continue;
			float load = HandlingWheelLoad(w, mg * w.vho_load_k);
			w.vho_load = w.vho_load > 0.f ? w.vho_load + (load - w.vho_load) * _min(1.f, step * 20.f) : load;
		}
	}
	HandlingFlip(step);
	HandlingYawAssist(step);
}

// yaw_assist: above the turning rate the tyres can carry at this speed (yaw_limit x grip x g / speed) the body is
// slowed, up to yaw_assist_max of what the tyres can turn it with, as a driver's steering would if the tyres answered at
// once. It stops the swing from side to side that a catch at speed turns into, and nothing else: inside the limit
// it does nothing, the hand brake turns it off, and it fades out from yaw_assist_fade degrees of sideslip to twice that,
// so a car already sideways stays the driver's. After a hard hit (crash_rebound) it takes the hit's spin out, three
// times as hard and also in the air.
void CCar::HandlingYawAssist(float step)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	S.dbg_yaw_assist = 0.f;
	S.dbg_ya_excess = S.dbg_ya_limit = S.dbg_ya_fade = 0.f;
	S.dbg_ya_reason = 0;
	if (P.yaw_assist <= 0.f || !S.chassis || S.wheelbase <= 0.5f) return;
	bool crash = S.rebound_timer > 0.f;
	if (!crash && S.ground_wheels < 2) return;
	Fvector v, w, up = HandlingDir(S.ax_up), fwd = HandlingDir(S.ax_fwd);
	m_pPhysicsShell->get_LinearVel(v);
	float along = v.dotproduct(fwd);
	float side = v.dotproduct(HandlingDir(S.ax_right));
	float speed = _sqrt(along * along + side * side);
	if (speed < 3.f) return;
	m_pPhysicsShell->get_AngularVel(w);
	float r = w.dotproduct(up);
	float mu = _max(S.tip_mu > 0.f ? _min(S.ground_mu, S.tip_mu) : S.ground_mu, 0.1f), g = EffectiveGravity();
	float excess = _abs(r) - P.yaw_limit * mu * g / speed;
	S.dbg_ya_limit = P.yaw_limit * mu * g / speed;
	S.dbg_ya_excess = excess;
	if (excess <= 0.f) return;
	float fade = 1.f - S.hand_slide;
	if (!crash)
	{
		float beta = rad2deg(atan2f(_abs(side), _abs(along)));
		fade *= 1.f - smoothstep01((beta - P.yaw_assist_fade) / _max(P.yaw_assist_fade, 1.f));
	}
	float inertia = HandlingInertiaAbout(S.ax_up);
	float cap = P.yaw_assist_max * mu * m_pPhysicsShell->getMass() * g * S.wheelbase * 0.5f;
	float t = _min(inertia * excess * P.yaw_assist, cap) * fade * (crash ? 3.f : 1.f);
	if (t <= 0.f) return;
	float sign = r > 0.f ? -1.f : 1.f;
	S.chassis->applyTorque(up.x * t * sign, up.y * t * sign, up.z * t * sign);
	S.dbg_yaw_assist = t;
	S.dbg_ya_fade = fade;
	S.dbg_ya_reason = crash ? 2 : 1;
}

// Compression is positive. Both strokes use the Hinge2 suspension row so stops and preload
// act at the joint anchors and deliver equal and opposite reactions through the solver.
void CCar::HandlingSuspension(float step)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (!S.chassis || step <= 0.f) return;
	const Fvector up = HandlingDir(S.ax_up);
	const float rest = P.droop_travel > 0.f || P.susp_level > 0.f ? -P.ride_height : 0.f;
	const float sprungWeight = S.sprung_corner_mass * float(m_wheels_map.size()) * EffectiveGravity();
	const bool calibrated = P.droop_travel > 0.f;
	auto recentContact = [&](const SWheel& w) { return S.step_count - w.contact_step < 3; };
	float level = 0.f;
	if (P.susp_level > 0.f)
	{
		Fvector velocity, acceleration;
		m_pPhysicsShell->get_LinearVel(velocity);
		acceleration.sub(velocity, S.lvl_v).div(step);
		S.lvl_v = velocity;
		acceleration.mad(up, -acceleration.dotproduct(up));
		S.lvl_a += (_min(acceleration.magnitude(), 30.f) - S.lvl_a) * _min(1.f, step * 5.f);
		level = (1.f - smoothstep01(S.lvl_a - 0.5f)) * smoothstep01((up.y - 0.98f) / 0.015f);
	}

	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (P.susp_level <= 0.f) w.vho_level_trim = 0.f;
		w.vho_axis_sign = w.vho_dbg_arb = 0.f;
		if (!w.joint || !w.element || !w.joint->GetSuspensionTravel(w.vho_comp_now, w.vho_susp_speed)) continue;
		Fvector axis;
		w.joint->GetAxisDirDynamic(0, axis);
		w.vho_axis_sign = axis.dotproduct(up) >= 0.f ? 1.f : -1.f;
		w.vho_comp_now *= w.vho_axis_sign;
		w.vho_susp_speed *= w.vho_axis_sign;
	}

	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		SWheel* mate = w.vho_arb;
		if (P.anti_roll <= 0.f || !mate || mate->vho_arb != &w || w.bone_id > mate->bone_id ||
		    !w.vho_axis_sign || !mate->vho_axis_sign) continue;
		const float axleShare = clampr(P.roll_front, 0.f, 1.f);
		const float axleFactor = 2.f * (HandlingIsRear(w) ? 1.f - axleShare : axleShare);
		const float spring = _min(HandlingSpringRate(w), HandlingSpringRate(*mate));
		const float mass = _min(w.element->getMass(), mate->element->getMass());
		const float rate = _min(spring * P.anti_roll * axleFactor, 0.15f * mass / (step * step));
		const float twist = w.vho_comp_now - mate->vho_comp_now;
		const float scale = P.anti_roll_travel > 0.f ? twist / P.anti_roll_travel : 0.f;
		w.vho_dbg_arb = rate * twist / _sqrt(1.f + scale * scale);
		mate->vho_dbg_arb = -w.vho_dbg_arb;
	}

	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (!w.vho_axis_sign) continue;
		const float comp = w.vho_comp_now;
		const float speed = w.vho_susp_speed;
		float cs, cd;
		w.joint->GetJointSDfactors(cs, cd);
		const float base = cs * HINGE2_SPRING / w.vho_bump_s;
		if (base <= EPS) continue;
		const float standing = sprungWeight * w.vho_load_k;
		const SWheel* mate = w.vho_arb;
		if (level > 0.f && recentContact(w) && _abs(speed) < 0.15f &&
		    (!mate || (mate->vho_arb == &w && mate->vho_axis_sign && recentContact(*mate) &&
		               _abs(mate->vho_susp_speed) < 0.15f && _abs(comp - mate->vho_comp_now) < 0.04f)))
		{
			const float axleComp = mate ? (comp + mate->vho_comp_now) * 0.5f : comp;
			const float trim = level * base * (axleComp - rest) * step / P.susp_level;
			w.vho_level_trim = clampr(w.vho_level_trim + trim, -0.5f * standing, 0.5f * standing);
		}
		float rate = base;
		float force = base * comp + _max(0.f, w.vho_preload + w.vho_level_trim);
		if (calibrated)
		{
			const float support = _max(standing + w.vho_level_trim, 0.f);
			const float extensionRate = _min(base, 0.85f * support / _max(P.droop_travel, 0.005f));
			if (comp < rest) rate = _max(extensionRate, EPS);
			force = support + rate * (comp - rest);
		}

		float stopDamping = 1.f;
		auto stop = [&](float penetration, float ramp, float stiffness, float direction)
		{
			if (penetration <= 0.f || stiffness <= 0.f) return;
			ramp = _max(ramp, 0.005f);
			const float t = _min(penetration / ramp, 2.f);
			const float stopRate = base * stiffness * t * (1.f + t);
			force += direction * (base * stiffness * ramp * t * t * (0.5f + t / 3.f) +
			                      stopRate * (penetration - t * ramp));
			rate += stopRate;
			if (speed * direction > 0.f) stopDamping += _max(P.bump_damping, 0.f) * t;
		};
		if (calibrated) stop(rest - P.droop_travel - comp, P.droop_ramp, P.droop_stiffness, -1.f);
		stop(comp - P.bump_start, P.bump_ramp, P.bump_stiffness, 1.f);

		const bool bump = speed >= 0.f;
		const float knee = bump ? P.damper_knee : P.damper_rebound_knee;
		const float fast = bump ? 0.3f : clampr(P.damper_rebound_fast, 0.f, 1.f);
		const float v = _abs(speed);
		float valve = bump ? P.damper_bump : P.damper_rebound;
		if (knee > 0.f && v > knee) valve *= (knee + (v - knee) * fast) / v;
		const float bumpTravel = _max(P.bump_start - rest, 0.02f);
		const float progress = smoothstep01(2.f * (comp - rest) / bumpTravel - 1.f);
		const float position = P.damper_soft + (P.damper_firm - P.damper_soft) * progress;
		const float damping = _max(0.05f, floorf(stopDamping * valve * position * 20.f + 0.5f) / 20.f);
		const float spring = rate / base;
		if (spring != w.vho_bump_s || damping != w.vho_bump_d)
			w.joint->SetJointSDfactors(cs / w.vho_bump_s * spring, cd / w.vho_bump_d * damping);
		w.vho_bump_s = spring;
		w.vho_bump_d = damping;
		w.vho_spring_bias = force - rate * comp;
		w.joint->SetSuspensionForce(w.vho_axis_sign * (w.vho_spring_bias + w.vho_dbg_arb));
	}
}

// rolls a flipped car slowly back toward its wheels while RecoverFlip keeps being called (the use key held):
// sideways only, about its long axis, the way whoever holds the use key pushes it (RecoverFlip picks it)
void CCar::HandlingFlip(float step)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (S.flip_timer <= 0.f || !S.chassis) return;
	S.flip_timer -= step;
	Fvector Y = { 0.f, 1.f, 0.f };
	Fvector axis = HandlingDir(S.ax_fwd);
	Fvector up = HandlingDir(S.ax_up);
	float w_target, rem;
	if (_abs(axis.y) < 0.85f)
	{
		// roll angle to upright about the long axis: the car's up and the world's, seen along that axis
		Fvector yp, up_p, c;
		yp.set(Y).mad(axis, -axis.y).normalize_safe();
		up_p.set(up).mad(axis, -up.dotproduct(axis)).normalize_safe();
		float phi = atan2f(c.crossproduct(up_p, yp).dotproduct(axis), up_p.dotproduct(yp));
		if (_abs(phi) < 0.25f && up.y > 0.f)
		{
			S.flip_timer = 0.f;
			S.flip_sign = 0.f;
			return;
		}
		if (S.flip_sign == 0.f) S.flip_sign = phi >= 0.f ? 1.f : -1.f;
		rem = S.flip_sign > 0.f ? (phi >= 0.f ? phi : phi + PI_MUL_2) : (phi <= 0.f ? -phi : PI_MUL_2 - phi);
		w_target = S.flip_sign * _min(rem * 1.2f, P.flip_speed);
	}
	else
	{
		// standing on its nose or tail: tip it over the shortest way
		axis.crossproduct(up, Y);
		float s = axis.magnitude();
		rem = acosf(clampr(up.y, -1.f, 1.f));
		if (rem < 0.25f || s < 0.05f)
		{
			S.flip_timer = 0.f;
			S.flip_sign = 0.f;
			return;
		}
		axis.mul(1.f / s);
		w_target = _min(rem * 1.2f, P.flip_speed);
	}

	// A torque that beats gravity on the lower edge, servoed to a slow roll speed that eases off near upright. It is
	// a force pair on the body one metre above and below its centre, so the wheels simply follow.
	float mass = m_pPhysicsShell->getMass();
	float g = EffectiveGravity();
	float t_max = 2.f * mass * g * _max(S.track * 0.5f, 0.6f);
	Fvector w;
	m_pPhysicsShell->get_AngularVel(w);
	float torque = clampr((w_target - w.dotproduct(axis)) * t_max, -t_max, t_max);
	Fvector f_dir;
	f_dir.crossproduct(axis, Y); // force at +1 m up gives a torque along axis
	const Fvector& c = S.chassis->XFORM().c;
	float half = 0.5f * torque * step;
	S.chassis->applyImpulseVsGF(Fvector().add(c, Y), f_dir, half);
	S.chassis->applyImpulseVsGF(Fvector().sub(c, Y), Fvector().set(f_dir).invert(), half);
	m_pPhysicsShell->applyForce(0.f, 0.25f * g * mass, 0.f); // ease the edge's friction
	S.dbg_ext_force.y += 0.25f * g * mass;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// creature bodies, alive or as ragdolls, cannot shove a standing or slow car: those that may not push it
// (NPCs, ordinary mutants, and the heavy species too, which push with their attacks instead) meet it as a wall
// they cannot move. Drive-through creatures (small animals) also never launch a moving car: it knocks them down
// with a blunt hit and rolls over their bodies. Big creatures (ram_mass) hit by a moving car damage it and jolt
// the driver

void CCar::SetHandlingDriveThrough(LPCSTR species_list)
{
	m_vho.ghost_species.clear();
	m_vho.ghost_cache.clear();
	if (!species_list) return;
	string64 tmp;
	for (int i = 0, cnt = _GetItemCount(species_list); i < cnt; ++i)
	{
		_GetItem(species_list, i, tmp);
		if (tmp[0]) m_vho.ghost_species.push_back(tmp);
	}
}

// by the creature's section (its species is a property of the section): asked every physics step from the contact
// callback, so the answer is kept per section, never per object id, which the game hands to new objects
bool CCar::HandlingIsGhost(CObject* obj)
{
	if (m_vho.ghost_species.empty() || smart_cast<CActor*>(obj)) return false;
	const shared_str& sec = obj->cNameSect();
	auto it = m_vho.ghost_cache.find(sec);
	if (it != m_vho.ghost_cache.end()) return it->second;
	bool ghost = false;
	LPCSTR species = READ_IF_EXISTS(pSettings, r_string, sec, "species", "");
	for (const shared_str& s : m_vho.ghost_species)
		if (!xr_strcmp(*s, species)) ghost = true;
	m_vho.ghost_cache[sec] = ghost;
	return ghost;
}

// A one-sided contact (the car side immovable) sees the car as a static wall, so it pushes the creature out only by
// its penetration correction. Capped at contact_max_vel, as the car's own contacts are, the car overran anyone it met
// faster than 1 m/s and drove through them. Here the cap is the car's speed plus contact_max_vel: the creature is
// carried out of the way at the speed the car comes on, never thrown faster. Only the creature moves.
static void vho_creature_correction(dContact& c, float car_speed, float max_vel)
{
	c.surface.mode &= ~dContactBounce;
	if (c.geom.depth <= 0.f || !(c.surface.mode & dContactSoftERP)) return;
	const float v = clampr(car_speed, 0.f, 40.f) + _max(max_vel, .5f);
	const float erp = v * fixed_step / c.geom.depth;
	if (c.surface.soft_erp > erp)
	{
		if ((c.surface.mode & dContactSoftCFM) && c.surface.soft_erp > 0.f) c.surface.soft_cfm *= erp / c.surface.soft_erp;
		c.surface.soft_erp = erp;
	}
}

void CCar::HandlingCreatureContact(bool& do_colide, bool bo1, dContact& c, SGameMtl* material_1,
                                   SGameMtl* material_2)
{
	if (!do_colide) return;
	dxGeomUserData* ud1 = PHRetrieveGeomUserData(c.geom.g1);
	dxGeomUserData* ud2 = PHRetrieveGeomUserData(c.geom.g2);
	if (!ud1 || !ud2) return;
	CCar* car = smart_cast<CCar*>(ud1->ph_ref_object);
	IPhysicsShellHolder* other = ud2->ph_ref_object;
	dxGeomUserData* own = ud1;
	if (!car)
	{
		car = smart_cast<CCar*>(ud2->ph_ref_object);
		other = ud1->ph_ref_object;
		own = ud2;
	}
	if (!car || !other || !car->m_vho.enabled) return;
	CEntityAlive* ent = smart_cast<CEntityAlive*>(other); // creatures, alive or as ragdolls (not cars)
	if (!ent || smart_cast<CActor*>(ent)) return;
	bool ghost = car->HandlingIsGhost(ent);
	Fvector v;
	car->m_pPhysicsShell->get_LinearVel(v);
	bool fast = v.square_magnitude() >= _sqr(car->m_vho.p.run_over_speed);
	// Without this a creature's own movement force and the character controller's stiff contact (it multiplies the
	// spring tenfold after this callback) moved even a loaded truck about: the contact pushes the creature only.
	bool wall = ghost || car->m_vho.p.creature_push < 1.f;
	// a moving car knocks people and other light creatures aside (HandlingRunOver) instead of riding up onto them
	// and being thrown into the air
	if (fast && (ghost || (car->m_vho.p.run_over_mass > 0.f && CreatureMass(ent) <= car->m_vho.p.run_over_mass)))
	{
		car->HandlingRunOver(ent, true);
		if (!ent->g_Alive())
		{
			do_colide = false; // bodies: the car rolls over them
			return;
		}
		// the living, small animals too, are hit, not driven through (without a contact the AI steps them right
		// through the car): a soft, frictionless contact that pushes them along the ground and never up, so the car
		// cannot climb onto them
		float h = _sqrt(c.geom.normal[0] * c.geom.normal[0] + c.geom.normal[2] * c.geom.normal[2]);
		if (h < 0.3f)
		{
			do_colide = false; // under or on top of the car: nothing to push sideways
			return;
		}
		c.geom.normal[0] /= h;
		c.geom.normal[1] = 0.f;
		c.geom.normal[2] /= h;
		c.surface.mu = 0.f;
		if (wall) vho_creature_correction(c, _sqrt(v.square_magnitude()), car->m_vho.p.contact_max_vel);
		else
		{
			MulSprDmp(c.surface.soft_cfm, c.surface.soft_erp, 0.05f, 0.2f);
			car->HandlingLimitCorrection(c);
		}
		own->contact_immovable = wall;
		return;
	}
	if (fast && ent->g_Alive()) car->HandlingRunOver(ent, false); // too heavy to knock aside: only the blow to the car
	if (!ghost && car->m_vho.p.creature_push >= 1.f) return; // MCM heavy cars off: stock contacts
	if (!fast)
	{
		// Slow. The living meet the car as a firm, frictionless wall along the ground that moves with it: they are
		// pushed out of its way at its own speed and cannot walk into it. The contact is one-sided (wall), so it
		// moves only the creature, never the car. Before, a 1 % spring let a person walking or a slowly driven car
		// sink right through. Bodies, and anyone on the roof or under the floor (a near-vertical normal), keep the
		// soft contact: the car rolls slowly over a body and someone standing on the roof is still held up.
		float h = _sqrt(c.geom.normal[0] * c.geom.normal[0] + c.geom.normal[2] * c.geom.normal[2]);
		if (wall && ent->g_Alive() && h >= 0.3f)
		{
			c.geom.normal[0] /= h;
			c.geom.normal[1] = 0.f;
			c.geom.normal[2] /= h;
			c.surface.mu = 0.f;
			vho_creature_correction(c, _sqrt(v.square_magnitude()), car->m_vho.p.contact_max_vel);
		}
		else
		{
			MulSprDmp(c.surface.soft_cfm, c.surface.soft_erp, 0.01f, 0.1f);
			c.surface.mu = 0.f;
		}
		own->contact_immovable = wall;
	}
	// (a fast car meeting a creature too heavy to knock aside stays a real collision, both ways)
}

// Only soften a low feature if the nearby static triangles fit below its
// height limit. A contact at the foot of a wall is low too.
static bool vho_low_edge(const dxGeomUserData* data, const Fvector& point, const Fvector& up, float headroom)
{
	if (!data || headroom < 0.f || data->cashed_tries.empty()) return false;
	const auto* faces = Level().ObjectSpace.GetStaticTris();
	const auto* vertices = Level().ObjectSpace.GetStaticVerts();
	bool found = false;
	for (int index : data->cashed_tries)
	{
		const auto& tri = faces[index];
		const Fvector& a = vertices[tri.verts[0]];
		const Fvector& b = vertices[tri.verts[1]];
		const Fvector& c = vertices[tri.verts[2]];
		Fvector ap, ab, ac, normal;
		ap.sub(point, a);
		ab.sub(b, a);
		ac.sub(c, a);
		normal.crossproduct(ab, ac);
		const float area = normal.magnitude();
		if (area < EPS_S || _abs(normal.dotproduct(ap)) > .045f * area) continue;
		normal.div(area);
		// Project into the triangle with a small tolerance for contact depth.
		auto outside = [&](const Fvector& v0, const Fvector& v1)
		{
			Fvector edge, rel, side;
			edge.sub(v1, v0);
			rel.sub(point, v0);
			side.crossproduct(edge, rel);
			return side.dotproduct(normal) < -.045f * edge.magnitude();
		};
		if (outside(a, b) || outside(b, c) || outside(c, a)) continue;
		const float limit = headroom + ap.dotproduct(up);
		if (0.f > limit || ab.dotproduct(up) > limit || ac.dotproduct(up) > limit)
			return false;
		found = true;
	}
	return found;
}

// Car body (not the tyres) against everything but creatures: a limited push-out and no bounce, and on static
// ground body_friction, so a body that scrapes a rail or a kerb slides over it instead of catching and launching
void CCar::HandlingBodyContact(bool& do_colide, bool bo1, dContact& c, SGameMtl* material_1, SGameMtl* material_2)
{
	if (!do_colide) return;
	dxGeomUserData* ud1 = PHRetrieveGeomUserData(c.geom.g1);
	dxGeomUserData* ud2 = PHRetrieveGeomUserData(c.geom.g2);
	dxGeomUserData* own = bo1 ? ud1 : ud2;
	dxGeomUserData* other = bo1 ? ud2 : ud1;
	if (!own || !own->ph_ref_object) return;
	CCar* car = smart_cast<CCar*>(own->ph_ref_object);
	if (!car || !car->HandlingActive()) return;
	if (own->object_callbacks && own->object_callbacks->HasCallback(SWheel::WheellCollisionCallback)) return; // tyres
	if (other && other->ph_ref_object && smart_cast<CEntityAlive*>(other->ph_ref_object)) return; // creatures
	const bool on_static = !other || !other->ph_ref_object;
	// a bush hit from the side is pushed through, not struck (HandlingBushPass)
	if (on_static && car->HandlingBushPass(c, bo1 ? material_2 : material_1))
	{
		do_colide = false;
		return;
	}
	if (car->m_vho.p.debug_trace > 0.f && car->m_vho.s.dbg_body_contacts < 60000) ++car->m_vho.s.dbg_body_contacts;
	const auto& p = car->m_vho.p;
	const auto& state = car->m_vho.s;
	if (on_static && p.step_height > 0.f && p.body_friction > 0.f && state.ground_wheels >= 2 && state.chassis)
	{
		const Fvector up = car->HandlingDir(state.ax_up);
		const float sign = bo1 ? 1.f : -1.f;
		Fvector normal, point;
		normal.set(c.geom.normal[0], c.geom.normal[1], c.geom.normal[2]).mul(sign);
		point.set(c.geom.pos[0], c.geom.pos[1], c.geom.pos[2]);
		const float ny = normal.dotproduct(up);
		if (up.y > .7f && ny > -.15f && ny < .96f)
		{
			float nearest = flt_max, height = flt_max;
			for (auto& pair : car->m_wheels_map)
			{
				auto& w = pair.second;
				if (!w.element || state.step_count - w.contact_step > 2) continue;
				Fvector rel;
				rel.sub(point, w.element->XFORM().c);
				const float distance = rel.square_magnitude();
				if (distance < nearest)
				{
					nearest = distance;
					height = rel.dotproduct(up) + w.radius;
				}
			}
			if (height >= -.04f && vho_low_edge(own, point, up, p.step_height - height))
			{
				// Glancing skid contact. Retain the penetration constraint and friction.
				normal.lerp(normal, up, .86f);
				normal.normalize_safe();
				normal.mul(sign);
				c.geom.normal[0] = normal.x;
				c.geom.normal[1] = normal.y;
				c.geom.normal[2] = normal.z;
				MulSprDmp(c.surface.soft_cfm, c.surface.soft_erp, .15f, .35f);
			}
		}
	}
	car->HandlingLimitCorrection(c);
	if (on_static && car->m_vho.p.body_friction > 0.f)
	{
		c.surface.mu = _min(c.surface.mu, car->m_vho.p.body_friction);
		// The triangle collider gives a contact that pushes a body back out of a triangle's back side unlimited friction
		// (mu = flt_max in xrPhysics' CollideIntoGroup, after this callback). A leaning body whose sill or bumper touched
		// the road there was glued to it for that step and the car tripped over its own edge on flat ground. Metal
		// scraping over the road slides: the body keeps body_friction, as the overhaul's tyres keep their grip.
		own->push_keeps_mu = true;
	}
}

// bush_drag: the levels' dense shrubs are solid meshes, so a car meeting one from the side stopped as at a wall or tripped
// over it (22 Nov 2026: a Niva rolled after its front wheel hit a bush at 75 km/h, contact normal 0.13 from horizontal). A
// real car pushes through branches. A contact with a bush material flatter than 45 degrees, for a tyre or the body, is
// dropped and the car is slowed by bush_drag instead (HandlingPhTune). Bush that faces up still carries the car, so it
// never falls through the ground; trees (tree_trunk) and everything else stay solid. 0 = off.
bool CCar::HandlingBushPass(const dContact& c, SGameMtl* mtl)
{
	if (!m_vho.enabled || m_vho.p.bush_drag <= 0.f || !mtl || !mtl->m_Name.size() || !strstr(*mtl->m_Name, "bush")) return false;
	if (_abs(c.geom.normal[1]) > 0.7f) return false;
	m_vho.s.bush_hit = m_vho.s.step_count + 1;
	return true;
}

// How fast a contact may push penetrating bodies apart (contact_max_vel). A fast car that sinks into a rail, a
// kerb or a body between two physics steps otherwise comes out at several m/s, which throws it into the air.
// The contact keeps its stiffness (ERP / CFM): lowering the ERP alone also capped the force a contact can hold at
// contact_max_vel / CFM (about 9 kN for a tyre), whatever the depth, so a heavy wheel, or any wheel over a bump,
// sank steadily into the ground.
void CCar::HandlingLimitCorrection(dContact& c) const
{
	float v = m_vho.p.contact_max_vel;
	if (v <= 0.f || c.geom.depth <= 0.f || !(c.surface.mode & dContactSoftERP)) return;
	float erp = v * fixed_step / c.geom.depth;
	if (c.surface.soft_erp > erp)
	{
		if ((c.surface.mode & dContactSoftCFM) && c.surface.soft_erp > 0.f) c.surface.soft_cfm *= erp / c.surface.soft_erp;
		c.surface.soft_erp = erp;
	}
	c.surface.mode &= ~dContactBounce;
}

// knock: knocked aside with a hit (light creatures and bodies); without, only the blow to the car (heavy ones,
// whose contact stays stock)
void CCar::HandlingRunOver(CObject* obj, bool knock)
{
	const SHandlingParams& P = m_vho.p;
	CEntityAlive* ea = smart_cast<CEntityAlive*>(obj);
	if (!ea) return;
	Fvector v;
	m_pPhysicsShell->get_LinearVel(v);
	float speed = v.magnitude();
	if (speed < P.run_over_speed) return;
	u32 now = Device.dwTimeGlobal;
	auto it = m_vho.run_over_time.find(obj->ID());
	if (it != m_vho.run_over_time.end() && now - it->second < 1000) return;
	m_vho.run_over_time[obj->ID()] = now;
	float m_car = P.real_mass > 0.f ? P.real_mass : m_pPhysicsShell->getMass();
	float m_c = _max(CreatureMass(ea), 1.f);
	SHandling::SRunOver r;
	r.id = obj->ID();
	r.alive = !!ea->g_Alive();
	Fvector fwd, side, rel;
	fwd.set(v).mul(1.f / speed);
	rel.sub(obj->Position(), Position());
	r.car_dir = fwd;
	r.power = r.impulse = r.car_dv = r.shove = 0.f;
	if (knock)
	{
		// knocked ahead and off to the side they are on, a little up; harder by a heavier car, which also needs less
		// speed to kill: a truck at walking pace still crushes a dog
		side.crossproduct(fwd, Fvector().set(0.f, 1.f, 0.f)).normalize_safe();
		if (rel.dotproduct(side) < 0.f) side.invert();
		r.dir.set(fwd).mul(0.75f).mad(side, 0.6f);
		r.dir.y += 0.35f;
		r.dir.normalize_safe();
		r.power = r.alive ? P.run_over_damage * speed * speed * _max(1.f, m_car / 1250.f) : 0.f;
		r.impulse = r.alive ? P.run_over_impulse * speed * clampr(m_car / 1250.f, 0.6f, 3.f) : m_c * speed * 1.2f;
		// the car loses the momentum it hands over, hardly anything for a heavy one
		r.car_dv = speed * m_c / (m_c + m_car);
		r.shove = r.alive ? m_c * speed : 0.f;
	}
	else
		r.dir = fwd;
	// a big creature is a blow to the car: the energy the impact takes from their closing speed (reduced mass), per
	// kg of car, so a heavier car takes less; the driver feels the speed it knocks off the car
	r.car_damage = r.jolt = 0.f;
	if (r.alive && P.ram_mass > 0.f && m_c >= P.ram_mass)
	{
		Fvector cv;
		cv.set(0.f, 0.f, 0.f);
		if (ea->character_physics_support() && ea->character_physics_support()->movement())
			cv.set(ea->character_physics_support()->movement()->GetVelocity());
		rel.y = 0.f;
		rel.normalize_safe();
		float closing = _max(0.f, Fvector().sub(v, cv).dotproduct(rel));
		float mu = m_c * m_car / (m_c + m_car);
		r.car_damage = P.ram_damage * P.collision_damage_scale * 0.5f * mu * closing * closing / m_car;
		r.jolt = mu * closing / m_car;
	}
	if (knock || r.car_damage > 0.f || r.jolt > 0.f) m_vho.run_overs.push_back(r);
}

// creature weight: the ragdoll's for a body, the character controller's for the living (they have no shell)
float CCar::CreatureMass(CEntityAlive* e)
{
	float m = e->GetMass();
	if (m <= 0.f && e->character_physics_support() && e->character_physics_support()->movement())
		m = e->character_physics_support()->movement()->GetMass();
	return m;
}

// People in the car's path who see it coming (or hear it close by) jump aside: a shove through their own
// movement controller, as a hit's knock-back gives, so no AI scheme or planner is touched. Only the player's car.
void CCar::HandlingDodge()
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (P.dodge <= 0.f || !smart_cast<CActor*>(Owner())) return;
	u32 now = Device.dwTimeGlobal;
	if (now < S.dodge_next) return;
	S.dodge_next = now + 150;
	Fvector v;
	m_pPhysicsShell->get_LinearVel(v);
	v.y = 0.f;
	float speed = v.magnitude();
	if (speed < 2.5f) return;
	Fvector dir, pos = Position();
	dir.set(v).mul(1.f / speed);
	float nose = S.wheelbase * 0.6f + 1.f; // from the car's origin to its leading end, roughly
	float half_w = S.track * 0.5f + 0.8f;
	m_vho.near_objects.clear();
	Level().ObjectSpace.GetNearest(m_vho.near_objects, pos, speed * P.dodge_time + nose + half_w, this);
	float loud = 0.6f + 0.4f * clampr(S.rpm / _max(m_max_rpm, 1.f), 0.f, 1.f);
	for (CObject* o : m_vho.near_objects)
	{
		CAI_Stalker* st = smart_cast<CAI_Stalker*>(o);
		if (!st || !st->g_Alive() || st->wounded() || o == Owner()) continue;
		Fvector rel;
		rel.sub(st->Position(), pos);
		rel.y = 0.f;
		float along = rel.dotproduct(dir);
		if (along <= 0.f) continue;
		float ttc = _max(along - nose, 0.f) / speed; // until the leading end reaches them
		if (ttc > P.dodge_time) continue;
		Fvector lat;
		lat.set(rel).mad(dir, -along);
		float off = lat.magnitude();
		if (off > half_w) continue;
		auto it = m_vho.dodge_time.find(o->ID());
		if (it != m_vho.dodge_time.end() && now - it->second < 400) continue; // again while still in the way
		// they must notice it: in sight ahead of them, or close enough to hear (louder at high revs)
		float dist = rel.magnitude();
		Fvector look = st->Direction(), to_car;
		look.y = 0.f;
		look.normalize_safe();
		to_car.set(rel).invert().normalize_safe();
		bool sees = look.dotproduct(to_car) > 0.42f && dist < P.dodge_see;
		bool hears = dist < P.dodge_hear * loud;
		if (!sees && !hears) continue;
		CPHMovementControl* mc = st->character_physics_support() ? st->character_physics_support()->movement() : NULL;
		if (!mc) continue;
		m_vho.dodge_time[o->ID()] = now;
		Fvector side;
		side.crossproduct(Fvector().set(0.f, 1.f, 0.f), dir).normalize_safe();
		bool left = off > 0.05f ? lat.dotproduct(side) < 0.f : ::Random.randI(2) == 0;
		if (left) side.invert();
		float jump = clampr((half_w - off + 0.5f) / _max(ttc, 0.25f), 3.5f, 7.f);
		side.y = 0.3f;
		side.normalize_safe();
		mc->ApplyImpulse(side, mc->GetMass() * jump);
		// and the scripts have them run on that way for a few metres (vho_dodge: a generic AI scheme)
		::luabind::functor<void> dodge_funct;
		if (ai().script_engine().functor("_G.CCar__OnDodge", dodge_funct))
			dodge_funct(st->lua_game_object(), side.x, side.z);
		Msg("[VHO] %s jumps out of the way of %s (%s, %.1f s away)", *o->cName(), *cName(), sees ? "saw it" : "heard it", ttc);
	}
	for (auto it = m_vho.dodge_time.begin(); it != m_vho.dodge_time.end();)
		it = now - it->second >= 400 ? m_vho.dodge_time.erase(it) : std::next(it);
}

bool CCar::IsFlipped()
{
	const SHandlingState& S = m_vho.s;
	// no shell (a car being destroyed, or one a script left without physics): nothing to test
	if (!m_vho.enabled || !S.chassis || !m_pPhysicsShell) return false;
	Fvector v;
	m_pPhysicsShell->get_LinearVel(v);
	// on its side (the car's right axis points up or down) or upside down; a nose-down car in a ditch is not
	return (_abs(HandlingDir(S.ax_right).y) > 0.75f || HandlingDir(S.ax_up).y < -0.2f) && v.magnitude() < 2.f;
}

bool CCar::RecoverFlip()
{
	if (!m_vho.enabled) return false;
	// once rolling it may carry on past the flipped test until it is upright (HandlingFlip clears the timer)
	if (!IsFlipped() && m_vho.s.flip_timer <= 0.f) return false;
	if (m_vho.s.flip_timer <= 0.f)
	{
		// a new push: the car rolls away from the player, its top toward the side he pushes it to (in front of or
		// behind it, or with nobody near, the short way back onto its wheels)
		m_vho.s.flip_sign = 0.f;
		CActor* a = Actor();
		if (a && m_vho.s.chassis)
		{
			Fvector axis = HandlingDir(m_vho.s.ax_fwd), rel, top;
			rel.sub(m_vho.s.chassis->XFORM().c, a->Position());
			rel.y = 0.f;
			top.crossproduct(axis, Fvector().set(0.f, 1.f, 0.f)); // where the top moves rolling about +axis
			float d = top.dotproduct(rel), len = rel.magnitude() * top.magnitude();
			if (len > EPS && _abs(d) > 0.3f * len) m_vho.s.flip_sign = d > 0.f ? 1.f : -1.f;
		}
	}
	m_vho.s.flip_timer = 0.3f;
	m_pPhysicsShell->Enable();
	return true;
}

// Where the driver gets out. The door's own spot stays when a person fits there. Else, as a real driver climbs out whichever
// way is open: beside the car on the door's side, on the other side, behind it, in front of it; and only then over the top
// of a car lying on its side (standing on it). A spot needs ground within reach below, room for a standing person, and a way
// from the seat that no wall or rock blocks, so nobody is put inside the car, in a wall or under the ground. None fits: the
// door's spot, as before.
void CCar::HandlingExitPosition(Fvector& pos)
{
	if (!m_pPhysicsShell || !Visual()) return;
	CObject* person = smart_cast<CObject*>(OwnerActor());
	Fvector eye;
	XFORM().transform_tiny(eye, m_camera_position);
	Fvector centre;
	Center(centre);
	auto clear = [&](const Fvector& from, const Fvector& dir, float range, collide::rq_target tgt) {
		collide::rq_result R;
		return !Level().ObjectSpace.RayPick(from, dir, range, tgt, R, person);
	};
	// on_ground: the spot must be the ground, not the car's own side
	auto fits = [&](const Fvector& p, bool on_ground, Fvector& feet) -> bool {
		collide::rq_result R;
		Fvector start = p;
		start.y += 1.f;
		if (!Level().ObjectSpace.RayPick(start, Fvector().set(0.f, -1.f, 0.f), 4.f, collide::rqtBoth, R, person)) return false;
		Fvector g = start;
		g.y -= R.range;
		if (on_ground && (R.O == this || g.y > centre.y)) return false;
		if (g.y > eye.y + 1.2f || g.y < eye.y - 3.f) return false; // not up on something tall, nor down a drop
		Fvector foot = g, chest = g;
		foot.y += 0.1f;
		chest.y += 1.f;
		if (!clear(foot, Fvector().set(0.f, 1.f, 0.f), 1.7f, collide::rqtBoth)) return false; // headroom
		const Fvector side[4] = { {1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}, {0.f, 0.f, -1.f} };
		for (const Fvector& d : side)
			if (!clear(chest, d, 0.3f, collide::rqtBoth)) return false; // shoulder room
		// the way out from the seat: the car's own body is what is climbed out of, so only the level counts
		Fvector to;
		to.sub(chest, eye);
		float len = to.magnitude();
		if (len > EPS_L && !clear(eye, to.div(len), len, collide::rqtStatic)) return false;
		feet.set(g.x, g.y + 0.05f, g.z);
		return true;
	};
	Fvector feet;
	if (fits(pos, true, feet)) return; // the door's spot: as the stock car does

	// spots around the model's box, in its own frame: the door's side first
	const Fbox& b = Visual()->getVisData().box;
	Fvector mid, eye_l, pos_l;
	b.getcenter(mid);
	Fmatrix inv;
	inv.invert(XFORM());
	inv.transform_tiny(eye_l, eye);
	inv.transform_tiny(pos_l, pos);
	float door_x = pos_l.x - mid.x >= 0.f ? 1.f : -1.f;
	Fvector local[4];
	local[0].set(door_x > 0.f ? b.max.x + 0.5f : b.min.x - 0.5f, mid.y, eye_l.z);
	local[1].set(door_x > 0.f ? b.min.x - 0.5f : b.max.x + 0.5f, mid.y, eye_l.z);
	local[2].set(mid.x, mid.y, b.min.z - 0.6f);
	local[3].set(mid.x, mid.y, b.max.z + 0.6f);
	Fvector world[4];
	for (int i = 0; i < 4; ++i) XFORM().transform_tiny(world[i], local[i]);
	// behind before in front: the end the car's nose does not point to
	Fvector fwd = HandlingDir(m_vho.s.ax_fwd);
	fwd.mul(m_vho.s.front_sign);
	Fvector d2, d3;
	d2.sub(world[2], centre);
	d3.sub(world[3], centre);
	if (d3.dotproduct(fwd) < d2.dotproduct(fwd)) std::swap(world[2], world[3]);
	for (int pass = 0; pass < 2; ++pass)
		for (const Fvector& w : world)
			if (fits(w, pass == 0, feet))
			{
				pos.set(feet);
				return;
			}
}

// Offset in vehicle space first. Bone 0 can be rolled or face along another axis.
Fvector CCar::GetDetectorMountPos()
{
	Fvector p = m_camera_position;
	p.x += .30f;
	p.y += m_vho.p.camera_raise - .32f;
	p.z += .55f * m_vho.s.front_sign;
	Fmatrix inv;
	inv.invert(smart_cast<IKinematics*>(Visual())->LL_GetTransform(0));
	Fvector local;
	inv.transform_tiny(local, p);
	return local;
}

Fvector CCar::GetDriverEyePos()
{
	IKinematics* K = smart_cast<IKinematics*>(Visual());
	Fmatrix inv;
	inv.invert(K->LL_GetTransform(0));
	Fvector p;
	inv.transform_tiny(p, m_camera_position);
	return p;
}

bool CCar::SetLowRange(bool on)
{
	if (!HandlingActive() || m_vho.p.low_range <= 1.f) return false;
	if (on == m_vho.s.low_range_on) return true;
	if (m_vho.s.ground_speed > 2.f) return false; // the transfer box only shifts at a crawl
	m_vho.s.low_range_on = on;
	HandlingApply();
	return true;
}

bool CCar::SetDiffLock(bool on)
{
	if (!HandlingActive() || m_vho.p.diff_lock <= 0.f) return false;
	m_vho.s.diff_locked = on;
	return true;
}

void CCar::HandlingPhUpdate(float step)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	++S.step_count;
	if (m_gear_ratious.size() < 2 || m_driving_wheels.empty()) return;
	if (S.test_on)
	{
		fwp = (S.test_keys & 1) != 0;
		bkp = (S.test_keys & 2) != 0;
		lsp = (S.test_keys & 4) != 0;
		rsp = (S.test_keys & 8) != 0;
		brp = (S.test_keys & 16) != 0;
		S.sprint = (S.test_keys & 32) != 0;
	}

	// forward is toward the steering wheels, also on a model built facing -z
	Fvector fwd = HandlingDir(S.ax_fwd);
	fwd.mul(S.front_sign);
	Fvector lin_vel;
	m_pPhysicsShell->get_LinearVel(lin_vel);
	// S.speed: signed, along the car (forward or back, rolling against the gear). S.ground_speed: how fast the car goes
	// over the ground, whatever way it points (in its own plane, so a slope's climb counts and a fall does not). Speed
	// rules that should not change because the car is sideways (steering, dashboard, drag) use ground_speed
	S.speed = lin_vel.dotproduct(fwd);
	const float lat = lin_vel.dotproduct(HandlingDir(S.ax_right));
	S.ground_speed = _sqrt(S.speed * S.speed + lat * lat);

	// crash: a sudden loss of horizontal speed (walls, trees, vehicles; bodies are too light to cause one).
	// The speed lost over about 0.15 s is collected, then reported once to scripts and may stall the engine.
	{
		Fvector dv, before = S.prev_vel;
		dv.sub(lin_vel, S.prev_vel);
		dv.y = 0.f;
		S.prev_vel = lin_vel;
		float lost = dv.magnitude();
		if (lost > 40.f) lost = 0.f; // teleport or level travel, not a crash
		// crash_rebound: a car is not a ball. A hard hit (3 m/s or more in one step, against the way it was going) leaves
		// it coming back off the obstacle at crash_rebound of the speed lost, at least 0.5 m/s so it can part from it.
		// The solver's push-out and the springs would otherwise throw it back at a third of its speed. Being hit from
		// behind is not this: the speed gained is not lost.
		if (P.crash_rebound > 0.f)
		{
			if (lost >= 3.f)
			{
				Fvector into;
				into.set(dv).mul(-1.f / lost);
				if (before.dotproduct(into) > 2.f)
				{
					if (S.rebound_timer <= 0.f || lost > S.rebound_lost)
					{
						S.rebound_dir = into;
						S.rebound_lost = lost;
					}
					S.rebound_timer = 0.4f;
				}
			}
			if (S.rebound_timer > 0.f)
			{
				S.rebound_timer -= step;
				float limit = _max(P.crash_rebound * S.rebound_lost, 0.5f);
				float along = lin_vel.dotproduct(S.rebound_dir);
				if (along < -limit)
				{
					m_pPhysicsShell->applyImpulse(S.rebound_dir, (-limit - along) * m_pPhysicsShell->getMass());
					lin_vel.mad(S.rebound_dir, -limit - along);
					S.prev_vel = lin_vel;
				}
			}
		}
		S.dbg_crash_lost = lost;
		S.crash_dv = S.crash_dv * (1.f - _min(1.f, step * 8.f)) + lost;
		if (S.crash_cooldown > 0.f)
		{
			S.crash_cooldown -= step;
			if (S.last_crash_speed < 0.f)
			{
				S.last_crash_speed = -_max(-S.last_crash_speed, S.crash_dv); // negative while collecting
				if (S.crash_cooldown <= 0.f)
				{
					S.last_crash_speed = -S.last_crash_speed;
					++S.crash_count;
					HandlingTraceEvent(SHandling::EV_CRASH, "crash", 100);
					if (P.crash_stall_speed > 0.f && S.last_crash_speed >= P.crash_stall_speed) HandlingStall(3);
					S.crash_cooldown = 1.f;
				}
			}
		}
		else if (S.crash_dv > 5.f)
		{
			S.last_crash_speed = -S.crash_dv;
			S.crash_cooldown = 0.15f;
		}
	}

	// ---- pedals and direction
	// Two pedals, in every gearbox mode: forward is the gas in whatever gear is in (in reverse it backs the car up,
	// in neutral it only revs), whichever way the car rolls; back is the brake, only, and holds the car at a
	// standstill. Both at once: braking with the revs up. Reverse is chosen like any gear (gear down below 1st, or the
	// 1st gear key held; HandlingSelectGear). Without the sprint key the throttle opens only to throttle_calm.
	bool clutch_mode = HandlingClutchMode();
	bool reverse_gear = (CurrentTransmission() == 0);
	float throttle_in = fwp ? 1.f : 0.f, brake_in = bkp ? 1.f : 0.f;
	// Without sprint the pedal goes only to throttle_calm, deeper up a slope the way the car is heading (calm_hill:
	// full from about 3 % + 1 / calm_hill), as a calm driver still presses harder to keep a car climbing
	float calm = P.throttle_calm;
	if (P.calm_hill > 0.f && calm < 1.f)
	{
		float climb = reverse_gear ? -fwd.y : fwd.y;
		calm += (1.f - calm) * clampr((climb - 0.03f) * P.calm_hill, 0.f, 1.f);
	}
	bool sprint = S.sprint;
	throttle_in *= sprint ? 1.f : calm;
	// the same for the brake key: without sprint it presses the pedal only to brake_calm, short of locking the
	// wheels on most ground; with sprint held it stamps on it
	brake_in *= sprint ? 1.f : clampr(P.brake_calm, 0.f, 1.f);
	// and it builds while held, as a foot squeezes a pedal: it bites at brake_bite of that, then presses harder over
	// brake_build seconds (half that with sprint), so a tap slows the car and only a long press brakes hard
	if (brake_in > 0.f && P.brake_build > 0.f)
	{
		S.brake_hold = _min(1.f, S.brake_hold + step / (P.brake_build * (sprint ? 0.5f : 1.f)));
		float bite = clampr(P.brake_bite, 0.f, 1.f);
		brake_in *= bite + (1.f - bite) * S.brake_hold;
	}
	else
		S.brake_hold = 0.f;
	throttle_in *= ThrottleFactor();

	float health = GetfHealth();
	bool engine_ok = b_engine_on && health > P.disable_health;
	float health_k = 1.f;
	if (health < P.low_health_start && P.low_health_start > P.disable_health)
	{
		float t = (health - P.disable_health) / (P.low_health_start - P.disable_health);
		clamp(t, 0.f, 1.f);
		health_k = P.low_health_power + (1.f - P.low_health_power) * t;
	}

	const float available = engine_ok ? P.power_scale * health_k * S.heat_k : 0.f;
	if (!engine_ok) throttle_in = 0.f;
	S.throttle = approach(S.throttle, throttle_in, P.throttle_rise, P.throttle_fall, step);
	S.brake = approach(S.brake, brake_in, P.brake_rise, 8.f, step);
	S.dbg_thr_in = throttle_in;
	S.dbg_brk_in = brake_in;
	if ((S.throttle > 0.f || S.brake > 0.f) && !m_pPhysicsShell->isEnabled()) m_pPhysicsShell->Enable();

	// hand brake: pulled at a standstill it also opens the clutch (free revs, a launch on release); at speed it
	// takes grip from the rear tyres (HandlingContact), so a short pull starts a slide instead of braking hard
	bool hand = brp || S.hold_brake || S.hand_latched;
	// the lever takes handbrake_rise seconds to pull fully, so a tap only slows the rear wheels
	S.hand_k = P.handbrake_rise > 0.f ? approach(S.hand_k, brp ? 1.f : 0.f, 1.f / P.handbrake_rise, 8.f, step) :
		(brp ? 1.f : 0.f);
	// only from a standstill: at speed the hand brake works on the rear wheels and leaves the clutch alone
	// (never with the clutch pedal: the driver works the clutch)
	// (handbrake_declutch 2: at any speed, so locking the rear wheels never drags the engine down and stalls it)
	S.declutched = !clutch_mode && brp && P.handbrake_declutch > 0.f &&
		(P.handbrake_declutch >= 2.f || S.declutched || S.ground_speed < 1.5f);
	S.hand_slide = approach(S.hand_slide, brp ? S.hand_k : 0.f, 10.f, P.handbrake_recover, step);
	// park_hold_speed: the same key both drifts and parks. Moving, the hand brake works on its own wheels (the rear ones),
	// for as long as it is held: holding it through a long slide stays a hand-brake slide. Once the car is down to this
	// speed (m/s) with the key still held, or the key is pulled with the car already standing, it holds every wheel as the
	// parking brake does, so a car held on a hill does not creep down on its locked rear wheels. Speed decides, not how
	// long the key is held; and once holding it stays so until the key is let go (no flicking between the two around
	// the threshold). 0 = the held key always brakes its own wheels only
	if (!brp || P.park_hold_speed <= 0.f)
		S.park_hold = false;
	else if (!S.park_hold)
	{
		Fvector v;
		m_pPhysicsShell->get_LinearVel(v);
		if (v.magnitude() < P.park_hold_speed) S.park_hold = true;
	}

	// ---- gearbox
	S.shift_timer = _max(0.f, S.shift_timer - step);
	S.auto_timer = _max(0.f, S.auto_timer - step);
	float wheel_w = 0.f;
	for (SWheelDrive& d : m_vho.drive)
		wheel_w += d.ASpeed() * d.gear_factor; // reference shaft speed, conjugate to wheel torque
	wheel_w /= _max(float(m_vho.drive.size()), 1.f);
	S.wheel_dist += _abs(wheel_w) * m_ref_radius * step; // like a gearbox-driven odometer: wheelspin counts
	float rpm_idle = m_min_rpm;
	float rpm_max = m_max_rpm;
	// The automatic box decides from ground speed (not wheel spin, which jumps over bumps and in the air)
	// and from a slow throttle average, with hysteresis between the up and down points.
	float ground_target = _abs(S.speed) / _max(m_ref_radius, 0.1f);
	S.ground_w += (ground_target - S.ground_w) * _min(1.f, step * 4.f);
	S.shift_throttle += (S.throttle - S.shift_throttle) * _min(1.f, step * 1.5f);
	bool grounded = false;
	for (SWheelDrive& d : m_vho.drive)
		if (S.step_count - d.pwheel->contact_step < 6) grounded = true;

	if (P.automatic > 0.f && !reverse_gear && !S.neutral && engine_ok && grounded && S.shift_timer <= 0.f &&
	    S.auto_timer <= 0.f)
	{
		size_t gear = CurrentTransmission();
		size_t top = m_gear_ratious.size() - 1;
		float thr = S.shift_throttle;
		// uphill the box shifts as at full throttle, keeping the revs up until the slope eases (hill_shift)
		if (P.hill_shift > 0.f) thr = _max(thr, clampr((fwd.y - 0.02f) * P.hill_shift, 0.f, 1.f));
		float up_full = P.shift_up_rpm > 0.f ? P.shift_up_rpm * RPM_TO_RAD : _min(m_power_rpm * 1.05f, rpm_max * 0.95f);
		float down_full = P.shift_down_rpm > 0.f ? P.shift_down_rpm * RPM_TO_RAD : _max(m_torque_rpm * 0.75f, rpm_idle * 1.5f);
		// calm driving shifts early and keeps the revs low (about 40 % of the full-throttle point at a light
		// throttle, 60 % at the calm one), a floored pedal holds each gear to the power peak
		float up = _max(up_full * (0.38f + 0.62f * thr * thr), rpm_idle * 2.2f);
		float down = rpm_idle * 1.3f + (down_full - rpm_idle * 1.3f) * thr * thr;
		float rpm_here = S.ground_w * _abs(m_gear_ratious[gear][0]);

		// What the car works against (slope, rolling, drag) and what a gear can pull at full throttle, both in
		// real-vehicle newtons: no upshift into a gear that would bog down on a hill, kick down when this one can't.
		float m_real = P.real_mass > 0.f ? P.real_mass : m_pPhysicsShell->getMass();
		float r = _max(m_ref_radius, 0.1f);
		float load = m_real * EffectiveGravity() * (fwd.y + P.rolling_resistance) + P.drag * S.ground_speed * S.ground_speed;
		auto pull = [&](size_t g) {
			float ratio_g = _abs(m_gear_ratious[g][0]);
			float rpm_g = clampr(S.ground_w * ratio_g, rpm_idle, rpm_max);
			return HandlingEngineTorque(rpm_g) * available * ratio_g * P.driveline_efficiency / r;
		};
		float reserve = m_real * P.auto_up_reserve; // acceleration left in hand after an upshift, m/s2

		// never up while braking (the slow throttle average still remembered the throttle before it)
		if (gear < top && S.locked && !S.clutch_held && !hand && S.brake < 0.05f &&
		    S.speed > 0.f && _abs(lat) < 0.4f * S.speed && rpm_here > up && S.ground_w * m_gear_ratious[gear + 1][0] > down * 1.15f &&
		    (rpm_here > rpm_max * 0.97f || pull(gear + 1) > load + reserve))
			HandlingShift(gear + 1);
		else if (gear > 1 && rpm_here < down && S.ground_w * m_gear_ratious[gear - 1][0] < up * 0.85f)
			HandlingShift(gear - 1);
		else if (gear > 1 && thr > 0.7f && pull(gear) < load && S.ground_w * m_gear_ratious[gear - 1][0] < up * 0.9f)
		{
			HandlingShift(gear - 1); // kick down: this gear is losing the fight against the hill
			S.auto_timer = _max(S.auto_timer, P.shift_cooldown * 2.f); // and stay down for a while
		}
	}

	// ---- engine and automatic clutch
	float ratio = m_current_gear_ratio;
	float abs_ratio = _abs(ratio);
	float shaft = wheel_w * ratio; // engine-side speed, positive when turning the way the gear drives
	// The clutch is open while shifting (the automatic clutch), with the hand brake pulled at a standstill, in
	// neutral, and with the clutch pedal while its key is down. The clutch pedal never opens it by itself.
	bool shifting = !clutch_mode && S.shift_timer > 0.f;
	bool pedal = S.clutch_held; // the clutch key works with the automatic clutch too
	bool rev_free = S.declutched || pedal || S.neutral; // engine revs freely
	float rpm_launch = _max(P.launch_rpm * RPM_TO_RAD, rpm_idle * 1.1f);
	u32 tf = 0; // trace flags of this step
	bool clutch_strict = false, car_spun = false; // this step's clutch rule, for idle_creep below
	bool clutch_open = shifting || rev_free; // nothing reaches the wheels: no drive, no engine braking

	if (!b_engine_on)
	{
		S.locked = false;
		S.rpm = approach(S.rpm, 0.f, 0.f, P.rev_down_rate * RPM_TO_RAD, step);
	}
	else
	{
		bool braking = S.brake > 0.05f || hand; // braking opens it, throttle or not: a brake never stalls it
		// Driven wheels skidding far below the road speed (braked into a lock): the automatic clutch lets go, as a
		// driver dips the clutch, so the engine drops to idle instead of being dragged down to a stop with the
		// wheels. It bites again once they roll. (The clutch pedal is the driver's.)
		float road = S.ground_w * abs_ratio;
		bool skid = braking && !clutch_mode && road > rpm_idle && shaft < road * 0.7f;
		bool open = shifting || rev_free || skid;
		clutch_open = open;
		// Manual box in a gear above launch_gears behaves like a real clutch left engaged: it neither slips to
		// save a labouring engine nor holds launch revs while pulling away, and coasting off the throttle keeps the
		// engine connected, so too high a gear for the speed and slope stalls it. Only braking (foot brake or hand
		// brake with the throttle shut) opens the clutch, like a driver dipping it to stop. The automatic (torque
		// converter), the launch gears and reverse keep the forgiving clutch.
		bool high_gear = P.lug_stall > 0.f && P.automatic <= 0.f && !reverse_gear &&
			CurrentTransmission() > size_t(_max(P.launch_gears, 1.f));
		// Only an automatic clutch may slip to save the engine in a spin.
		// The clutch lets go and the revs follow the throttle, falling only as fast as an engine's do, and the driven wheels
		// keep their torque. From about 24 degrees of sideslip (sin 0.41 of the speed over the ground) above walking pace, or
		// travelling backwards against the gear faster than 3 m/s (after a spin). It ends once the car is back within about
		// 12 degrees of its path and going the gear's way, plus 0.5 s (was a flat 1.5 s after any of it), so the clutch
		// bites again soon but not while the car still crosses its line.
		// Rolling slowly backwards against the gear (on a slope, after a bump) is NOT a spin: the clutch and idle creep
		// below hold against it like any car in gear.
		{
			float side = lin_vel.dotproduct(HandlingDir(S.ax_right));
			float along = S.speed * (ratio < 0.f ? -1.f : 1.f);
			bool sideways = _abs(side) > 2.f && _abs(side) > 0.41f * S.ground_speed;
			bool back_fast = along < -3.f;
			bool straight = (_abs(side) < 0.21f * S.ground_speed || S.ground_speed < 1.f) && along > -0.5f;
			if (sideways || back_fast) S.spun_timer = 0.5f;
			else if (S.spun_timer > 0.f && !straight) S.spun_timer = 0.5f; // still crossing its line
			else S.spun_timer = _max(S.spun_timer - step, 0.f);
		}
		bool spun = !clutch_mode && S.spun_timer > 0.f;
		// with the clutch pedal every gear is strict: let the clutch out too early or too slowly and it stalls
		bool strict = !spun && (clutch_mode || (high_gear && !braking));
		clutch_strict = strict;
		car_spun = spun;
		bool can_stall = P.lug_stall > 0.f;
		// the engine dies only after stall_time below stall_rpm (default half the idle): a wheel catching a rock
		// or a dip in the revs while the driver reacts is survived, a gear the car cannot pull is not
		float rpm_stall = P.stall_rpm > 0.f ? P.stall_rpm * RPM_TO_RAD : rpm_idle * 0.5f;
		bool dying = false; // held below rpm_stall this step
		// Under throttle the automatic clutch (or the torque converter) lets the engine run up toward slip_top
		// while the wheels are slow (pulling away, a steep hill, deep mud): it slips instead of lugging, so the
		// revs rise with the throttle and the engine works where it has torque.
		float slip_top = P.automatic > 0.f ?
			(P.tc_stall_rpm > 0.f ? P.tc_stall_rpm * RPM_TO_RAD : rpm_launch * 1.2f) :
			(P.slip_rpm > 0.f ? P.slip_rpm * RPM_TO_RAD : rpm_launch);
		slip_top = _min(slip_top, rpm_max * 0.9f);
		float slip_target = rpm_idle + (slip_top - rpm_idle) * S.throttle;
		bool lugging = !strict && S.throttle > 0.3f && shaft < slip_target * 0.85f;
		if (S.locked && (open || (shaft < rpm_idle * 0.9f && !strict) || lugging || (spun && shaft < S.rpm * 0.9f))) S.locked = false;
		if (!S.locked && !open && !lugging && shaft >= rpm_idle && shaft >= S.rpm - 50.f * RPM_TO_RAD) S.locked = true;
		S.clutch_engage = strict && !S.locked && !open ? _min(1.f, S.clutch_engage + step / _max(P.clutch_time, 0.1f)) : 0.f;
		tf |= (strict ? TF_STRICT : 0) | (braking ? TF_BRAKING : 0) | (lugging ? TF_LUGGING : 0) | (open ? TF_OPEN : 0) |
			(high_gear ? TF_HIGH_GEAR : 0) | (!open && shaft < -0.1f * rpm_idle ? TF_AGAINST : 0) |
			(strict && !S.locked && !open ? TF_ENGAGING : 0);

		if (S.locked)
		{
			S.rpm += (shaft - S.rpm) * _min(1.f, step * 25.f);
			if (strict && S.rpm < rpm_stall)
			{
				if (!can_stall) S.rpm = rpm_stall;
				else dying = true;
			}
		}
		else if (strict && !open)
		{
			// the clutch drags the engine down toward the gearbox speed; the engine fights back with its torque.
			// Letting the clutch out, the engine helps itself to up to clutch_assist of throttle while its revs sag
			// below 1.5 x idle, a touch of gas a driver would give: without the gas key the car moves off gently and
			// the revs settle back to idle, with it the driver's throttle is the gas.
			float assist = 0.f;
			if (P.clutch_assist > 0.f)
			{
				float top = rpm_idle * 1.5f;
				assist = clampr(P.clutch_assist, 0.f, 1.f) * clampr((top - S.rpm) / _max(top - rpm_stall, 1.f), 0.f, 1.f);
			}
			const float idle = clampr(P.idle_hold, 0.f, 1.f) * clampr((rpm_idle - S.rpm) / _max(rpm_idle - rpm_stall, 1.f), 0.f, 1.f);
			float t_avail = HandlingEngineTorque(S.rpm) * available * _max(S.throttle, _max(idle, assist));
			float t_clutch = S.clutch_engage * 1.5f * m_a * available;
			float d_rpm = (t_avail - t_clutch) / _max(P.engine_inertia, 0.05f) * step;
			S.rpm = d_rpm > 0.f ? _min(S.rpm + d_rpm, _max(S.rpm, rpm_launch)) : S.rpm + d_rpm;
			if (S.rpm <= shaft + 50.f * RPM_TO_RAD) S.locked = true;
			else if (S.rpm < rpm_stall)
			{
				if (!can_stall) S.rpm = rpm_stall;
				else dying = true;
			}
		}
		else
		{
			float thr = shifting ? 0.f : S.throttle;
			// Rolling back against a selected gear still loads the slipping clutch.
			float top = rev_free ? rpm_max : slip_top;
			float target = rpm_idle + (top - rpm_idle) * thr;
			if (!open && shaft > target) target = shaft;
			// free revs follow the torque curve: quick through the mid range, slower near the top
			float curve = m_a > EPS ? clampr(HandlingEngineTorque(S.rpm) / m_a, 0.3f, 1.f) : 1.f;
			S.rpm = approach(S.rpm, target, P.rev_up_rate * RPM_TO_RAD * _max(thr, 0.35f) * curve,
			                 P.rev_down_rate * RPM_TO_RAD, step);
			if (rev_free && S.rpm >= rpm_max) S.rpm = rpm_max - 250.f * RPM_TO_RAD; // limiter bounce
		}
		// below stall rpm the engine labours (never backwards); it dies once that has lasted stall_time, unless the
		// clutch, the throttle or the wheels bring it back first
		S.stall_timer = dying ? S.stall_timer + step : 0.f;
		if (dying) S.rpm = _max(S.rpm, 0.f);
		if (dying && S.stall_timer >= P.stall_time)
		{
			S.stall_timer = 0.f;
			HandlingStall(4);
		}
	}
	S.clutch = S.locked ? 1.f : (rev_free || S.rpm <= EPS ? 0.f : _max(0.f, _min(1.f, shaft / S.rpm)));
	tf |= (S.locked ? TF_LOCKED : 0) | (shifting ? TF_SHIFTING : 0) | (rev_free ? TF_REV_FREE : 0) |
		(S.declutched ? TF_DECLUTCHED : 0) | (S.neutral ? TF_NEUTRAL : 0) | (pedal ? TF_PEDAL : 0) |
		(b_engine_on ? TF_ENGINE_ON : 0) | (clutch_mode ? TF_CLUTCH_MODE : 0) | (P.automatic > 0.f ? TF_AUTOMATIC : 0) |
		(hand ? TF_HAND : 0) | (grounded ? TF_GROUNDED : 0) | (S.park_hold ? TF_PARK : 0);
	S.dbg_shaft = shaft;

	// Drivetrain inertia: with the clutch in, the engine, flywheel and gearbox turn with the driven wheels
	// (engine_inertia x ratio^2, shared out between them). A wheel that loses grip in a spin, a slide or a jump
	// keeps turning, and the revs with it, until the tyres slow it, as on a real car. A slipping clutch or a torque
	// converter couples part of it, an open one none. Changed in steps so the bodies are not reset every step.
	if (P.drivetrain_inertia > 0.f)
	{
		float couple = !b_engine_on || clutch_open ? 0.f : (S.locked ? 1.f : 0.35f);
		float n = _max(float(m_vho.drive.size()), 1.f);
		float extra = couple * P.drivetrain_inertia * P.engine_inertia * abs_ratio * abs_ratio * P.driveline_efficiency *
			S.mass_k / n;
		extra = _min(extra, P.inertia_cap);
		for (SWheelDrive& d : m_vho.drive)
		{
			const float reflected = extra * d.gear_factor * d.gear_factor;
			float cur = d.pwheel->vho_inertia;
			if ((reflected <= 0.f) != (cur <= 0.f) || _abs(reflected - cur) > 0.1f * _max(reflected, cur))
				HandlingSetWheelInertia(*d.pwheel, reflected);
		}
	}

	// idle control: with the clutch in and the revs dragged below idle, the engine opens its own throttle up to
	// idle_hold (fully at stall rpm) to hold the idle, as a real one does, so it creeps instead of dying
	float thr_engine = S.throttle;
	if (P.idle_hold > 0.f && b_engine_on && (S.locked || S.clutch_engage > 0.f) && S.rpm < rpm_idle)
	{
		float stall = P.stall_rpm > 0.f ? P.stall_rpm * RPM_TO_RAD : rpm_idle * 0.5f;
		float k = clampr((rpm_idle - S.rpm) / _max(rpm_idle - stall, 1.f), 0.f, 1.f);
		thr_engine = _max(thr_engine, clampr(P.idle_hold, 0.f, 1.f) * k);
	}
	float t_engine = HandlingEngineTorque(S.rpm) * available * thr_engine;
	const float rpm_margin = rpm_max - _max(S.rpm, S.locked ? shaft : 0.f);
	if (rpm_margin <= 0.f) t_engine = 0.f;
	else if (P.governor_band > 0.f) t_engine *= smoothstep01(rpm_margin / (P.governor_band * RPM_TO_RAD));
	float t_shaft = 0.f;
	// shifting, the clutch key, neutral, the declutched hand brake or a braked skid: the clutch is open and the wheels
	// roll free of the engine (only brakes, tyres and air slow the car)
	if (b_engine_on && !clutch_open)
	{
		if (S.locked)
		{
			// engine braking grows with the square of the revs: off the throttle the car mostly glides and the
			// revs fall slowly with the speed; only high revs (low gear, over-rev) hold it back hard
			float rev = S.rpm / rpm_max;
			float t_brake = P.engine_brake * m_a * rev * rev * (1.f - thr_engine);
			t_shaft = t_engine - t_brake;
		}
		else if (S.clutch_engage > 0.f)
			t_shaft = S.clutch_engage * 1.5f * m_a * available; // what the clutch passes while it bites
		else
		{
			t_shaft = t_engine; // slipping clutch passes engine torque, not engine braking
			// a torque converter multiplies it while slipping hard, fading out as the speeds meet
			if (P.automatic > 0.f && P.tc_multiply > 1.f && S.rpm > EPS)
				t_shaft *= 1.f + (P.tc_multiply - 1.f) * clampr(1.f - shaft / (S.rpm * 0.85f), 0.f, 1.f);
			// idle_creep: in gear with the clutch slipping (the automatic clutch or a torque converter, not the clutch
			// pedal), an idling engine still drags the car its gear's way with this share of its peak torque, fading out
			// as the driveline reaches idle speed: on the flat the car creeps at walking pace, a slight slope or a bump
			// cannot roll it back, a steeper one does, slowly. Not a hill hold: it is the engine's torque, and it can lose
			// (S9.2; before, a car rolling back in gear was taken for a spin and freewheeled)
			if (P.idle_creep > 0.f && !clutch_strict && !car_spun && S.rpm > EPS && engine_ok)
			{
				float creep = clampr(P.idle_creep, 0.f, 0.5f) * m_a * available * clampr(1.f - shaft / _max(rpm_idle, 1.f), 0.f, 1.f);
				t_shaft = _max(t_shaft, creep);
			}
		}
	}
	m_current_rpm = S.rpm;
	m_current_engine_power = t_engine * S.rpm;

	float overrev = P.overrev_rpm > 0.f ? P.overrev_rpm * RPM_TO_RAD : rpm_max * 1.05f;
	S.overrev = b_engine_on && S.rpm > overrev;
	if (S.overrev && P.overrev_damage > 0.f)
		S.pending_damage += P.overrev_damage * _min((S.rpm / overrev - 1.f) / 0.25f, 2.f) * step;

	// ---- torques per wheel (positive drive = toward the gear's direction)
	float dir = ratio < 0.f ? -1.f : 1.f;
	float wheel_load = m_pPhysicsShell->getMass() * EffectiveGravity() / _max(u32(m_wheels_map.size()), u32(1));
	float grip_sum = 0.f;
	S.ground_wheels = 0;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		w.vho_drive = 0.f;
		const SHandlingSurface* s = (S.step_count - w.contact_step < 4) ? HandlingSurface(w.contact_mtl) : NULL;
		float s_grip, s_rolling, s_slip;
		HandlingSurfaceFactors(s, s_grip, s_rolling, s_slip);
		if (S.step_count - w.contact_step < 4)
		{
			grip_sum += s_grip;
			++S.ground_wheels;
		}
		// rolling resistance only on a wheel that touches the ground: in the air nothing presses on the tyre. Applied
		// there at the standing load, it slowed a light (10 kg) free wheel by a sixth in 0.3 s of air, so it landed
		// sliding
		float rolling = P.rolling_resistance * s_rolling;
		w.vho_resist = m_axle_friction + (S.step_count - w.contact_step < 4 ? rolling * wheel_load * w.radius : 0.f);
	}

	if (S.ground_wheels)
		S.ground_mu = (P.tyre_friction > 0.f ? P.tyre_friction : 1.f) * P.grip_scale * P.weather_grip * grip_sum / float(S.ground_wheels);
	float t_wheels = t_shaft * abs_ratio * P.driveline_efficiency * S.mass_k / _max(float(m_vho.drive.size()), 1.f);
	for (SWheelDrive& d : m_vho.drive)
		d.pwheel->vho_drive += t_wheels * d.gear_factor;
	S.dbg_t_engine = t_engine;
	S.dbg_t_shaft = t_shaft;
	S.dbg_t_wheels = t_wheels;
	S.dbg_flags = tf | (S.dbg_yaw_assist > 0.f ? TF_YAW_ASSIST : 0);

	const bool parked = S.hold_brake || S.hand_latched || S.park_hold; // every wheel, fully
	auto brake_wheel = [&](SWheel& w, float foot, float hand_torque) {
		w.vho_resist += BRAKE_UNIT * foot * P.brake_scale * S.mass_k * S.brake;
		if (hand && (parked || P.handbrake_rear_only <= 0.f || HandlingIsRear(w)))
			w.vho_resist += BRAKE_UNIT * hand_torque * P.handbrake_scale * S.mass_k * (parked ? 1.f : S.hand_k);
	};
	if (P.brake_g > 0.f)
		for (auto& it : m_wheels_map)
		{
			// sized from the vehicle (HandlingSizeBrakes): every wheel brakes, as on every real vehicle
			SWheel& w = it.second;
			w.vho_resist += w.vho_brake_full * P.brake_scale * S.brake;
			if (hand && (parked || P.handbrake_rear_only <= 0.f || HandlingIsRear(w)))
				w.vho_resist += w.vho_hand_full * P.handbrake_scale * (parked ? 1.f : S.hand_k);
		}
	else if (P.brake_all_wheels > 0.f && !m_breaking_wheels.empty())
	{
		// models that leave wheels without brakes (KamAZ semi) brake every wheel with their mean brake
		float foot = 0.f, hand_t = 0.f;
		for (SWheelBreak& b : m_breaking_wheels)
		{
			foot += b.break_torque;
			hand_t += b.hand_break_torque;
		}
		foot /= float(m_breaking_wheels.size());
		hand_t /= float(m_breaking_wheels.size());
		for (auto& it : m_wheels_map)
			brake_wheel(it.second, foot, hand_t);
	}
	else
		for (SWheelBreak& b : m_breaking_wheels)
			brake_wheel(*b.pwheel, b.break_torque, b.hand_break_torque);

	// one joint motor per wheel: either a torque source toward the drive direction or a brake toward zero.
	// The velocity cap is the engine's inertia: a wheel that loses grip spins up about as fast as the engine
	// revs through the gear, so wheelspin shows in the rpm instead of the wheel flaring instantly.
	float spin_step = _max(2.f * P.rev_up_rate * RPM_TO_RAD * step / _max(abs_ratio, 1.f), 0.2f);
	// Differentials. Drive torque is handed out in equal shares, so an open differential is modelled by what it
	// can pass on: when one side runs away from the other (a wheel in the air, on ice or in mud) by more than the
	// turn and ordinary tyre slip explain, the side that grips gets only what the spinning side can hold, almost
	// nothing, while the spinning side spins up and the engine revs with it instead of pushing the car. A self-locking axle differential keeps
	// diff_axle_bias of it (GAZ-66). The diff lock locks the centre / inter-axle differential, with
	// diff_lock_axles the axle differentials too.
	bool lock_centre = S.diff_locked && P.diff_lock > 0.f;
	bool lock_axles = lock_centre && P.diff_lock_axles > 0.f;
	S.dbg_flags |= (lock_centre ? TF_LOCK_CENTRE : 0) | (lock_axles ? TF_LOCK_AXLES : 0);
	{
		Fvector w_body, fwd = HandlingDir(S.ax_fwd);
		fwd.mul(S.front_sign);
		m_pPhysicsShell->get_AngularVel(w_body);
		float slack = 1.f + 0.05f * _abs(S.speed); // m/s of rim speed difference that is ordinary tyre slip
		auto pass = [&](float excess, float floor) { return excess <= slack ? 1.f : _max(slack / excess, floor); };
		// An open differential passes the gripping side what the spinning one holds. Off the ground that is next to
		// nothing, but a tyre spinning on the road still holds its sliding friction, so the other side keeps
		// pushing with as much (the share of the drive torque, at least the differential's own floor).
		// (with the load the wheel carries now: the inside wheel of a bend, unloaded, holds less and spins first)
		auto hold = [&](SWheel& x) {
			if (S.step_count - x.contact_step >= 4) return 0.f;
			float g, r, sl;
			HandlingSurfaceFactors(HandlingSurface(x.contact_mtl), g, r, sl);
			float mu = (P.tyre_friction > 0.f ? P.tyre_friction : 1.f) * g * P.grip_scale * P.weather_grip *
				_min(P.slide_grip, 1.f);
			return mu * HandlingWheelLoad(x, wheel_load) * x.radius;
		};
		auto hold_k = [&](float held, float drive) { return drive > EPS ? clampr(held / drive, 0.f, 1.f) : 1.f; };
		float v_grp[2] = {0.f, 0.f};
		int n_grp[2] = {0, 0};
		for (SWheelDrive& d : m_vho.drive)
		{
			SWheel& w = *d.pwheel;
			w.vho_rim = d.ASpeed() * w.radius;
			v_grp[w.vho_diff_group] += w.vho_rim * dir;
			++n_grp[w.vho_diff_group];
		}
		float k_centre = 1.f;
		int fast_grp = -1; // the axle group running away from the other (open centre differential)
		if (P.diff_center > 0.f && !lock_centre && n_grp[0] && n_grp[1])
		{
			int fast = v_grp[0] / n_grp[0] > v_grp[1] / n_grp[1] ? 0 : 1;
			float held = 0.f, drive = 0.f;
			for (SWheelDrive& d : m_vho.drive)
				if (d.pwheel->vho_diff_group == fast)
				{
					held += hold(*d.pwheel);
					drive += _max(d.pwheel->vho_drive, 0.f);
				}
			k_centre = pass(_abs(v_grp[0] / n_grp[0] - v_grp[1] / n_grp[1]), _max(0.04f, hold_k(held, drive)));
			fast_grp = fast;
		}
		for (SWheelDrive& d : m_vho.drive)
		{
			SWheel& w = *d.pwheel;
			// The cut goes to the side that grips: it gets only what the spinning side holds. The spinning side keeps
			// its share and runs away (as fast as the engine can rev it), so the revs climb with the wheelspin, as with
			// a real open differential, instead of the engine being held down by wheels that cannot take its torque.
			float k = w.vho_diff_group == fast_grp ? 1.f : k_centre;
			SWheel* m = w.vho_diff_mate;
			if (m && !lock_axles && m->element && w.element)
			{
				// the wheels of an axle turn at different speeds in a bend; only the rest is slip
				Fvector rel, turn;
				rel.sub(w.element->XFORM().c, m->element->XFORM().c);
				turn.crossproduct(w_body, rel);
				// the side running away is the one faster in the gear's direction beyond the bend (S12; the raw rim speeds
				// picked the outer wheel of a tight bend even while the inner one spun)
				float ahead = w.vho_rim - m->vho_rim - turn.dotproduct(fwd);
				SWheel& spinning = ahead * dir > 0.f ? w : *m;
				float excess = _abs(ahead);
				// A self-locking (clutch) differential, diff_axle_bias = its lock S: while one side turns faster than the
				// other (beyond the bend), its clutches take up to S of the torque coming in from the faster side and give
				// it to the slower one: shares 1 - S and 1 + S (S12; before, the faster wheel kept its whole share and
				// ran away, and the lock only spared the gripping wheel the open differential's cut). Engaged smoothly
				// over the first 1 m/s of rim speed difference. Where the faster wheel runs away (an open differential's
				// cut, below), the slower one gets what the faster side holds plus the lock, 2 S of one share, as before.
				float lock = clampr(P.diff_axle_bias, 0.f, 0.6f) * smoothstep01(excess);
				float min_k = clampr(hold_k(hold(spinning), _max(spinning.vho_drive, 0.f)), 0.04f, 1.f);
				if (&spinning != &w) k *= _min(1.f + lock, pass(excess, min_k) + 2.f * lock);
				else k *= 1.f - lock;
			}
			// quick to cut, slower to come back, so a wheel that bites again does not make the revs flutter
			w.vho_diff_k = approach(w.vho_diff_k, k, _max(P.diff_recovery, 0.1f), 12.f, step);
		}
	}

	// Locked differentials: a driven wheel spinning faster than the slowest one is held back to its speed and
	// its share of the torque goes to the wheels that still grip.
	float lock_boost = 1.f, lock_rate = 0.f;
	if (lock_axles)
	{
		float slowest = flt_max;
		int n = 0, n_spin = 0;
		auto scan_min = [&](SWheelDrive& d) { slowest = _min(slowest, d.ASpeed() * d.gear_factor * dir); ++n; };
		auto scan_spin = [&](SWheelDrive& d) { if (d.ASpeed() * d.gear_factor * dir > slowest + 2.f) ++n_spin; };
		for (SWheelDrive& d : m_vho.drive) scan_min(d);
		for (SWheelDrive& d : m_vho.drive) scan_spin(d);
		if (n_spin > 0 && n_spin < n)
		{
			lock_boost = float(n) / float(n - n_spin);
			lock_rate = slowest;
		}
	}
	// Locked or rigid centre (the diff lock without diff_lock_axles, or diff_center 0, a part-time 4x4's transfer box):
	// the front and rear driven axles turn together. An axle running away from the other (in the air, on ice) is held
	// back to its speed, keeping the spread between its own wheels, whose differential stays open, and its share of
	// the torque goes to the axle that grips. (Before, nothing coupled them: the lock only lifted the open centre's
	// cut, so the spinning axle still wasted its half.)
	int centre_fast = -1;
	float centre_shift = 0.f, centre_boost = 1.f;
	if (!lock_axles && (lock_centre || P.diff_center <= 0.f))
	{
		float r[2] = {0.f, 0.f};
		int n[2] = {0, 0};
		for (SWheelDrive& d : m_vho.drive)
		{
			r[d.pwheel->vho_diff_group] += d.ASpeed() * d.gear_factor * dir;
			++n[d.pwheel->vho_diff_group];
		}
		if (n[0] && n[1])
		{
			r[0] /= n[0];
			r[1] /= n[1];
			// slack for a bend, where the front axle runs a wider arc than the rear (a quarter faster at 35 degrees
			// of lock), so a coupled 4x4 does not bind in tight turns
			int fast = r[0] > r[1] ? 0 : 1;
			float allowed = r[1 - fast] + 2.f + 0.25f * _abs(r[1 - fast]);
			if (r[fast] > allowed)
			{
				centre_fast = fast;
				centre_shift = allowed - r[fast];
				centre_boost = float(n[0] + n[1]) / float(n[1 - fast]);
				S.dbg_flags |= TF_CENTRE_HELD;
			}
		}
	}

	auto motor = [](SWheel& w, float vel, float fmax) {
		w.vho_dbg_mvel = vel;
		w.vho_dbg_mfmax = fmax;
		w.ApplyDriveAxisVelTorque(vel, fmax);
	};
	auto drive_wheel = [&](SWheelDrive& d) {
		SWheel& w = *d.pwheel;
		float wg = d.ASpeed() * d.gear_factor * dir;
		const float axis = d.pos_fvd * dir / _max(d.gear_factor, 0.01f);
		float drive = w.vho_drive; // positive: pushes the way the gear drives
		w.vho_drive = 0.f; // consumed here; wheels that are not driven are handled below
		if (drive > 0.f) drive *= w.vho_diff_k;
		if (lock_boost > 1.f)
		{
			if (wg > lock_rate + 2.f)
			{
				motor(w, axis * lock_rate, _abs(drive) + w.vho_resist);
				w.vho_resist = -1.f;
				return;
			}
			drive *= lock_boost;
		}
		if (centre_fast >= 0)
		{
			if (w.vho_diff_group == centre_fast)
			{
				motor(w, axis * _max(wg + centre_shift, 0.f), _abs(drive) + w.vho_resist);
				w.vho_resist = -1.f;
				return;
			}
			drive *= centre_boost;
		}
		if (drive < 0.f)
		{
			// engine braking: acts as resistance, never pushes the car backwards
			w.vho_resist -= drive;
			drive = 0.f;
		}
		if (drive > w.vho_resist)
		{
			// Drives toward the gear's direction even while the wheel still turns the other way (rolling back
			// down a hill in 1st): the torque first stops the wheel, then spins it up if the ground cannot hold it.
			motor(w, axis * (_max(wg, 0.f) + spin_step), drive - w.vho_resist);
		}
		else
			motor(w, 0.f, w.vho_resist - drive);
		w.vho_resist = -1.f; // mark as applied
	};
	for (SWheelDrive& d : m_vho.drive)
		drive_wheel(d);
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (w.vho_resist >= 0.f) motor(w, 0.f, w.vho_resist);
	}

	HandlingSteer(step);
	if (P.debug_trace > 0.f && m_vho.log_on) HandlingTraceRecord(step); // only the car being driven, and no other trace files
	else if (!m_vho.log_on && !m_vho.trace.empty()) HandlingTraceFree(); // a log still on is ended by HandlingLogUpdate, which writes its last rows
}

void CCar::HandlingSteer(float step)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;

	float target = S.script_steer_on ? S.script_steer : float((rsp ? 1 : 0) - (lsp ? 1 : 0));
	clamp(target, -1.f, 1.f);
	// Three kinds of key change, each at its own rate:
	// - centring (no key, or less of the same one): blend the parking and rolling release rates;
	// - reversal (the other key while the wheels still point the first way): steer_reversal_rate, a deliberate crossing
	//   rather than the release rate (at 3/s an ordinary right-left at 66 km/h crossed the range in 0.7 s and threw a
	//   VAZ-2107 from 2 into 27 deg of slide), never slower than the turn-in rate, so it stays quick at parking speeds;
	// - turn-in (the key's own side): steer_rate, slowed by speed (steer_speed_half: half as fast at this many m/s, a third
	//   at twice it).
	// Reversal and turn-in blend over 0.15 of travel either side of centre, so the rate doesn't jump where the wheels pass
	// straight. steer_reversal_rate 0: as before S9.1, the release rate up to centre
	const bool centring = target == 0.f || (target * S.steer >= 0.f && _abs(target) < _abs(S.steer));
	const float previous = S.steer;
	float rate = P.steer_return_rate;
	if (centring && P.steer_return_park > 0.f)
	{
		const float rolling = smoothstep01(S.ground_speed / _max(P.steer_low_speed, .1f));
		rate = P.steer_return_park + (rate - P.steer_return_park) * rolling;
		// Ease the last part of the return without leaving a permanent steering offset.
		rate *= .3f + .7f * smoothstep01(_abs(previous - target) / .25f);
	}
	if (!centring)
	{
		float turn_in = P.steer_rate;
		if (P.steer_speed_half > 0.f) turn_in /= 1.f + S.ground_speed / P.steer_speed_half; // a car going sideways is no slower
		// Shape short key presses progressively: near centre a tap at speed moves the wheels gently, for fine
		// corrections. The shaping fades out from 0.15 to 0.4 of travel, so a held key carries on at the plain
		// speed-slowed rate and reaches full lock. Applied over the whole travel, it kept a held key at 80 km/h
		// from reaching lock for 1.7 s and 110 km/h for 2.3 s.
		const float precision = P.steer_speed_half > 0.f ?
			smoothstep01((S.ground_speed - P.steer_low_speed) / (2.f * P.steer_speed_half)) : 0.f;
		const float near_centre = 1.f - smoothstep01((_abs(S.steer) - .15f) / .25f);
		turn_in *= 1.f - .42f * precision * near_centre;
		rate = turn_in;
		if (P.steer_reversal_rate > 0.f)
		{
			float reversal = _max(P.steer_reversal_rate, turn_in);
			float x = S.steer * (target > 0.f ? 1.f : -1.f); // -1: full lock the other way, +1: full lock this way
			rate = reversal + (turn_in - reversal) * smoothstep01((x + 0.15f) / 0.3f);
		}
		else if (target * S.steer < 0.f)
			rate = P.steer_return_rate;
	}
	// steer_counter_rate: a key pressed toward the side the car's rear is sliding to is a countersteer: the player's input
	// then reaches the wheels faster than the turn-in or reversal rate, so a catch at speed arrives in time. The rate grows
	// smoothly with the rear axle's slip angle, from that rate at half of steer_counter_slip (degrees) to steer_counter_rate
	// at it: no step from one rate to the other, and the mild slip of an ordinary quick change of direction doesn't speed
	// the steering up and feed itself (0 = the old switch at 4 degrees). It works during a reversal too. Only the rate changes; the wheels never turn further than the key asks or without one. Only travelling
	// forward: backwards the steering wheels trail and there is no such catch. Turning in, and a plain change of direction
	// with the rear gripping, stay slowed: counting every key against the yaw made a front-drive car's quick right-left
	// at 108 km/h slide 33 deg instead of 12 on the bench.
	bool counter = false; // the key points toward the side the rear slides to
	float counterSlip = 0.f;
	if (!centring && (P.steer_counter_rate > rate || P.steer_env_g > 0.f) && m_pPhysicsShell && S.ground_speed > P.steer_low_speed)
	{
		Fvector fwd = HandlingDir(S.ax_fwd), right = HandlingDir(S.ax_right), up = HandlingDir(S.ax_up), av;
		fwd.mul(S.front_sign);
		right.mul(S.front_sign);
		m_pPhysicsShell->get_AngularVel(av);
		// rotation toward the right, whatever way the model's axes are built
		float yaw_right = av.dotproduct(up) * (Fvector().crossproduct(up, fwd).dotproduct(right) >= 0.f ? 1.f : -1.f);
		Fvector vf = HandlingFrontAxleVel();
		float along = vf.dotproduct(fwd);
		float across_rear = vf.dotproduct(right) - yaw_right * _max(S.front_u - S.rear_u, 0.5f);
		float side = target > 0.f ? 1.f : -1.f;
		if (along > 1.f && side * across_rear > 0.f)
		{
			counterSlip = atan2f(_abs(across_rear), along);
			counter = P.steer_counter_rate > rate;
			if (counter && P.steer_counter_slip > 0.f)
			{
				float full = deg2rad(P.steer_counter_slip);
				rate += (P.steer_counter_rate - rate) * smoothstep01((counterSlip - 0.5f * full) / (0.5f * full));
			}
			else if (counter && _abs(across_rear) > along * 0.07f)
				rate = P.steer_counter_rate;
		}
	}
	rate *= 1.f + (P.handbrake_steer_rate - 1.f) * S.hand_slide; // quicker hands during and after a hand-brake turn
	// handbrake_counter_boost (S11): while the hand brake is held on a moving car (a hand-brake turn, not parking), a
	// reversal or a countersteer reaches the wheels up to this many times faster, as hands working a hand-brake turn
	// do. Turn-in and centring keep their rates. Nothing in park hold (the same key held down to a stop), with the
	// latched parking brake or the standing hold brake, or at parking speed. It grows with the lever (hand_slide) and
	// is capped at 2x; it changes only how fast the command moves, never how far: steer_env_g's angle below still holds
	if (!centring && P.handbrake_counter_boost > 1.f && brp && !S.park_hold && !S.hand_latched && !S.hold_brake &&
		S.ground_speed > P.steer_low_speed && (counter || target * S.steer < 0.f))
		rate *= 1.f + (_min(P.handbrake_counter_boost, 2.f) - 1.f) * S.hand_slide;
	S.steer = approach(S.steer, target, rate, rate, step);

	float k = 1.f;
	// steer_slip and steer_speed_half replace it
	if (P.steer_slip <= 0.f && P.steer_speed_half <= 0.f && P.steer_high_speed > P.steer_low_speed)
	{
		float t = (S.ground_speed - P.steer_low_speed) / (P.steer_high_speed - P.steer_low_speed);
		k = 1.f + (P.steer_high_factor - 1.f) * smoothstep01(t);
		k += (1.f - k) * P.handbrake_steer_lock * S.hand_slide;
	}
	float max_angle = P.steer_max_angle > 0.f ? deg2rad(P.steer_max_angle) : 0.f;

	// Every steering wheel follows one turning circle around a pivot line: the rear axles, or with rear
	// steering wheels (BTR) a point moving toward the middle at low speed so the rear axles counter-steer
	// for tight manoeuvres; above rear_steer_speed they stay straight. Axles nearer the pivot turn less.
	float rear_k = 0.f;
	if (S.rear_steering && P.rear_steer > 0.f)
	{
		float t = P.rear_steer_speed > P.steer_low_speed ?
			(S.ground_speed - P.steer_low_speed) / (P.rear_steer_speed - P.steer_low_speed) : 1.f;
		rear_k = P.rear_steer * (1.f - smoothstep01(t));
	}
	// Interpolate each rear axle from parallel to its own angle about the common low-speed pivot.
	const float ack = clampr(P.ackermann, 0.f, 1.f);
	float pivot = S.rear_u * (1.f - rear_k);
	float L_ref = S.front_u - pivot;

	// reference: centre-line angle at the frontmost axle. The limit is where the inner wheel stops, as on a real car, so
	// the centre line stops short of it and Ackermann holds at full lock instead of the inner wheel being clipped
	float lim_ref = flt_max, half_track = 0.f;
	for (SWheelSteer& sw : m_steering_wheels)
		if ((sw.pwheel->pos.z - S.axle_mid_z) * S.front_sign > S.front_u - 0.3f)
		{
			lim_ref = _min(lim_ref, max_angle > 0.f ? max_angle : _min(_abs(sw.lo_limit), _abs(sw.hi_limit)));
			half_track = _max(half_track, _abs(sw.pwheel->pos.x - S.axle_mid_x));
		}
	const float inner_lock = lim_ref == flt_max ? 0.f : lim_ref;
	if (lim_ref == flt_max) lim_ref = 0.f;
	else if (L_ref > 0.3f && lim_ref > EPS_L)
		lim_ref = atanf(1.f / (1.f / tanf(lim_ref) + ack * half_track / L_ref));

	// a held key keeps widening the limits below, the slower the faster the car goes, until the wheels reach full lock
	S.steer_open = approach(S.steer_open, target * S.steer > 0.f ? 1.5f * lim_ref : 0.f,
		deg2rad(P.steer_slip_rate) * 10.f / _max(S.ground_speed, 10.f), P.steer_return_rate * lim_ref, step);

	const float filtered = S.steer;
	float s = filtered * k; // right positive
	float envelope = lim_ref;
	u32 limiter = k < 1.f ? 1u : 0u;
	// steer_slip: above walking pace a held key turns the front wheels at once only as far as a tyre grips best: steer_slip
	// degrees, and when the front axle already travels toward that side (a turn under way, or a slide being caught) that
	// far past the way it travels. Holding the key opens it further (steer_open), up to full lock. The limit is on the held
	// key's side only: with no key the wheels go straight, and they never turn by themselves or the other way than asked.
	// The hand brake lifts handbrake_steer_lock of the limit at once, for drifting on purpose.
	if (lim_ref > 0.f && (P.steer_slip > 0.f || P.reverse_corner_g > 0.f))
	{
		Fvector v = HandlingFrontAxleVel(), fwd = HandlingDir(S.ax_fwd), right = HandlingDir(S.ax_right);
		fwd.mul(S.front_sign);
		right.mul(S.front_sign);
		float along = v.dotproduct(fwd), across = v.dotproduct(right);
		if (along > EPS && P.steer_slip > 0.f)
		{
			float travel = atan2f(across, along); // right positive, like s
			float sg = s >= 0.f ? 1.f : -1.f;
			float most = (deg2rad(P.steer_slip) + _max(sg * travel, 0.f) + S.steer_open) / lim_ref;
			float limited = sg * _min(_abs(s), most);
			limited += (s - limited) * P.handbrake_steer_lock * S.hand_slide;
			// by ground speed, so a car going sideways still has it. Eased in from half of steer_low_speed to one and a
			// half times it: parking and pulling away are plain wheel angles
			float ground_v = _sqrt(along * along + across * across);
			float fade = clampr((ground_v - P.steer_low_speed * 0.5f) / _max(P.steer_low_speed, 0.5f), 0.f, 1.f);
			if (fade > 0.f && limited != s) limiter |= 2;
			s += (limited - s) * fade;
			clamp(s, -1.f, 1.f);
		}
		// rolling backwards the rear leads and nothing steadies the car, so full input asks for this much cornering at
		// most; full lock stays for parking speeds
		else if (along < -EPS && P.reverse_corner_g > 0.f && L_ref > 0.3f)
		{
			float most = (atanf(P.reverse_corner_g * EffectiveGravity() * L_ref / (along * along)) + S.steer_open) / lim_ref;
			if (_abs(s) > most) limiter |= 4;
			clamp(s, -most, most);
		}
	}
	// steer_env_g: at speed a held key asks for at most the wheel angle that corners at steer_env_g (g) on this car's
	// wheelbase, plus steer_env_slip degrees for the tyres' own slip: atan(g_env x L / v^2) + slip. Full lock at parking
	// speeds, a road angle at 100 km/h, so a front tyre is not turned far past where it grips. The base comes from the
	// speed over the ground, so it does not open as the car slides sideways (S9.2). Only the command is capped:
	// nothing steers by itself. Countersteering a slide (going forward, the front axle travelling toward the key's side)
	// the cap widens by that travel angle, so the wheels can always be pointed where the car is going. The same speed rule
	// applies backwards, where a reversing car keeps enough lock to swing round (it replaces reverse_corner_g)
	if (lim_ref > 0.f && P.steer_env_g > 0.f && L_ref > 0.3f)
	{
		Fvector v = HandlingFrontAxleVel(), fwd = HandlingDir(S.ax_fwd), right = HandlingDir(S.ax_right);
		fwd.mul(S.front_sign);
		right.mul(S.front_sign);
		float along = v.dotproduct(fwd), across = v.dotproduct(right);
		// from the speed over the ground: the cap must not open because the car turns sideways to its path (S9.2)
		float env = atanf(P.steer_env_g * EffectiveGravity() * L_ref / _max(S.ground_speed * S.ground_speed, 0.01f)) +
			deg2rad(P.steer_env_slip);
		float sg = s >= 0.f ? 1.f : -1.f;
		if (along > 1.f && target * s > 0.f)
		{
			const float full = deg2rad(P.steer_counter_slip > 0.f ? P.steer_counter_slip : 8.f);
			const float relief = smoothstep01((counterSlip - 0.5f * full) / (0.5f * full));
			env += relief * _max(sg * atan2f(across, along), 0.f);
			if (relief > 0.f) limiter |= 16;
		}
		// Full parking travel in either direction, including very short wheelbases.
		const float blend = smoothstep01((S.ground_speed - P.steer_low_speed) / _max(P.steer_low_speed, 1.f));
		envelope += blend * (_min(env, lim_ref) - envelope);
		// Losing countersteer allowance on release must not skip the return ramp.
		if ((centring || previous * target < 0.f) && previous * s > 0.f && _abs(s) < _abs(previous))
			envelope = _max(envelope, _abs(s) * lim_ref);
		const float most = envelope / lim_ref;
		if (_abs(s) > most)
		{
			limiter |= 8;
			clamp(s, -most, most);
			// A held key must not wind up behind the physical limit and delay release or reversal.
			if (k == 1.f && P.steer_slip <= 0.f && P.reverse_corner_g <= 0.f) S.steer = s;
		}
	}
	if (S.hand_slide > EPS_L) limiter |= 32;
	S.dbg_steer_k = _abs(filtered) > 0.01f ? s / filtered : k;
	float side = s > 0.f ? 1.f : -1.f;
	float delta_ref = _abs(s) * lim_ref;
	float R = (L_ref > 0.3f && delta_ref > EPS_L) ? L_ref / tanf(delta_ref) : 0.f;

	// the visuals' authority (steer_vis): what the front steering joints have actually reached, summed right positive
	float vis_sum = 0.f, max_error = 0.f;
	float vis_min = flt_max, vis_max = -flt_max;
	const float sweep = _max(P.steer_servo_speed * step, EPS_L);
	u32 vis_n = 0;
	for (SWheelSteer& sw : m_steering_wheels)
	{
		SWheel& w = *sw.pwheel;
		if (!w.joint) continue;
		const bool front = (w.pos.z - S.axle_mid_z) * S.front_sign > S.front_u - 0.3f;
		const float actual = w.joint->GetAxisAngle(0);
		const float x = (w.pos.x - S.axle_mid_x) * S.front_sign;
		const float u = (w.pos.z - S.axle_mid_z) * S.front_sign;
		float L_i = u - pivot;
		if (u < 0.f)
		{
			const float fade = P.rear_steer > EPS_L ? rear_k / P.rear_steer : 0.f;
			L_i = (u - S.rear_u * (1.f - P.rear_steer)) * fade;
		}
		const float lim_right = max_angle > 0.f ? max_angle : _abs(sw.lo_limit);
		const float lim_left = max_angle > 0.f ? max_angle : _abs(sw.hi_limit);
		w.SetSteerLimits(lim_left, -lim_right);
		// Isolated Hinge2 excursions beyond the stops cannot represent rack motion.
		// Preserve the raw joint angle for the physical motor and the trace.
		if (front && (actual < -lim_right - sweep || actual > lim_left + sweep))
			limiter |= 64;
		else if (front)
		{
			// Invert each linkage before averaging its feedback.
			const float a = -clampr(actual, -lim_right, lim_left) * w.vho_steer_dir;
			const float t = tanf(a);
			const float equivalent = L_ref > .3f ? atanf(L_ref * t / _max(L_i + ack * x * t, .1f)) : a;
			vis_min = _min(vis_min, equivalent);
			vis_max = _max(vis_max, equivalent);
			vis_sum += equivalent;
			++vis_n;
		}
		const float yaw = R > 0.f ? atanf(L_i / _max(R - ack * side * x, .1f)) :
			(L_ref > .3f ? delta_ref * L_i / L_ref : 0.f);
		float target_angle = -side * yaw * w.vho_steer_dir;
		clamp(target_angle, -lim_right, lim_left);
		const float err = target_angle - actual;
		max_error = _max(max_error, _abs(err));
		// The chassis can fall asleep mid-sweep at a standstill, even with a steering motor running.
		if (_abs(err) > EPS_L && _abs(target_angle - w.vho_dbg_steer) > EPS_L && !m_pPhysicsShell->isEnabled())
			m_pPhysicsShell->Enable();
		w.vho_dbg_steer = target_angle;
		float vel = err * 12.f;
		clamp(vel, -P.steer_servo_speed, P.steer_servo_speed);
		w.ApplySteerAxisVel(vel);
	}
	S.steer_lock = lim_ref;
	float rack = vis_n ? vis_sum / float(vis_n) : (limiter & 64 ? S.steer_vis_rad : 0.f);
	if (vis_n > 1 && vis_max - vis_min > 2.f * sweep)
	{
		// Conflicting joints during impact recovery. Follow their mean at the mechanism's slew rate.
		limiter |= 128;
		rack = clampr(rack, S.steer_vis_rad - sweep, S.steer_vis_rad + sweep);
	}
	S.steer_vis_rad = clampr(rack, -lim_ref, lim_ref);
	if (m_vho.log_on && P.debug_trace > 0.f)
	{
		SSteeringTrace& trace = S.steering;
		trace.raw = target;
		trace.filtered = filtered;
		trace.speed = S.ground_speed;
		trace.display = S.ground_speed * 3.6f;
		trace.mechanical = inner_lock;
		trace.envelope = envelope;
		trace.requested = s * lim_ref;
		trace.achieved = S.steer_vis_rad;
		trace.error = max_error;
		trace.limiter = limiter;
	}
	S.steer_vis = lim_ref > EPS_L ? clampr(S.steer_vis_rad / lim_ref, -1.f, 1.f) : 0.f;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// tyre contact (called from the wheel collision callback during collision detection)

void CCar::HandlingContact(SWheel& w, dContact& c, SGameMtl* ground, bool set_surface)
{
	// the triangle collider gives this tyre a ground triangle's own face (ground_face), from its next pass on
	dxGeomUserData* tyre = PHRetrieveGeomUserData(c.geom.g1);
	if (!tyre || tyre->callback_data != &w.collision_params) tyre = PHRetrieveGeomUserData(c.geom.g2);
	if (tyre && tyre->callback_data == &w.collision_params) tyre->ground_face = m_vho.p.ground_face;
	if (!set_surface)
	{
		// two overhaul cars wheel to wheel: the other tyre has set this contact up already (setting it up twice
		// softened and scaled it twice); only note that this wheel touches something
		w.contact_mtl = ground;
		w.contact_step = m_vho.s.step_count;
		return;
	}
	const SHandlingParams& P = m_vho.p;
	// one collision pass per physics step; the first contact of a new pass starts the count again. A tyre touching at
	// two points is still one tyre: both share its sideways stiffness (below)
	if (w.contact_step != m_vho.s.step_count)
	{
		w.vho_contacts_last = _max(w.vho_dbg_contacts, u32(1));
		w.vho_dbg_contacts = 0;
		w.vho_dbg_neg = false;
		w.vho_dbg_climb = false;
		w.vho_dbg_depth = 0.f;
		if (w.vho_fb) w.vho_fb->used = 0;
	}
	++w.vho_dbg_contacts;
	const SHandlingSurface* s = HandlingSurface(ground);
	const SHandlingState& S = m_vho.s;
	dSurfaceParameters& sp = c.surface;
	bool lowEdge = false;
	const bool first = tyre && tyre == PHRetrieveGeomUserData(c.geom.g1);
	const dxGeomUserData* other = PHRetrieveGeomUserData(first ? c.geom.g2 : c.geom.g1);
	if (P.wheel_climb > 0.f && w.joint && w.element && tyre && tyre->callback_data == &w.collision_params &&
	    (!other || !other->ph_ref_object))
	{
		// A tyre meeting a kerb, a rail or a root climbs it instead of slamming into its edge: a contact low on
		// the wheel with a steep normal (the edge of a step) is tilted toward the car's up axis by wheel_climb,
		// so the suspension takes the step rather than the whole car, as the ray-cast wheels of other games do
		Fvector n, d, axle, up = HandlingDir(m_vho.s.ax_up);
		n.set(c.geom.normal[0], c.geom.normal[1], c.geom.normal[2]);
		d.set(w.element->XFORM().c).sub(Fvector().set(c.geom.pos[0], c.geom.pos[1], c.geom.pos[2]));
		float sign = n.dotproduct(d) >= 0.f ? 1.f : -1.f; // normal pointing into the wheel
		n.mul(sign);
		w.joint->GetAxisDirDynamic(1, axle);
		float nu = n.dotproduct(up);
		const float below = d.dotproduct(up);
		const float height = w.radius - below;
		if (P.step_height > 0.f && up.y > .7f && nu > -.15f && nu < .98f &&
		    height >= -.03f && height <= P.step_height && below > .45f * w.radius)
		{
			const Fvector point = Fvector().set(c.geom.pos[0], c.geom.pos[1], c.geom.pos[2]);
			lowEdge = vho_low_edge(tyre, point, up, P.step_height - height);
		}
		if (lowEdge || (below > .25f * w.radius && nu < .8f && nu > -.2f && _abs(n.dotproduct(axle)) < .5f &&
		                (P.step_height <= 0.f || nu > .2f)))
		{
			w.vho_dbg_climb = true;
			const float climb = clampr(P.wheel_climb, 0.f, 1.f);
			n.lerp(n, up, lowEdge ? climb * (2.f - climb) : climb);
			n.normalize_safe();
			n.mul(sign);
			c.geom.normal[0] = n.x;
			c.geom.normal[1] = n.y;
			c.geom.normal[2] = n.z;
		}
	}
	bool tracing = P.debug_trace > 0.f;
	float separating = 0.f;
	Fvector patch_v = {0.f, 0.f, 0.f}, tyre_v = {0.f, 0.f, 0.f};
	if (w.element && w.element->isActive())
	{
		Fvector v, vc, n;
		w.element->get_LinearVel(v);
		const Fvector contact = Fvector().set(c.geom.pos[0], c.geom.pos[1], c.geom.pos[2]);
		w.element->GetPointVel(vc, contact);
		n.set(c.geom.normal[0], c.geom.normal[1], c.geom.normal[2]);
		const float normalSpeed = vc.dotproduct(n);
		separating = _max(first ? normalSpeed : -normalSpeed, 0.f);
		vc.mad(n, -normalSpeed);
		patch_v = vc;
		tyre_v.set(v).mad(n, -v.dotproduct(n));
		if (tracing)
		{
			w.vho_dbg_patch = vc.magnitude();
			w.vho_dbg_vc = vc;
		}
	}
	float grip, rolling, slip;
	HandlingSurfaceFactors(s, grip, rolling, slip);
	grip *= P.grip_scale * P.weather_grip;
	const bool compliant = P.tyre_spring > 0.f && P.tyre_damping > 0.f;
	if (compliant)
		MulSprDmp(sp.soft_cfm, sp.soft_erp, P.tyre_spring * w.vho_tyre_k * (lowEdge ? .60f : 1.f),
			P.tyre_damping * w.vho_tyre_k * (lowEdge ? .75f : 1.f));
	HandlingLimitCorrection(c);

	// On landing the filtered spring load still describes an airborne wheel.
	// Use this contact's elastic load as a floor, relieved by rebound damping.
	// Never add overlapping triangles or feed the estimate back into suspension.
	if (P.tyre_load_sens > 0.f && w.vho_load > 0.f)
	{
		const float standing = m_pPhysicsShell->getMass() * EffectiveGravity() * w.vho_load_k;
		float load = w.vho_load;
		if (compliant && (!other || !other->ph_ref_object) && c.geom.depth > 0.f &&
		    (sp.mode & dContactSoftCFM) && (sp.mode & dContactSoftERP) && sp.soft_cfm > 0.f)
		{
			const float elastic = Spring(sp.soft_cfm, sp.soft_erp) * c.geom.depth;
			load = _max(load, elastic - Damping(sp.soft_cfm, sp.soft_erp) * separating);
		}
		if (standing > 1.f) grip *= powf(clampr(load / standing, 0.5f, 2.f), -clampr(P.tyre_load_sens, 0.f, 0.3f));
	}
	// tyre_friction: one tyre-on-road coefficient for every model, so the surface table alone decides traction
	// (the stock value multiplies game material frictions and per-model factors that vary a lot)
	if (P.tyre_friction > 0.f) sp.mu = P.tyre_friction * grip;
	else sp.mu *= w.collision_params.mu_factor * grip;
	const float mu_peak = sp.mu;

	// The tyre (S7): one curve for every way a tyre loses grip, from what the contact patch actually does. Its slip is the
	// patch's speed over the ground (wheel centre velocity plus spin, in the ground plane) over the wheel's ground speed
	// (at least slide_speed m/s): a wheel spinning under power, locked by a brake or the hand brake, or pushed sideways all
	// slip the same way. Up to slide_peak the tyre grips fully; from there to slide_full its friction eases down to
	// slide_grip of the peak and stays there, a plateau the driver can still steer and pull with. A tyre's force points
	// against its slip, so as the slip grows its limits along and across take the slip's direction, fully from slide_peak
	// (slide_keep: neither falls below this share): a wheel spinning or locked along the road keeps slide_keep of its side
	// grip, a wheel sliding sideways keeps slide_keep along it. That replaces S2-S6's spin_side_grip, slide_drive, tyre_circle and the hand
	// brake's own grip, side grip and slip factors, which stacked on the same axle. The hand brake is now only a brake
	// that locks the rear wheels (handbrake_lock); the curve does the rest, and grip returns as the wheels turn again.
	const float v_ref = _max(tyre_v.magnitude(), _max(P.slide_speed, 0.1f));
	const float slip_m = patch_v.magnitude();
	const float w_slide = P.slide_full > P.slide_peak ? smoothstep01((slip_m / v_ref - P.slide_peak) / (P.slide_full - P.slide_peak)) : 0.f;
	const float f_slide = 1.f - (1.f - clampr(P.slide_grip, 0.f, 1.f)) * w_slide;
	sp.mu = mu_peak * f_slide;

	if (P.cornering_stiffness > 0.f && w.joint)
	{
		// rolling direction as friction direction 1, across the tyre as direction 2
		Fvector axle, n, roll;
		w.joint->GetAxisDirDynamic(1, axle);
		n.set(c.geom.normal[0], c.geom.normal[1], c.geom.normal[2]);
		roll.crossproduct(axle, n);
		float m = roll.magnitude();
		if (m > 0.1f)
		{
			roll.mul(1.f / m);
			c.fdir1[0] = roll.x;
			c.fdir1[1] = roll.y;
			c.fdir1[2] = roll.z;
			sp.mode |= dContactFDir1 | dContactSlip2 | dContactMu2;
			float along = _abs(patch_v.dotproduct(roll));
			float across = _sqrt(_max(slip_m * slip_m - along * along, 0.f));
			// the sharing grows with the slip from none to slide_peak and is full past it: a friction circle from what the
			// patch does (slip along and across), not from the torque asked of the wheel. A tyre that pulls hard in a turn
			// has less left across, so a rear-drive car steps out under power before its wheels spin; a front-drive car's
			// front washes wide instead. On the bench (S7, 23 Nov) sharing only past the peak left power oversteer at 6 deg
			float r_long = 1.f, r_lat = 1.f;
			if (P.slide_keep > 0.f && slip_m > 1e-3f && P.slide_peak > 0.f)
			{
				float keep = clampr(P.slide_keep, 0.f, 1.f);
				float w_dir = smoothstep01(slip_m / v_ref / P.slide_peak);
				// Independent fore/aft capacity under side slip. The contact solver still
				// needs a load and a traction or braking demand to produce force.
				const float longitudinal = P.slide_long_keep > 0.f ? clampr(P.slide_long_keep, 0.f, 1.f) : keep;
				r_long = 1.f - w_dir * (1.f - _max(along / slip_m, longitudinal));
				r_lat = 1.f - w_dir * (1.f - _max(across / slip_m, keep));
				// slide_combine (S12): the side grip a tyre keeps while it spins or locks follows its own slip along the
				// road progressively, 1 / sqrt(1 + (slide_combine x slip)^2), the weighting of combined-slip tyre models,
				// instead of reaching slide_keep at slide_peak: with 3, 94 % at 12 % wheelspin, 84 % at 20, 74 % at 30, 55 %
				// at 50, slide_keep from about 65 % (all before slide_grip). Before, a driven tyre fell from full side grip
				// to slide_keep x slide_grip (38 %) within the first 12 % of wheelspin, which on a rear-drive car with power
				// is the snap from hooked up to spinning. The grip along the road keeps the direction rule above, so a tyre
				// sliding sideways (cornering at the limit, braking in a turn) is as before and the budget stays finite.
				// 0 = the S7-S11 rule for both.
				if (P.slide_combine > 0.f)
				{
					float kx = P.slide_combine * along / v_ref;
					r_lat = _max(1.f / _sqrt(1.f + kx * kx), keep);
				}
			}
			// mu 0 would delete the mu2 row (4.1); tip_margin (an assist, 0 in the data) caps side grip where it is set
			sp.mu = _max(mu_peak * f_slide * r_long, 0.01f);
			float mu2 = mu_peak * f_slide * r_lat;
			sp.mu2 = S.tip_mu > 0.f ? _min(mu2, S.tip_mu) : mu2;
			// cornering_load: stiffness in proportion to the load this wheel carries standing, so a truck tyre is as
			// stiff for its load as a car's and neither axle gains from where a model has its weight; else
			// cornering_stiffness N/rad per wheel. Set per contact: HandlingContactCount scales it by the number of
			// contacts the tyre has in this pass, so a tyre on two triangles is as stiff as on one.
			float c_k = P.cornering_load > 0.f ?
				P.cornering_load * m_pPhysicsShell->getMass() * EffectiveGravity() * w.vho_load_k :
				P.cornering_stiffness * S.mass_k;
			// the tyre's own rolling speed (its centre's velocity along its rolling direction), not the car's speed along
			// itself: a steered or sliding wheel rolls at its own speed, and the side stiffness F = c_k x v_across / v_roll
			// = c_k x tan(slip angle) needs that one (S9.2). At least 1 m/s, so it stays smooth through a standstill
			sp.slip2 = _max(_abs(tyre_v.dotproduct(roll)), 1.f) * slip / _max(c_k, 1.f);
			// Round the transition to sliding. At large slip use the actual
			// solver load, not a second force ceiling from the spring estimate.
			if (P.tyre_knee > 0.f)
			{
				const float load = w.vho_load > 0.f ? w.vho_load : m_pPhysicsShell->getMass() * EffectiveGravity() * w.vho_load_k;
				const float x = across / _max(sp.slip2 * sp.mu2 * load, .001f);
				if (x > 1e-3f)
				{
					const float knee = _min(x, 2.f);
					sp.slip2 *= 1.f + clampr(P.tyre_knee, 0.f, 1.f) * (knee / tanhf(knee) - 1.f);
				}
			}
		}
	}
	if (tracing)
	{
		w.vho_dbg_mu = sp.mu;
		w.vho_dbg_mu2 = (sp.mode & dContactMu2) ? sp.mu2 : sp.mu;
		w.vho_dbg_slip2 = (sp.mode & dContactSlip2) ? sp.slip2 : 0.f;
		w.vho_dbg_slip1 = (sp.mode & dContactSlip1) ? sp.slip1 : 0.f;
		w.vho_dbg_n.set(c.geom.normal[0], c.geom.normal[1], c.geom.normal[2]);
		w.vho_dbg_f1.set(c.fdir1[0], c.fdir1[1], c.fdir1[2]);
		w.vho_dbg_ny = _abs(w.vho_dbg_n.dotproduct(HandlingDir(m_vho.s.ax_up)));
		w.vho_dbg_depth = _max(w.vho_dbg_depth, float(c.geom.depth));
	}
	w.contact_mtl = ground;
	w.contact_step = m_vho.s.step_count;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// damage

// raw_power: the hit as it came, before the model's immunities. An anomaly's damage is sized here from that alone: the
// models' immunities differ wildly (the ZoneCars cars take a thousandth of shock and strike and nothing of acid), which
// left most anomalies harmless to them.
void CCar::HandlingHit(SHit& HDS, float raw_power)
{
	const SHandlingParams& P = m_vho.p;
	bool explosive = HDS.hit_type == ALife::eHitTypeExplosion;
	m_vho.s.last_hit_explosive = explosive;
	bool zone = !!smart_cast<CCustomZone*>(HDS.who);
	bool fire = HDS.hit_type == ALife::eHitTypeBurn || HDS.hit_type == ALife::eHitTypeLightBurn;
	float zone_power = raw_power * P.damage_scale; // the model's immunities were not set with anomalies in mind
	if (zone && fire) HDS.power = zone_power * P.anomaly_fire_damage; // burners, campfires
	else if (zone && HDS.hit_type == ALife::eHitTypeStrike) HDS.power = zone_power * P.anomaly_push_damage; // gravitational
	else if (zone && HDS.hit_type == ALife::eHitTypeShock) HDS.power = zone_power * P.anomaly_shock_damage; // electric
	else if (zone && HDS.hit_type == ALife::eHitTypeChemicalBurn) HDS.power = zone_power * P.anomaly_acid_damage; // acid
	else if (explosive) HDS.power *= P.explosion_damage_scale;
	else if (HDS.hit_type == ALife::eHitTypeStrike) HDS.power *= P.collision_damage_scale;
	else HDS.power *= P.damage_scale;

	// A burner or acid pool also hits on every frame of a burst of several seconds, which was 40 % a second at 60 fps
	// and more at higher rates: what follows another anomaly hit within half a second counts by time instead.
	if (zone && !explosive)
	{
		u32 now = Device.dwTimeGlobal;
		float since = float(now - m_vho.s.zone_hit_time) * 0.001f;
		m_vho.s.zone_hit_time = now;
		float most = since < 0.5f ? P.anomaly_burn_rate * since : P.anomaly_hit_cap;
		HDS.power = _min(HDS.power, most * P.damage_scale);
	}

	if (!explosive && P.explosive_only_death > 0.f)
	{
		float room = _max(GetfHealth() - P.min_health, 0.f);
		HDS.power = _min(HDS.power, room);
	}
}

bool CCar::HandlingAllowFuse()
{
	return !m_vho.enabled || m_vho.p.explosive_only_death <= 0.f || m_vho.s.last_hit_explosive;
}

// How the front axle moves, from the body's motion: the wheels' own velocities shake with the suspension on rough ground,
// and the steering follows this all the time
Fvector CCar::HandlingFrontAxleVel()
{
	SHandlingState& S = m_vho.s;
	Fvector v, spin, at = {0.f, 0.f, 0.f};
	int n = 0;
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		if (w.element && (w.pos.z - S.axle_mid_z) * S.front_sign > S.front_u - 0.3f)
		{
			at.add(w.element->XFORM().c);
			++n;
		}
	}
	if (!S.chassis || !n)
	{
		m_pPhysicsShell->get_LinearVel(v);
		return v;
	}
	S.chassis->get_LinearVel(v);
	S.chassis->get_AngularVel(spin);
	at.mul(1.f / float(n));
	at.sub(S.chassis->mass_Center());
	v.add(Fvector().crossproduct(spin, at));
	return v;
}

float CCar::VisionTransparency()
{
	if (!m_vho.enabled || !Owner() || m_vho.p.see_through <= 0.f) return 0.f;
#ifdef CAR_NEW
	if (m_remote_control) return 0.f; // driven from afar: nobody is inside
#endif
	return 1.f;
}

// The car's collision shapes have no window holes, and a ray through any of them hid its driver from NPC vision
// whatever the material said. This flag has vision skip the car (as for a mounted gun) only while it is occupied,
// so an empty car remains cover for someone behind it.
void CCar::HandlingSightUpdate()
{
#ifdef SPATIAL_CHANGE
	ISpatial* self = smart_cast<ISpatial*>(this);
	if (!self) return;
	if (VisionTransparency() > 0.f) self->spatial.type |= STYPE_FEELVISIONIGNORE;
	else self->spatial.type &= ~STYPE_FEELVISIONIGNORE;
#endif
}

void CCar::HandlingUpdateCL()
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (S.apply_pending && m_pPhysicsShell) HandlingApply();
	HandlingSightUpdate();
	HandlingLogUpdate();
	if (m_vho.dump_count) HandlingTraceWrite();
	// sprint (full throttle) follows the key as it is held: its press can be taken by another handler on the way
	if (OwnerActor() && OwnerActor() == Level().CurrentControlEntity() && pInput)
	{
		int k0 = get_action_dik(kSPRINT_TOGGLE, 0), k1 = get_action_dik(kSPRINT_TOGGLE, 1);
		S.sprint = (k0 && pInput->iGetAsyncKeyState(k0)) || (k1 && pInput->iGetAsyncKeyState(k1));
		// and so does the hand brake: another mod may hold its press or release back to make it a latch (Zone Cars),
		// which left the rear wheels locked and the clutch open at speed. A quick double pull still leaves it on here.
		k0 = get_action_dik(kJUMP, 0);
		k1 = get_action_dik(kJUMP, 1);
		bool menu = CurrentGameUI() && CurrentGameUI()->TopInputReceiver();
		bool down = !menu && ((k0 && pInput->iGetAsyncKeyState(k0)) || (k1 && pInput->iGetAsyncKeyState(k1)));
		if (down != brp)
		{
			brp = down;
			if (down) HandlingHandBrakeTap();
		}
	}
	if (S.pending_damage > 0.f)
	{
		float dmg = S.pending_damage;
		S.pending_damage = 0.f;
		float h = GetfHealth();
		float nh = _max(P.min_health, h - dmg);
		if (nh < h && g_Alive())
		{
			S.last_hit_explosive = false;
			SetfHealth(nh);
			CDamagableItem::HitEffect();
		}
	}
	if (b_engine_on && GetfHealth() <= P.disable_health)
		StopEngine();

	// hits on run-over creatures, queued during collision detection
	for (const SHandling::SRunOver& r : m_vho.run_overs)
	{
		if (r.car_dv > 0.f)
			m_pPhysicsShell->applyImpulse(Fvector().set(r.car_dir).invert(), r.car_dv * m_pPhysicsShell->getMass());
		if (r.car_damage > 0.f) S.pending_damage += r.car_damage;
		CActor* driver = smart_cast<CActor*>(Owner());
		if (driver && r.jolt > 1.f && P.ram_player_damage > 0.f)
		{
			NET_Packet pkt;
			SHit hit;
			hit.GenHeader(GE_HIT, driver->ID());
			hit.whoID = driver->ID();
			hit.weaponID = ID();
			hit.dir.set(r.car_dir).invert();
			hit.power = P.ram_player_damage * r.jolt;
			hit.p_in_bone_space.set(0.f, 0.f, 0.f);
			hit.impulse = 0.f;
			hit.hit_type = ALife::eHitTypeStrike;
			hit.boneID = 0;
			hit.Write_Packet(pkt);
			u_EventSend(pkt);
		}
		CObject* target = Level().Objects.net_Find(r.id);
		if (!target) continue;
		if (!r.alive)
		{
			CPhysicsShellHolder* sh = smart_cast<CPhysicsShellHolder*>(target);
			if (sh && sh->PPhysicsShell() && sh->PPhysicsShell()->isActive())
				sh->PPhysicsShell()->applyImpulse(r.dir, r.impulse);
			continue;
		}
		// thrown out of the way at the car's speed through their own movement controller (the hit alone hardly
		// moves someone standing)
		CEntityAlive* ea = smart_cast<CEntityAlive*>(target);
		if (r.shove > 0.f && ea && ea->g_Alive() && ea->character_physics_support() &&
		    ea->character_physics_support()->movement())
			ea->character_physics_support()->movement()->ApplyImpulse(r.dir, r.shove);
		if (r.power <= 0.f && r.impulse <= 0.f) continue;
		NET_Packet pkt;
		SHit hit;
		hit.GenHeader(GE_HIT, r.id);
		hit.whoID = Owner() ? Owner()->ID() : ID();
		hit.weaponID = ID();
		hit.dir = r.dir;
		hit.power = r.power;
		// The bumper strikes the body, not the root bone at the feet. The point is in the bone's own space: the world
		// position used before put it hundreds of metres off the bone, a lever arm for the ragdoll impulse.
		u16 bone = 0;
		if (IKinematics* k = target->Visual() ? smart_cast<IKinematics*>(target->Visual()) : nullptr)
		{
			const u16 spine = k->LL_BoneID("bip01_spine");
			if (spine != BI_NONE) bone = spine;
		}
		hit.p_in_bone_space.set(0.f, 0.f, 0.f);
		hit.impulse = r.impulse;
		hit.hit_type = ALife::eHitTypeStrike;
		hit.boneID = bone;
		hit.Write_Packet(pkt);
		u_EventSend(pkt);
	}
	m_vho.run_overs.clear();
	// the per-creature hit times only matter for a second: drop the old ones, so the list never grows and an id the
	// game hands to a new object starts clean
	for (auto it = m_vho.run_over_time.begin(); it != m_vho.run_over_time.end();)
		it = Device.dwTimeGlobal - it->second >= 1000 ? m_vho.run_over_time.erase(it) : std::next(it);
	HandlingDodge();

	// cranking: the engine catches (or sputters out) when the starter time is up
	if (S.crank_timer > 0.f)
	{
		S.crank_timer -= Device.fTimeDelta;
		if (S.crank_timer <= 0.f)
		{
			S.crank_timer = 0.f;
			if (S.crank_ok && S.flood_timer <= 0.f && !S.start_blocked && !S.seized && m_fuel > EPS && GetfHealth() > P.disable_health)
			{
				PlayExhausts();
				b_engine_on = true;
				m_current_rpm = 0.f;
				b_starting = true;
			}
			else
			{
				m_car_sound->Stall();
				++S.stall_count;
				S.stall_reason = S.start_blocked ? 8 : (S.flood_timer > 0.f ? 5 : (S.seized ? 7 : 6));
			}
		}
	}
	if (S.start_blocked) HandlingStall(8);
	HandlingWater(Device.fTimeDelta);
	HandlingTemp(Device.fTimeDelta);

	// a worn engine may stall: nothing above stall_health, rising to stall_chance per second at disable_health
	float h = GetfHealth();
	if (b_engine_on && Owner() && P.stall_chance > 0.f && h < P.stall_health && P.stall_health > P.disable_health)
	{
		float t = (P.stall_health - h) / (P.stall_health - P.disable_health);
		clamp(t, 0.f, 1.f);
		if (::Random.randF() < P.stall_chance * (0.1f + 0.9f * t) * Device.fTimeDelta)
			HandlingStall(1);
	}
}

// Start attempt with the overhaul: the starter turns for crank_time (longer on a worn engine), then the engine
// catches or not. Worn engines (below stall_health) and flooded ones can fail; try again.
bool CCar::HandlingCrankStart()
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (P.crank_time <= 0.f && !S.start_blocked && !S.seized && S.flood_timer <= 0.f) return false; // instant stock start
	if (S.crank_timer > 0.f) return true; // already cranking
	float h = GetfHealth();
	float worn = P.stall_health > P.disable_health ? (P.stall_health - h) / (P.stall_health - P.disable_health) : 0.f;
	clamp(worn, 0.f, 1.f);
	float fail = (S.flood_timer > 0.f || S.seized || S.start_blocked) ? 1.f : P.start_fail * worn;
	S.crank_ok = ::Random.randF() >= fail;
	S.crank_timer = (P.crank_time > 0.f ? P.crank_time : 0.8f) * (1.f + 1.5f * worn) * ::Random.randF(0.85f, 1.15f);
	m_car_sound->Start();
	return true;
}

// Wheel patches can enter a ford separately. Keep the fluid samples out of the
// contact callback and use the axle nearest the intake for the engine.
void CCar::HandlingWater(float dt)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	if (!S.chassis || !m_pPhysicsShell || (P.water_drag <= 0.f && P.wade_depth <= 0.f))
	{
		S.water_area = S.water_body = S.water_depth = S.water_check = S.flood_exposure = S.flood_timer = 0.f;
		return;
	}
	S.water_check -= dt;
	if (S.water_check <= 0.f)
	{
		S.water_check = S.ground_speed > 1.f ? .075f : .25f;
		if (!Owner() && !b_engine_on && !m_pPhysicsShell->isEnabled() && S.flood_timer <= 0.f)
		{
			S.water_area = S.water_body = S.water_depth = S.flood_exposure = 0.f;
			return;
		}
		float tyres = 0.f, body = 0.f, intake = 0.f;
		int count = 0, intakeCount = 0;
		const float clearance = _max(P.water_clearance, 0.f);
		const float height = _max(BoundingBox().max.y - BoundingBox().min.y - clearance, .1f);
		const float up = HandlingDir(S.ax_up).y;
		for (auto& it : m_wheels_map)
		{
			SWheel& w = it.second;
			if (!w.element || w.radius <= EPS) continue;
			++count;
			const bool engineEnd = HandlingIsRear(w) == (P.rear_intake > 0.f);
			if (engineEnd) ++intakeCount;
			Fvector from = w.element->XFORM().c;
			from.y += 4.f;
			collide::rq_result hit;
			if (!Level().ObjectSpace.RayPick(from, Fvector().set(0.f, -1.f, 0.f), 4.f + w.radius,
				collide::rqtStatic, hit, this)) continue;
			const auto& tri = Level().ObjectSpace.GetStaticTris()[hit.element];
			if (!GMLib.GetMaterialByIdx(tri.material)->Flags.test(SGameMtl::flLiquid)) continue;
			const float wet = _max(0.f, 4.f + w.radius - hit.range);
			// A drooping wheel going deeper does not lower a body-mounted intake.
			const float travel = w.vho_axis_sign ? w.vho_comp_now + P.ride_height : 0.f;
			const float depth = _max(0.f, wet + travel * up);
			tyres += _min(wet, _min(2.f * w.radius, clearance));
			body += clampr(depth - clearance, 0.f, height);
			if (engineEnd) intake += depth;
		}
		S.water_depth = intakeCount ? intake / float(intakeCount) : 0.f;
		// Average floor-to-roof immersion over the whole footprint, including dry wheel stations.
		S.water_body = count ? body / (height * float(count)) : 0.f;
		// The two tyre tracks displace roughly a quarter of the width below the sill.
		S.water_area = count ? HandlingTrack() * (0.25f * tyres + body) / float(count) : 0.f;
	}
	if (P.wade_depth <= 0.f)
	{
		S.flood_timer = S.flood_exposure = 0.f;
		return;
	}
	const float threshold = clampr(P.flood_body, 0.5f, 1.f);
	if (S.water_body + EPS_S >= threshold && S.water_depth > P.wade_depth)
	{
		const float rate = 1.f + 2.f * _max(0.f, S.water_body - threshold);
		S.flood_exposure = _min(P.flood_delay, S.flood_exposure + dt * rate);
		if (S.flood_exposure >= P.flood_delay)
		{
			S.flood_timer = _max(P.flood_time, dt);
			if (b_engine_on) HandlingStall(5);
		}
	}
	else
	{
		S.flood_exposure = _max(0.f, S.flood_exposure - dt * 2.f);
		S.flood_timer = _max(0.f, S.flood_timer - dt);
	}
}

// Coolant temperature: friction (growing with the revs) and the power the engine delivers heat it, the radiator
// carries the heat off once the thermostat opens at 88 C, better with speed (airflow) and worse on a damaged
// engine. Until then only the engine's own coolant warms, temp_warmup times faster: idling it reaches the
// thermostat in a few minutes, hard driving in under one. Crawling at full throttle up a long hill, over-revving
// or a worn engine overheat it. With overheat on, it loses power above 108 C, takes damage above 115 C and seizes
// at 128 C (stall reason 7), restarting only below 100 C.
void CCar::HandlingTemp(float dt)
{
	const SHandlingParams& P = m_vho.p;
	SHandlingState& S = m_vho.s;
	const float ambient = 15.f;
	float heat = 0.f;
	float k = 0.004f; // standing still with the engine off
	if (b_engine_on)
	{
		float load = m_max_power > 0.f ? _max(m_current_engine_power, 0.f) / m_max_power : 0.f;
		float revs = m_max_rpm > 0.f ? clampr(S.rpm / m_max_rpm, 0.f, 1.2f) : 0.f;
		heat = (0.15f + 0.6f * load + 0.15f * revs * revs + (S.overrev ? 0.3f : 0.f)) * P.heat_scale;
		k = (0.005f + 0.0006f * S.ground_speed) * (0.4f + 0.6f * GetfHealth()) * P.cool_scale; // air through the radiator
		if (S.engine_temp < P.temp_thermostat)
		{
			k *= 0.1f; // thermostat closed while it warms up
			heat *= _max(P.temp_warmup, 1.f);
		}
	}
	S.engine_temp += (heat - (S.engine_temp - ambient) * k) * dt;
	clamp(S.engine_temp, ambient, 140.f);

	S.heat_k = 1.f;
	if (S.seized && S.engine_temp < P.temp_restart) S.seized = false;
	if (P.overheat <= 0.f) return;
	if (S.engine_temp > P.temp_derate) S.heat_k = _max(0.5f, 1.f - (S.engine_temp - P.temp_derate) / 40.f);
	if (b_engine_on && S.engine_temp > P.temp_damage) S.pending_damage += 0.0004f * (S.engine_temp - P.temp_damage) * dt;
	if (b_engine_on && S.engine_temp >= P.temp_seize)
	{
		S.seized = true;
		HandlingStall(7);
	}
}

// fuel follows load: idling burns little, engine braking (throttle shut) almost nothing, full throttle the most
void CCar::HandlingFuel(float step)
{
	if (!b_engine_on) return;
	const SHandlingState& S = m_vho.s;
	const SHandlingParams& P = m_vho.p;
	// Fuel follows the work the engine does: an idle flow that grows slowly with the revs (friction and
	// pumping), plus fuel_per_kwh litres for every kWh it delivers. Idle flow defaults to about 1.2 % of the
	// engine's rated power in litres per hour per hp (1 l/h for an 80 hp car, 2.5 l/h for a 210 hp truck).
	float idle_lph = P.fuel_idle > 0.f ? P.fuel_idle : 0.012f * m_max_power / 800.f; // m_max_power = hp * 800
	float revs = _sqrt(_max(S.rpm, m_min_rpm) / _max(m_min_rpm, 1.f));
	float lph = idle_lph * revs + P.fuel_per_kwh * _max(m_current_engine_power, 0.f) / 1000.f;
	m_fuel -= step * lph / 3600.f * P.fuel_scale;
	if (m_fuel < EPS) StopEngine();
}

void CCar::HandlingStall(u32 reason)
{
	if (!b_engine_on) return;
	Stall();
	++m_vho.s.stall_count;
	m_vho.s.stall_reason = reason;
	if (m_vho.p.debug_trace > 0.f)
	{
		string32 tag;
		xr_sprintf(tag, "stall%u", reason);
		Msg("[VHO] %s: engine stalled, reason %u, %.0f rpm, %.1f km/h", *cName(), reason, m_vho.s.rpm / RPM_TO_RAD,
		    m_vho.s.speed * 3.6f);
		HandlingTraceEvent(SHandling::EV_STALL, tag, 100);
	}
}

// a car body touches the ground or a wall at many points every physics step; one impact sound per hit is enough
bool CCar::HandlingCollideSound()
{
	u32 now = Device.dwTimeGlobal;
	if (now - m_vho.s.collide_sound_time < 150) return false;
	m_vho.s.collide_sound_time = now;
	return true;
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// pushing: anomalies and ordinary creatures cannot shove a car, heavy species (pseudogiant, chimera, burer) can
// with a share each. List items are "species=share" or a bare species, which uses heavy_push.

void CCar::SetHandlingHeavyPushers(LPCSTR species_list)
{
	m_vho.heavy_species.clear();
	m_vho.pusher_cache.clear();
	if (!species_list) return;
	string64 tmp;
	for (int i = 0, cnt = _GetItemCount(species_list); i < cnt; ++i)
	{
		_GetItem(species_list, i, tmp);
		SHandling::SPusher p;
		p.k = -1.f;
		if (char* eq = strchr(tmp, '='))
		{
			*eq = 0;
			p.k = float(atof(eq + 1));
		}
		if (!tmp[0]) continue;
		p.species = tmp;
		m_vho.heavy_species.push_back(p);
	}
}

float CCar::HandlingMassScale()
{
	float m = m_vho.p.real_mass > 0.f ? m_vho.p.real_mass : (m_pPhysicsShell ? m_pPhysicsShell->getMass() : 0.f);
	return m > 0.f ? _min(1250.f / m, 1.5f) : 1.f;
}

// 0 = the push is ignored, 1 = full push. pusher NULL means a creature's telekinesis or another shove without a known
// source. Anomalies are not asked here: their momentum is the vehicle anomaly events' or stock (VehicleAnomaly.h).
float CCar::HandlingPushScale(CObject* pusher, bool explosion)
{
	if (!m_vho.enabled || explosion) return 1.f;
	const SHandlingParams& P = m_vho.p;
	if (!pusher) return P.creature_push;
	if (smart_cast<CCar*>(pusher)) return 1.f;
	if (m_vho.heavy_species.empty()) return P.creature_push;
	// also asked from the contact callback every physics step, so the species match is kept per section (as
	// HandlingIsGhost: never per object id, which the game reuses)
	int idx = -1;
	const shared_str& sec = pusher->cNameSect();
	auto it = m_vho.pusher_cache.find(sec);
	if (it != m_vho.pusher_cache.end())
		idx = it->second;
	else
	{
		LPCSTR species = READ_IF_EXISTS(pSettings, r_string, sec, "species", "");
		for (u32 i = 0; i < m_vho.heavy_species.size(); ++i)
			if (!xr_strcmp(*m_vho.heavy_species[i].species, species)) idx = int(i);
		m_vho.pusher_cache[sec] = idx;
	}
	if (idx < 0) return P.creature_push;
	float k = m_vho.heavy_species[idx].k;
	return k >= 0.f ? k : P.heavy_push;
}

Fvector CCar::HandlingDir(const Fvector& local)
{
	Fvector d;
	(m_vho.s.chassis ? m_vho.s.chassis->XFORM() : XFORM()).transform_dir(d, local);
	return d;
}

float vehicle_push_scale(CPhysicsShellHolder* obj, CObject* pusher)
{
	CCar* car = smart_cast<CCar*>(obj);
	if (!car || !car->IsHandlingEnabled()) return 1.f;
	return car->HandlingPushScale(pusher, false) * car->HandlingMassScale();
}

bool vehicle_blocks_push(CPhysicsShellHolder* obj, CObject* pusher)
{
	// effects that cannot be scaled (lifting, gravity off) need a full push
	CCar* car = smart_cast<CCar*>(obj);
	if (!car) return false;
	return car->HandlingPushScale(pusher, false) < 1.f;
}

// ---- vehicle anomaly events (S9.3; VehicleAnomaly.h)
// The zone decides that an event fires (its membership and the registered rule); the car turns it into an impulse:
//   pull  - toward the centre, r.pull_dv x (0.5 + 0.5 severity), r.pull_up of it upward;
//   core  - toward the centre, r.core_dv, r.core_up upward;
//   push  - away from the centre, r.push_dv x severity, r.push_up upward, applied off the centre of mass: a toward the
//           anomaly and a sideways to the push (a = r.push_offset x half the wheelbase, the sideways step at most
//           0.5 m), so r x J has a vertical part and the heading moves through the physics, not by steering;
//   throw - away from the centre, r.throw_dv x severity, r.throw_up upward.
// Each velocity change is for a car of r.mass_reference kg, x clamp((mass_reference / mass) ^ mass_exponent,
// response_min, response_max) with mass = real_mass (the real vehicle's), else the physics mass, x the global scale.
// The impulse is that velocity change x the physics mass, so the car's velocity changes by exactly it: the mass
// scaling is applied once. Added to the car's motion; its speed plays no part.
void CCar::HandlingAnomalyEvent(CCustomZone* zone, const vehicle_anomaly::SRule& r, u8 kind, const Fvector& centre,
                                float severity)
{
	SHandling& H = m_vho;
	const SHandlingParams& P = H.p;
	SHandlingState& S = H.s;
	if (!zone || !m_pPhysicsShell) return;

	float dv = 0.f, up = 0.f, sign = 1.f; // sign: +1 toward the centre, -1 away from it
	LPCSTR name = "?";
	switch (kind)
	{
	case vehicle_anomaly::kPull: dv = r.pull_dv * (0.5f + 0.5f * severity); up = r.pull_up; name = "pull"; break;
	case vehicle_anomaly::kCore: dv = r.core_dv; up = r.core_up; name = "core"; break;
	case vehicle_anomaly::kPush: dv = r.push_dv * severity; up = r.push_up; sign = -1.f; name = "push"; break;
	case vehicle_anomaly::kThrow: dv = r.throw_dv * severity; up = r.throw_up; sign = -1.f; name = "throw"; break;
	default: return;
	}
	float m_ref = P.real_mass > 0.f ? P.real_mass : m_pPhysicsShell->getMass();
	float resp = 1.f;
	if (m_ref > 0.f && r.mass_reference > 0.f)
		resp = clampr(powf(r.mass_reference / m_ref, clampr(r.mass_exponent, 0.f, 2.f)), r.mass_response_min,
		              _max(r.mass_response_max, r.mass_response_min));
	dv = _max(dv, 0.f) * resp * vehicle_anomaly::scale();
	up = clampr(up, 0.f, 1.f);

	Fvector com, d;
	com = Position();
	HandlingMassCentre(com);
	// level direction toward (or away from) the centre, then the upward share
	d.sub(centre, com);
	d.y = 0.f;
	d.mul(sign);
	if (d.square_magnitude() < 1e-4f)
	{
		Fvector f = HandlingDir(S.ax_right); // straight above or below the centre: sideways to the car
		d.set(f.x, 0.f, f.z);
	}
	d.normalize_safe();
	d.mul(1.f - up);
	d.y += up;
	d.normalize_safe();
	float mass = m_pPhysicsShell->getMass();
	float J = dv * mass;
	Fvector at = com;
	float arm_rad = 0.f, arm_tan = 0.f;
	if (kind == vehicle_anomaly::kPush && S.chassis && r.push_offset > 0.f && S.wheelbase > 0.5f)
	{
		// radial: a toward the anomaly; tangent: a as well, at most 0.5 m, on the car's near end (the end nearer the
		// anomaly, knocked away); with the anomaly almost dead ahead or behind, on the side it lies on; exactly on the
		// axis, +tangent. No randomness.
		Fvector fwd = HandlingDir(S.ax_fwd), rt = HandlingDir(S.ax_right), to, rad, tng, vert;
		to.sub(centre, com);
		rad.set(d.x, 0.f, d.z);
		rad.normalize_safe();
		vert.set(0.f, 1.f, 0.f);
		tng.crossproduct(vert, rad);
		tng.normalize_safe();
		const float a = 0.5f * S.wheelbase * clampr(r.push_offset, 0.f, 1.f);
		Fvector near_end = fwd;
		if (to.dotproduct(fwd) < 0.f) near_end.invert();
		float tn = near_end.dotproduct(tng), sgn = 1.f;
		if (_abs(tn) > 0.25f)
			sgn = tn > 0.f ? 1.f : -1.f;
		else
		{
			float side = to.dotproduct(rt) * rt.dotproduct(tng);
			if (side != 0.f) sgn = side > 0.f ? 1.f : -1.f;
		}
		arm_rad = -a;
		arm_tan = sgn * _min(a, 0.5f);
		at.mad(rad, arm_rad);
		at.mad(tng, arm_tan);
		// the chassis carries nearly all the mass; the wheels follow through their joints
		if (J > 0.f) S.chassis->applyImpulseVsGF(at, d, J);
	}
	else if (J > 0.f)
		m_pPhysicsShell->applyImpulse(d, J);
	if (J > 0.f && !m_pPhysicsShell->isEnabled()) m_pPhysicsShell->Enable();

	// one line in the drive log per event (also a zero-strength one: the event was spent), only while it records
	if (H.log_on && P.debug_trace > 0.f && H.log_notes.size() < 8000)
	{
		// arm: the application point's offset from the centre of mass, radial (negative = toward the anomaly) and
		// tangential, in m; yaw_impulse: the vertical component of (at - com) x (J d), N m s
		Fvector rr, Jd, mom;
		rr.sub(at, com);
		Jd.mul(d, J);
		mom.crossproduct(rr, Jd);
		string512 l;
		xr_sprintf(l, "# anomaly step=%u zone=%s id=%u kind=%s profile=%s vehicle=%s mass=%.0f resp=%.2f scale=%.2f "
		              "severity=%.2f dv=%.2f impulse=%.0f dir=%.2f;%.2f;%.2f at=%.2f;%.2f;%.2f centre=%.2f;%.2f;%.2f "
		              "arm=%.2f;%.2f yaw_impulse=%.0f\n",
		    S.step_count, *zone->cNameSect(), zone->ID(), name, r.profile.size() ? *r.profile : "-", *cNameSect(), mass,
		    resp, vehicle_anomaly::scale(), severity, dv, J, d.x, d.y, d.z, at.x, at.y, at.z, centre.x, centre.y,
		    centre.z, arm_rad, arm_tan, mom.y);
		H.log_notes += l;
	}
}

void CCar::HandlingMassCentre(Fvector& c) const
{
	if (m_vho.s.chassis) c = m_vho.s.chassis->mass_Center();
}

bool vehicle_zone_target(CObject* obj)
{
	CCar* car = smart_cast<CCar*>(obj);
	return car && car->IsHandlingEnabled() && car->HandlingDriven();
}

void vehicle_zone_center(CObject* obj, Fvector& c)
{
	CCar* car = smart_cast<CCar*>(obj);
	if (car && car->IsHandlingEnabled()) car->HandlingMassCentre(c);
}

int vehicle_zone_recharge(CObject* obj, ALife::EHitType hit_type)
{
	CCar* car = smart_cast<CCar*>(obj);
	if (!car || !car->IsHandlingEnabled() || hit_type != ALife::eHitTypeShock) return 0;
	return iFloor(_max(car->HandlingParams().shock_recharge, 0.f) * 1000.f);
}

bool vehicle_collide_sound(IPhysicsShellHolder* obj)
{
	CCar* car = smart_cast<CCar*>(obj);
	return !car || !car->IsHandlingEnabled() || car->HandlingCollideSound();
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// sound

void CCar::HandlingSound(ref_sound& snd, float base_volume)
{
	const SHandlingParams& P = m_vho.p;
	float k = (m_current_rpm - m_min_rpm) / _max(m_max_rpm - m_min_rpm, 1.f);
	float pitch = P.snd_pitch_idle + (P.snd_pitch_max - P.snd_pitch_idle) * k;
	clamp(pitch, 0.3f, 2.2f);
	float vol = base_volume * (P.snd_volume_idle + (P.snd_volume_load - P.snd_volume_idle) * m_vho.s.throttle);
	if (m_vho.s.overrev) vol *= 1.15f;
	snd.set_frequency(pitch);
	snd.set_volume(vol);
}

//////////////////////////////////////////////////////////////////////////////////////////////////////////
// handling trace (debug_trace). Observation only: nothing here changes how the car behaves.

namespace
{
void trace_cat(xr_string& out, LPCSTR fmt, ...)
{
	string1024 tmp;
	va_list args;
	va_start(args, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, args);
	va_end(args);
	tmp[sizeof(tmp) - 1] = 0;
	out += tmp;
}
}

LPCSTR CCar::GetHandlingFlags()
{
	static string512 buf;
	buf[0] = 0;
	u32 f = m_vho.s.dbg_flags;
	for (u32 i = 0; i < sizeof(g_trace_flag_names) / sizeof(g_trace_flag_names[0]); ++i)
		if (f & (1u << i))
		{
			xr_strcat(buf, g_trace_flag_names[i]);
			xr_strcat(buf, " ");
		}
	return buf;
}

void CCar::HandlingTraceFree()
{
	SHandling& H = m_vho;
	xr_vector<SHandling::STraceStep>().swap(H.trace);
	if (!H.dump_count) xr_vector<SHandling::STraceStep>().swap(H.dump); // else HandlingTraceWrite frees it
	H.trace_head = H.trace_count = 0;
	H.dump_pending = false;
	H.test_tracing = false;
	H.trace_steps = SHandling::TRACE_STEPS;
	if (H.log_w) FS.w_close(H.log_w);
	H.log_w = NULL;
	H.log_on = false;
	for (auto& it : m_wheels_map)
	{
		xr_delete(it.second.vho_fb);
	}
}

// This tyre's contacts in the current pass (HandlingContactCount scales their side compliance by their number); the
// solver's force on them is asked for only while a trace is on, so nothing pays for it otherwise
dxContactFeedbackSlots* CCar::HandlingTraceSlots(SWheel& w)
{
	if (!w.vho_fb) w.vho_fb = xr_new<dxContactFeedbackSlots>();
	w.vho_fb->want_fb = m_vho.p.debug_trace > 0.f;
	return w.vho_fb;
}

// A tyre touching two or three ground triangles gets that many contacts, each with the whole tyre's slip2, and their side
// compliances act in parallel: it was that much stiffer sideways, so terrain tessellation decided how a car cornered.
// S2-S6 multiplied slip2 by the previous pass's count, a step late whenever the count changed. Now, once this pass is
// complete (PhTune runs between collision and the step), every contact of the tyre is scaled by this pass's count.
void CCar::HandlingContactCount()
{
	for (auto& it : m_wheels_map)
	{
		SWheel& w = it.second;
		dxContactFeedbackSlots* fb = w.vho_fb;
		if (!fb || w.contact_step != m_vho.s.step_count || fb->used < 2) continue;
		for (u32 c = 0; c < fb->used; ++c)
			PHContactScaleSlip2(fb->joint[c], float(fb->used));
	}
}

// A scripted test takes over the trace: the ring holds the whole run, HandlingTestEnd writes it
void CCar::HandlingTestBegin(LPCSTR name, float seconds)
{
	if (!HandlingActive()) return;
	SHandling& H = m_vho;
	H.trace_steps = clampr(iCeil(seconds / fixed_step) + 8, int(SHandling::TRACE_STEPS), 12000);
	H.trace.clear();
	H.dump.clear();
	H.trace.resize(H.trace_steps);
	H.dump.resize(H.trace_steps);
	H.trace_head = H.trace_count = H.dump_count = 0;
	H.dump_pending = false;
	H.test_tracing = true;
	H.dump_reason = name;
}

void CCar::HandlingTestEnd()
{
	SHandling& H = m_vho;
	if (!H.test_tracing || H.trace.empty()) return;
	H.dump_events = *H.dump_reason;
	H.dump_at = H.s.step_count;
	H.dump_pending = true;
	H.test_tracing = false;
}

// The drive log: the same rows as any trace, but streamed. Each frame hands over the steps since the last frame, so the
// formatting is spread out and driving never hitches; a new file every 30000 steps (5 min).
void CCar::HandlingLogStart(LPCSTR name)
{
	SHandling& H = m_vho;
	if (H.log_on) return;
	H.trace_steps = SHandling::TRACE_STEPS;
	H.trace.clear();
	H.dump.clear();
	H.trace.resize(H.trace_steps);
	H.dump.resize(H.trace_steps);
	H.trace_head = H.trace_count = H.dump_count = 0;
	H.dump_pending = false;
	H.test_tracing = true;
	H.dump_reason = name;
	H.log_on = true;
	H.log_rows = H.log_flush = 0;
}

void CCar::HandlingLogUpdate()
{
	SHandling& H = m_vho;
	// records while the player drives and MCM's Record driving log is on (debug_trace)
	if (H.p.debug_trace > 0.f && OwnerActor() && OwnerActor() == Level().CurrentControlEntity())
	{
		if (!H.log_on) HandlingLogStart("S4__drive");
	}
	else if (H.log_on)
		HandlingLogStop();
	if (!H.log_on || H.dump_count || !H.trace_count) return;
	if (H.log_w && H.log_rows >= 30000)
	{
		FS.w_close(H.log_w);
		H.log_w = NULL;
		H.log_rows = 0;
	}
	HandlingTraceSnapshot();
}

void CCar::HandlingLogStop()
{
	SHandling& H = m_vho;
	if (!H.log_on) return;
	if (H.dump_count) HandlingTraceWrite();
	if (H.trace_count) HandlingTraceSnapshot();
	if (H.dump_count) HandlingTraceWrite();
	if (H.log_w) FS.w_close(H.log_w);
	H.log_w = NULL;
	H.log_on = false;
	H.test_tracing = false;
}

void CCar::SetTestKeys(int mask)
{
	if (!HandlingActive()) return;
	SHandlingState& S = m_vho.s;
	if (mask < 0)
	{
		S.test_on = false;
		fwp = bkp = lsp = rsp = brp = false;
		S.sprint = false;
		return;
	}
	S.test_on = true;
	S.test_keys = u32(mask);
	S.hand_latched = S.hold_brake = S.park_hold = false;
	S.hand_tap = 0;
	if (m_pPhysicsShell) m_pPhysicsShell->Enable();
}

// Puts the car level at a ground point, facing heading_deg (from +z toward +x), rolling forward at speed
void CCar::TestPlace(const Fvector& pos, float heading_deg, float speed)
{
	SHandlingState& S = m_vho.s;
	if (!HandlingActive() || !m_pPhysicsShell || !S.chassis) return;
	m_pPhysicsShell->Enable();
	Fvector fwd = HandlingDir(S.ax_fwd), up = HandlingDir(S.ax_up), right;
	fwd.mul(S.front_sign);
	right.crossproduct(up, fwd).normalize_safe();
	const Fvector& at = S.chassis->XFORM().c;
	float lowest = flt_max;
	for (auto& it : m_wheels_map)
		if (it.second.element) lowest = _min(lowest, (it.second.element->XFORM().c.y - it.second.radius));
	float above = lowest == flt_max ? 1.f : at.y - lowest;
	Fmatrix cur, tgt, inv, d;
	cur.identity();
	cur.i.set(right);
	cur.j.set(up);
	cur.k.set(fwd);
	cur.c.set(at);
	float h = deg2rad(heading_deg);
	Fvector nf, nu, nr;
	nf.set(_sin(h), 0.f, _cos(h));
	nu.set(0.f, 1.f, 0.f);
	nr.crossproduct(nu, nf).normalize_safe();
	tgt.identity();
	tgt.i.set(nr);
	tgt.j.set(nu);
	tgt.k.set(nf);
	tgt.c.set(pos.x, pos.y + above + 0.03f, pos.z);
	inv.invert(cur);
	d.mul_43(tgt, inv);
	m_pPhysicsShell->TransformPosition(d, mh_clear);
	Fvector v;
	v.set(nf).mul(speed);
	m_pPhysicsShell->set_LinearVel(v);
	m_pPhysicsShell->set_AngularVel(Fvector().set(0.f, 0.f, 0.f));
	Fvector spin;
	spin.crossproduct(nu, nf);
	for (auto& it : m_wheels_map)
		if (it.second.element && it.second.radius > EPS)
			it.second.element->set_AngularVel(Fvector().set(spin).mul(speed / it.second.radius));
	m_pPhysicsShell->GetGlobalTransformDynamic(&XFORM());
	S.prev_vel = v;
	S.crash_cooldown = 1.f;
	S.crash_dv = S.last_crash_speed = 0.f;
	S.rebound_timer = 0.f;
	S.cog_prev_v = v;
	S.dbg_prev_step = 0;
}

float CCar::TestSideslip()
{
	if (!m_pPhysicsShell) return 0.f;
	SHandlingState& S = m_vho.s;
	Fvector v, fwd = HandlingDir(S.ax_fwd), right = HandlingDir(S.ax_right);
	fwd.mul(S.front_sign);
	right.mul(S.front_sign);
	m_pPhysicsShell->get_LinearVel(v);
	return rad2deg(atan2f(v.dotproduct(right), _abs(v.dotproduct(fwd))));
}

float CCar::TestGroundSpeed()
{
	if (!m_pPhysicsShell) return 0.f;
	Fvector v;
	m_pPhysicsShell->get_LinearVel(v);
	return _sqrt(v.x * v.x + v.z * v.z);
}

// An event latches one trace: the ring keeps the steps before it, post_steps more are recorded, then the trace is
// handed to HandlingUpdateCL to be written. While one is pending, further events are only listed in it. The event
// type is then blocked until it has cleared (HandlingTraceRecord re-arms it) and its cooldown passed.
void CCar::HandlingTraceEvent(u32 type, LPCSTR reason, u32 post_steps)
{
	SHandling& H = m_vho;
	SHandlingState& S = H.s;
	if (H.p.debug_trace <= 0.f || H.trace.empty() || type >= SHandling::EV_COUNT || H.test_tracing) return;
	bool busy = H.dump_pending; // a latched trace still to be written does not block the next one
	// the latch, whether this event starts a trace or is only listed in the pending one
	if (!S.dbg_armed[type] || S.step_count < S.dbg_block_until[type]) return;
	if (!busy && H.auto_dumps >= TRACE_MAX_AUTO) return;
	S.dbg_armed[type] = false;
	S.dbg_block_until[type] = S.step_count + post_steps + TRACE_COOLDOWN_STEPS;
	string64 ev;
	xr_sprintf(ev, "%s@%u", reason, S.step_count);
	if (busy)
	{
		if (H.dump_events.size() < 1000)
		{
			H.dump_events += " +";
			H.dump_events += ev;
		}
		return;
	}
	if (++H.auto_dumps == TRACE_MAX_AUTO)
		Msg("[VHO] %s: %u handling traces this session, no more", *cName(), TRACE_MAX_AUTO);
	H.dump_pending = true;
	H.dump_at = S.step_count + post_steps; // keep recording a while, so the trace shows what followed
	H.dump_reason = reason;
	H.dump_events = ev;
}

// Latches the ring as the trace to write by swapping buffers: both are sized when tracing starts, so nothing is
// copied or allocated inside the physics step. The ring starts again on the buffer of the trace written last.
void CCar::HandlingTraceSnapshot()
{
	SHandling& H = m_vho;
	H.dump.swap(H.trace);
	H.dump_head = H.trace_head;
	H.dump_count = H.trace_count;
	H.latched_reason = H.dump_reason;
	H.latched_events.swap(H.dump_events);
	H.trace_head = H.trace_count = 0;
	H.dump_pending = false;
}

void CCar::HandlingTraceRecord(float step)
{
	SHandling& H = m_vho;
	SHandlingState& S = H.s;
	const u32 N = H.trace_steps;
	if (H.trace.size() != N)
	{
		H.trace.resize(N);
		H.trace_head = H.trace_count = 0;
	}
	if (H.dump.size() != N) H.dump.resize(N); // only empty when nothing waits in it
	SHandling::STraceStep& r = H.trace[H.trace_head];
	H.trace_head = (H.trace_head + 1) % N;
	if (H.trace_count < N) ++H.trace_count;

	// The car's own axes, from the root bone's bind rotation (HandlingDir): forward toward the steering wheels,
	// right and up turned with it, so models whose root bone is rotated read the same as the others
	Fvector up = HandlingDir(S.ax_up), fwd = HandlingDir(S.ax_fwd), right = HandlingDir(S.ax_right), v, av;
	fwd.mul(S.front_sign);
	right.mul(S.front_sign);
	m_pPhysicsShell->get_LinearVel(v);
	m_pPhysicsShell->get_AngularVel(av);
	r.step = S.step_count;
	r.time_ms = Device.dwTimeGlobal;
	r.h = step;
	r.flags = S.dbg_flags;
	r.valid = 0;
	r.v_long = v.dotproduct(fwd);
	r.v_lat = v.dotproduct(right);
	r.v_vert = v.dotproduct(up);
	r.yaw_rate = av.dotproduct(up);
	r.roll_rate = av.dotproduct(fwd);
	r.pitch_rate = av.dotproduct(right);
	r.roll = rad2deg(asinf(clampr(right.y, -1.f, 1.f)));
	r.pitch = rad2deg(asinf(clampr(fwd.y, -1.f, 1.f)));
	r.heading = rad2deg(atan2f(fwd.x, fwd.z));
	float vh = _sqrt(v.x * v.x + v.z * v.z);
	r.vel_heading = vh > 0.5f ? rad2deg(atan2f(v.x, v.z)) : r.heading;
	r.sideslip = 0.f;
	if (vh > 1.f)
	{
		r.sideslip = rad2deg(atan2f(r.v_lat, _abs(r.v_long))); // + = the car slides toward its right side
		r.valid |= 1;
	}

	// Momentum balance of the whole vehicle. The solver steps every body as v' = v + h/m (F_external + constraint
	// forces); joint and motor forces are internal and cancel, so the momentum change less gravity and the known
	// non-contact forces is the net contact force on the vehicle (tyres, body scrapes, anything it touches).
	{
		Fvector p = {0.f, 0.f, 0.f}, air = {0.f, 0.f, 0.f};
		float mass = 0.f;
		if (S.dbg_air_k < 0.f)
		{
			IKinematics* K = smart_cast<IKinematics*>(Visual());
			CInifile* ini = K ? K->LL_UserData() : NULL;
			S.dbg_air_k = ini && ini->section_exist("air_resistance") ?
				default_k_l * READ_IF_EXISTS(ini, r_float, "air_resistance", "linear_factor", 0.f) : 0.f;
		}
		for (u16 i = 0; i < m_pPhysicsShell->get_ElementsNumber(); ++i)
		{
			CPhysicsElement* e = m_pPhysicsShell->get_ElementByStoreOrder(i);
			Fvector ve;
			e->get_LinearVel(ve);
			float me = e->getMass();
			p.mad(ve, me);
			mass += me;
			bool wheel = false;
			for (auto& it : m_wheels_map)
				if (it.second.element == e) wheel = true;
			if (!wheel && S.dbg_air_k > 0.f) air.mad(ve, -S.dbg_air_k * ve.magnitude()); // applied in the next step
		}
		Fvector a = {0.f, 0.f, 0.f}, fc = {0.f, 0.f, 0.f};
		// (not while repairing: Revert lifts the car with a force this balance does not know)
		if (S.dbg_prev_step + 1 == S.step_count && step > 0.f && mass > 0.f && !m_repairing)
		{
			Fvector dp;
			dp.sub(p, S.dbg_prev_p).mul(1.f / step);
			a.set(dp).mul(1.f / mass);
			fc.set(dp).sub(S.dbg_ext_force).sub(S.dbg_air_force);
			fc.y += mass * EffectiveGravity();
			r.valid |= 2;
		}
		r.a_long = a.dotproduct(fwd);
		r.a_lat = a.dotproduct(right);
		r.a_vert = a.dotproduct(up);
		r.fc_long = fc.dotproduct(fwd);
		r.fc_lat = fc.dotproduct(right);
		r.fc_norm = fc.dotproduct(up);
		S.dbg_prev_p = p;
		S.dbg_air_force = air;
		S.dbg_prev_step = S.step_count;
	}
	r.thr_in = S.dbg_thr_in;
	r.thr = S.throttle;
	r.brk_in = S.dbg_brk_in;
	r.brk = S.brake;
	r.hand_k = S.hand_k;
	r.hand_slide = S.hand_slide;
	r.steer = S.steering.filtered;
	r.steer_k = S.dbg_steer_k;
	r.steering = S.steering;
	r.rpm = S.rpm / RPM_TO_RAD;
	r.shaft = S.dbg_shaft / RPM_TO_RAD;
	r.ground = S.ground_w * _abs(m_current_gear_ratio) / RPM_TO_RAD;
	r.ratio = m_current_gear_ratio;
	r.clutch = S.clutch;
	r.engage = S.clutch_engage;
	r.t_engine = S.dbg_t_engine;
	r.t_shaft = S.dbg_t_shaft;
	r.t_wheels = S.dbg_t_wheels;
	r.crash_lost = S.dbg_crash_lost;
	r.crash_dv = S.crash_dv;
	r.stall_count = u16(S.stall_count);
	r.gear = u8(CurrentTransmission());
	r.stall_reason = u8(S.stall_reason);
	r.keys = u8((fwp ? 1 : 0) | (bkp ? 2 : 0) | (lsp ? 4 : 0) | (rsp ? 8 : 0) | (brp ? 16 : 0) | (S.sprint ? 32 : 0) | (S.test_on ? 64 : 0));
	{
		int exact = -1, nj = 0, nb = 0;
		ph_island_debug(m_pPhysicsShell, exact, nj, nb);
		r.solver = u8(exact);
		r.island_nj = u16(_max(nj, 0));
		r.island_nb = u16(_max(nb, 0));
		r.body_contacts = S.dbg_body_contacts;
		S.dbg_body_contacts = 0;
		const Fvector& at = S.chassis ? S.chassis->XFORM().c : XFORM().c;
		r.px = at.x;
		r.py = at.y;
		r.pz = at.z;
		r.ya_torque = S.dbg_yaw_assist;
		r.ya_excess = S.dbg_ya_excess;
		r.ya_limit = S.dbg_ya_limit;
		r.ya_fade = S.dbg_ya_fade;
		r.ya_reason = S.dbg_ya_reason;
	}

	u32 i = 0;
	bool locking = false;
	for (auto& it : m_wheels_map)
	{
		if (i >= SHandling::TRACE_WHEELS) break;
		SWheel& w = it.second;
		SHandling::STraceWheel& tw = r.wheel[i++];
		// forward rotation for every wheel, driven or not (same rule as the driven wheels' pos_fvd)
		float rate = 0.f, cs = 1.f, cd = 1.f;
		if (w.joint)
		{
			Fvector axle, roll;
			w.joint->GetAxisDirDynamic(1, axle);
			roll.crossproduct(axle, up);
			rate = w.joint->GetAxisAngleRate(1) * (roll.dotproduct(fwd) >= 0.f ? -1.f : 1.f);
			w.joint->GetJointSDfactors(cs, cd);
		}
		float comp = 0.f, suspensionSpeed = 0.f;
		if (w.joint && w.joint->GetSuspensionTravel(comp, suspensionSpeed))
		{
			comp *= w.vho_axis_sign;
			suspensionSpeed *= w.vho_axis_sign;
		}
		u32 age = S.step_count - w.contact_step; // 1 = touched the ground in this step's collision pass
		bool contact = age <= 1;
		tw.w = rate;
		tw.rim = rate * w.radius;
		tw.comp = comp;
		// an estimate, not the solved contact force: the joint spring at this compression plus the preload
		// (damping, the anti-roll bar and the wheel's own inertia are left out)
		tw.load_est = contact ? _max(cs * HINGE2_SPRING * comp + w.vho_spring_bias, 0.f) : 0.f;
		tw.mvel = w.vho_dbg_mvel;
		tw.mfmax = w.vho_dbg_mfmax;
		tw.diff_k = w.vho_diff_k;
		tw.mu = w.vho_dbg_mu;
		tw.mu2 = w.vho_dbg_mu2;
		tw.slip2 = w.vho_dbg_slip2;
		tw.patch = w.vho_dbg_patch;
		tw.steer_tgt = w.vho_dbg_steer;
		tw.steer_act = w.joint ? w.joint->GetAxisAngle(0) : 0.f;
		tw.mtl = contact && w.contact_mtl ? s16(w.contact_mtl->GetID()) : s16(-1);
		tw.contact = u8(_min(age, 255u));
		tw.contacts = u8(_min(w.vho_dbg_contacts, 255u));
		tw.neg = w.vho_dbg_neg ? 1 : 0;
		tw.climb = w.vho_dbg_climb ? 1 : 0;
		tw.slip1 = w.vho_dbg_slip1;
		tw.ny = w.vho_dbg_ny;
		tw.depth = w.vho_dbg_depth;
		tw.comp_vel = suspensionSpeed;
		w.vho_dbg_prev_comp = comp;
		// Preload is the current spring force intercept. Adding k * compression gives the elastic force.
		tw.preload = w.vho_spring_bias;
		tw.k = cs * HINGE2_SPRING;
		tw.c = cd * HINGE2_DAMPING;
		tw.arb = w.vho_dbg_arb;
		tw.vy = tw.perp = 0.f;
		tw.gap = -9.f; // not measured: only for a wheel off the ground during a scripted test
		if (w.joint && w.element && S.chassis)
		{
			Fvector a, rest, d, wv;
			w.joint->GetAxisDirDynamic(0, a);
			S.chassis->XFORM().transform_tiny(rest, w.rest_local);
			d.sub(w.element->XFORM().c, rest);
			d.mad(a, -d.dotproduct(a));
			tw.perp = d.magnitude();
			w.element->get_LinearVel(wv);
			tw.vy = wv.y;
			if (H.test_tracing && age > 1)
			{
				collide::rq_result R;
				Fvector from = w.element->XFORM().c;
				from.y += 1.f;
				if (Level().ObjectSpace.RayPick(from, Fvector().set(0.f, -1.f, 0.f), 6.f, collide::rqtStatic, R, this))
					tw.gap = R.range - 1.f - w.radius;
			}
		}
		// patch velocity and force in the tyre's own friction directions: along = fdir1, across = normal x fdir1
		tw.pv_long = tw.pv_lat = tw.fx = tw.fy = tw.fn = 0.f;
		if (contact)
		{
			Fvector f2;
			f2.crossproduct(w.vho_dbg_n, w.vho_dbg_f1);
			tw.pv_long = w.vho_dbg_vc.dotproduct(w.vho_dbg_f1);
			tw.pv_lat = w.vho_dbg_vc.dotproduct(f2);
			if (w.vho_fb)
			{
				Fvector f = {0.f, 0.f, 0.f};
				for (u32 c = 0; c < w.vho_fb->used; ++c)
				{
					const dReal* a = w.vho_fb->first[c] ? w.vho_fb->fb[c].f1 : w.vho_fb->fb[c].f2;
					f.x += a[0];
					f.y += a[1];
					f.z += a[2];
				}
				tw.fx = f.dotproduct(w.vho_dbg_f1);
				tw.fy = f.dotproduct(f2);
				tw.fn = f.dotproduct(w.vho_dbg_n);
			}
		}
		if (contact && _abs(S.speed) > 3.f && S.brake > 0.05f && _abs(tw.rim) < 0.2f * _abs(S.speed)) locking = true;
	}
	r.wheels = u8(i);

	// Re-arm each automatic event type once it has cleared: the engine runs again after a stall, the crash detector
	// is quiet again, no wheel has been locked for a while. A wheel hovering at the lock threshold, a crash that
	// keeps registering or a stall that persists therefore latch one trace, not one per step.
	S.dbg_lock_clear = locking ? 0 : _min(S.dbg_lock_clear + 1, 100000u);
	if (b_engine_on) S.dbg_armed[SHandling::EV_STALL] = true;
	if (S.crash_cooldown <= 0.f && S.crash_dv < 2.f) S.dbg_armed[SHandling::EV_CRASH] = true;
	if (S.dbg_lock_clear >= TRACE_LOCK_CLEAR_STEPS) S.dbg_armed[SHandling::EV_LOCK] = true;
	if (locking) HandlingTraceEvent(SHandling::EV_LOCK, "wheel_lock", 150);
	// (a trace latched earlier and not yet written holds the other buffer: wait for it, the ring keeps recording)
	if (H.dump_pending && S.step_count >= H.dump_at && !H.dump_count) HandlingTraceSnapshot();
}

// Writes the latched trace to logs\vho_trace\<time>_<section>_<n>_<reason>.csv: a header that pins down the
// whole configuration (schema, build, the script's description, every parameter, gears, surfaces, wheels), then
// one row per physics step. Called from HandlingUpdateCL, never from the physics step or a contact callback.
void CCar::HandlingTraceWrite()
{
	SHandling& H = m_vho;
	const SHandlingParams& P = H.p;
	const SHandlingState& S = H.s;
	const u32 N = H.trace_steps;
	auto row = [&](u32 k) -> const SHandling::STraceStep& { return H.dump[(H.dump_head + N - H.dump_count + k) % N]; };
	string64 stamp;
	time_t now = time(NULL);
	tm lt;
	localtime_s(&lt, &now);
	strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &lt);
	static u32 seq = 0; // shared by every car, so two traces in the same second never share a name
	string_path fname;
	xr_sprintf(fname, "vho_trace\\%s_%s_%u_%s.csv", stamp, *cNameSect(), ++seq, *H.latched_reason);
	const bool head = !H.log_w; // the drive log's later rows go on in the open file, without the header
	IWriter* W = H.log_w ? H.log_w : FS.w_open("$logs$", fname);
	if (!W || !W->valid())
	{
		Msg("! [VHO] cannot write the handling trace %s", fname);
		if (W) FS.w_close(W);
		H.dump_count = 0;
		if (P.debug_trace <= 0.f) HandlingTraceFree();
		return;
	}
	xr_string l;
	auto line = [&]() { W->w_string(l.c_str()); l.clear(); };

	if (head)
	{
	// identity: format, build, parameter list
	trace_cat(l, "# vho_trace_schema=%u", VHO_TRACE_SCHEMA); line();
	l = "# steering: radians, right positive at rack. flags 1 legacy 2 slip 4 reverse 8 speed cap 16 slide relief 32 handbrake 64 invalid joint 128 split feedback. Last rendered grip release 1 left 2 right"; line();
	trace_cat(l, "# vho_runtime: engine_stage=%s wheel_mass_api=yes", vho_engine_stage()); line();
	// what the acceleration columns are (S11): checked against the derivative of the logged world velocity, a_lat agrees
	// to 0.2 % (median); it differs from v_long x yaw_rate whenever the slip angle changes (a slide building or recovering)
	trace_cat(l, "# columns a_long,a_lat,a_vert: acceleration of the whole vehicle's centre of mass, m/s^2, from its momentum "
		"change per step, along the car's forward, right and up axes (true lateral acceleration = dv_lat/dt + v_long x "
		"yaw_rate; not v_long x yaw_rate alone); valid bit 2"); line();
	{
		string_path exe = "?";
		GetModuleFileNameA(NULL, exe, sizeof(exe));
		WIN32_FILE_ATTRIBUTE_DATA fa;
		SYSTEMTIME st = {};
		u64 size = 0;
		if (GetFileAttributesExA(exe, GetFileExInfoStandard, &fa))
		{
			FileTimeToSystemTime(&fa.ftLastWriteTime, &st);
			size = (u64(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
		}
		trace_cat(l, "# build: exe %s, %llu bytes, written %04u-%02u-%02u %02u:%02u:%02u UTC; CarHandling.cpp compiled %s %s",
		          exe, size, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, __DATE__, __TIME__);
		line();
		u32 h = 2166136261u, n = 0;
		for (const SHandlingParamInfo& p : g_vho_params)
		{
			for (LPCSTR c = p.name; *c; ++c) h = (h ^ u8(*c)) * 16777619u;
			h = (h ^ u8(',')) * 16777619u;
			++n;
		}
		trace_cat(l, "# param_list: %u parameters, fnv1a %08x", n, h); line();
	}
	trace_cat(l, "# car %s section %s reason %s; steps %u..%u; fixed_step %.4f s", *cName(), *cNameSect(),
	          *H.latched_reason, row(0).step, row(H.dump_count - 1).step, fixed_step); line();
	l = "# events: ";
	l += H.latched_events;
	line();
	// the script's description of the configuration, one header line per line of it
	{
		xr_string info = H.trace_info.size() ? *H.trace_info : "(none: the script did not describe it)";
		size_t pos = 0;
		while (pos <= info.size())
		{
			size_t e = info.find('\n', pos);
			if (e == xr_string::npos) e = info.size();
			l = "# config: ";
			l += info.substr(pos, e - pos);
			line();
			pos = e + 1;
		}
	}
	const auto active_mass = active_wheel_mass(*m_pPhysicsShell);
	trace_cat(l, "# mass: physics %.1f kg, real_mass %.1f, mass_k %.4f, sprung corner %.1f kg, wheelbase %.3f m, "
	          "track %.3f m, model cog %.3f m, chassis inertia x%.3f + %.0f/%.0f/%.0f kg m2 (pitch/yaw/roll), now "
	          "%.0f/%.0f/%.0f", active_mass.shell_mass, P.real_mass, S.mass_k,
	          active_mass.corner(), S.wheelbase, S.track, S.cog_h, S.chassis_inertia_k, S.inertia_add.x, S.inertia_add.y,
	          S.inertia_add.z, HandlingInertiaAbout(S.ax_right), HandlingInertiaAbout(S.ax_up),
	          HandlingInertiaAbout(S.ax_fwd)); line();
	trace_cat(l, "# active shell mass: %u physical wheels %.3f kg (share %.5f), sprung %.3f kg",
	          unsigned(active_mass.wheels), active_mass.wheel_mass, active_mass.share(), active_mass.sprung()); line();
	trace_cat(l, "# engine: peak torque %.2f N m at %.0f rpm, peak power %.0f W at %.0f rpm, idle %.0f rpm, max %.0f rpm; "
	          "reference radius %.4f m; axle_friction %.5f; gravity %.3f", m_a, m_torque_rpm / RPM_TO_RAD, m_max_power,
	          m_power_rpm / RPM_TO_RAD, m_min_rpm / RPM_TO_RAD, m_max_rpm / RPM_TO_RAD, m_ref_radius, m_axle_friction,
	          EffectiveGravity()); line();
	l = "# gears (total ratios, final drive included";
	if (S.low_range_on) l += ", low range on";
	l += "):";
	for (u32 g = 0; g < m_gear_ratious.size(); ++g)
		trace_cat(l, " %s%u=%.4f", g ? "" : "R", g, m_gear_ratious[g][0]);
	line();
	{
		u32 n = 0;
		l = "# params:";
		for (const SHandlingParamInfo& p : g_vho_params)
		{
			trace_cat(l, " %s=%g", p.name, P.*p.member);
			if (++n % 12 == 0) { line(); l = "# params:"; }
		}
		if (n % 12) line();
		l.clear();
	}
	for (const SHandlingSurface& s : H.surfaces)
	{
		trace_cat(l, "# surface %s id=%d grip=%.3f rolling=%.3f slip=%.3f", *s.material->m_Name, s.material->GetID(),
		          s.grip, s.rolling, s.slip);
		line();
	}
	{
		// the model's own air drag stays on with the overhaul (k_l * |v| * v on every non-wheel element, k_w * w)
		IKinematics* K = smart_cast<IKinematics*>(Visual());
		CInifile* ini = K ? K->LL_UserData() : NULL;
		if (ini && ini->section_exist("air_resistance"))
			trace_cat(l, "# model air_resistance: linear_factor %g (k_l %g), angular_factor %g (x 0.05)",
			          READ_IF_EXISTS(ini, r_float, "air_resistance", "linear_factor", 0.f), S.dbg_air_k,
			          READ_IF_EXISTS(ini, r_float, "air_resistance", "angular_factor", 0.f));
		else
			l = "# model air_resistance: none";
		line();
	}
	{
		IKinematics* K = smart_cast<IKinematics*>(Visual());
		float mu = (P.tyre_friction > 0.f ? P.tyre_friction : 1.f) * P.grip_scale * P.weather_grip;
		float static_load = m_pPhysicsShell->getMass() * EffectiveGravity() / _max(float(m_wheels_map.size()), 1.f);
		u32 i = 0;
		for (auto& it : m_wheels_map)
		{
			SWheel& w = it.second;
			CPhysicsJoint* joint = m_pPhysicsShell->get_Joint(w.bone_id);
			CPhysicsElement* body = wheel_body(joint);
			const bool attached = body && body->PhysicsShell() == m_pPhysicsShell;
			trace_cat(l, "# wheel %u %s: radius %.3f m, mass %.1f kg, pos %.2f %.2f %.2f, rear %d, stock spring/damping %.3f/%.3f",
			          i, K ? K->LL_BoneName_dbg(w.bone_id) : "?", w.radius, attached ? body->getMass() : 0.f, w.pos.x,
			          w.pos.y, w.pos.z, HandlingIsRear(w) ? 1 : 0, w.stock_spring, w.stock_damping);
			if (attached)
			{
				float spring, damping;
				joint->GetJointSDfactors(spring, damping);
				const auto& mass = *body->getMassTensor();
				trace_cat(l, ", active inertia xyz %.4f/%.4f/%.4f kg*m^2, active spring %.1f N/m, active damper %.1f N*s/m",
				          mass.I[0], mass.I[5], mass.I[10], spring * HINGE2_SPRING, damping * HINGE2_DAMPING);
			}
			else
				trace_cat(l, ", detached from active shell");
			for (const SWheelDrive& d : H.drive)
				if (d.pwheel == &w)
					trace_cat(l, ", driven (pos_fvd %.0f, gear_factor %.3f, diff group %d, mate %s)", d.pos_fvd, d.gear_factor,
					          w.vho_diff_group, w.vho_diff_mate && K ? K->LL_BoneName_dbg(w.vho_diff_mate->bone_id) : "-");
			for (const SWheelSteer& sw : m_steering_wheels)
				if (sw.pwheel == &w)
					trace_cat(l, ", steering (limits %.1f/%.1f deg, axis %+.0f)", rad2deg(sw.lo_limit), rad2deg(sw.hi_limit),
					          w.vho_steer_dir);
			if (P.brake_g > 0.f)
				trace_cat(l, ", brakes sized (full pedal %.0f N m, hand %.0f N m; front share %.2f, weight on the front %.2f)",
				          w.vho_brake_full * P.brake_scale, w.vho_hand_full * P.handbrake_scale, S.brake_front_share,
				          S.static_front_share);
			else
				for (const SWheelBreak& b : m_breaking_wheels)
					if (b.pwheel == &w)
						trace_cat(l, ", brakes (model %.4f / hand %.4f; full pedal %.0f N m)", b.break_torque,
						          b.hand_break_torque, BRAKE_UNIT * b.break_torque * P.brake_scale * S.mass_k);
			trace_cat(l, ", static tyre capacity mu*N*r %.0f N m (mu %.3f on grip 1), tyre stiffness x%.2f", mu * static_load * w.radius,
			          mu, w.vho_tyre_k);
			line();
			++i;
		}
		if (P.brake_all_wheels > 0.f)
		{
			l = "# brake_all_wheels: every wheel brakes with the mean of the model's brake torques";
			line();
		}
	}
	{
		xr_set<int> ids;
		for (u32 k = 0; k < H.dump_count; ++k)
			for (u32 i = 0; i < row(k).wheels; ++i)
				if (row(k).wheel[i].mtl >= 0) ids.insert(row(k).wheel[i].mtl);
		l = "# materials under the wheels:";
		for (int id : ids)
		{
			SGameMtl* m = GMLib.GetMaterialByID(id);
			trace_cat(l, " %d=%s", id, m ? *m->m_Name : "?");
		}
		line();
	}
	l = "# flags bits:";
	for (u32 i = 0; i < sizeof(g_trace_flag_names) / sizeof(g_trace_flag_names[0]); ++i)
		trace_cat(l, " %u=%s", i, g_trace_flag_names[i]);
	line();
	l = "# frame: the car's own axes from the root bone's bind rotation; forward points toward the steering wheels, "
	    "right and up turn with it. Signs are as the engine reports them (X-Ray world: x, y up, z), so check them "
	    "against a known manoeuvre: heading, vel_heading deg from +z toward +x; sideslip deg, + = sliding toward the "
	    "car's right; roll deg, + = right side up; pitch deg, + = nose up; yaw/roll/pitch rates rad/s about up/forward/right";
	line();
	l = "# units: h s (physics step), time_ms game time; v_* m/s of the chassis body; a_* m/s2 of the whole vehicle's "
	    "centre of mass (gravity not included); rpm; ratio signed (reverse < 0); torques N m at physics scale "
	    "(t_engine, t_shaft engine side, t_wheels per driven wheel before the differentials); crash_lost/crash_dv m/s; "
	    "valid bits 1 = sideslip (over 1 m/s), "
	    "2 = contact force (momentum of the previous step known)";
	line();
	l = "# solved vs estimated: fc_long/fc_lat/fc_norm N are SOLVED, for the whole vehicle: its momentum change over "
	    "the step less gravity, overhaul drag, flip force and the model's air drag; that is the net contact force of "
	    "everything it touches (all tyres, plus any body scrape, creature or other object; anomaly impulses would also "
	    "show here). Per-wheel contact forces are NOT available: the wheel contact joints are not reachable from "
	    "xrGame without changing xrPhysics. w*_load_est_N is an ESTIMATE (joint spring at this compression plus "
	    "preload; no damping, anti-roll bar or wheel inertia). w*_mu and w*_slip2 are what the contact was given "
	    "(the solver may override mu where w*_neg = 1), not what it used.";
	line();
	l = "# wheels: w rad/s forward, rim m/s, comp m (+ = into the body), mvel/mfmax joint motor target rad/s (joint "
	    "sign) and force cap N m, diff_k, mu (along the tyre), mu2 (across it) and slip2 ((m/s)/N) of the last contact, patch m/s contact-patch slip, "
	    "steer target/actual rad, mtl id, contact = steps since the last contact (1 = this step), n = contacts in "
	    "that pass, neg = pushed out of a triangle's back side (the solver gives that contact unlimited friction)";
	line();
	l = "# schema 4: solver 1 dWorldStep, 0 dWorldQuickStep, island_nj joints including contacts, body_contacts on non-wheel parts this step; "
	    "pos_* m world; ya_torque N m, ya_excess and ya_limit rad/s, ya_reason 0 none, 1 yaw above the limit, 2 after a crash; "
	    "w*_pv_long/lat m/s contact patch velocity along fdir1 and along normal x fdir1; w*_fx/fy/fn N: SOLVED force on the wheel from its contacts in "
	    "those directions and along the normal, valid only where solver = 1 (dWorldQuickStep's joint feedback is not per joint); "
	    "w*_ny |normal . car up|, w*_depth m deepest contact, w*_comp_vel m/s, w*_climb 1 = wheel_climb tilted a contact; "
	    "keys: 1 forward, 2 back, 4 left, 8 right, 16 hand brake, 32 sprint, 64 test input on; w*_preload spring force intercept N, w*_k N/m, w*_c N s/m the joint's spring and "
	    "damping now, w*_arb N anti-roll force, w*_vy m/s world vertical, w*_perp m joint separation across its axis, w*_gap m wheel bottom above the "
	    "static ground straight below it, measured only off the ground in a scripted test or the drive log (-9 = not measured)";
	line();

	u32 nw = row(0).wheels;
	l = "step,time_ms,h,flags,valid,gear,ratio,v_long,v_lat,v_vert,a_long,a_lat,a_vert,yaw_rate,roll_rate,"
	    "pitch_rate,roll,pitch,heading,vel_heading,sideslip,fc_long,fc_lat,fc_norm,thr_in,thr,brk_in,brk,hand_k,"
	    "hand_slide,steer,steer_k,rpm,shaft,ground,clutch,engage,t_engine,t_shaft,t_wheels,crash_lost,crash_dv,stalls,"
	    "stall_reason,solver,island_nj,island_nb,body_contacts,pos_x,pos_y,pos_z,ya_torque,ya_excess,ya_limit,ya_fade,ya_reason,keys";
	l += ",steer_raw,speed_plane_ms,hud_kmh,steer_inner_lock,steer_envelope,steer_request,steer_equivalent,steer_error_max,steer_flags,rim_ratio,rim_target,rim_angle,grip_l,grip_r,lift_l,lift_r,shift_phase,regrip";
	for (u32 i = 0; i < nw; ++i)
		trace_cat(l, ",w%u_w,w%u_rim,w%u_comp,w%u_load_est_N,w%u_mvel,w%u_mfmax,w%u_diff_k,w%u_mu,w%u_mu2,w%u_slip2,w%u_patch,"
		          "w%u_steer_tgt,w%u_steer_act,w%u_mtl,w%u_contact,w%u_n,w%u_neg",
		          i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i, i),
		trace_cat(l, ",w%u_slip1,w%u_pv_long,w%u_pv_lat,w%u_fx,w%u_fy,w%u_fn,w%u_comp_vel,w%u_ny,w%u_depth,w%u_climb", i, i, i, i, i, i, i, i, i, i),
		trace_cat(l, ",w%u_preload,w%u_k,w%u_c,w%u_arb,w%u_vy,w%u_perp,w%u_gap", i, i, i, i, i, i, i);
	line();
	}
	const u32 nw = row(0).wheels;
	for (u32 k = 0; k < H.dump_count; ++k)
	{
		const SHandling::STraceStep& r = row(k);
		trace_cat(l, "%u,%u,%.4f,0x%05x,%u,%u,%.4f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.4f,%.4f,%.4f,%.2f,%.2f,%.2f,%.2f,%.2f,",
		          r.step, r.time_ms, r.h, r.flags, r.valid, r.gear, r.ratio, r.v_long, r.v_lat, r.v_vert, r.a_long,
		          r.a_lat, r.a_vert, r.yaw_rate, r.roll_rate, r.pitch_rate, r.roll, r.pitch, r.heading, r.vel_heading,
		          r.sideslip);
		trace_cat(l, "%.0f,%.0f,%.0f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.0f,%.0f,%.0f,%.3f,%.3f,%.2f,%.2f,%.1f,%.4f,%.3f,%u,%u",
		          r.fc_long, r.fc_lat, r.fc_norm, r.thr_in, r.thr, r.brk_in, r.brk, r.hand_k, r.hand_slide, r.steer, r.steer_k,
		          r.rpm, r.shaft, r.ground, r.clutch, r.engage, r.t_engine, r.t_shaft, r.t_wheels, r.crash_lost, r.crash_dv,
		          r.stall_count, r.stall_reason);
		trace_cat(l, ",%d,%u,%u,%u,%.3f,%.3f,%.3f,%.0f,%.4f,%.4f,%.3f,%u,%u", int(s8(r.solver)), r.island_nj, r.island_nb, r.body_contacts, r.px, r.py,
		          r.pz, r.ya_torque, r.ya_excess, r.ya_limit, r.ya_fade, r.ya_reason, r.keys);
		const SSteeringTrace& st = r.steering;
		trace_cat(l, ",%.4f,%.3f,%.2f,%.5f,%.5f,%.5f,%.5f,%.5f,%u,%.3f,%.5f,%.5f,%.5f,%.5f,%.4f,%.4f,%.3f,%u",
		          st.raw, st.speed, st.display, st.mechanical, st.envelope, st.requested, st.achieved, st.error, st.limiter,
		          st.ratio, st.rimTarget, st.rim, st.grip[0], st.grip[1], st.lift[0], st.lift[1], st.shift, st.release);
		for (u32 i = 0; i < nw && i < r.wheels; ++i)
		{
			const SHandling::STraceWheel& w = r.wheel[i];
			trace_cat(l, ",%.3f,%.3f,%.4f,%.0f,%.3f,%.1f,%.3f,%.3f,%.3f,%.3g,%.3f,%.4f,%.4f,%d,%u,%u,%u", w.w, w.rim, w.comp,
			          w.load_est, w.mvel, w.mfmax, w.diff_k, w.mu, w.mu2, w.slip2, w.patch, w.steer_tgt, w.steer_act, w.mtl,
			          w.contact, w.contacts, w.neg);
			trace_cat(l, ",%.3g,%.3f,%.3f,%.0f,%.0f,%.0f,%.3f,%.3f,%.4f,%u", w.slip1, w.pv_long, w.pv_lat, w.fx, w.fy, w.fn, w.comp_vel, w.ny, w.depth, w.climb);
			trace_cat(l, ",%.0f,%.0f,%.0f,%.0f,%.3f,%.4f,%.3f", w.preload, w.k, w.c, w.arb, w.vy, w.perp, w.gap);
		}
		line();
	}
	if (H.log_on && !H.log_notes.empty())
	{
		W->w(H.log_notes.c_str(), H.log_notes.size()); // "# anomaly ..." lines; the loaders skip short rows
		H.log_notes.clear();
	}
	if (H.log_on)
	{
		H.log_w = W;
		H.log_rows += H.dump_count;
		H.dump_count = 0;
		if (++H.log_flush >= 60)
		{
			H.log_flush = 0;
			W->flush();
		}
		return;
	}
	FS.w_close(W);
	Msg("[VHO] handling trace written: logs\\%s (%u steps; %s)", fname, H.dump_count, H.latched_events.c_str());
	H.dump_count = 0; // the buffer stays sized for the next swap
	if (P.debug_trace <= 0.f) HandlingTraceFree();
}
