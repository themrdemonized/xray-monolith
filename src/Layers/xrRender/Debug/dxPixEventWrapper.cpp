#include "stdafx.h"
#include "dxPixEventWrapper.h"
#include "../R_Backend.h"

#ifdef DEBUG

dxPixEventWrapper::dxPixEventWrapper(CBackend& cmd_list, LPCWSTR wszName)
    : cmd_list(cmd_list)
{
    cmd_list.gpu_mark_begin(wszName);
}

dxPixEventWrapper::~dxPixEventWrapper()
{
    cmd_list.gpu_mark_end();
}

#endif //	DEBUG
