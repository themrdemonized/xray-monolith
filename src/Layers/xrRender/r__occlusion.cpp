#include "StdAfx.h"
#include ".\r__occlusion.h"

#include "QueryHelper.h"

extern ECORE_API BOOL occq_debug;

R_occlusion::R_occlusion(void)
{
    enabled = TRUE;
}

R_occlusion::~R_occlusion(void)
{
    occq_destroy();
}

void R_occlusion::occq_create(u32 limit)
{
    xrCriticalSectionGuard guard(render_lock);
    enabled = !Core.ParamsData.test(ECoreParams::no_occq);
    pool.reserve(limit);
    used.reserve(limit);
    fids.reserve(limit);
    for (u32 it = 0; it < limit; it++)
    {
        _Q q{};
        q.order = next_order;
        if (FAILED(CreateQuery(&q.Q, D3DQUERYTYPE_OCCLUSION)))
        {
            _RELEASE(q.Q);
            break;
        }
        next_order++;
        pool.push_back(q);
    }
    std::reverse(pool.begin(), pool.end());
}

void R_occlusion::occq_destroy()
{
    xrCriticalSectionGuard guard(render_lock);
    while (!used.empty())
    {
        _RELEASE(used.back().Q);
        used.pop_back();
    }
    while (!pool.empty())
    {
        _RELEASE(pool.back().Q);
        pool.pop_back();
    }
    used.clear();
    pool.clear();
    fids.clear();
    next_order = 0;
    last_create_failure_frame = u32(-1);
}

void R_occlusion::occq_refresh()
{
    xrCriticalSectionGuard guard(render_lock);
    if (!enabled)
        return;

    PROF_EVENT("R_occlusion::occq_refresh", PROF_CAT(Visibility));
    if (!used.empty())
    {
        while (!used.empty())
        {
            _RELEASE(used.back().Q);
            used.pop_back();
        }
        used.clear();
    }
    if (!fids.empty())
        fids.clear();
}

void R_occlusion::occq_stats()
{
    xrCriticalSectionGuard guard(render_lock);
    if (occq_debug)
        Msg("R_occlusion::occq_stats: pool: %u fids: %u used: %u",
            u32(pool.size()), u32(fids.size()), u32(used.size()));
}

u32 R_occlusion::occq_begin(u32& ID)
{
    PROF_EVENT("R_occlusion::occq_begin", PROF_CAT(Visibility));
    xrCriticalSectionGuard guard(render_lock);
    if (!enabled)
        return 0;

    //	Igor: prevent release crash if we issue too many queries
    if (pool.empty())
    {
        if (used.size() == used.capacity())
        {
            const size_t new_capacity = used.capacity() + occq_size_base;
            used.reserve(new_capacity);
            pool.reserve(new_capacity);
            fids.reserve(new_capacity);
        }

        _Q q{};
        q.order = next_order;
        if (FAILED(CreateQuery(&q.Q, D3DQUERYTYPE_OCCLUSION)))
        {
            _RELEASE(q.Q);
            const u32 current_frame = Device.dwFrame;
            if (last_create_failure_frame == u32(-1) || current_frame - last_create_failure_frame >= 40)
            {
                last_create_failure_frame = current_frame;
                const u32 active_count = u32(used.size() - fids.size());
                const u32 capacity = active_count + u32(pool.size());
                Msg(" RENDER [Warning]: Failed to grow occlusion query pool (active=%u, capacity=%u).",
                    active_count, capacity);
            }

            ID = iInvalidHandle;
            return 0;
        }

        next_order++;
        pool.push_back(q);
    }

    RImplementation.stats.o_queries++;
    if (!fids.empty())
    {
        ID = fids.back();
        fids.pop_back();
        VERIFY(pool.size());
        used[ID] = pool.back();
    }
    else
    {
        ID = used.size();
        VERIFY(pool.size());
        used.push_back(pool.back());
    }
    pool.pop_back();
    //CHK_DX					(used[ID].Q->Issue	(D3DISSUE_BEGIN));
    CHK_DX(BeginQuery(used[ID].Q));

    // Msg				("begin: [%2d] - %d", used[ID].order, ID);

    return used[ID].order;
}

void R_occlusion::occq_end(u32& ID)
{
    PROF_EVENT("R_occlusion::occq_end", PROF_CAT(Visibility));
    xrCriticalSectionGuard guard(render_lock);
    if (!enabled)
        return;

    //	Igor: prevent release crash if we issue too many queries
    if (ID == iInvalidHandle)
        return;

    // Msg				("end  : [%2d] - %d", used[ID].order, ID);
    //CHK_DX			(used[ID].Q->Issue	(D3DISSUE_END));
    CHK_DX(EndQuery(used[ID].Q));
}

R_occlusion::occq_result R_occlusion::occq_get(u32& ID)
{
    PROF_EVENT("R_occlusion::occq_get", PROF_CAT(Visibility));
    xrCriticalSectionGuard guard(render_lock);
    if (!enabled)
        return 0xffffffff;

    //	Igor: prevent release crash if we issue too many queries
    if (ID == iInvalidHandle)
        return 0xFFFFFFFF;

    occq_result fragments = 0;
    HRESULT hr;
    // CHK_DX		(used[ID].Q->GetData(&fragments,sizeof(fragments),D3DGETDATA_FLUSH));
    // Msg			("get  : [%2d] - %d => %d", used[ID].order, ID, fragments);
    CTimer T;
    T.Start();
    Device.Statistic->RenderDUMP_Wait.Begin();
    //while	((hr=used[ID].Q->GetData(&fragments,sizeof(fragments),D3DGETDATA_FLUSH))==S_FALSE) {
    VERIFY2(ID < used.size(), make_string("_Pos = %d, size() = %d ", ID, used.size()));
#if XRCORE_PROFILER == PROFILER_OPTICK
    // One zone around the spin, only when the first result is not ready
    if ((hr = GetData(used[ID].Q, &fragments, sizeof(fragments))) == S_FALSE)
    {
        PROF_EVENT("GPU::GetData", PROF_CAT(Wait));
        do
        {
            if (!SwitchToThread())
                Sleep(ps_r2_wait_sleep);

            if (T.GetElapsed_ms() > 500)
            {
                fragments = (occq_result)-1;
                break;
            }
        } while ((hr = GetData(used[ID].Q, &fragments, sizeof(fragments))) == S_FALSE);
    }
#else
    while ((hr = GetData(used[ID].Q, &fragments, sizeof(fragments))) == S_FALSE)
    {
        if (!SwitchToThread())
            Sleep(ps_r2_wait_sleep);

        if (T.GetElapsed_ms() > 500)
        {
            fragments = (occq_result)-1; //0xffffffff;
            break;
        }
    }
#endif
    Device.Statistic->RenderDUMP_Wait.End();
    if (hr == D3DERR_DEVICELOST)
        fragments = 0xffffffff;

    if (0 == fragments)
        RImplementation.stats.o_culled++;

    // insert into pool (sorting in decreasing order)
    _Q& Q = used[ID];
    if (pool.empty())
        pool.push_back(Q);
    else
    {
        int it = int(pool.size()) - 1;
        while ((it >= 0) && (pool[it].order < Q.order))
            it--;
        pool.insert(pool.begin() + it + 1, Q);
    }

    // remove from used and shrink as nesessary
    used[ID].Q = 0;
    fids.push_back(ID);
    ID = 0;
    return fragments;
}
