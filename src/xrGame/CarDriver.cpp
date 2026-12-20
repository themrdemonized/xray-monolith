#include "stdafx.h"
#include "Car.h"
#include "Actor.h"
#include "CarWeapon.h"
#include "../xrEngine/CameraBase.h"
#include "../Include/xrRender/Kinematics.h"
#include "../xrEngine/bone.h"
#include "../xrEngine/FDemoRecord.h"

extern xr_unordered_set<CDemoRecord*> pDemoRecords;

namespace
{
// ZoneCars installs one local driver's hands. Cache its car-space wrist contacts for the full-body rig.
struct ZoneCarsDriverPose
{
	CCar* car = nullptr;
	Fvector wrists[2]{};
	Fmatrix palms[2];
	bool oriented = false;
	u32 wristFrame = 0, handsFrame = 0, gestureFrame = 0;
	bool gesture = false;
	bool hasWrists = false, drawHands = false;
};

ZoneCarsDriverPose zoneCarsPose;

struct Limb
{
	u16 upper = BI_NONE, lower = BI_NONE, tip = BI_NONE;
	u16 index = BI_NONE, little = BI_NONE, toe = BI_NONE;
	u16 fingers[5][3]{};

	void ResolveHand(IKinematics& k, LPCSTR prefix)
	{
		// Stock actors combine the last three fingers in one chain. Some outfits have five.
		for (int digit = 0; digit < 5; ++digit)
		{
			u16 parent = tip;
			for (int joint = 0; joint < 3; ++joint)
			{
				string64 name;
				xr_sprintf(name, "%s%d%s", prefix, digit, joint == 0 ? "" : joint == 1 ? "1" : "2");
				const u16 id = parent == BI_NONE ? BI_NONE : k.LL_BoneID(name);
				parent = id != BI_NONE && k.LL_GetData(id).GetParentID() == parent ? id : BI_NONE;
				fingers[digit][joint] = parent;
			}
		}
		index = fingers[1][0];
		little = fingers[4][0] != BI_NONE ? fingers[4][0] : fingers[3][0] != BI_NONE ? fingers[3][0] : fingers[2][0];
	}

	void Resolve(IKinematics& k, LPCSTR a, LPCSTR b, LPCSTR c)
	{
		upper = k.LL_BoneID(a);
		lower = k.LL_BoneID(b);
		tip = k.LL_BoneID(c);
	}

