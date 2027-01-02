#pragma once

XRCORE_API u32 getShaderSourceCrc32(const void* sourceData, u32 sourceSize, LPCSTR shaderPath);

// Nested scopes share include text and parsed names. Outside loading, every check reads fresh sources.
XRCORE_API void beginShaderSourceCache();
XRCORE_API void endShaderSourceCache();
