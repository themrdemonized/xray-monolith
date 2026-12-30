// Copyright (c) 2021-2024, Intel Corporation.
// Detection-only adaptation of Intel HybridDetect. See LICENSE.md and README.md.
#pragma once

#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace HybridDetect
{
struct CORE_INFO
{
	BYTE efficiencyClass = 0;
	std::vector<GROUP_AFFINITY> processors;
};

struct LOGICAL_PROCESSOR_INFO
{
	ULONG id = 0;
	WORD group = 0;
	BYTE logicalProcessorIndex = 0;
	BYTE coreIndex = 0;
	BYTE lastLevelCacheIndex = 0;
	BYTE efficiencyClass = 0;
	bool parked = false;
	bool allocated = false;
	bool allocatedToTargetProcess = false;
};

struct CACHE_INFO
{
	DWORD size = 0;
	std::vector<GROUP_AFFINITY> processors;
};

struct PROCESSOR_INFO
{
	DWORD coreError = ERROR_NOT_READY;
	DWORD cpuSetError = ERROR_NOT_READY;
	DWORD cacheError = ERROR_NOT_READY;
	std::vector<CORE_INFO> cores;
	std::vector<LOGICAL_PROCESSOR_INFO> cpuSets;
	std::vector<CACHE_INFO> l3Caches;
};

namespace Detail
{
// Both Windows topology APIs return records with an eight-byte header and a
// variable Size. Do not advance by sizeof(record), or assume one group.
template <typename Record, typename Visitor>
bool VisitRecords(const void* data, size_t length, Visitor visit)
{
	const auto bytes = static_cast<const std::uint8_t*>(data);
	for (size_t offset = 0; offset < length;)
	{
		if (length - offset < 2 * sizeof(DWORD))
			return false;
		const auto record = reinterpret_cast<const Record*>(bytes + offset);
		if (record->Size < 2 * sizeof(DWORD) || record->Size > length - offset ||
			record->Size % alignof(Record) != 0 || !visit(*record))
			return false;
		offset += record->Size;
	}
	return true;
}

inline bool CopyMasks(const GROUP_AFFINITY* masks, WORD count,
	std::vector<GROUP_AFFINITY>& processors)
{
	for (WORD index = 0; index < count; ++index)
	{
		if (masks[index].Mask == 0)
			return false;
		processors.push_back(masks[index]);
	}
	return true;
}

inline bool ReadCores(const void* data, size_t length, PROCESSOR_INFO& info)
{
	return VisitRecords<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data, length,
		[&info](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& record)
		{
			if (record.Relationship != RelationProcessorCore)
				return true;
			constexpr size_t masksOffset = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Processor) +
				offsetof(PROCESSOR_RELATIONSHIP, GroupMask);
			if (record.Size < masksOffset)
				return false;
			const auto& core = record.Processor;
			if (core.GroupCount == 0 ||
				core.GroupCount > (record.Size - masksOffset) / sizeof(GROUP_AFFINITY))
				return false;
			CORE_INFO result;
			result.efficiencyClass = core.EfficiencyClass;
			if (!CopyMasks(core.GroupMask, core.GroupCount, result.processors))
				return false;
			info.cores.push_back(std::move(result));
			return true;
		});
}

inline bool ReadCaches(const void* data, size_t length, PROCESSOR_INFO& info)
{
	return VisitRecords<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data, length,
		[&info](const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX& record)
		{
			if (record.Relationship != RelationCache)
				return true;
			constexpr size_t masksOffset = offsetof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, Cache) +
				offsetof(CACHE_RELATIONSHIP, GroupMask);
			if (record.Size < masksOffset)
				return false;
			const auto& cache = record.Cache;
			// GroupCount occupies reserved bytes on Windows 10 1903. A zero
			// value means the original single GroupMask, not an empty cache.
			const WORD count = cache.GroupCount == 0 ? 1 : cache.GroupCount;
			if (count > (record.Size - masksOffset) / sizeof(GROUP_AFFINITY))
				return false;
			if (cache.Level != 3 || cache.Type != CacheUnified)
				return true;
			if (cache.CacheSize == 0)
				return false;
			CACHE_INFO result;
			result.size = cache.CacheSize;
			if (!CopyMasks(&cache.GroupMask, count, result.processors))
				return false;
			info.l3Caches.push_back(std::move(result));
			return true;
		});
}