	bool Valid() const { return upper != BI_NONE && lower != BI_NONE && tip != BI_NONE; }
};

template <class Callback, int Count>
bool HasCallbackRoom(const svector<Callback, Count>& list)
{
	return list.size() < Count;
}

struct Grip
{
	float angle = 0.f; // where the hand holds the rim, turned from its authored hold (0 = the ZoneCars grip)
	float phase = 0.f; // 0..1 through a re-grip in flight
	float lift = 0.f;  // clearance off the rim while in flight
	float from = 0.f, to = 0.f, time = 0.f; // a flight's start and landing angles, and its duration
	bool flying = false, home = false; // home: the flight lands on the authored hold, which turns with the rim
};

float Smooth(float x)
{
	x = clampr(x, 0.f, 1.f);
	return x * x * (3.f - 2.f * x);
}

void ApplyLimbDelta(IKinematics& k, CBoneData& data, const Limb& limb,
                    const Fmatrix& upper, const Fmatrix& lower, const Fmatrix& tip)
{
	const Fmatrix& delta = data.GetSelfID() == limb.lower ? lower : data.GetSelfID() == limb.tip ? tip : upper;
	CBoneInstance& bone = k.LL_GetBoneInstance(data.GetSelfID());
	bone.mTransform.mulA_43(delta);
	bone.mTransformHidden.mulA_43(delta);
	bone.mRenderTransform.mul_43(bone.mTransform, data.m2b_transform);
	for (CBoneData* child : data.children)
		ApplyLimbDelta(k, *child, limb, delta, lower, tip);
}

Fmatrix Aim(const Fvector& oldDirection, const Fvector& newDirection, const Fvector& oldPoint, const Fvector& newPoint)
{
	Fvector from = Fvector().set(oldDirection).normalize_safe();
	Fvector to = Fvector().set(newDirection).normalize_safe();
	Fvector axis = Fvector().crossproduct(from, to);
	const float dot = clampr(from.dotproduct(to), -1.f, 1.f);
	if (axis.square_magnitude() < EPS_S && dot < 0.f)
		axis.crossproduct(from, _abs(from.y) < .9f ? Fvector().set(0, 1, 0) : Fvector().set(1, 0, 0));
	Fmatrix delta = Fidentity;
	if (axis.square_magnitude() > EPS_S)
		delta.rotation(axis.normalize_safe(), acosf(dot));
	Fvector shifted;
	delta.transform_dir(shifted, oldPoint);
	delta.c.sub(newPoint, shifted);
	return delta;
}

// Use the index and little knuckles as landmarks, independent of the outfit's bone roll.
bool PalmFrame(Fmatrix& frame, const Fvector& forward, const Fvector& across, const Fvector& wrist)
{
	if (forward.square_magnitude() < EPS_S) return false;
	Fvector x = forward;
	x.normalize();
	Fvector z = Fvector().crossproduct(x, across);
	if (z.square_magnitude() < EPS_S) return false;
	z.normalize();
	frame.set(x, Fvector().crossproduct(z, x), z, wrist);
	return true;
}

// Retarget closed grip directions in palm space. Keep the actor's actual joint lengths.
void CloseGrip(IKinematics& k, const Limb& limb, const Fmatrix& palm, float side, float weight)
{
	static constexpr float direction[5][2][3] = {
		{{.83f, .29f, .47f}, {.99f, .11f, .11f}}, // thumb
		{{.63f, -.01f, .78f}, {-.64f, -.28f, .71f}},
		{{.70f, -.09f, .71f}, {-.64f, -.26f, .72f}},
		{{.60f, -.19f, .78f}, {-.72f, -.30f, .62f}},
		{{.57f, -.22f, .79f}, {-.71f, -.29f, .64f}}
	};
	for (int digit = 0; digit < 5; ++digit)
	{
		for (int joint = 0; joint < 2; ++joint)
		{
			const u16 id = limb.fingers[digit][joint], child = limb.fingers[digit][joint + 1];
			if (id == BI_NONE || child == BI_NONE) break;
			const Fvector at = k.LL_GetTransform(id).c;
			Fvector before = Fvector().sub(k.LL_GetTransform(child).c, at);
			if (before.square_magnitude() < EPS_S) break;
			const float* dir = direction[digit][joint];
			Fvector after = Fvector().set(dir[0], dir[1], side * dir[2]);
			palm.transform_dir(after);
			if (weight < 1.f)
				after.lerp(before.normalize(), after, weight);
			const Fmatrix delta = Aim(before, after, at, at);
			ApplyLimbDelta(k, k.LL_GetData(id), limb, delta, delta, delta);
		}
	}
}

void SolveLimb(IKinematics& k, const Limb& limb, const Fvector& target, bool arm, float side,
               const Fmatrix* palm = nullptr, float gripWeight = 1.f, const Fvector* footDirection = nullptr,
               float elbowOut = .32f)
{
	if (!limb.Valid()) return;
	const Fvector a = k.LL_GetTransform(limb.upper).c;
	const Fvector b = k.LL_GetTransform(limb.lower).c;
	const Fvector c = k.LL_GetTransform(limb.tip).c;
	const Fvector first = Fvector().sub(b, a);
	const Fvector second = Fvector().sub(c, b);
	const float l1 = first.magnitude(), l2 = second.magnitude();
	Fvector axis = Fvector().sub(target, a);
	// Match the knuckle contact, since stock actor palms are longer than the cockpit rig's.
	Fmatrix source, desired;
	bool hasPalm = false;
	if (arm && palm && limb.index != BI_NONE && limb.little != BI_NONE && gripWeight > EPS_L)
	{
		const Fvector index = k.LL_GetTransform(limb.index).c;
		const Fvector little = k.LL_GetTransform(limb.little).c;
		const Fvector knuckles = Fvector().lerp(index, little, .5f).sub(c);
		hasPalm = PalmFrame(source, knuckles, Fvector().sub(index, little), c) &&
			PalmFrame(desired, palm->i, palm->j, target);
		if (hasPalm)
			axis.mad(desired.i, gripWeight * (palm->i.magnitude() - knuckles.magnitude()));
	}
	const float distance = axis.magnitude();
	if (distance < EPS_L || _min(l1, l2) < EPS_L) return;
	axis.div(distance);

	Fvector pole = arm ? Fvector().set(elbowOut * side, -1.f, -.15f) : Fvector().set(.22f * side, 1.f, .2f);
	pole.mad(axis, -pole.dotproduct(axis));
	if (pole.square_magnitude() < EPS_L)
		pole.crossproduct(axis, _abs(axis.x) < .9f ? Fvector().set(1, 0, 0) : Fvector().set(0, 0, 1));
	pole.normalize_safe();

	const float reach = clampr(distance, _abs(l1 - l2) + .001f, (l1 + l2) * .999f);
	const float along = (l1 * l1 - l2 * l2 + reach * reach) / (2.f * reach);
	const float bend = sqrtf(_max(0.f, l1 * l1 - along * along));
	Fvector elbow = Fvector().mad(a, axis, along).mad(pole, bend);
	Fvector end = Fvector().mad(a, axis, reach);
	const Fvector newFirst = Fvector().sub(elbow, a);
	const Fvector newSecond = Fvector().sub(end, elbow);
	const Fmatrix upper = Aim(first, newFirst, a, a);
	const Fmatrix lower = Aim(second, newSecond, b, elbow);
	Fmatrix tip = lower;
	if (hasPalm)
	{
		desired.c = end;
		Fmatrix delta;
		delta.mul_43(desired, Fmatrix().invert(source));
		if (gripWeight < 1.f)
		{
			Fquaternion q, from, to;
			from.set(lower);
			to.set(delta);
			q.slerp(from, to, gripWeight);
			delta.rotation(q);
		}
		Fvector moved;
		delta.transform_dir(moved, c);
		delta.c.sub(end, moved);
		tip = delta;
	}
	if (footDirection && limb.toe != BI_NONE)
	{
		const Fvector toes = Fvector().sub(k.LL_GetTransform(limb.toe).c, c);
		if (toes.square_magnitude() > EPS_S) tip = Aim(toes, *footDirection, c, end);
	}
	ApplyLimbDelta(k, k.LL_GetData(limb.upper), limb, upper, lower, tip);
	if (hasPalm) CloseGrip(k, limb, desired, side, gripWeight);
}
}

