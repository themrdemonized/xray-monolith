#include "stdafx.h"
#include "EngineThreading.h"
#include "CustomHUD.h"
#include "IGame_Persistent.h"
#include "IGame_Level.h"
#include "Rain.h"
#include "../../xrCDB/ISpatial.h"
#include "../../xrCDB/Frustum.h"
#include "Render.h"
#include "Irenderable.h"
#include "../../Include/xrRender/Kinematics.h"

BOOL mt_Scheduler = TRUE;
BOOL mt_SchedulerRT = FALSE;

namespace
{
    // Stamps a task body into the perf hub's frame record while the hub reads it
    struct task_stamp
    {
        u64* span;

        task_stamp(u32 task) : span(Device.frame_record_on ? Device.frame_record.task[task] : nullptr)
        {
            if (span)
                span[0] = CPU::QPC();
        }

        ~task_stamp()
        {
            if (span)
                span[1] = CPU::QPC();
        }
    };
}

void XRay::Engine::PreRenderThread()
{
    PROF_THREAD("Secondary Task 1");
    task_stamp stamp(CRenderDevice::FrameRecord::task_pre_render);

    if (g_pGamePersistent && g_pGamePersistent->pEnvironment && g_pGamePersistent->pEnvironment->eff_Rain)
    {
        PROF_EVENT("CEffect_Rain::UpdateItems", PROF_CAT(VFX));
        g_pGamePersistent->pEnvironment->eff_Rain->UpdateItems();
    }

    if (g_pGamePersistent && Device.ParticleWorkerCallback)
    {
        PROF_EVENT("Process Particles", PROF_CAT(VFX));
        Device.ParticleWorkerCallback();
    }
}

void XRay::Engine::PreRenderPostTransformsThread()
{
    PROF_THREAD("Secondary Task 1.1");
    task_stamp stamp(CRenderDevice::FrameRecord::task_parallel_render);
    {
        PROF_EVENT("seqParallelRender", PROF_CAT(Rendering));
        for (auto& it : Device.seqParallelRender)
            it();
    }
}

struct SpatialSnapshot
{
    ISpatialShared ptr;
    IRenderable* pRenderable;
    IKinematics* pKin;
    float distSq;

    SpatialSnapshot(ISpatialShared _ptr, IRenderable* _pRenderable, IKinematics* _pKin, float _distSq) : ptr(_ptr), pRenderable(_pRenderable), pKin(_pKin), distSq(_distSq) {};
};
void XRay::Engine::CalculateBonesThread()
{
    PROF_THREAD("Secondary Task 3");
    task_stamp stamp(CRenderDevice::FrameRecord::task_bones);

    PROF_EVENT("CalculateBones", PROF_CAT(Animation));

    if (!g_SpatialSpace)
        return;
    if (Device.Paused())
        return;
    if (!psDeviceFlags.test(rsDrawDynamic))
        return;
    if (!g_pGameLevel || !g_pGameLevel->bReady)
        return;
    if (!g_pGameLevel->CurrentEntity())
        return;

    static CFrustum ViewBase;
    ViewBase.CreateFromMatrix(Device.mFullTransform_saved, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);

    static xr_vector<ISpatialShared> spatials = {};
    spatials.clear();
    g_SpatialSpace->q_sphere(
        spatials,
        ISpatial_DB::O_ORDERED,
        STYPE_RENDERABLE + STYPE_RENDERABLESHADOW + STYPE_PARTICLE + STYPE_LIGHTSOURCE,
        Device.vCameraPosition_saved,
        g_pGamePersistent->Environment().CurrentEnv->fog_distance);

    static xr_vector<SpatialSnapshot> spatialsSnapshot;
    spatialsSnapshot.clear();
    {
        for (const ISpatialShared& spatial : spatials)
        {
            if (!spatial)
                continue;

            float distSq = Device.vCameraPosition_saved.distance_to_sqr(spatial->spatial.sphere.P);
            if (!ViewBase.testSphere_dirty(spatial->spatial.sphere.P, spatial->spatial.sphere.R))
            {
                if (distSq > 62500.f) //250 m
                    continue;
            }

            spatial->spatial_updatesector();

            if (
                (spatial->spatial.type & (STYPE_PARTICLE | STYPE_LIGHTSOURCE)) ||
                !(spatial->spatial.type & (STYPE_RENDERABLE | STYPE_RENDERABLESHADOW)))
                continue;

            auto renderable = spatial->dcast_Renderable();
            if (!(renderable && renderable->renderable.visual))
                continue;

            IKinematics* pKin = renderable->renderable.visual->dcast_PKinematics();
            if (!pKin)
                continue;

            spatialsSnapshot.emplace_back(spatial, renderable, pKin, distSq);
        }
    }

    static auto sortFunc = [](const SpatialSnapshot& _1, const SpatialSnapshot& _2) noexcept
    {
        return _1.distSq < _2.distSq;
    };
    std::sort(spatialsSnapshot.begin(), spatialsSnapshot.end(), sortFunc);

    for (const auto& snapshot : spatialsSnapshot)
    {
        xrCriticalSectionGuard guard(&snapshot.pRenderable->renderable_lock);
        snapshot.pKin->CalculateBones(TRUE);
    }
}

