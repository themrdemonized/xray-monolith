#include "stdafx.h"
#include "ParticlesAsyncManager.h"

#include "../Include/xrRender/ParticleCustom.h"
#include "../Include/xrRender/RenderVisual.h"
#include "../xrEngine/IGame_Persistent.h"

static CParticlesAsync Instance;

void CParticlesAsync::Play()
{
    if (DevicePtr && !Device.ParticleWorkerCallback)
        Device.ParticleWorkerCallback.bind(&CParticlesAsync::Start);

    Instance.State = stQueued;
    if (!psDeviceFlags.test(mtParticles))
    {
        Instance.Start();
    }
}

void CParticlesAsync::Start()
{
    // The worker and Wait both come here, the first one runs the frame's update
    u32 queued = stQueued;
    if (!Instance.State.compare_exchange_strong(queued, stRunning))
        return;

    {
        PROF_EVENT("Particle Update", PROF_CAT(VFX));
        for (intrusive_ptr<CPS_Instance>& particle : g_pGamePersistent->ps_active)
        {
            if (particle->m_bDead)
                continue;

            Instance.UpdateParticle(particle);
        }
    }

    PROF_EVENT("Particle Shedule", PROF_CAT(VFX));
    for (intrusive_ptr<CPS_Instance>& particle : g_pGamePersistent->ps_active)
    {
        particle->Update(Device.dwTimeDelta);
    }

    Instance.State = stIdle;
}

void CParticlesAsync::Wait()
{
    PROF_EVENT("Particles Wait", PROF_CAT(Wait));
    // A worker that has not begun yet is not waited for
    Start();

    xrSpinWait w;
    while (Instance.State == stRunning)
    {
        w();
    }
}

void CParticlesAsync::ForceUpdate(intrusive_ptr<CPS_Instance> Obj)
{
    if (!NeedForceUpdate())
        return;

    Instance.UpdateParticle(Obj);
}

bool CParticlesAsync::NeedForceUpdate()
{
    return Instance.State == stRunning;
}

CParticlesAsync::CParticlesAsync()
{
    if (!DevicePtr)
        return;

    if (g_dedicated_server)
        return;

    Device.ParticleWorkerCallback.bind(&CParticlesAsync::Start);
}

void CParticlesAsync::UpdateParticle(intrusive_ptr<CPS_Instance> particle) const
{
    u32 dt = Device.dwTimeGlobal - particle->dwLastTime;
    IParticleCustom* V = smart_cast<IParticleCustom*>(particle->renderable.visual);

    if (V == nullptr)
        return;

    PROF_EVENT("Particle OnFrame", PROF_CAT(VFX));
    V->OnFrame(dt);

    particle->dwLastTime = Device.dwTimeGlobal;
}