void SetDriverZoneCarsHands(CCar* car, bool visible)
{
	if (zoneCarsPose.car != car)
		zoneCarsPose = {};
	zoneCarsPose.car = car;
	zoneCarsPose.drawHands = visible;
	zoneCarsPose.handsFrame = Device.dwFrame;
}

void SetDriverZoneCarsGesture(CCar* car, bool busy)
{
	if (zoneCarsPose.car != car) zoneCarsPose = {};
	zoneCarsPose.car = car;
	zoneCarsPose.gestureFrame = Device.dwFrame;
	zoneCarsPose.gesture = busy;
}

void SetDriverZoneCarsWrists(CCar* car, const Fvector& left, const Fvector& right)
{
	if (!car || !_valid(left) || !_valid(right) || !car->DriverPoseActive()) return;
	if (zoneCarsPose.car != car)
		zoneCarsPose = {};
	zoneCarsPose.car = car;
	zoneCarsPose.oriented = false;
	zoneCarsPose.wrists[0] = left;
	zoneCarsPose.wrists[1] = right;
	zoneCarsPose.hasWrists = true;
	zoneCarsPose.wristFrame = Device.dwFrame;
}

void SetDriverZoneCarsPalms(CCar* car, const Fmatrix& left, const Fmatrix& right)
{
	if (!car || !car->DriverPoseActive() || !_valid(left) || !_valid(right)) return;
	SetDriverZoneCarsWrists(car, left.c, right.c);
	zoneCarsPose.palms[0] = left;
	zoneCarsPose.palms[1] = right;
	zoneCarsPose.oriented = true;
}

bool DriverUsesZoneCarsHands(const CCar* car)
{
	return zoneCarsPose.car == car && zoneCarsPose.drawHands && Device.dwFrame - zoneCarsPose.handsFrame <= 2;
}

struct CCar::SDriverPresentation
{
	shared_str section;
	IKinematics* skeleton = nullptr;
	Limb arms[2], legs[2];
	u16 seat = BI_NONE;
	u16 pelvis = BI_NONE, head = BI_NONE, chest = BI_NONE;
	float elbowOut = .32f, gripRaise = 0.f, steeringTwist = 0.f;
	u16 shiftBone = BI_NONE;
	float radius = 0.f;
	float plane = 0.f;
	float ratio = 0.f;
	float pitch = 0.f;
	float roof = 0.f, minimumScale = .82f;
	float wheelLock = 0.f, rimSpeed = 0.f;
	float scale = 1.f;
	float reach = 0.f;
	float releaseTime = 0.f;
	float pedalTravel = 0.f, pedalPitch = 0.f, pedalTransfer = 0.f;
	Fvector offset{}, gear{}, clutch{}, brake{}, accelerator{};
	bool hasGear = false, hasClutch = false, hasPedals = false;
	float angle = 0.f;
	float shift = 1.f;
	float leftPedal = 0.f, rightPedal = 0.f, brakeBlend = 0.f;
	int lastGear = -2;
	bool ready = false, callbackAdded = false, correctedWheel = false;
	float cockpitNear = .035f, originalNear = -1.f, wheelRoll = 0.f;
	Fvector originalEye{}, drivingEye{};
	Fvector2 originalYaw{}, originalPitch{}, driverLook{};
	BOOL clampYaw = FALSE, clampPitch = FALSE;
	bool fullTraverse = false, turretView = false, coverHidden = false;
	float chaseMinPitch = 0.f;
	u16 cover = BI_NONE;

	void ViewCover(IKinematics* model, bool hide)
	{
		if (!model || cover == BI_NONE || cover >= model->LL_BoneCount() || hide == coverHidden) return;
		if (hide && !model->LL_GetBoneVisible(cover)) return;
		model->LL_SetBoneVisible(cover, !hide, FALSE);
		coverHidden = hide;
	}

	void ToggleTurret(CCameraBase& cam, CCameraBase& chase, bool active)
	{
		if (active == turretView) return;
		if (active)
		{
			driverLook.set(cam.yaw, cam.pitch);
			cam.bClampYaw = FALSE;
			chaseMinPitch = chase.lim_pitch.x;
			chase.lim_pitch.x = _min(chaseMinPitch, cam.lim_pitch.x);
		}
		else
		{
			cam.yaw = driverLook.x;
			cam.pitch = driverLook.y;
			cam.bClampYaw = clampYaw;
			chase.lim_pitch.x = chaseMinPitch;
			if (chase.bClampPitch) clamp(chase.pitch, chase.lim_pitch.x, chase.lim_pitch.y);
		}
		turretView = active;
	}

	Fmatrix wheelBase = Fidentity;
	int releasing = -1;
	Grip grips[2];
	Fmatrix wheel = Fidentity, body = Fidentity, fit = Fidentity;

	void UpdatePedals(float dt, float clutch, float brake, float throttle)
	{
		// Unload the old pedal, move the foot across, then depress the new pedal.
		const float blend = 1.f - expf(-18.f * dt);
		leftPedal += (clutch - leftPedal) * blend;
		const bool braking = brake > .01f;
		const float target = braking ? 1.f : 0.f;
		const float step = dt / pedalTransfer;
		brakeBlend += clampr(target - brakeBlend, -step, step);
		const float demand = braking ? brake : throttle;
		rightPedal += (demand - rightPedal) * blend;
	}

