#include "stdafx.h"
#include "DetailManager.h"
#include "../../xrCore/profiler.h"

void CDetailManager::cache_Initialize()
{
    // Centroid
    cache_cx = 0;
    cache_cz = 0;

    // Initialize cache-grid
    Slot* slt = cache_pool;
    for (u32 i = 0; i < dm_cache_line; i++)
        for (u32 j = 0; j < dm_cache_line; j++, slt++)
        {
            cache[i][j] = slt;
            cache_Task(j, i, slt);
        }
    VERIFY(cache_Validate());
}

void CDetailManager::cache_RebuildGroup(u32 mx, u32 mz)
{
    auto& group = cache_level1[mz][mx];
    group.count = group.next_hom_test = group.last_cached_frame = 0;
    group.box.invalidate();
    for (u32 z = 0; z < dm_cache1_count; ++z)
    {
        for (u32 x = 0; x < dm_cache1_count; ++x)
        {
            Slot* slot = cache[mz * dm_cache1_count + z][mx * dm_cache1_count + x];
            if (slot->empty || slot->type == stPending)
                continue;

            group.slots[group.count++] = slot;
            group.box.merge(slot->vis.box);
            group.next_hom_test = std::max(group.next_hom_test, slot->vis.hom_frame);
            group.last_cached_frame = std::max(group.last_cached_frame, u32(slot->frame));
        }
    }
    if (group.count)
        group.box.getsphere(group.sphere.P, group.sphere.R);
}

CDetailManager::Slot* CDetailManager::cache_Query(int r_x, int r_z)
{
    int gx = w2cg_X(r_x + cache_cx);
    VERIFY(gx >= 0 && gx < dm_cache_line);
    int gz = w2cg_Z(r_z + cache_cz);
    VERIFY(gz >= 0 && gz < dm_cache_line);
    return cache[gz][gx];
}

void CDetailManager::cache_Task(int gx, int gz, Slot* D)
{
    int sx = cg2w_X(gx);
    int sz = cg2w_Z(gz);
    DetailSlot& DS = QueryDB(sx, sz);

    D->empty = (DS.id0 == DetailSlot::ID_Empty) &&
               (DS.id1 == DetailSlot::ID_Empty) &&
               (DS.id2 == DetailSlot::ID_Empty) &&
               (DS.id3 == DetailSlot::ID_Empty);

    // Unpacking
    u32 old_type = D->type;
    D->type = stPending;
    D->frame = 0;
    D->sx = sx;
    D->sz = sz;

    D->vis.box.min.set(sx * dm_slot_size, DS.r_ybase(), sz * dm_slot_size);
    D->vis.box.max.set(D->vis.box.min.x + dm_slot_size, DS.r_ybase() + DS.r_yheight(), D->vis.box.min.z + dm_slot_size);
    D->vis.box.grow(EPS_L);

    for (u32 i = 0; i < dm_obj_in_slot; i++)
    {
        D->G[i].id = DS.r_id(i);
        for (u32 clr = 0; clr < D->G[i].items.size(); clr++)
            poolSI.destroy(D->G[i].items[clr]);
        D->G[i].items.clear();
        // A recycled slot must not retain instances from its old coordinates.
        for (auto& items : D->G[i].r_items)
            items.clear_not_free();
    }

    if (old_type != stPending)
    {
        VERIFY(stPending == D->type);
        cache_task.push_back(D);
    }
}

BOOL CDetailManager::cache_Validate()
{
    for (u32 z = 0; z < dm_cache_line; z++)
    {
        for (u32 x = 0; x < dm_cache_line; x++)
        {
            int w_x = cg2w_X(x);
            int w_z = cg2w_Z(z);
            Slot* D = cache[z][x];

            if (D->sx != w_x)
                return FALSE;
            if (D->sz != w_z)
                return FALSE;
        }
    }
    return TRUE;
}

