#pragma once

#include "alife_space.h"

class CObject;
class CPhysicsShellHolder;
class IPhysicsShellHolder;

// Vehicle Handling Overhaul: true when obj is a car that ignores direct pushes (impulses, telekinesis,
// gravity changes) from pusher. pusher NULL stands for anomaly or telekinesis sources without an owner.
// Always false for non-cars and for cars without the overhaul.
bool vehicle_blocks_push(CPhysicsShellHolder* obj, CObject* pusher);

// Push share for effects that can be scaled and move anything alike (gravi anomaly pull, burer wave, giant stomp),
// scaled like a fixed impulse by vehicle mass (1 at 1250 kg, at most 1.5). 1 for anything that is not a car with
// the overhaul.
float vehicle_push_scale(CPhysicsShellHolder* obj, CObject* pusher);

// Anomalies and cars with the overhaul (S9.2): events, not forces. A gravitational anomaly (CBaseGraviZone, CMincer)
// gives the car one impulse toward its centre when the car gets into its field and one stronger one if it reaches the
// core; a springboard (CMosquitoBald) one shove away from its centre; a burst one throw out of it. Each kind fires
// once per visit, sized by the car's mass (HandlingAnomalyResponse), never by its speed, and added to its motion.
// Each returns true when obj is such a car (the caller then gives it no physical impulse of its own: its hit keeps
// only its damage), false for anything else, which the anomaly treats as before.
// rel_power: 0 at the edge of the anomaly .. 1 at its centre (CCustomZone::RelativePower).
bool vehicle_anomaly_pull(CPhysicsShellHolder* obj, CObject* zone, const Fvector& dir, float rel_power);
bool vehicle_anomaly_push(CPhysicsShellHolder* obj, CObject* zone, const Fvector& centre, float rel_power);
bool vehicle_anomaly_throw(CPhysicsShellHolder* obj, CObject* zone, const Fvector& dir, float rel_power);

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
