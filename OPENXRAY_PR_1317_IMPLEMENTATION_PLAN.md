# OpenXRay PR #1317 Implementation Plan

## Scope

This plan covers porting [OpenXRay/xray-16#1317](https://github.com/OpenXRay/xray-16/pull/1317) into the Monolith codebase.

The PR was merged by commit `904b374d4` and contains 22 authored commits, from `543b7e6b7` through `5bb0694e8`. It parallelizes CPU-side renderer calculation and scene gathering. It does not yet implement deferred command-list recording; `r2_mt_render` is groundwork for a subsequent PR.

## Commit Series

| Commit | Upstream change |
| --- | --- |
| `543b7e6b7` | Access to current phase moved out of visual |
| `740af82e5` | Added contexts pool |
| `11162b5cf` | Separate contexts |
| `5ee5df4fe` | Separate rain calculation |
| `d7b055e3d` | Main scene geometry traversal moved into calculate phase |
| `1db605ca9` | Decoupled sun rendering |
| `b671c70a3` | Basic tasks |
| `3a0555423` | `r2_mt_*` console options |
| `c946b53d3` | Proper update of visuals markers |
| `93f691340` | Parallel cascades calculation |
| `33c1b0304` | Separate main render phase |
| `66b4ba55e` | A template for parallel static and dynamic geometry gathering |
| `69de1b004` | Some locks in game objects |
| `51326e9dd` | Remove secondary scene traversal for transparent and distortion geometry |
| `e5c5b8bfb` | Batched lights |
| `4284a1b10` | Separate menu rendering function |
| `813d3c1aa` | Particles lock |
| `378f88f79` | Stabilization commit |
| `e356c4df7` | Pooled contexts |
| `ec568d4d7` | Build fixes and cosmetics |
| `ef6b175c0` | Proper lights pooling |
| `5bb0694e8` | Debug build fixed |

## Required Adaptations

- Keep Monolith's explicit `IDSGraphManager*` render interface instead of porting OpenXRay's context-ID API through the game object hierarchy.
- Build a reusable context pool around `CDSGraphManager`.
- Use the existing `xr_task_group` and PPL infrastructure instead of importing OpenXRay's `TaskManager`.
- Preserve the existing `r2_mt` behavior for HOM and details.
- Add separate `r2_mt_calculate` and dormant `r2_mt_render` controls.
- Preserve Monolith-specific SSFX, scope, water, cam-attached, second viewport, and render-queue behavior.
- Replace embedded per-light and per-cascade graph managers only after pooled contexts are operational.

## Implementation Stages

### 1. Phase-Local Rendering State

Upstream commit: `543b7e6b7`

- Add phase or fast-geometry information to visual rendering calls.
- Remove visual and shader-selection dependencies on global `RImplementation.phase`.
- Store the active phase in each `CDSGraphManager`.
- Update all visual implementations and dsgraph render call sites.

Primary files:

- `src/Layers/xrRender/FBasicVisual.h`
- `src/Layers/xrRender/FVisual.cpp`
- `src/Layers/xrRender/FProgressive.cpp`
- `src/Layers/xrRender/FSkinned.cpp`
- `src/Layers/xrRender/FTreeVisual.cpp`
- `src/Layers/xrRender/ParticleEffect.cpp`
- `src/Layers/xrRender/r__dsgraph_render.cpp`
- Renderer-specific shader-selection code

### 2. Context Pool Foundation

Upstream commits: `740af82e5`, `11162b5cf`

- Introduce a `CDSGraphManager` context pool for R2, R3, and R4.
- Provide allocate, get, release, and reset operations.
- Reserve one permanent immediate context and four worker contexts:
  - Three sun cascade contexts.
  - One auxiliary context for rain or shadowed lights.
- Make all pass-specific state belong to the selected graph manager.
- Keep `IDSGraphManager*` propagation through Monolith renderables.
- Add assertions for invalid IDs, double allocation, double release, and leaked contexts.

### 3. Separate Main, Rain, and Sun Calculation

Upstream commits: `5ee5df4fe`, `d7b055e3d`, `1db605ca9`

- Introduce phase objects with `init`, `calculate`, `wait`, and `render` operations.
- Move main traversal and queue capture from `r*_R_render.cpp` into `CRender::Calculate`.
- Split rain calculations from rain GPU submission.
- Split cascade transform and scene-gather calculations from sun shadow-map rendering.
- Keep all Direct3D calls and `RCache` access on the render thread.

Primary files:

- `src/Layers/xrRender/R_calculate.cpp`
- `src/Layers/xrRender/R_sun.cpp`
- `src/Layers/xrRenderPC_R3/r3_R_rain.cpp`
- `src/Layers/xrRenderPC_R4/r4_R_rain.cpp`
- `src/Layers/xrRenderPC_R2/r2_R_render.cpp`
- `src/Layers/xrRenderPC_R3/r3_R_render.cpp`
- `src/Layers/xrRenderPC_R4/r4_R_render.cpp`

### 4. Task Scheduling and Console Controls

Upstream commits: `b671c70a3`, `3a0555423`

- Implement phase scheduling with `xr_task_group`.
- Give main, sun, rain, and light calculations explicit synchronization points.
- Ensure serial and parallel modes execute the same calculation functions.
- Add:
  - `r2_mt_calculate`, range `0..1`.
  - `r2_mt_render`, range `0..1`, initially unused.
- Keep `r2_mt` controlling the existing HOM and detail calculation behavior.
- Default the new calculation option to disabled until stabilization is complete.

### 5. Context-Safe Visibility and Deduplication

Upstream commit: `c946b53d3`

- Retain Monolith's per-manager `m_static_seen` instead of copying OpenXRay's visual marker arrays unless profiling demonstrates a need.
- Audit shared `vis_data::hom_frame` and `hom_tested` writes from concurrent passes.
- Use pass-local copies or narrow synchronization where visibility metadata is shared.
- Verify that one pass cannot suppress a visual in another context.
- Preserve Monolith's multi-frustum static deduplication.

### 6. Parallel Sun Cascade Gathering

Upstream commit: `93f691340`

- Calculate cascade transforms sequentially where ray chaining requires ordering.
- Allocate one context per cascade.
- Gather cascade geometry concurrently.
- Wait before the first cascade is submitted.
- Render and release contexts in the original near, middle, and far order.
- Preserve grass shadows, sunshafts, min/max shadow maps, and SSFX cascade sizes.

### 7. Main Render Phase and Gather Template

Upstream commits: `33c1b0304`, `66b4ba55e`

- Add a dedicated main calculation phase using the immediate context.
- Capture static, dynamic, HUD, cam-attached, light, wallmark, emissive, water, scope, transparent, and distortion queues.
- Preserve the upstream disabled template for inner static-geometry parallelization.
- Do not enable multiple workers writing into one graph's queue containers.
- Consider worker-partitioned queues only as a later optimization.

### 8. Renderable Synchronization

Upstream commits: `69de1b004`, `813d3c1aa`

- Audit render-time mutation in:
  - HUD manager.
  - Actor and inventory rendering.
  - Weapons and shooting objects.
  - Particles and particle groups.
  - Crow and monster special rendering.
  - Script attachments.
- Reuse Monolith's existing UI and particle locks.
- Add only narrowly scoped locks around mutable state used by parallel calculation.
- Avoid holding locks during GPU submission.

### 9. Remove Secondary Scene Traversals

Upstream commit: `51326e9dd`

- Ensure the main calculation captures all queues required later in the frame.
- Remove redundant traversal for transparent and distortion rendering.
- Verify Monolith-specific queues:
  - Static and dynamic sorted geometry.
  - HUD and cam-attached sorted geometry.
  - Distortion.
  - Emissive and bloom emissive.
  - Water and water SSR.
  - Scope geometry.
  - Wallmarks.

### 10. Batched Shadow-Light Calculation

Upstream commits: `e5c5b8bfb`, `ef6b175c0`

- Separate shadow-light visibility, packing, gathering, and rendering.
- Allocate pooled graph contexts for shadowed lights.
- Gather lights concurrently in batches limited by available contexts.
- Wait and submit shadows in shadow-map packing order.
- Release every context after submission.
- Preserve:
  - Omnipart visibility behavior.
  - Decorative lights.
  - Cached static light geometry.
  - Dynamic ignore objects.
  - Grass shadows.
  - Volumetric lights.
  - HUD light transforms.
- Remove `light::GMLight` only after the pooled path is complete.

### 11. Menu and Lifecycle Separation

Upstream commit: `4284a1b10`

- Keep menu rendering independent from world calculation.
- Preserve save screenshots, post-process UI, ReShade integration, and dialog rendering.
- On level unload, device reset, renderer destruction, and first frame after reset:
  - Wait for renderer calculation tasks.
  - Release all leased contexts.
  - Clear transient queues.
  - Reset phase state.

### 12. Stabilization and Final Pooling

Upstream commits: `378f88f79`, `e356c4df7`, `ec568d4d7`, `5bb0694e8`

- Replace embedded `GMCascade` and `GMRainWet` instances with pooled contexts.
- Complete pooled context ownership for lights.
- Reset all graph inputs, masks, vectors, references, and debug state between leases.
- Add debug assertions for render-thread-only GPU operations.
- Compile every supported renderer configuration.
- Keep one adapted local commit corresponding to every upstream commit.
- Record explicit no-op commits when Monolith already contains equivalent behavior.

## Suggested Local Commit Structure

Follow the upstream order strictly:

1. Port or adapt one upstream commit.
2. Build the affected renderer configurations.
3. Run a focused runtime test when the commit changes behavior.
4. Commit with the upstream hash in the message.
5. Continue to the next upstream commit only after the current stage is stable.

Example:

```text
render: move phase state into dsgraph contexts

Adapt OpenXRay/xray-16@543b7e6b7 for Monolith's IDSGraphManager API.
```

## Verification Matrix

### Builds

- `VerifiedDX9`
- `DX10`
- `VerifiedDX11`
- `VerifiedDX11ASAN`
- `VerifiedDX8` after shared interface changes
- Release DX9, DX10, and DX11 before enabling the feature by default

### Runtime Scenarios

- `r2_mt_calculate 0` and `1`.
- Indoor and outdoor levels.
- Static and moving camera.
- Rain start, stop, and weather transition.
- Sunshafts enabled and disabled.
- Many shadowed point and spot lights.
- Omnipart lights.
- Volumetric and decorative lights.
- Grass shadows from sun and local lights.
- HUD weapons, scopes, binoculars, and cam-attached objects.
- Dense particles and particle-group creation/destruction.
- Second viewport and PDA rendering.
- Main menu and save screenshot.
- Level unload and reload.
- `vid_restart`.
- Alt-tab and shutdown.

### Correctness Checks

- Compare serial and parallel queue sizes by category.
- Compare visible, pending, and rendered light counts.
- Compare static and dynamic geometry counts.
- Capture screenshots from identical camera positions.
- Verify stable submission ordering.
- Verify no cross-context queue writes.
- Verify no GPU API calls occur on worker threads.
- Verify all tasks finish before context reset or resource destruction.

### Performance Checks

- Profile main scene gathering.
- Profile rain gathering.
- Profile each sun cascade separately.
- Profile shadow-light batches.
- Track task wait time on the render thread.
- Track context-pool utilization and forced batch flushes.
- Acceptance requires reduced CPU calculation wall time without increased frame-time spikes or changed rendering output.

## Out of Scope

- Deferred Direct3D command-list recording and execution.
- Parallel writes into a single dsgraph's queue containers.
- Replacing PPL with OpenXRay's task scheduler.
- Unrelated renderer refactors.
- Enabling `r2_mt_render`.

