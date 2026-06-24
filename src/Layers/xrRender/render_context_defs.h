#pragma once

namespace RenderContext
{
constexpr u32 SunCascadeCount = 3;
constexpr u32 AuxiliaryContextCount = 1;
constexpr u32 WorkerContextCount = SunCascadeCount + AuxiliaryContextCount;
constexpr u32 ContextCount = WorkerContextCount + 1;
} // namespace RenderContext
