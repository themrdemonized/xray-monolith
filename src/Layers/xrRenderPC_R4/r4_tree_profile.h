#pragma once

#if XRCORE_PROFILER == PROFILER_OPTICK
#include "../../xrCore/_global_functions.h"
#include "../xrRender/FTreeVisual.h"
#include "../../xrEngine/fmesh.h"

// Estimate batching over each complete opaque pass. Only the scratch table
// changes, so scene workers can keep reading the original packet ranges.
namespace TreeInstanceProfile
{
    using Packet = R_dsgraph::RenderPacket;
    using Queues = R_dsgraph::RenderQueueArray;

    struct Key
    {
        const Packet* packet;
        const FTreeVisual_ST* tree;

        bool operator==(const Key& other) const
        {
            // CreateGeom interns the declaration, stride and both buffers.
            // Compare full bindings because the sort key truncates pointers.
            const auto& a = *packet;
            const auto& b = *other.packet;
            return a.compact_leaf_shadow == b.compact_leaf_shadow &&
                   tree->rm_geom._get() == other.tree->rm_geom._get() &&
                   tree->vBase == other.tree->vBase && tree->vCount == other.tree->vCount &&
                   tree->iBase == other.tree->iBase && tree->dwPrimitives == other.tree->dwPrimitives &&
                   a.pVS == b.pVS && a.pPS == b.pPS && a.pState == b.pState &&
                   a.pCS == b.pCS && a.pTextures == b.pTextures;
        }
    };

    struct Hash
    {
        size_t operator()(const Key& key) const noexcept
        {
            const auto& mesh = *key.tree;
            const auto& sort = key.packet->sortKey;
            return hash_combine(size_t(mesh.rm_geom._get()), mesh.vBase, mesh.vCount, mesh.iBase, mesh.dwPrimitives,
                                sort.high, sort.low);
        }
    };

    struct Counts
    {
        u32 packets = 0, progressive = 0, unsupported = 0, triangles = 0, aref_triangles = 0;
        u32 singletons = 0, groups = 0, instances = 0, largest = 0;
        u32 saved4 = 0, saved8 = 0;
        u32 compact_draws = 0, triangles_saved = 0;

        void scan(const R_dsgraph::RenderQueue& queue, bool shadow)
        {
            // One table per recording thread. Drop all packet references
            // before the caller can clear or transfer this queue.
            static thread_local xr_unordered_flat_map<Key, u32, Hash> sizes;
            for (const auto& packet : queue)
            {
                const auto* visual = packet.item.pVisual;
                if (visual->Type == MT_TREE_PM)
                {
                    ++packets;
                    ++progressive;
                    continue;
                }
                if (visual->Type != MT_TREE_ST)
                    continue;

                ++packets;
                const auto* tree = static_cast<const FTreeVisual_ST*>(visual);
                const u32 submitted = packet.compact_leaf_shadow ? tree->dwPrimitives / 2 : tree->dwPrimitives;
                triangles += submitted;
                if (packet.compact_leaf_shadow)
                {
                    ++compact_draws;
                    triangles_saved += submitted;
                }
                const char* vs = packet.pVS ? packet.pVS->cName.c_str() : nullptr;
                if (!tree->rm_geom || packet.item.fov || packet.pGS || packet.pHS || packet.pDS || !vs ||
                    (shadow ? strncmp(vs, "shadow_direct_tree", 18) : strncmp(vs, "deffer_tree_", 12)))
                {
                    ++unsupported;
                    continue;
                }
                if (shadow && strstr(vs, "_aref"))
                    aref_triangles += submitted;
                ++sizes[Key{&packet, tree}];
            }

            for (const auto& entry : sizes)
            {
                const u32 count = entry.second;
                if (count == 1)
                {
                    ++singletons;
                    continue;
                }
                ++groups;
                instances += count;
                largest = std::max(largest, count);
                if (count >= 4)
                    saved4 += count - 1;
                if (count >= 8)
                    saved8 += count - 1;
            }
            sizes.clear();
        }
    };

    inline void measure(const Queues& queues, bool shadow)
    {
        Counts counts;
        for (const auto& pass : queues[0])
            if (!pass.empty())
                counts.scan(pass, shadow);

        const u32 saved = counts.instances - counts.groups;
        PROF_TAG("Tree packets", counts.packets);
        PROF_TAG("Tree static triangles", counts.triangles);
        if (shadow)
        {
            PROF_TAG("Tree shadow aref triangles", counts.aref_triangles);
            PROF_TAG("Tree compact shadow draws", counts.compact_draws);
            PROF_TAG("Tree shadow triangles saved", counts.triangles_saved);
        }
        PROF_TAG("Tree progressive", counts.progressive);
        PROF_TAG("Tree unsupported", counts.unsupported);
        PROF_TAG("Tree singletons", counts.singletons);
        PROF_TAG("Tree instance groups", counts.groups);
        PROF_TAG("Tree grouped instances", counts.instances);
        PROF_TAG("Tree largest group", counts.largest);
        PROF_TAG("Tree projected draws", counts.packets - saved);
        PROF_TAG("Tree draws saved min 2", saved);
        PROF_TAG("Tree draws saved min 4", counts.saved4);
        PROF_TAG("Tree draws saved min 8", counts.saved8);
    }

    inline void scene(const Queues& queues)
    {
        if (!Optick::IsActive())
            return;
        PROF_EVENT("Tree instancing: scene", PROF_CAT(Rendering));
        measure(queues, false);
    }

    inline void sun(const Queues& queues, u32 cascade)
    {
        if (!Optick::IsActive())
            return;
        PROF_EVENT("Tree instancing: sun", PROF_CAT(Rendering));
        PROF_TAG("Tree sun cascade", cascade);
        measure(queues, true);
    }

    inline void local(const Queues& queues, bool worker)
    {
        if (!Optick::IsActive())
            return;
        PROF_EVENT("Tree instancing: local", PROF_CAT(Rendering));
        PROF_TAG("Tree local worker", u32(worker));
        measure(queues, true);
    }

    inline void rain(const Queues& queues)
    {
        if (!Optick::IsActive())
            return;
        PROF_EVENT("Tree instancing: rain", PROF_CAT(Rendering));
        measure(queues, true);
    }
}
#endif
