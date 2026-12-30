#pragma once

#include "../xrphysics/iphysics_scripted.h"
#include "../xrphysics/physicsshell.h"
#include "script_export_space.h"

class CPhysicsShell;
class cphysics_element_scripted;
class cphysics_joint_scripted;

class cphysics_shell_scripted : public cphysics_game_scripted<CPhysicsShell>
{
public:
    cphysics_shell_scripted(CPhysicsShell* imp) : cphysics_game_scripted<CPhysicsShell>(imp)
    {
    }

    void applyForce(float x, float y, float z)
    {
        physics_impl().applyForce(x, y, z);
    }

    // island exact-integration opt-in (see CPHIsland::Step)
    void setForceExactIntegration()
    {
        physics_impl().SetForceExactIntegration();
    }

    // demonized: applyTorque
    void applyTorque(float x, float y, float z)
    {
        physics_impl().applyTorque(x, y, z);
    }
    void applyRelTorque(float x, float y, float z)
    {
        physics_impl().applyRelTorque(x, y, z);
    }

    cphysics_element_scripted* get_Element(LPCSTR bone_name);
    cphysics_element_scripted* get_Element(u16 bone_id);
    cphysics_element_scripted* get_ElementByStoreOrder(u16 idx);

    u16 get_ElementsNumber()
    {
        return physics_impl().get_ElementsNumber();
    }

    cphysics_joint_scripted* get_Joint(LPCSTR bone_name);
    cphysics_joint_scripted* get_Joint(u16 bone_id);
    cphysics_joint_scripted* get_JointByStoreOrder(u16 idx);

    //&cphysics_shell_scripted::get_JointByStoreOrder)

    u16 get_JointsNumber()
    {
        return physics_impl().get_JointsNumber();
    }
    void BlockBreaking()
    {
        physics_impl().BlockBreaking();
    }
    void UnblockBreaking()
    {
        physics_impl().UnblockBreaking();
    }
    bool IsBreakingBlocked()
    {
        return physics_impl().IsBreakingBlocked();
    }
    bool isBreakable()
    {
        return physics_impl().isBreakable();
    }
    void get_LinearVel(Fvector& velocity) const
    {
        physics_impl().get_LinearVel(velocity);
    }
    void set_LinearVel(Fvector& velocity)
    {
        physics_impl().set_LinearVel(velocity);
    }
    void get_AngularVel(Fvector& velocity) const
    {
        physics_impl().get_AngularVel(velocity);
    }
    void set_AngularVel(Fvector& velocity)
    {
        physics_impl().set_AngularVel(velocity);
    }
    void set_DynamicLimits(float l, float w)
    {
        physics_impl().set_DynamicLimits(l, w);
    }
    void set_velocity_divisors(float linear, float angular)
    {
        if (linear > 0.f && angular > 0.f && !fis_zero(linear) && !fis_zero(angular))
            physics_impl().set_DynamicScales(linear, angular);
    }
    void set_air_resistance(float linear, float angular)
    {
        if (linear >= 0.f && angular >= 0.f)
            physics_impl().SetAirResistance(linear, angular);
    }
    void freeze();
    void unfreeze();
    void SetScale(Fvector scale);
    void SetScale(float scale)
    {
        SetScale(Fvector().set(scale, scale, scale));
    }
    Fvector GetScale();
    float GetMass();
    DECLARE_SCRIPT_REGISTER_FUNCTION
};
