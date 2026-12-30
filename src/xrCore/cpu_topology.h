#pragma once

#include "cpuid.h"
#include "../3rd party/HybridDetect/HybridDetect.h"
#include <algorithm>
#include <cstring>
#include <set>

namespace CPU
{
    namespace Detail
    {
        inline unsigned CountProcessors(KAFFINITY mask)
        {
            unsigned count = 0;
            while (mask != 0)
            {
                mask &= mask - 1;
                ++count;
            }
            return count;
        }

        inline _processor_topology_info SummarizeTopology(const HybridDetect::PROCESSOR_INFO& info,
                                                          bool isIntel, bool intelHybrid)
        {
            _processor_topology_info result{};
            result.cores_available = info.coreError == ERROR_SUCCESS && !info.cores.empty();
            result.cpu_sets_available = info.cpuSetError == ERROR_SUCCESS && !info.cpuSets.empty();
            result.l3_available = info.cacheError == ERROR_SUCCESS && !info.l3Caches.empty();
            result.intel_hybrid = isIntel && intelHybrid;

            if (result.cores_available)
            {
                std::set<WORD> groups;
                BYTE minClass = 255;
                BYTE maxClass = 0;
                for (const auto& core : info.cores)
                {
                    ++result.n_cores;
                    minClass = (std::min)(minClass, core.efficiencyClass);
                    maxClass = (std::max)(maxClass, core.efficiencyClass);
                    for (const auto& processors : core.processors)
                    {
                        groups.insert(processors.Group);
                        result.n_threads += CountProcessors(processors.Mask);
                    }
                }
                result.n_groups = static_cast<unsigned>(groups.size());
                // Relative OS classes provide a P/E estimate, not Intel CPUID core
                // types. Uniform classes must not be interpreted as "no E-cores".
                result.intel_core_classes_available = result.intel_hybrid && minClass != maxClass;
                if (result.intel_core_classes_available)
                {
                    for (const auto& core : info.cores)
                    {
                        const bool performance = core.efficiencyClass == maxClass;
                        ++(performance ? result.n_p_cores : result.n_e_cores);
                        for (const auto& processors : core.processors)
                            (performance ? result.n_p_threads : result.n_e_threads) += CountProcessors(processors.Mask);
                    }
                }
            }

            if (result.l3_available)
            {
                result.n_l3_caches = static_cast<unsigned>(info.l3Caches.size());
                result.min_l3_bytes = info.l3Caches.front().size;
                for (const auto& cache : info.l3Caches)
                {
                    const auto size = static_cast<unsigned>(cache.size);
                    result.min_l3_bytes = (std::min)(result.min_l3_bytes, size);
                    result.max_l3_bytes = (std::max)(result.max_l3_bytes, size);
                }
                result.asymmetric_l3 = result.min_l3_bytes != result.max_l3_bytes;
            }
            return result;
        }

        enum class AffinitySelection
        {
            NoPreference,
            IntelPerformance,
            AmdLargeL3,
            TopologyUnavailable,
            MultipleGroups,
            IntelClassesUnknown,
            CacheTopologyIncomplete,
            NoAllowedPreferredProcessors,
        };

        struct AffinityPlan
        {
            AffinitySelection selection = AffinitySelection::NoPreference;
            KAFFINITY mask = 0;

            bool HasPreference() const
            {
                return selection == AffinitySelection::IntelPerformance || selection == AffinitySelection::AmdLargeL3;
            }
        };

        inline bool IsAmdX3d(const _processor_info& processor)
        {
            if (std::strncmp(processor.v_name, "AuthenticAMD", 12) != 0)
                return false;
            // Brand confirmation avoids treating arbitrary asymmetric AMD caches as
            // V-Cache. Cache sizes identify the preferred CCD without fixed indices.
            for (size_t index = 0; index + 2 < sizeof(processor.model_name); ++index)
            {
                const auto text = processor.model_name + index;
                if (text[0] == '\0')
                    break;
                if ((text[0] == 'X' || text[0] == 'x') && text[1] == '3' &&
                    (text[2] == 'D' || text[2] == 'd'))
                    return true;
            }
            return false;
        }