	// Hand over hand. A holding hand turns with the rim. Carried past its reach (grip_travel from the authored hold) the
	// way the rim turns, it lets go and takes a new hold back across while the other hand keeps turning: one hand at a
	// time, as often as the turn needs, either way. From a two-handed hold the leading hand goes at half its reach, so
	// the two work out of step. Once the rim is back within reach of the authored hold and not turning away from it,
	// each hand in turn takes that hold again (the ZoneCars grip) until the next turn needs re-grips. A hand at its
	// arm's limit lets the rim slide through it, as loose hands do when the wheel spins faster than they can follow.
	void UpdateGrips(float next, float dt, bool gesture = false)
	{
		const float turn = next - angle;
		angle = next;
		releasing = -1;
		if (dt <= 0.f) return;
		rimSpeed += (turn / dt - rimSpeed) * _min(1.f, 12.f * dt);
		const float limit = 1.1f * reach;
		int flying = -1;
		for (int i = 0; i != 2; ++i)
		{
			Grip& g = grips[i];
			if (!g.flying)
			{
				g.angle = clampr(g.angle + turn, -limit, limit);
				g.lift = 0.f;
				continue;
			}
			g.phase = _min(1.f, g.phase + dt / g.time);
			const float to = clampr(g.home ? angle : g.to, -limit, limit);
			g.angle = g.from + (to - g.from) * Smooth(g.phase);
			g.lift = .032f * sinf(PI * g.phase);
			if (g.phase >= 1.f)
			{
				g.angle = to;
				g.phase = g.lift = 0.f;
				g.flying = false;
			}
			else
				flying = i;
		}
		releasing = flying;
		const bool busy = gesture || (shift < 1.f && (hasGear || ratio > 0.f));
		if (busy || flying >= 0) return;

		const float way = rimSpeed >= 0.f ? 1.f : -1.f;
		const bool turning = _abs(rimSpeed) > deg2rad(8.f);
		const bool together = _abs(grips[0].angle - grips[1].angle) < .2f * reach;
		int pick = -1;
		float target = 0.f;
		bool home = false;
		if (turning)
			for (int i = 0; i != 2; ++i)
			{
				const float carried = grips[i].angle * way;
				const bool leads = (way > 0.f) == (i == 0);
				const float start = (together && leads ? .5f : .85f) * reach;
				if (carried >= start && (pick < 0 || carried > grips[pick].angle * way))
				{
					pick = i;
					target = -way * .35f * reach;
				}
			}
		if (pick < 0 && _abs(angle) <= .8f * reach && !(turning && angle * way > 0.f))
		{
			float worst = deg2rad(3.f);
			for (int i = 0; i != 2; ++i)
				if (_abs(grips[i].angle - angle) > worst)
				{
					worst = _abs(grips[i].angle - angle);
					pick = i;
					home = true;
				}
		}
		if (pick < 0 && !turning)
			// Holding a lock with an arm stretched past its reach: that hand takes an easier hold on the same side.
			for (int i = 0; i != 2; ++i)
				if (_abs(grips[i].angle) > reach && (pick < 0 || _abs(grips[i].angle) > _abs(grips[pick].angle)))
				{
					pick = i;
					target = (grips[i].angle > 0.f ? .6f : -.6f) * reach;
				}
		if (pick < 0) return;
		Grip& g = grips[pick];
		g.flying = true;
		g.home = home;
		g.from = g.angle;
		g.to = target;
		g.phase = 0.f;
		// quicker hands for a quickly spinning rim, down to 0.57 of regrip_time
		g.time = releaseTime / clampr(_abs(rimSpeed) * releaseTime / (1.2f * reach), 1.f, 1.75f);
		releasing = pick;
	}
};

void CCar::ClearDriverPose()
{
	if (zoneCarsPose.car == this) zoneCarsPose = {};
	if (!m_driver_presentation) return;
	if (CActor* actor = OwnerActor(); actor && m_driver_presentation->callbackAdded)
	{
		actor->remove_visual_callback(DriverBonePose);
		if (IKinematics* k = PKinematics(actor->Visual())) k->CalculateBones_Invalidate();
		actor->setVisible(!HUDView());
	}
	SDriverPresentation& p = *m_driver_presentation;
	p.ViewCover(Visual() ? PKinematics(Visual()) : nullptr, false);
	if (m_car_weapon && p.fullTraverse) m_car_weapon->SetFullTraverse(false);
	CCameraBase& cam = *camera[ectFirst];
	p.ToggleTurret(cam, *camera[ectChase], false);
	cam.lim_yaw = p.originalYaw;
	cam.lim_pitch = p.originalPitch;
	cam.bClampYaw = p.clampYaw;
	cam.bClampPitch = p.clampPitch;
	if (cam.bClampYaw) clamp(cam.yaw, cam.lim_yaw.x, cam.lim_yaw.y);
	if (cam.bClampPitch) clamp(cam.pitch, cam.lim_pitch.x, cam.lim_pitch.y);
	m_camera_position = p.originalEye;
#ifdef CAR_NEW
	m_viewport_near = m_driver_presentation->originalNear;
#endif
	xr_delete(m_driver_presentation);
}

