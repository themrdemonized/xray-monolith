#pragma once

namespace RenderContext
{
// Shared CPU graph capacity for shadow traversal and light batching.
constexpr u32 SunCascadeCount = 3;
constexpr u32 AuxiliaryContextCount = 1;
constexpr u32 ShadowContextCount = SunCascadeCount + AuxiliaryContextCount;

#ifdef USE_DX11
// D3D11 slots start with the shadow graphs, followed by the graph-free
// main detail pass and finally the immediate context.
constexpr u32 DetailContext = ShadowContextCount;
constexpr u32 DeferredContextCount = DetailContext + 1;
constexpr u32 ContextCount = DeferredContextCount + 1;
#endif
} // namespace RenderContext