        inline AffinityPlan SelectAffinity(const HybridDetect::PROCESSOR_INFO& info,
                                           const _processor_info& processor, WORD group, KAFFINITY allowedMask)
        {
            AffinityPlan result;
            result.mask = allowedMask;
            const auto& topology = processor.topology;
            if (!topology.cores_available)
            {
                result.selection = AffinitySelection::TopologyUnavailable;
                return result;
            }
            if (topology.n_groups != 1)
            {
                result.selection = AffinitySelection::MultipleGroups;
                return result;
            }

            KAFFINITY knownProcessors = 0;
            for (const auto& core : info.cores)
                for (const auto& processors : core.processors)
                    if (processors.Group == group)
                        knownProcessors |= processors.Mask;
            if (allowedMask == 0 || (allowedMask & ~knownProcessors) != 0)
            {
                result.selection = AffinitySelection::TopologyUnavailable;
                return result;
            }

            KAFFINITY preferredMask = 0;
            if (topology.intel_hybrid)
            {
                if (!topology.intel_core_classes_available)
                {
                    result.selection = AffinitySelection::IntelClassesUnknown;
                    return result;
                }
                BYTE maxClass = 0;
                for (const auto& core : info.cores)
                    maxClass = (std::max)(maxClass, core.efficiencyClass);
                for (const auto& core : info.cores)
                    if (core.efficiencyClass == maxClass)
                        for (const auto& processors : core.processors)
                            if (processors.Group == group)
                                preferredMask |= processors.Mask;
                result.selection = AffinitySelection::IntelPerformance;
            }
            else if (IsAmdX3d(processor))
            {
                if (!topology.l3_available)
                {
                    result.selection = AffinitySelection::CacheTopologyIncomplete;
                    return result;
                }
                if (!topology.asymmetric_l3)
                    return result;

                KAFFINITY cachedProcessors = 0;
                for (const auto& cache : info.l3Caches)
                {
                    for (const auto& processors : cache.processors)
                    {
                        if (processors.Group != group)
                            continue;
                        // Every logical processor must belong to exactly one L3
                        // domain before its cache size can drive a restriction.
                        if ((cachedProcessors & processors.Mask) != 0)
                        {
                            result.selection = AffinitySelection::CacheTopologyIncomplete;
                            return result;
                        }
                        cachedProcessors |= processors.Mask;
                        if (cache.size == topology.max_l3_bytes)
                            preferredMask |= processors.Mask;
                    }
                }
                if (cachedProcessors != knownProcessors)
                {
                    result.selection = AffinitySelection::CacheTopologyIncomplete;
                    return result;
                }
                result.selection = AffinitySelection::AmdLargeL3;
            }
            else
                return result;

            const KAFFINITY selectedMask = preferredMask & allowedMask;
            if (selectedMask == 0)
            {
                result.selection = AffinitySelection::NoAllowedPreferredProcessors;
                return result;
            }
            result.mask = selectedMask;
            return result;
        }

        // Keep validation and error handling shared with the standalone tests. A
        // selection must never broaden a launcher/job/user's existing process mask.
        template <typename Setter>
        DWORD ApplyAffinityPlan(const AffinityPlan& plan, KAFFINITY allowedMask, Setter set)
        {
            if (!plan.HasPreference())
                return ERROR_SUCCESS;
            if (plan.mask == 0 || (plan.mask & ~allowedMask) != 0)
                return ERROR_INVALID_PARAMETER;
            if (plan.mask == allowedMask)
                return ERROR_SUCCESS;
            if (set(plan.mask))
                return ERROR_SUCCESS;
            const DWORD error = GetLastError();
            return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
        }
    } // namespace Detail
} // namespace CPU
