#pragma once

#include <limits>
#include <vector>
#include <intrin.h>

namespace CDB
{
    // Build with OPCODE, then store sibling bounds together. A single triangle inherits
    // its parent's bounds. Two leaf siblings share one link and one bounding box.
    class PackedTree
    {
    public:
        static constexpr u32 Single = 1u << 31;
        static constexpr u32 Pair = 1u << 30;
        static constexpr u32 Index = Pair - 1;

        struct Triangle
        {
            u32 verts[3];
            u32 id;
        };

        struct alignas(64) Fork
        {
            // Each axis contains center 0, center 1, extent 0, extent 1.
            float axis[3][4];
            u32 links[2];

            void set(unsigned side, const Fvector& center, const Fvector& extent)
            {
                for (unsigned i = 0; i < 3; ++i)
                {
                    axis[i][side] = center[i];
                    axis[i][side + 2] = extent[i];
                }
            }

            // Direct leaves have no separate bounds. Both ray lanes can still
            // use the same slab test if this lane always passes.
            void setSingle(unsigned side, u32 index)
            {
                links[side] = Single | index;
                for (auto& a : axis)
                {
                    a[side] = 0.f;
                    a[side + 2] = std::numeric_limits<float>::infinity();
                }
            }

            Fvector center(unsigned side) const
            {
                return {axis[0][side], axis[1][side], axis[2][side]};
            }

            Fvector extent(unsigned side) const
            {
                return {axis[0][side + 2], axis[1][side + 2], axis[2][side + 2]};
            }
        };
        static_assert(sizeof(Fork) == 64 && alignof(Fork) == 64);

        Fvector center, extent;

        PackedTree(const Opcode::AABBNoLeafTree& source, const TRI* tris, u32 count)
        {
            using Node = Opcode::AABBNoLeafNode;
            const Node* nodes = source.GetNodes();
            R_ASSERT(count <= Index && source.GetNbNodes() == count - 1);
            size_t forkCount = 0;
            for (u32 i = 0; i < count - 1; ++i)
                forkCount += !(nodes[i].HasLeaf() && nodes[i].HasLeaf2());
            forks.reserve(forkCount);
            triangles.reserve(count);

            const auto leaf = [&](u32 id)
            {
                R_ASSERT(id < count);
                const auto& v = tris[id].verts;
                triangles.push_back({{v[0], v[1], v[2]}, id});
            };
            struct Build
            {
                const Node* node;
                u32 parent, side, depth;
            };
            std::vector<Build> todo;
            todo.push_back({nodes, 0, 0, 0});
            while (!todo.empty())
            {
                const auto [node, parent, side, depth] = todo.back();
                todo.pop_back();
                const auto& c = node->mAABB.mCenter;
                const auto& e = node->mAABB.mExtents;
                const Fvector mid = {c.x, c.y, c.z};
                const Fvector half = {e.x, e.y, e.z};
                if (depth == 0)
                {
                    center = mid;
                    extent = half;
                }
                else
                    forks[parent].set(side, mid, half);
                if (depth > maxDepth)
                    maxDepth = depth;

                u32 link;
                if (node->HasLeaf() && node->HasLeaf2())
                {
                    link = Pair | u32(triangles.size());
                    leaf(node->GetPrimitive());
                    leaf(node->GetPrimitive2());
                }
                else
                {
                    link = u32(forks.size());
                    auto& fork = forks.emplace_back();
                    // Push the negative side first so the positive subtree follows this fork.
                    if (node->HasLeaf2())
                    {
                        fork.setSingle(1, u32(triangles.size()));
                        leaf(node->GetPrimitive2());
                    }
                    else
                        todo.push_back({node->GetNeg(), link, 1, depth + 1});
                    if (node->HasLeaf())
                    {
                        fork.setSingle(0, u32(triangles.size()));
                        leaf(node->GetPrimitive());
                    }
                    else
                        todo.push_back({node->GetPos(), link, 0, depth + 1});
                }
                if (depth == 0)
                    root = link;
                else
                    forks[parent].links[side] = link;
            }
            VERIFY(triangles.size() == count && forks.size() == forkCount);
        }

        size_t memory() const
        {
            return sizeof(*this) + forks.capacity() * sizeof(Fork) + triangles.capacity() * sizeof(Triangle);
        }

        // Test the root once. A pending sibling carries either a frustum plane mask
        // or a ray entry distance, which must be checked again after a nearer hit.
        template <class State, class Children, class Leaf, class Skip>
        void walk(State initial, Children children, Leaf leaf, Skip skip) const
        {
            struct Pending
            {
                u32 link;
                State state;
            };
            Pending local[64];
            std::vector<Pending> deep;
            Pending* stack = local;
            if (maxDepth > 64)
            {
                deep.resize(maxDepth);
                stack = deep.data();
            }
            unsigned top = 0;
            Pending current{root, initial};
            for (;;)
            {
                if (current.link & (Single | Pair))
                {
                    if (leaf(&triangles[current.link & Index], current.link & Pair ? 2u : 1u))
                        return;
                }
                else
                {
                    const Fork& fork = forks[current.link];
                    // Let the hardware load both children while we test their bounds.
                    for (u32 link : fork.links)
                    {
                        const void* address = link & (Pair | Single) ?
                            static_cast<const void*>(&triangles[link & Index]) : static_cast<const void*>(&forks[link]);
                        _mm_prefetch(static_cast<const char*>(address), _MM_HINT_T0);
                    }
                    State next[2];
                    unsigned hit = children(fork, current.state, next);
                    if (hit)
                    {
                        if (hit == 3)
                            stack[top++] = {fork.links[1], next[1]};
                        const unsigned side = hit == 2;
                        current = {fork.links[side], next[side]};
                        continue;
                    }
                }
                do
                {
                    if (!top)
                        return;
                    current = stack[--top];
                } while (skip(current.state));
            }
        }

        template <class Test, class Emit>
        void query(u32 mask, Test test, Emit emit) const
        {
            if (!test(center, extent, mask))
                return;
            walk(mask, [&](const Fork& fork, u32 active, u32* next)
            {
                unsigned hit = 0;
                for (unsigned i = 0; i < 2; ++i)
                {
                    next[i] = active;
                    if ((fork.links[i] & Single) || test(fork.center(i), fork.extent(i), next[i]))
                        hit |= 1u << i;
                }
                return hit;
            }, [&](const Triangle* t, unsigned count)
            {
                for (unsigned i = 0; i < count; ++i)
                    if (emit(t[i].id))
                        return true;
                return false;
            }, [](u32) { return false; });
        }

    private:
        std::vector<Fork> forks;
        std::vector<Triangle> triangles;
        u32 root = 0;
        u32 maxDepth = 0;
    };
}