bool CCar::SetDriverPose(LPCSTR section, float attachmentRatio)
{
	if (!section || !*section)
	{
		ClearDriverPose();
		return false;
	}
	if (m_driver_presentation && m_driver_presentation->section == section &&
		fsimilar(m_driver_presentation->ratio, attachmentRatio))
		return true;
	ClearDriverPose();
	IKinematics* k = PKinematics(Visual());
	if (!HandlingActive() || !OwnerActor() || !k ||
		!FS.exist("$game_config$", "vho_driver_poses.ltx"))
		return false;
#ifdef CAR_NEW
	if (IsRemoteControl()) return false;
#endif

	string_path path;
	FS.update_path(path, "$game_config$", "vho_driver_poses.ltx");
	CInifile data(path);
	if (!data.section_exist(section)) return false;
	u16 seat = data.line_exist(section, "seat") ? k->LL_BoneID(data.r_string(section, "seat")) : BI_NONE;
	if (seat == BI_NONE)
	{
		const CInifile* carData = k->LL_UserData();
		if (carData && carData->line_exist("car_definition", "driver_place"))
			seat = k->LL_BoneID(carData->r_string("car_definition", "driver_place"));
	}
	if (seat == BI_NONE && m_bone_steer == BI_NONE) return false;

	SDriverPresentation& p = *(m_driver_presentation = xr_new<SDriverPresentation>());
	p.section = section;
	p.seat = seat;
	p.ratio = attachmentRatio;
	p.originalEye = m_camera_position;
	CCameraBase& cam = *camera[ectFirst];
	p.originalYaw = cam.lim_yaw;
	p.originalPitch = cam.lim_pitch;
	p.clampYaw = cam.bClampYaw;
	p.clampPitch = cam.bClampPitch;
	const float lookYaw = deg2rad(READ_IF_EXISTS(&data, r_float, section, "cockpit_yaw", 0.f));
	const float lookPitch = deg2rad(READ_IF_EXISTS(&data, r_float, section, "cockpit_pitch", 0.f));
	if (cam.bClampYaw && lookYaw > 0.f)
		cam.lim_yaw.set(_min(cam.lim_yaw.x, -lookYaw), _max(cam.lim_yaw.y, lookYaw));
	if (cam.bClampPitch && lookPitch > 0.f)
		cam.lim_pitch.set(_min(cam.lim_pitch.x, -lookPitch), _max(cam.lim_pitch.y, lookPitch));
	p.fullTraverse = m_car_weapon && READ_IF_EXISTS(&data, r_bool, section, "turret_full_traverse", false);
	if (data.line_exist(section, "cockpit_view_cover"))
		p.cover = k->LL_BoneID(data.r_string(section, "cockpit_view_cover"));
#ifdef CAR_NEW
	p.originalNear = m_viewport_near;
#endif
	p.cockpitNear = clampr(READ_IF_EXISTS(&data, r_float, section, "cockpit_near", .035f), .02f, .08f);
	m_camera_position.add(READ_IF_EXISTS(&data, r_fvector3, section, "cockpit_eye_offset", Fvector().set(0, 0, 0)));
	p.drivingEye = m_camera_position;
	if (data.line_exist(section, "cockpit_position") &&
		(p.cover != BI_NONE || !data.line_exist(section, "cockpit_view_cover")))
		p.drivingEye = data.r_fvector3(section, "cockpit_position");
	m_camera_position = p.drivingEye;
	p.wheelRoll = deg2rad(READ_IF_EXISTS(&data, r_float, section, "wheel_neutral_roll", 0.f));
	if (data.line_exist(section, "wheel_pivot") && data.line_exist(section, "wheel_axis"))
	{
		Fvector axis = data.r_fvector3(section, "wheel_axis");
		axis.normalize_safe();
		Fvector right = Fvector().set(1, 0, 0).mad(axis, -axis.x);
		if (axis.square_magnitude() > .5f && right.square_magnitude() > .01f)
		{
			right.normalize();
			p.wheelBase.set(right, Fvector().crossproduct(axis, right), axis, data.r_fvector3(section, "wheel_pivot"));
			p.correctedWheel = true;
		}
	}
	p.radius = READ_IF_EXISTS(&data, r_float, section, "wheel_radius", 0.f);
	p.plane = READ_IF_EXISTS(&data, r_float, section, "wheel_plane", 0.f);
	p.pitch = deg2rad(READ_IF_EXISTS(&data, r_float, section, "pitch", 0.f));
	p.elbowOut = READ_IF_EXISTS(&data, r_float, section, "elbow_out", .32f);
	p.gripRaise = deg2rad(READ_IF_EXISTS(&data, r_float, section, "grip_raise", 0.f));
	p.steeringTwist = deg2rad(READ_IF_EXISTS(&data, r_float, section, "steering_twist", 0.f));
	p.roof = READ_IF_EXISTS(&data, r_float, section, "cabin_roof", 0.f);
	p.minimumScale = clampr(READ_IF_EXISTS(&data, r_float, section, "driver_min_scale", .82f), .7f, 1.f);
	// wheel_turns: the rim's real lock-to-lock in turns, for the hand-over-hand grips. wheel_lock_to_lock (degrees) is
	// what builds before them read, kept in the data for those.
	const float lockToLock = data.line_exist(section, "wheel_turns") ?
		360.f * data.r_float(section, "wheel_turns") : READ_IF_EXISTS(&data, r_float, section, "wheel_lock_to_lock", 540.f);
	p.wheelLock = deg2rad(.5f * clampr(lockToLock, 30.f, 2880.f));
	p.reach = deg2rad(_max(READ_IF_EXISTS(&data, r_float, section, "grip_travel", 55.f), 10.f));
	p.releaseTime = _max(READ_IF_EXISTS(&data, r_float, section, "regrip_time", .18f), .05f);
	p.pedalTravel = READ_IF_EXISTS(&data, r_float, section, "pedal_travel", .045f);
	p.pedalPitch = deg2rad(READ_IF_EXISTS(&data, r_float, section, "pedal_pitch", 14.f));
	p.pedalTransfer = _max(.025f, READ_IF_EXISTS(&data, r_float, section, "pedal_transfer", .13f));
	p.offset = READ_IF_EXISTS(&data, r_fvector3, section, "pelvis_offset", Fvector().set(0, 0, 0));
	if (data.line_exist(section, "gear_bone"))
		p.shiftBone = k->LL_BoneID(data.r_string(section, "gear_bone"));
	p.hasGear = p.shiftBone != BI_NONE || data.line_exist(section, "gear_target");
	if (data.line_exist(section, "gear_target")) p.gear = data.r_fvector3(section, "gear_target");
	p.hasClutch = data.line_exist(section, "clutch_target");
	if (p.hasClutch) p.clutch = data.r_fvector3(section, "clutch_target");
	p.hasPedals = data.line_exist(section, "brake_target") && data.line_exist(section, "accelerator_target");
	if (p.hasPedals)
	{
		p.brake = data.r_fvector3(section, "brake_target");
		p.accelerator = data.r_fvector3(section, "accelerator_target");
	}
	if (seat != BI_NONE && (!p.hasClutch || !p.hasPedals) && data.line_exist(section, "pedal_offset"))
	{
		k->CalculateBones();
		const Fvector hip = Fvector().add(k->LL_GetTransform(seat).c, p.offset);
		const Fvector center = Fvector().add(hip, data.r_fvector3(section, "pedal_offset"));
		if (!p.hasClutch) p.clutch.set(center).add(Fvector().set(-.17f, .01f, .03f));
		if (!p.hasPedals)
		{
			p.brake = center;
			p.accelerator.set(center).add(Fvector().set(.105f, -.005f, .04f));
		}
		p.hasClutch = p.hasPedals = true;
	}
	p.lastGear = m_vho.s.neutral ? -1 : m_vho.p.automatic <= 0.f ? GetGear() : (GetGear() == 0 ? 0 : 1);
	return true;
}

