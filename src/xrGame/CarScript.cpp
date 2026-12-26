#include "pch_script.h"
#include "alife_space.h"
#include "Car.h"
#include "Actor.h"
#include "../xrEngine/FDemoRecord.h"

extern xr_unordered_set<CDemoRecord*> pDemoRecords;
void SetDriverZoneCarsHands(CCar* car, bool visible);
void SetDriverZoneCarsGesture(CCar* car, bool busy);
void SetDriverZoneCarsPalms(CCar* car, const Fmatrix& left, const Fmatrix& right);
void SetDriverZoneCarsWrists(CCar* car, const Fvector& left, const Fvector& right);

static bool DriverNeedsLegacyHands(CCar* car)
{
	if (!car || !car->DriverPoseActive()) return true;
	CActor* driver = Actor();
	return car->HUDView() && pDemoRecords.empty() && (!driver || driver->Holder() != car || !driver->m_legs_controller.is_active());
}
#include "CarWeapon.h"
#include "script_game_object.h"
#include "CustomZone.h"
#include "VehicleAnomaly.h"

using namespace luabind;

LPCSTR vho_engine_stage();

// vehicle_anomaly.fire(zone, car, kind, severity): a registered event of kind ("pull", "core", "push", "throw") for a car
// inside the zone, at severity 0..1 (below 0: from the car's distance); once per visit like the zone's own. True when
// it fired.
static bool vehicle_anomaly_fire(CScriptGameObject* zone, CScriptGameObject* car, LPCSTR kind, float severity)
{
	CCustomZone* z = zone ? smart_cast<CCustomZone*>(&zone->object()) : nullptr;
	const u8 bit = vehicle_anomaly::kind_bit(kind);
	return z && car && bit && z->VhoFire(&car->object(), bit, severity);
}

