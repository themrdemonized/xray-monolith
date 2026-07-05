#include "stdafx.h"
#pragma hdrstop
#include "dx10EventWrapper.h"
#include "../xrRender/R_Backend.h"

dxPixEventWrapper::dxPixEventWrapper(CBackend& cmd_list, LPCWSTR wszName)
    : cmd_list(cmd_list)
{
    cmd_list.gpu_mark_begin(wszName);
}

dxPixEventWrapper::~dxPixEventWrapper()
{
    cmd_list.gpu_mark_end();
}
