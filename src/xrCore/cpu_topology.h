#pragma once

#include "cpuid.h"
#include "../3rd party/HybridDetect/HybridDetect.h"
#include <algorithm>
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
} // namespace Detail
} // namespace CPU
