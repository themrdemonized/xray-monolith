#pragma once

namespace RenderContext
{
// Shared CPU graph capacity for shadow traversal and light batching.
constexpr u32 SunCascadeCount = 3;
constexpr u32 AuxiliaryContextCount = 1;
constexpr u32 ShadowContextCount = SunCascadeCount + AuxiliaryContextCount;

#ifdef USE_DX11
// Main-view recordings overlap the shadow graphs and never borrow their slots.
constexpr u32 DetailContext = ShadowContextCount;
constexpr u32 SceneStaticFirst = DetailContext + 1;
constexpr u32 SceneStaticCount = 3;
constexpr u32 SceneDynamic = SceneStaticFirst + SceneStaticCount;
constexpr u32 DeferredContextCount = SceneDynamic + 1;
constexpr u32 ContextCount = DeferredContextCount + 1;
#endif
} // namespace RenderContext
