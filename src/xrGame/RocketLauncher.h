#pragma once

// GhenTuong: grenades and rockets extension
#ifndef CROCKETLAUNCHER_CHANGE
#define CROCKETLAUNCHER_CHANGE
#endif

class CCustomRocket;
class CGameObject;

class CRocketLauncher
{
public:
    CRocketLauncher();
    ~CRocketLauncher();

    virtual void Load(LPCSTR section);

    void AttachRocket(xr_object_id rocket_id, CGameObject* parent_rocket_launcher);
    void DetachRocket(xr_object_id rocket_id, bool bLaunch);

    void SpawnRocket(const shared_str& rocket_section, CGameObject* parent_rocket_launcher);
    void LaunchRocket(const Fmatrix& xform, const Fvector& vel, const Fvector& angular_vel);

protected:
    DEFINE_VECTOR(CCustomRocket*, ROCKET_VECTOR, ROCKETIT);
    ROCKET_VECTOR m_rockets;
    ROCKET_VECTOR m_launched_rockets;

    CCustomRocket* getCurrentRocket();
    void dropCurrentRocket();
    u32 getRocketCount();
    float m_fLaunchSpeed;

public:
    float LaunchSpeed()
    {
        return m_fLaunchSpeed;
    }
};