void CDetailManager::cache_Update(int v_x, int v_z, const Fvector& view)
{
    const bool shifted = cache_cx != v_x || cache_cz != v_z;
    // *****	Cache shift
    while (cache_cx != v_x)
    {
        if (v_x > cache_cx)
        {
            // shift matrix to left
            cache_cx++;
            for (u32 z = 0; z < dm_cache_line; z++)
            {
                Slot* S = cache[z][0];
                for (u32 x = 1; x < dm_cache_line; x++)
                    cache[z][x - 1] = cache[z][x];
                cache[z][dm_cache_line - 1] = S;
                cache_Task(dm_cache_line - 1, z, S);
            }
            // R_ASSERT	(cache_Validate());
        }
        else
        {
            // shift matrix to right
            cache_cx--;
            for (u32 z = 0; z < dm_cache_line; z++)
            {
                Slot* S = cache[z][dm_cache_line - 1];
                for (u32 x = dm_cache_line - 1; x > 0; x--)
                    cache[z][x] = cache[z][x - 1];
                cache[z][0] = S;
                cache_Task(0, z, S);
            }
            // R_ASSERT	(cache_Validate());
        }
    }
    while (cache_cz != v_z)
    {
        if (v_z > cache_cz)
        {
            // shift matrix down a bit
            cache_cz++;
            for (u32 x = 0; x < dm_cache_line; x++)
            {
                Slot* S = cache[dm_cache_line - 1][x];
                for (u32 z = dm_cache_line - 1; z > 0; z--)
                    cache[z][x] = cache[z - 1][x];
                cache[0][x] = S;
                cache_Task(x, 0, S);
            }
            // R_ASSERT	(cache_Validate());
        }
        else
        {
            // shift matrix up
            cache_cz--;
            for (u32 x = 0; x < dm_cache_line; x++)
            {
                Slot* S = cache[0][x];
                for (u32 z = 1; z < dm_cache_line; z++)
                    cache[z - 1][x] = cache[z][x];
                cache[dm_cache_line - 1][x] = S;
                cache_Task(x, dm_cache_line - 1, S);
            }
            // R_ASSERT	(cache_Validate());
        }
    }

    const u32 pending = cache_task.size();
    PROF_TAG("Grass slots pending", pending);

    // A full unpack also needs a rebuild when the initial camera is at the cache origin.
    const bool unpack_all = pending == dm_cache_size || ps_r2_ls_flags_ext.test(R2FLAGEXT_FAST_DETAILS_UPDATE);
    if (pending && unpack_all)
    {
        while (!cache_task.empty())
        {
            cache_Decompress(cache_task.back());
            cache_task.pop_back();
        }
    }
    else if (pending)
        cache_DecompressNearest(view, shifted);

    PROF_TAG("Grass slots decompressed", u32(pending - cache_task.size()));
    if (shifted || (pending && unpack_all))
    {
        for (u32 mz = 0; mz < dm_cache1_line; ++mz)
            for (u32 mx = 0; mx < dm_cache1_line; ++mx)
                cache_RebuildGroup(mx, mz);
    }
}

void CDetailManager::cache_DecompressNearest(const Fvector& view, bool rebuild_all)
{
    struct Candidate
    {
        float distance_sq;
        u32 index;
    };
    Candidate nearest[dm_max_decompress];
    u32 count = 0;
    {
        PROF_EVENT("Grass slot selection", PROF_CAT(Visibility));
        for (u32 i = 0; i < cache_task.size(); ++i)
        {
            Slot* slot = cache_task[i];
            VERIFY(slot->type == stPending);
            Fvector center;
            slot->vis.box.getcenter(center);
            const float distance_sq = view.distance_to_sqr(center);

            // A strict comparison preserves queue order for equally distant slots.
            if (count < dm_max_decompress)
                ++count;
            else if (distance_sq >= nearest[count - 1].distance_sq)
                continue;

            u32 pos = count - 1;
            while (pos && distance_sq < nearest[pos - 1].distance_sq)
            {
                nearest[pos] = nearest[pos - 1];
                --pos;
            }
            nearest[pos] = {distance_sq, i};
        }
    }

    // Decompression consumes random numbers for wind variants. Keep nearest-first order.
    std::pair<u32, u32> dirty_groups[dm_max_decompress];
    u32 dirty_count = 0;
    for (u32 i = 0; i < count; ++i)
    {
        Slot* slot = cache_task[nearest[i].index];
        cache_Decompress(slot);
        if (rebuild_all || slot->empty)
            continue;

        // Slots can finish after the camera stops. Rebuild each affected group once.
        const u32 mx = w2cg_X(slot->sx) / dm_cache1_count;
        const u32 mz = w2cg_Z(slot->sz) / dm_cache1_count;
        if (mx >= dm_cache1_line || mz >= dm_cache1_line)
            continue; // The outermost cache row and column are outside the group grid.

        const auto group = std::make_pair(mx, mz);
        if (std::find(dirty_groups, dirty_groups + dirty_count, group) == dirty_groups + dirty_count)
            dirty_groups[dirty_count++] = group;
    }

    // Erase from the back so all remaining indices and queue order stay valid.
    std::sort(nearest, nearest + count, [](const Candidate& a, const Candidate& b)
              {
                  return a.index > b.index;
              });
    for (u32 i = 0; i < count; ++i)
        cache_task.erase(nearest[i].index);

    for (u32 i = 0; i < dirty_count; ++i)
        cache_RebuildGroup(dirty_groups[i].first, dirty_groups[i].second);
}

DetailSlot& CDetailManager::QueryDB(int sx, int sz)
{
    int db_x = sx + dtH.offs_x;
    int db_z = sz + dtH.offs_z;
    if ((db_x >= 0) && (db_x < int(dtH.size_x)) && (db_z >= 0) && (db_z < int(dtH.size_z)))
    {
        u32 linear_id = db_z * dtH.size_x + db_x;
        return dtSlots[linear_id];
    }
    else
    {
        // Empty slot
        DS_empty.w_id(0, DetailSlot::ID_Empty);
        DS_empty.w_id(1, DetailSlot::ID_Empty);
        DS_empty.w_id(2, DetailSlot::ID_Empty);
        DS_empty.w_id(3, DetailSlot::ID_Empty);
        return DS_empty;
    }
}
