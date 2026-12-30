#include "stdafx.h"
#pragma hdrstop

#include "cpu_topology.h"
#include <intrin.h>
#include <cstring>
#include <map>

namespace
{
    HybridDetect::PROCESSOR_INFO& TopologySnapshot()
    {
        static HybridDetect::PROCESSOR_INFO snapshot;
        return snapshot;
    }
}

void CPU::DetectTopology(_processor_info& processor)
{
    auto& snapshot = TopologySnapshot();
    HybridDetect::GetProcessorTopology(snapshot);

    const bool isIntel = std::strncmp(processor.v_name, "GenuineIntel", 12) == 0;
    bool intelHybrid = false;
    if (isIntel)
    {
        int registers[4]{};
        __cpuid(registers, 0);
        if (registers[0] >= 7)
        {
            __cpuidex(registers, 7, 0);
            intelHybrid = (static_cast<unsigned>(registers[3]) & (1u << 15)) != 0;
        }
    }
    processor.topology = Detail::SummarizeTopology(snapshot, isIntel, intelHybrid);
}

void CPU::LogTopology(const _processor_info& processor)
{
    const auto& snapshot = TopologySnapshot();
    const auto& topology = processor.topology;
    if (topology.cores_available)
    {
        Msg("* CPU topology (Windows-visible): %u cores / %u logical processors, %u processor groups",
            topology.n_cores, topology.n_threads, topology.n_groups);
        std::map<BYTE, std::pair<unsigned, unsigned>> classes;
        for (const auto& core : snapshot.cores)
        {
            auto& counts = classes[core.efficiencyClass];
            ++counts.first;
            for (const auto& processors : core.processors)
                counts.second += Detail::CountProcessors(processors.Mask);
        }
        for (const auto& entry : classes)
            Msg("* CPU efficiency class %u: %u cores / %u logical processors",
                static_cast<unsigned>(entry.first), entry.second.first, entry.second.second);
    }
    else
    {
        if (snapshot.coreError == ERROR_SUCCESS)
            Msg("* CPU topology: no physical cores reported by Windows");
        else
            Msg("* CPU topology: unavailable (Windows error %lu)", snapshot.coreError);
    }

    if (std::strncmp(processor.v_name, "GenuineIntel", 12) == 0)
    {
        Msg("* CPU Intel hybrid capability: %s", topology.intel_hybrid ? "yes" : "no");
        if (topology.intel_core_classes_available)
            Msg("* CPU Intel P/E estimate (Windows efficiency classes): P %u cores / %u threads, E %u cores / %u threads",
                topology.n_p_cores, topology.n_p_threads, topology.n_e_cores, topology.n_e_threads);
        else
            Msg("* CPU Intel P/E classification: unknown (distinct hybrid core classes unavailable)");
    }

    if (topology.cpu_sets_available)
        Msg("* CPU sets (Windows-visible): %u", static_cast<unsigned>(snapshot.cpuSets.size()));
    else
    {
        if (snapshot.cpuSetError == ERROR_SUCCESS)
            Msg("* CPU sets: none reported by Windows");
        else
            Msg("* CPU sets: unavailable (Windows error %lu)", snapshot.cpuSetError);
    }

    if (!topology.l3_available)
    {
        if (snapshot.cacheError == ERROR_SUCCESS)
            Msg("* CPU L3 topology: no shared L3 caches reported by Windows");
        else
            Msg("* CPU L3 topology: unavailable (Windows error %lu)", snapshot.cacheError);
        return;
    }
    Msg("* CPU L3 topology: %u shared caches, %s sizes (%u..%u KiB)", topology.n_l3_caches,
        topology.asymmetric_l3 ? "asymmetric" : "uniform", topology.min_l3_bytes / 1024,
        topology.max_l3_bytes / 1024);
    for (size_t index = 0; index < snapshot.l3Caches.size(); ++index)
    {
        const auto& cache = snapshot.l3Caches[index];
        for (const auto& processors : cache.processors)
            Msg("* CPU L3[%u]: %u KiB shared, group %u mask 0x%016llX (%u logical processors)%s",
                static_cast<unsigned>(index), static_cast<unsigned>(cache.size / 1024), static_cast<unsigned>(processors.Group),
                static_cast<unsigned long long>(processors.Mask), Detail::CountProcessors(processors.Mask),
                topology.asymmetric_l3 && cache.size == topology.max_l3_bytes ? " [larger-cache group]" : "");
    }
    if (std::strncmp(processor.v_name, "AuthenticAMD", 12) == 0 && topology.asymmetric_l3)
        Msg("* CPU AMD asymmetric L3 detected; cache sizes alone do not confirm 3D V-Cache");
}

