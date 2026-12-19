// stdafx.h : the validator's stand-in for the engine's stdafx.h.
//
// src/Layers/xrRenderVK/vkShaderShim.cpp begins with #include "stdafx.h" and
// is compiled by the engine with a precompiled header. MSVC discards
// everything that precedes the PCH include, so an #ifdef around it cannot be
// used to swap preludes (the matching #endif would be left dangling).
// Instead the validator's include path puts this directory first, so the
// same unmodified #include lands here - the engine build is byte-for-byte
// unchanged.

#pragma once

#ifndef R5_STANDALONE_VALIDATOR
#error "this stdafx.h is the offline validator's; the engine has its own"
#endif

#include "r5_standalone_shim.h"