bool CCar::DriverPoseActive() const
{
	return m_driver_presentation && m_driver_presentation->ready && HandlingActive();
}

float CCar::DriverWheelAngle() const
{
	return m_driver_presentation && HandlingActive() ? m_driver_presentation->angle : m_steer_angle;
}

Fvector CCar::DriverGrip(bool right) const
{
	Fvector result = Fvector().set(0, 0, 0);
	if (DriverPoseActive())
	{
		const Grip& g = m_driver_presentation->grips[right ? 1 : 0];
		result.set(g.angle, g.lift, m_driver_presentation->shift);
	}
	return result;
}

void CCar::UpdateDriverPose()
{
	if (!m_driver_presentation) return;
	CActor* actor = OwnerActor();
	IKinematics* k = actor && actor->g_Alive() ? PKinematics(actor->Visual()) : nullptr;
	if (!k || !HandlingActive())
	{
		ClearDriverPose();
		return;
	}
	SDriverPresentation& p = *m_driver_presentation;
	if (p.skeleton != k)
	{
		p.skeleton = k;
		p.ready = false;
		p.pelvis = k->LL_BoneID("bip01_pelvis");
		p.head = k->LL_BoneID("bip01_head");
		p.chest = k->LL_BoneID("bip01_spine2");
		p.arms[0].Resolve(*k, "bip01_l_upperarm", "bip01_l_forearm", "bip01_l_hand");
		p.arms[1].Resolve(*k, "bip01_r_upperarm", "bip01_r_forearm", "bip01_r_hand");
		p.arms[0].ResolveHand(*k, "bip01_l_finger");
		p.arms[1].ResolveHand(*k, "bip01_r_finger");
		p.legs[0].Resolve(*k, "bip01_l_thigh", "bip01_l_calf", "bip01_l_foot");
		p.legs[1].Resolve(*k, "bip01_r_thigh", "bip01_r_calf", "bip01_r_foot");
		p.legs[0].toe = k->LL_BoneID("bip01_l_toe0");
		p.legs[1].toe = k->LL_BoneID("bip01_r_toe0");
		auto& callbacks = actor->visual_callbacks();
		if (p.seat != BI_NONE && p.pelvis != BI_NONE && (p.callbackAdded || HasCallbackRoom(callbacks)))
		{
			if (!p.callbackAdded)
			{
				actor->add_visual_callback(DriverBonePose);
				std::rotate(callbacks.begin(), callbacks.end() - 1, callbacks.end());
				p.callbackAdded = true;
			}
			if (!k->GetUpdateCallback()) actor->SetKinematicsCallback(true);
			p.ready = true;
		}
		Msg("[VHO driver] presentation_stage=driver-v8 profile=%s full_body=%s steering=%s shift=%s pedals=%s clutch=%s wheel_axis=%s transmission=%s",
			p.section.c_str(), p.ready ? "yes" : "no",
			m_bone_steer != BI_NONE && p.radius > 0.f && p.arms[0].Valid() && p.arms[1].Valid() ? "yes" : "no",
			p.hasGear ? "yes" : "no", p.hasPedals && p.legs[1].Valid() ? "yes" : "no",
			p.hasClutch && p.legs[0].Valid() && m_vho.p.automatic <= 0.f ? "yes" : "no",
			p.correctedWheel ? "calibrated" : "model", m_vho.p.automatic > 0.f ? "automatic" : "manual");
	}
#ifdef CAR_NEW
	m_viewport_near = HUDView() && pDemoRecords.empty() ? p.cockpitNear : p.originalNear;
#endif
	IKinematics& car = *PKinematics(Visual());
	if (p.fullTraverse && m_car_weapon)
	{
		const bool active = m_car_weapon->IsActive();
		m_car_weapon->SetFullTraverse(active);
		CCameraBase& cam = *camera[ectFirst];
		p.ToggleTurret(cam, *camera[ectChase], active);
		if (active) cam.yaw = angle_normalize_signed(cam.yaw);
		m_camera_position = active ? p.originalEye : p.drivingEye;
	}
	p.ViewCover(&car, !p.turretView && HUDView() && actor->IsMyCamera() && pDemoRecords.empty());
	const SHandlingState& s = m_vho.s;
	const float dt = clampr(Device.fTimeDelta, 0.f, .05f);
	const bool manual = m_vho.p.automatic <= 0.f;
	const int gear = s.neutral ? -1 : manual ? GetGear() : (GetGear() == 0 ? 0 : 1);
	if (gear != p.lastGear)
	{
		const float duration = m_vho.p.shift_time;
		p.shift = duration > EPS_L && s.shift_timer > EPS_L ? clampr(1.f - s.shift_timer / duration, 0.f, 1.f) : 0.f;
		p.lastGear = gear;
	}
	else if (p.shift < 1.f)
	{
		const float duration = _max(m_vho.p.shift_time, .18f);
		p.shift = _min(1.f, p.shift + dt / duration);
	}

	// The rim follows the rack the road wheels have reached at one constant ratio, as a steering box does: half the
	// rim's lock-to-lock over the road wheels' lock, so a small correction is a small turn of the rim and full lock is
	// the rim's full turns. (The earlier mapping held the rim within the authored ZoneCars range near centre and wound
	// the rest on quadratically near lock, so the rim barely moved and the grips hardly ever changed.)
	const float ratio = s.steer_lock > EPS_L ? p.wheelLock / s.steer_lock : 0.f;
	const float targetAngle = -s.steer_vis_rad * ratio;
	p.UpdateGrips(targetAngle, dt, zoneCarsPose.car == this && zoneCarsPose.gesture &&
		Device.dwFrame - zoneCarsPose.gestureFrame <= 2);
	if (m_vho.log_on && m_vho.p.debug_trace > 0.f)
	{
		SSteeringTrace& trace = m_vho.s.steering;
		trace.ratio = ratio;
		trace.rimTarget = targetAngle;
		trace.rim = p.angle;
		trace.shift = p.shift;
		trace.release = u32(p.releasing + 1);
		for (int i = 0; i != 2; ++i)
		{
			trace.grip[i] = p.grips[i].angle;
			trace.lift[i] = p.grips[i].lift;
		}
	}
	car.CalculateBones_Invalidate();
	car.CalculateBones();
	if (!p.ready) return;
	if (!actor->getVisible()) actor->setVisible(TRUE);

	if (p.correctedWheel)
		p.wheel = p.wheelBase;
	else if (m_bone_steer != BI_NONE)
		p.wheel.mul_43(car.LL_GetTransform(m_bone_steer), Fmatrix().rotateZ(-p.angle + p.wheelRoll));
	if (p.shiftBone != BI_NONE) p.gear = car.LL_GetTransform(p.shiftBone).c;

	const float clutch = manual && (s.clutch_held || (!HandlingClutchMode() && s.shift_timer > 0.f)) ? 1.f : 0.f;
	p.UpdatePedals(dt, clutch, s.brake, s.throttle);

	Fmatrix pelvis;
	k->Bone_GetAnimPos(pelvis, p.pelvis, u8(-1), true);
	const Fvector hip = Fvector().add(car.LL_GetTransform(p.seat).c, p.offset);
	p.body.rotateX(p.pitch);
	Fvector animatedHip;
	p.body.transform_dir(animatedHip, pelvis.c);
	p.body.c.sub(hip, animatedHip);
	actor->XFORM().mul_43(XFORM(), p.body);

	p.scale = 1.f;
	if (p.roof > 0.f)
	{
		float crown = .885f;
		if (p.head != BI_NONE)
		{
			Fmatrix head;
			k->Bone_GetAnimPos(head, p.head, u8(-1), true);
			p.body.transform_dir(head.c.sub(pelvis.c));
			crown = _max(head.c.y + .26f, .65f);
		}
		p.scale = clampr((p.roof - hip.y - .02f) / crown, p.minimumScale, 1.f);
	}
	p.fit.scale(p.scale, p.scale, p.scale);
	p.fit.c.mul(pelvis.c, 1.f - p.scale);
	k->CalculateBones_Invalidate();
}

