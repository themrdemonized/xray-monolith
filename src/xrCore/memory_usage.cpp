#include "stdafx.h"
#include <malloc.h>
#include <errno.h>

XRCORE_API void vminfo(size_t* _free, size_t* reserved, size_t* committed)
{
    MEMORY_BASIC_INFORMATION memory_info;
    memory_info.BaseAddress = 0;
    *_free = *reserved = *committed = 0;
    while (VirtualQuery(memory_info.BaseAddress, &memory_info, sizeof(memory_info)))
    {
        switch (memory_info.State)
        {
        case MEM_FREE:
            *_free += memory_info.RegionSize;
            break;
        case MEM_RESERVE:
            *reserved += memory_info.RegionSize;
            break;
        case MEM_COMMIT:
            *committed += memory_info.RegionSize;
            break;
        }
        memory_info.BaseAddress = (char*)memory_info.BaseAddress + memory_info.RegionSize;
    }
}

xrCriticalSection mem_lock;
// The locked regions use __finally because xrCore builds without C++ unwinding, so a guard destructor
// would not run when an exception leaves the region and the lock would stay owned
XRCORE_API void log_vminfo()
{
    mem_lock.Enter();
    __try
    {
        PROF_EVENT("log_vminfo", PROF_CAT(Debug));
        size_t w_free, w_reserved, w_committed;
        vminfo(&w_free, &w_reserved, &w_committed);
        Msg(
            "* [win32]: free[%lld K], reserved[%lld K], committed[%lld K]",
            w_free / 1024,
            w_reserved / 1024,
            w_committed / 1024);
    }
    __finally
    {
        mem_lock.Leave();
    }
}

size_t xrMemory::mem_usage(bool assert)
{
    size_t bytesUsed = 0;
    mem_lock.Enter();
    __try
    {
        PROF_EVENT("mem_usage", PROF_CAT(Debug));
        // The walk runs without HeapLock and other threads allocate meanwhile, so a failed or faulting walk starts over
        const int max_walks = 3;
        int status = _HEAPOK;
        for (int walk = 0; walk < max_walks; ++walk)
        {
            _HEAPINFO hinfo = {};
            bytesUsed = 0;
            __try
            {
                while ((status = _heapwalk(&hinfo)) == _HEAPOK)
                {
                    if (hinfo._useflag == _USEDENTRY)
                        bytesUsed += hinfo._size;
                }
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                status = _HEAPBADNODE;
            }
            if (status == _HEAPEND || status == _HEAPEMPTY)
                break;
        }
        if (status != _HEAPEND && status != _HEAPEMPTY)
        {
            if (assert)
                Msg("! [x-ray]: heap walk failed %d times, last status %d, process heap stats unavailable", max_walks, status);
            bytesUsed = 0;
        }
    }
    __finally
    {
        mem_lock.Leave();
    }
    return bytesUsed;
}
