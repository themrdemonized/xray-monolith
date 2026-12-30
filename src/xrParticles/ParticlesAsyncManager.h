#pragma once
#include "../xrGame/ParticlesObject.h"

class CPS_Instance;

class CParticlesAsync
{
public:
    static void Play();
    static void Wait();

    static void ForceUpdate(intrusive_ptr<CPS_Instance> Obj);
    static bool NeedForceUpdate();

private:
    void UpdateParticle(intrusive_ptr<CPS_Instance> particle) const;
    static void Start();

public:
    CParticlesAsync();

private:
    enum EState : u32
    {
        stIdle,
        stQueued,
        stRunning,
    };

    xr_atomic_u32 State = stIdle;
};