void CCar::cb_Steer(CBoneInstance* bone)
{
	CCar& car = *static_cast<CCar*>(bone->callback_param());
	const SDriverPresentation* p = car.m_driver_presentation;
	const float angle = car.DriverWheelAngle();
	Fmatrix turn;
	if (p && p->correctedWheel)
	{
		// The buggy rim is tilted relative to the original steering bone's Z axis.
		turn.rotation(p->wheelBase.k, angle);
		Fvector rotated;
		turn.transform_dir(rotated, p->wheelBase.c);
		turn.c.sub(p->wheelBase.c, rotated);
		bone->mTransform.mulA_43(turn);
	}
	else
		bone->mTransform.mulB_43(turn.rotateZ(angle));
	VERIFY(_valid(bone->mTransform));
}

void CCar::DriverBonePose(IKinematics* k)
{
	CActor* actor = smart_cast<CActor*>(static_cast<CObject*>(k->GetUpdateCallbackParam()));
	CCar* car = actor ? smart_cast<CCar*>(actor->Holder()) : nullptr;
	if (!car || !car->DriverPoseActive()) return;
	const SDriverPresentation& p = *car->m_driver_presentation;
	const Fmatrix inverse = Fmatrix().invert(Fmatrix().mul_43(p.body, p.fit));
	// Turn the shoulder girdle before arm IK. Hips, pedals and the camera stay fixed.
	if (p.chest != BI_NONE && p.steeringTwist != 0.f && !fis_zero(p.angle))
	{
		const Fvector center = k->LL_GetTransform(p.chest).c;
		Fmatrix turn;
		turn.rotateY(-p.steeringTwist * clampr(p.angle / p.wheelLock, -1.f, 1.f));
		Fvector rotated;
		turn.transform_dir(rotated, center);
		turn.c.sub(center, rotated);
		ApplyLimbDelta(*k, k->LL_GetData(p.chest), Limb{}, turn, turn, turn);
	}
	const float sideSign = p.wheel.i.x >= 0.f ? 1.f : -1.f;
	const bool sharedWrists = zoneCarsPose.car == car && zoneCarsPose.hasWrists &&
		Device.dwFrame - zoneCarsPose.wristFrame <= 2;

	for (int i = 0; i != 2; ++i)
	{
		const float side = i == 0 ? -1.f : 1.f;
		if (car->m_bone_steer != BI_NONE && p.radius > 0.f)
		{
			// The fallback uses the same wrist inset and knuckle axes as the neutral cockpit grip.
			const float hand = side * sideSign;
			const float forward = p.wheel.k.z > 0.f ? 1.f : -1.f;
			const float radius = _max(.05f, p.radius - .035f);
			Fmatrix turn;
			turn.rotateZ(p.grips[i].angle + hand * p.gripRaise);
			Fvector contact = Fvector().set(.984808f * hand * radius, .173648f * radius,
				p.plane - forward * (.06453f + p.grips[i].lift));
			turn.transform_dir(contact);
			Fmatrix palm = Fidentity;
			palm.i.set(.42955f * hand, -.06865f, .90043f * forward);
			palm.j.set(-.02971f * hand, .97005f, .24108f * forward);
			turn.transform_dir(palm.i);
			turn.transform_dir(palm.j);
			p.wheel.transform_dir(palm.i);
			p.wheel.transform_dir(palm.j);
			if (sharedWrists && zoneCarsPose.oriented) palm = zoneCarsPose.palms[i];
			else palm.i.mul(.06389f); // wrist to knuckle centre in the neutral authored grip
			float weightOnRim = 1.f - clampr(p.grips[i].lift / .032f, 0.f, 1.f) * .32f;
			Fvector target;
			if (sharedWrists)
				target = zoneCarsPose.wrists[i];
			else
				p.wheel.transform_tiny(target, contact);
			if (!sharedWrists && i == 1 && p.hasGear && p.shift < 1.f)
			{
				const float weight = Smooth(p.shift / .32f) * Smooth((1.f - p.shift) / .32f);
				weightOnRim *= 1.f - weight;
				target.lerp(target, p.gear, weight);
				target.y += .035f * sinf(PI * weight);
			}
			inverse.transform_tiny(target);
			inverse.transform_dir(palm.i);
			inverse.transform_dir(palm.j);
			SolveLimb(*k, p.arms[i], target, true, side, &palm, weightOnRim, nullptr, p.elbowOut);
		}

		const bool left = i == 0;
		if (left ? !p.hasClutch : !p.hasPedals) continue;
		const float mix = Smooth(p.brakeBlend);
		Fvector target = left ? p.clutch : Fvector().lerp(p.accelerator, p.brake, mix);
		const float lift = left ? 0.f : 4.f * mix * (1.f - mix);
		const float pedal = left ? p.leftPedal : p.rightPedal * (1.f - lift);
		if (left && car->m_vho.p.automatic > 0.f) target.add(Fvector().set(-.025f, -.025f, -.065f));
		target.y += .035f * lift - pedal * p.pedalTravel * .45f;
		target.z += pedal * p.pedalTravel - .035f * lift;
		const float pitch = p.pedalPitch * (.55f - pedal) + .1f * lift;
		Fvector toes = Fvector().set(.08f * side, sinf(pitch), cosf(pitch));
		inverse.transform_tiny(target);
		inverse.transform_dir(toes);
		SolveLimb(*k, p.legs[i], target, false, side, nullptr, 1.f, &toes);
	}
	// Keep the actor transform rigid and fit only the rendered skeleton around the seated pelvis.
	if (p.scale < 1.f)
		for (u16 id = 0; id < k->LL_BoneCount(); ++id)
		{
			CBoneInstance& bone = k->LL_GetBoneInstance(id);
			bone.mTransform.mulA_43(p.fit);
			bone.mTransformHidden.mulA_43(p.fit);
			bone.mRenderTransform.mul_43(bone.mTransform, k->LL_GetData(id).m2b_transform);
		}
}