inline bool ReadCpuSets(const void* data, size_t length, PROCESSOR_INFO& info)
{
	return VisitRecords<SYSTEM_CPU_SET_INFORMATION>(data, length,
		[&info](const SYSTEM_CPU_SET_INFORMATION& record)
		{
			if (record.Type != CpuSetInformation)
				return true;
			if (record.Size < offsetof(SYSTEM_CPU_SET_INFORMATION, CpuSet.AllFlags) + sizeof(BYTE) ||
				record.CpuSet.LogicalProcessorIndex >= sizeof(KAFFINITY) * 8)
				return false;
			const auto& cpu = record.CpuSet;
			LOGICAL_PROCESSOR_INFO result;
			result.id = cpu.Id;
			result.group = cpu.Group;
			result.logicalProcessorIndex = cpu.LogicalProcessorIndex;
			result.coreIndex = cpu.CoreIndex;
			result.lastLevelCacheIndex = cpu.LastLevelCacheIndex;
			result.efficiencyClass = cpu.EfficiencyClass;
			result.parked = cpu.Parked != 0;
			result.allocated = cpu.Allocated != 0;
			result.allocatedToTargetProcess = cpu.AllocatedToTargetProcess != 0;
			info.cpuSets.push_back(result);
			return true;
		});
}

template <typename Query, typename Parser>
DWORD QueryRecords(Query query, Parser parse)
{
	ULONG size = 0;
	const BOOL queried = query(nullptr, 0, &size);
	if (!queried)
	{
		const DWORD error = GetLastError();
		if (error != ERROR_INSUFFICIENT_BUFFER)
			return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
	}
	if (size == 0)
		return ERROR_NOT_FOUND;

	// Processor availability may change between the size and data queries.
	for (unsigned attempt = 0; attempt < 3; ++attempt)
	{
		std::vector<std::uint8_t> buffer(size);
		ULONG returned = size;
		if (query(buffer.data(), size, &returned))
		{
			if (returned == 0)
				return ERROR_NOT_FOUND;
			if (returned > size || !parse(buffer.data(), returned))
				return ERROR_INVALID_DATA;
			return ERROR_SUCCESS;
		}
		const DWORD error = GetLastError();
		if (error != ERROR_INSUFFICIENT_BUFFER || returned <= size)
			return error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error;
		size = returned;
	}
	return ERROR_INSUFFICIENT_BUFFER;
}

template <typename Parser>
DWORD QueryRelationships(LOGICAL_PROCESSOR_RELATIONSHIP relationship, Parser parse)
{
	return QueryRecords([relationship](void* data, ULONG size, ULONG* returned)
		{
			*returned = size;
			return GetLogicalProcessorInformationEx(relationship,
				static_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(data), returned);
		}, parse);
}
} // namespace Detail

// Query all Windows-visible processors. Passing the process handle to the CPU
// set query supplies allocation flags; it does not filter to process affinity.
inline void GetProcessorTopology(PROCESSOR_INFO& info)
{
	info = {};
	info.coreError = Detail::QueryRelationships(RelationProcessorCore,
		[&info](const void* data, size_t length) { return Detail::ReadCores(data, length, info); });
	if (info.coreError != ERROR_SUCCESS)
		info.cores.clear();

	info.cacheError = Detail::QueryRelationships(RelationCache,
		[&info](const void* data, size_t length) { return Detail::ReadCaches(data, length, info); });
	if (info.cacheError != ERROR_SUCCESS)
		info.l3Caches.clear();

	info.cpuSetError = Detail::QueryRecords([](void* data, ULONG size, ULONG* returned)
		{
			return GetSystemCpuSetInformation(static_cast<PSYSTEM_CPU_SET_INFORMATION>(data),
				size, returned, GetCurrentProcess(), 0);
		}, [&info](const void* data, size_t length) { return Detail::ReadCpuSets(data, length, info); });
	if (info.cpuSetError != ERROR_SUCCESS)
		info.cpuSets.clear();
}
} // namespace HybridDetect
