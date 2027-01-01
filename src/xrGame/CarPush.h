#pragma once

#include "alife_space.h"

class CObject;
class CPhysicsShellHolder;
class IPhysicsShellHolder;

// Vehicle Handling Overhaul: creatures and cars. Anomalies are not handled here: their momentum on a car is the
// vehicle anomaly events' while those are active (VehicleAnomaly.h), and stock otherwise.

// true when obj is a car that ignores direct pushes (impulses, telekinesis) from the creature pusher. pusher NULL
// stands for a creature's telekinesis without a known owner. Always false for non-cars and for cars without the
// overhaul.
bool vehicle_blocks_push(CPhysicsShellHolder* obj, CObject* pusher);

// Push share for creature effects that can be scaled and move anything alike (burer wave, giant stomp), scaled like a
// fixed impulse by vehicle mass (1 at 1250 kg, at most 1.5). 1 for anything that is not a car with the overhaul.
float vehicle_push_scale(CPhysicsShellHolder* obj, CObject* pusher);

// Hurts the driver of a car that pusher just shoved, by the speed dv (m/s) the shove gave it along dir. Does nothing
// for anything else, or for a car set to take full stock pushes.
void vehicle_push_jolt(CPhysicsShellHolder* obj, CObject* pusher, const Fvector& dir, float dv);

// ms a zone recharges at least after it hit obj with hit_type: a car with the overhaul drains an electric
// anomaly (shock_recharge), so the driver can restart and get away before the next discharge. 0 otherwise.
int vehicle_zone_recharge(CObject* obj, ALife::EHitType hit_type);

// A car with the overhaul and a driver stays a target of the zone it is in, like the living (zones stop noticing
// non-living objects after their disable_time, 50 ms for an electric anomaly, before its first hit can land).
bool vehicle_zone_target(CObject* obj);

// Where a zone should take a car to be: its centre of mass (the model's visual centre can be metres off). Leaves c
// as it is for anything else.
void vehicle_zone_center(CObject* obj, Fvector& c);

// Limits a car to one static-geometry impact sound per hit instead of one per contact point and physics step.
bool vehicle_collide_sound(IPhysicsShellHolder* obj);