extern BOOL psLua_ParallelGC;
int psLua_ParallelGC_CallAmount = 25;
void XRay::Engine::GameThread()
{
    PROF_THREAD("Secondary Task 2")
    task_stamp stamp(CRenderDevice::FrameRecord::task_game);

    // we has granted permission to execute
    if (g_hud)
    {
        PROF_EVENT("g_hud OnFrameMT", PROF_CAT(UI));
        g_hud->OnFrameMT();
    }

    if (g_pGameLevel && g_pGameLevel->bReady)
    {
        PROF_EVENT("SoundEvent_Dispatch", PROF_CAT(Audio));
        g_pGameLevel->SoundEvent_Dispatch();
    }

    if (!Device.Paused())
    {
        if (mt_Scheduler)
        {
            PROF_EVENT("Sheduler Deferred", PROF_CAT(GameLogic));
            if (mt_SchedulerRT)
            {
                ::Engine.Sheduler.Update();
            }
            else
            {
                ::Engine.Sheduler.UpdateDeferred();
                ::Engine.Sheduler.UpdateFinalize();
            }
        }
    }

    {
        PROF_EVENT("seqParallel", PROF_CAT(GameLogic));
        for (u32 pit = 0; pit < Device.seqParallel.size(); pit++)
            Device.seqParallel[pit]();
        Device.seqParallel.clear();
    }

    // Physics contact callbacks in seqFrameMT can enter Lua. Do before GC
    {
        PROF_EVENT("seqFrameMT", PROF_CAT(GameLogic));
        Device.seqFrameMT.Process(rp_Frame);
    }

    // demonized: While Renderer prepares frame and GPU renders it, use time opportunity to repeatedly call Lua GC with small step value
    // Reduces stutters since less work will be done in main GC step or no work at all
    static auto LuaGC = []()
    {
        PROF_EVENT("seqLuaGC", PROF_CAT(Script));
        Device.LuaGCFrameStart.store(CPU::QPC(), std::memory_order_relaxed);
        // Do at least once
        do
        {
            PROF_EVENT("LuaGC step", PROF_CAT(Script));
            Device.LuaGCCount++;
            const u64 stepStart = CPU::QPC();
            const int gcComplete = Device.LuaGC();
            const u64 stepCost = CPU::QPC() - stepStart;
            const u64 previousStepCost = Device.LuaGCStepCost;
            const u64 averageStepCost = previousStepCost
                                            ? (previousStepCost * 3 + stepCost) / 4
                                            : stepCost;
            Device.LuaGCStepCost = averageStepCost;

            if (gcComplete == 1) // 1 informs that GC cycle is complete
            {
                Device.LuaGCDone = true;
                break;
            }

            if (!Device.isRendering.load(std::memory_order_relaxed) || Device.LuaGCCount >= psLua_ParallelGC_CallAmount)
                break;

            const u64 renderDuration = Device.LuaGCRenderDuration.load(std::memory_order_relaxed);
            const u64 frameStart = Device.LuaGCFrameStart.load(std::memory_order_relaxed);
            const u64 elapsed = CPU::QPC() - frameStart;
            const u64 remaining = renderDuration > elapsed ? renderDuration - elapsed : 0;
            const u64 predictedStepCost = (stepCost > averageStepCost ? stepCost : averageStepCost);
            if (remaining <= predictedStepCost + predictedStepCost / 4)
                break;

        } while (true);
    };
    if (psLua_ParallelGC && Device.LuaGC)
        Device.secondary_tasks.run(LuaGC);
}
