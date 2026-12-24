#pragma once

#include <tbb/concurrent_unordered_map.h>
#include <tbb/concurrent_vector.h>
#include <tbb/parallel_for.h>
#include <tbb/parallel_for_each.h>
#include <tbb/parallel_sort.h>
#include <tbb/task_arena.h>
#include <tbb/task_group.h>
#include <atomic>
#include <exception>
#include <functional>
#include <algorithm>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>

// Atomic types
using xr_atomic_u32 = std::atomic_uint32_t;
using xr_atomic_s32 = std::atomic_int;
using xr_atomic_bool = std::atomic_bool;

// Tasks Redefinition
#if defined(XRCORE_PROFILER) && defined(PROFILER_OPTICK) && XRCORE_PROFILER == PROFILER_OPTICK
#include "profiler.h"
#define XR_PROFILER_WORKERS

#endif

// Declared here because log.h is included after this header
void XRCORE_API Msg(const char* format, ...);

// The destructor of tbb::task_group cancels pending tasks and may throw. Classes that
// hold a group have noexcept destructors, so this one finishes the work and logs errors.
class xr_task_group
{
public:
	xr_task_group() = default;
	xr_task_group(const xr_task_group&) = delete;
	xr_task_group& operator=(const xr_task_group&) = delete;

	~xr_task_group() noexcept
	{
		try
		{
			group.wait();
		}
		catch (const std::exception& e)
		{
			Msg("! xr_task_group: task failed during destruction: %s", e.what());
		}
		catch (...)
		{
			Msg("! xr_task_group: task failed during destruction");
		}
	}

	template <typename Function>
	void run(Function&& Func)
	{
#ifdef XR_PROFILER_WORKERS
		// Registers each pool worker with the profiler before it runs an engine task
		group.run([Func = std::forward<Function>(Func)]() { ::xrProfiler::RegisterWorker(); Func(); });
#else
		group.run(std::forward<Function>(Func));
#endif
	}

	void wait()
	{
		group.wait();
	}

private:
	tbb::task_group group;
};

// std::allocator keeps the allocator PPL used, the TBB default is tbb::tbb_allocator
template <typename T, typename U>
using xr_concurrent_unordered_map = tbb::concurrent_unordered_map<T, U, std::hash<T>, std::equal_to<T>, std::allocator<std::pair<const T, U>>>;

template <typename T, typename allocator = xalloc<T>>
using xr_concurrent_vector = tbb::concurrent_vector<T, allocator>;

// A thread that waits for a TBB algorithm may run other queued tasks meanwhile. isolate()
// limits it to the work of that algorithm, so a caller never runs an unrelated engine task.
template<typename BlockRangeType, typename Body>
inline void xr_parallel_for(BlockRangeType Begin, BlockRangeType End, Body Functor)
{
#ifdef XR_PROFILER_WORKERS
	tbb::this_task_arena::isolate([&] { tbb::parallel_for(Begin, End, [&Functor](BlockRangeType i) { ::xrProfiler::RegisterWorker(); Functor(i); }); });
#else
	tbb::this_task_arena::isolate([&] { tbb::parallel_for(Begin, End, Functor); });
#endif
}

template<typename Index, typename Body>
inline void xr_parallel_foreach(Index Begin, Index End, Body Functor)
{
#ifdef XR_PROFILER_WORKERS
	tbb::this_task_arena::isolate([&] { tbb::parallel_for_each(Begin, End, [&Functor](auto&& v) { ::xrProfiler::RegisterWorker(); Functor(v); }); });
#else
	tbb::this_task_arena::isolate([&] { tbb::parallel_for_each(Begin, End, Functor); });
#endif
}
// Helper to deduce the value type for the default predicate
template <typename RandomIt>
using IterValueT = typename std::iterator_traits<RandomIt>::value_type;

// Helper to check if an iterator is Random Access
template <typename It>
using IsRandomAccess = std::is_base_of<
    std::random_access_iterator_tag,
    typename std::iterator_traits<It>::iterator_category
>;

template<typename RandomIt, typename P = std::less<IterValueT<RandomIt>>>
IC void xr_parallel_sort(RandomIt first, RandomIt last, P pred = {})
{
#ifdef XR_PROFILER_WORKERS
    tbb::this_task_arena::isolate([&] { tbb::parallel_sort(first, last, [pred](const IterValueT<RandomIt>& a, const IterValueT<RandomIt>& b) { ::xrProfiler::RegisterWorker(); return pred(a, b); }); });
#else
    tbb::this_task_arena::isolate([&] { tbb::parallel_sort(first, last, pred); });
#endif
}