#pragma optimize("s",on)
void CCar::script_register(lua_State* L)
{
	module(L)[def("CCar__VHOEngineStage", &vho_engine_stage)];

	// Vehicle anomaly events (VehicleAnomaly.h), for scripts that register anomaly behaviour (Vehicle Handling
	// Overhaul's vho_anomalies.script). Emptied and inactive at every script engine start.
	vehicle_anomaly::reset();
	module(L, "vehicle_anomaly")
	[
		def("clear", &vehicle_anomaly::clear),
		def("add", &vehicle_anomaly::add),
		def("set", &vehicle_anomaly::set),
		def("remove", &vehicle_anomaly::remove),
		def("set_active", &vehicle_anomaly::set_active),
		def("is_active", &vehicle_anomaly::is_active),
		def("set_global", &vehicle_anomaly::set_global),
		def("count", &vehicle_anomaly::count),
		def("fire", &vehicle_anomaly_fire)
	];

	module(L)
	[
#ifdef CAR_NEW
		class_<CCar, bases<CGameObject, CHolderCustom, CExplosive>>("CCar")
#else
		class_<CCar, bases<CGameObject, CHolderCustom>>("CCar")
#endif
		.enum_("wpn_action")
		[
			value("eWpnDesiredDir", int(CCarWeapon::eWpnDesiredDir)),
			value("eWpnDesiredPos", int(CCarWeapon::eWpnDesiredPos)),
			value("eWpnActivate", int(CCarWeapon::eWpnActivate)),
			value("eWpnFire", int(CCarWeapon::eWpnFire)),
			value("eWpnAutoFire", int(CCarWeapon::eWpnAutoFire)),
			value("eWpnToDefaultDir", int(CCarWeapon::eWpnToDefaultDir))
		]
		.def("Action", &CCar::Action)
		//		.def("SetParam",		(void (CCar::*)(int,Fvector2)) &CCar::SetParam)
		.def("SetParam", (void (CCar::*)(int, Fvector))&CCar::SetParam)
		.def("CanHit", &CCar::WpnCanHit)
		.def("FireDirDiff", &CCar::FireDirDiff)
		.def("IsObjectVisible", &CCar::isObjectVisible)
		.def("HasWeapon", &CCar::HasWeapon)
		.def("CurrentVel", &CCar::CurrentVel)
		.def("GetSpeed", &CCar::GetSpeed)
		.def("SetTargetSpeed", &CCar::SetTargetSpeed)
		.def("ClearTargetSpeed", &CCar::ClearTargetSpeed)
		.def("SetThrottle", &CCar::SetThrottle)
		.def("SetSteer", &CCar::SetSteer)
		.def("GetWheelFriction", &CCar::GetWheelFriction)
		.def("SetWheelFriction", &CCar::SetWheelFriction)
		.def("TransmissionUp", &CCar::TransmissionUp)
		.def("TransmissionDown", &CCar::TransmissionDown)
		.def("CurrentTransmission", &CCar::CurrentTransmissionScript)
		.def("Transmission", &CCar::Transmission)
		.def("RefWheelMaxSpeed", &CCar::RefWheelMaxSpeed)
		.def("EnginePower", &CCar::EnginePower)
		.def("EngineCurTorque", &CCar::EngineCurTorque)
		.def("DoorOpen", &CCar::DoorOpen)
		.def("DoorClose", &CCar::DoorClose)
		.def("DoorUse", &CCar::DoorUse)
		.def("DoorSwitch", &CCar::DoorSwitch)
		.def("IsDoor", (bool (CCar::*)(u16))&CCar::is_Door)
		.def("GetfHealth", &CCar::GetfHealth)
		.def("SetfHealth", &CCar::SetfHealth)
		.def("SetExplodeTime", &CCar::SetExplodeTime)
		.def("ExplodeTime", &CCar::ExplodeTime)
		.def("CarExplode", &CCar::CarExplode)
		/************************************************** added by Ray Twitty (aka Shadows) START **************************************************/
		.def("GetfFuel", &CCar::GetfFuel)
		.def("SetfFuel", &CCar::SetfFuel)
		.def("GetfFuelTank", &CCar::GetfFuelTank)
		.def("SetfFuelTank", &CCar::SetfFuelTank)
		.def("GetfFuelConsumption", &CCar::GetfFuelConsumption)
		.def("SetfFuelConsumption", &CCar::SetfFuelConsumption)
		.def("ChangefFuel", &CCar::ChangefFuel)
		.def("ChangefHealth", &CCar::ChangefHealth)
		.def("PlayDamageParticles", &CCar::PlayDamageParticles)
		.def("StopDamageParticles", &CCar::StopDamageParticles)
		.def("StartEngine", &CCar::StartEngine)
		.def("StopEngine", &CCar::StopEngine)
		.def("IsActiveEngine", &CCar::isActiveEngine)
		.def("HandBreak", &CCar::HandBreak)
		.def("ReleaseHandBreak", &CCar::ReleaseHandBreak)
		.def("GetRPM", &CCar::GetRPM)
		.def("SetRPM", &CCar::SetRPM)

		// Vehicle Handling Overhaul
		.def("IsHandlingEnabled", &CCar::IsHandlingEnabled)
		.def("SetHandlingEnabled", &CCar::SetHandlingEnabled)
		.def("LoadHandling", &CCar::LoadHandling)
		.def("GetHandlingSection", &CCar::GetHandlingSection)
		.def("GetHandlingParam", &CCar::GetHandlingParam)
		.def("HasHandlingParam", &CCar::HasHandlingParam)
		.def("SetHandlingParam", &CCar::SetHandlingParam)
		.def("SetHandlingGears", &CCar::SetHandlingGears)
		.def("SetHandlingSurface", &CCar::SetHandlingSurface)
		.def("ClearHandlingSurfaces", &CCar::ClearHandlingSurfaces)
		.def("SetHandlingHeavyPushers", &CCar::SetHandlingHeavyPushers)
		.def("SetHandlingDriveThrough", &CCar::SetHandlingDriveThrough)
		.def("GetPhysicsMass", &CCar::GetPhysicsMass)
		.def("SetGear", &CCar::SetGear)
		.def("ShiftGear", &CCar::ShiftGear)
		.def("GetEngineRPM", &CCar::GetEngineRPM)
		.def("GetGearCount", &CCar::GetGearCount)
		.def("GetGear", &CCar::GetGear)
		.def("SetClutchPedal", &CCar::SetClutchPedal)
		.def("IsClutchHeld", &CCar::IsClutchHeld)
		.def("SetDriverPose", &CCar::SetDriverPose)
		.def("DriverPoseActive", &CCar::DriverPoseActive)
		.def("DriverNeedsLegacyHands", &DriverNeedsLegacyHands)
		.def("DriverCockpitView", &CCar::HUDView)
		.def("DriverWheelAngle", &CCar::DriverWheelAngle)
		.def("DriverGrip", &CCar::DriverGrip)
		.def("SetDriverZoneCarsHands", &SetDriverZoneCarsHands)
		.def("SetDriverZoneCarsGesture", &SetDriverZoneCarsGesture)
		.def("SetDriverZoneCarsWrists", &SetDriverZoneCarsWrists)
		.def("SetDriverZoneCarsPalms", &SetDriverZoneCarsPalms)
		.def("SetNeutral", &CCar::SetNeutral)
		.def("IsNeutral", &CCar::IsNeutral)
		.def("GetCogHeight", &CCar::GetCogHeight)
		.def("GetStallCount", &CCar::GetStallCount)
		.def("GetStallReason", &CCar::GetStallReason)
		.def("GetCrashCount", &CCar::GetCrashCount)
		.def("GetLastCrashSpeed", &CCar::GetLastCrashSpeed)
		.def("SetLowRange", &CCar::SetLowRange)
		.def("IsLowRange", &CCar::IsLowRange)
		.def("SetDiffLock", &CCar::SetDiffLock)
		.def("IsDiffLocked", &CCar::IsDiffLocked)
		.def("GetGroundSpeed", &CCar::GetGroundSpeed)
		.def("SetHandBrakeLatched", &CCar::SetHandBrakeLatched)
		.def("EditorLook", &CCar::EditorLook)
		.def("IsHandBrakeLatched", &CCar::IsHandBrakeLatched)
		.def("IsFlipped", &CCar::IsFlipped)
		.def("RecoverFlip", &CCar::RecoverFlip)
		.def("GetWaterDepth", &CCar::GetWaterDepth)
		.def("IsFlooded", &CCar::IsFlooded)
		.def("IsCranking", &CCar::IsCranking)
		.def("GetEngineTemp", &CCar::GetEngineTemp)
		.def("HeadLightsOn", &CCar::HeadLightsOn)
		.def("SetHeadLights", &CCar::SetHeadLights)
		.def("SetStartBlocked", &CCar::SetStartBlocked)
		.def("IsStartBlocked", &CCar::IsStartBlocked)
		.def("GetWheelDistance", &CCar::GetWheelDistance)
		.def("GetRedlineRPM", &CCar::GetRedlineRPM)
		.def("GetIdleRPM", &CCar::GetIdleRPM)
		.def("GetDriverEyePos", &CCar::GetDriverEyePos)
		.def("GetDetectorMountPos", &CCar::GetDetectorMountPos)
		.def("GetThrottle", &CCar::GetThrottle)
		.def("GetBrake", &CCar::GetBrake)
		.def("GetClutch", &CCar::GetClutch)
		.def("GetSteerInput", &CCar::GetSteerInput)
		.def("IsOverRevving", &CCar::IsOverRevving)
		.def("GetSurface", &CCar::GetSurface)
		.def("GetWheelDebug", &CCar::GetWheelDebug)
		.def("SetHandlingTraceInfo", &CCar::SetHandlingTraceInfo)
		.def("HandlingTestBegin", &CCar::HandlingTestBegin)
		.def("HandlingTestEnd", &CCar::HandlingTestEnd)
		.def("SetTestKeys", &CCar::SetTestKeys)
		.def("TestPlace", &CCar::TestPlace)
		.def("TestSideslip", &CCar::TestSideslip)
		.def("TestGroundSpeed", &CCar::TestGroundSpeed)
		.def("HandlingLogStart", &CCar::HandlingLogStart)
		.def("HandlingLogStop", &CCar::HandlingLogStop)
		.def("HandlingLogNote", &CCar::HandlingLogNote)
		.def("GetHandlingFlags", &CCar::GetHandlingFlags)
		/*************************************************** added by Ray Twitty (aka Shadows) END ***************************************************/

#ifdef CAR_NEW
		.def("SetUseAction", &CCar::SetUseAction)
		.def("GetZoomFactor", &CCar::GetZoomFactor)
		.def("GetViewportNear", &CCar::GetViewportNear)
		.def("SetViewportNear", &CCar::SetViewportNear)
		.def("IsScopeEnable", &CCar::IsScopeEnable)
		.def("GetScopeSize", &CCar::GetScopeSize)
		.def("GetScopeActive", &CCar::GetScopeActive)
		.def("SetScopeActive", &CCar::SetScopeActive)

		.def("CCarDrone_GetPowerEfficiency", &CCar::CCarDrone_GetPowerEfficiency)
		.def("CCarDrone_SetPowerEfficiency", &CCar::CCarDrone_SetPowerEfficiency)

		.def("VisualCamera_GetDesireAngle", &CCar::VisualCamera_GetDesireAngle)
		.def("VisualCamera_GetRotXCur", &CCar::VisualCamera_GetRotXCur)
		.def("VisualCamera_GetRotYCur", &CCar::VisualCamera_GetRotYCur)
#endif
		.def(constructor<>())
	];
}