unsigned CPU::GetProcessThreadCount()
{
    // A process mask cannot describe an application spanning several groups.
    if (GetActiveProcessorGroupCount() != 1)
        return 0;
    DWORD_PTR processMask = 0, systemMask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask))
        return 0;
    return Detail::CountProcessors(processMask & systemMask);
}

void CPU::ApplyAffinity(_processor_info& processor, bool disabled)
{
    if (disabled)
    {
        return;
    }
    Msg("* CPU affinity: automatic selection enabled by -cpu_affinity");

    // CPU Sets express a soft preference; use a process mask to exclude the
    // unwanted cores from existing and future threads. Do not truncate a
    // multi-group configuration to one group's mask.
    const WORD activeGroups = GetActiveProcessorGroupCount();
    if (activeGroups != 1)
    {
        Msg("* CPU affinity: unchanged (automatic hard affinity requires one processor group; Windows reports %u)",
            static_cast<unsigned>(activeGroups));
        return;
    }
    DWORD_PTR processMask = 0, systemMask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &processMask, &systemMask))
    {
        Msg("* CPU affinity: unchanged (cannot query process mask, Windows error %lu)", GetLastError());
        return;
    }
    const KAFFINITY allowedMask = processMask & systemMask;
    if (allowedMask == 0)
    {
        Msg("* CPU affinity: unchanged (no usable process mask reported by Windows)");
        return;
    }
    processor.affinity_mask = allowedMask;
    const auto plan = Detail::SelectAffinity(TopologySnapshot(), processor, 0, allowedMask);
    if (!plan.HasPreference())
    {
        const char* reason = "no core exclusions needed";
        switch (plan.selection)
        {
        case Detail::AffinitySelection::TopologyUnavailable:
            reason = "processor topology unavailable or does not cover the allowed mask";
            break;
        case Detail::AffinitySelection::MultipleGroups:
            reason = "multiple processor groups are not supported for automatic hard affinity";
            break;
        case Detail::AffinitySelection::IntelClassesUnknown:
            reason = "Intel P/E classes unknown";
            break;
        case Detail::AffinitySelection::CacheTopologyIncomplete:
            reason = "X3D cache topology unavailable or incomplete";
            break;
        case Detail::AffinitySelection::NoAllowedPreferredProcessors:
            reason = "existing process restrictions permit no preferred cores";
            break;
        default:
            break;
        }
        Msg("* CPU affinity: unchanged (%s), mask 0x%016llX (%u logical processors)", reason,
            static_cast<unsigned long long>(allowedMask), Detail::CountProcessors(allowedMask));
        return;
    }

    const char* policy = plan.selection == Detail::AffinitySelection::IntelPerformance ? "Intel P-cores (Windows efficiency classes)" : "AMD X3D larger-L3 cores";
    const DWORD error = Detail::ApplyAffinityPlan(plan, allowedMask,
                                                  [](KAFFINITY mask)
                                                  {
                                                      return SetProcessAffinityMask(GetCurrentProcess(), mask);
                                                  });
    if (error != ERROR_SUCCESS)
    {
        Msg("* CPU affinity: unchanged (cannot apply %s, Windows error %lu)", policy, error);
        return;
    }
    processor.affinity_mask = plan.mask;
    Msg("* CPU affinity: %s%s, mask 0x%016llX -> 0x%016llX (%u of %u logical processors)",
        policy, plan.mask == allowedMask ? " already selected" : " selected",
        static_cast<unsigned long long>(allowedMask), static_cast<unsigned long long>(plan.mask),
        Detail::CountProcessors(plan.mask), Detail::CountProcessors(allowedMask));
}
