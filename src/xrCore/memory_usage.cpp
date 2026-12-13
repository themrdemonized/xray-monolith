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
			w_committed / 1024
		);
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
		_HEAPINFO hinfo = {};
		int status;
		while ((status = _heapwalk(&hinfo)) == _HEAPOK)
		{
			if (hinfo._useflag == _USEDENTRY)
				bytesUsed += hinfo._size;
		}
		switch (status)
		{
		case _HEAPEMPTY:
			break;
		case _HEAPEND:
			break;
		case _HEAPBADPTR:
			if (assert) FATAL("bad pointer to heap");
			break;
		case _HEAPBADBEGIN:
			if (assert) FATAL("bad start of heap");
			break;
		case _HEAPBADNODE:
			if (assert) FATAL("bad node in heap");
			break;
		}
	}
	__finally
	{
		mem_lock.Leave();
	}
	return bytesUsed;
}
