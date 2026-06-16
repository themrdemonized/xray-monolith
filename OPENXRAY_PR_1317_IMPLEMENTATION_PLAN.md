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
- Add `r2_mt_calculate` for the CPU calculation path.
- Keep the upstream `r2_mt_render` compatibility control R4-only and dormant
  in this PR; R2 and R3 must not acquire command-list state.
- Preserve Monolith-specific SSFX, scope, water, cam-attached, second viewport, and render-queue behavior.
- Replace embedded per-light and per-cascade graph managers only after pooled contexts are operational.

## CPU And GPU Context Boundary

Monolith has two distinct context concepts that must remain separate:

- `CDSGraphManagerPool` owns CPU-side scene-gathering state and is valid for
  R2, R3, and R4.
- Deferred device contexts, backend caches, and command lists are a DX11/R4
  feature and must not be stored in `CDSGraphManager` or
  `CDSGraphManagerPool`.

Use `CDSGraphManagerPool::GraphContextID` only for CPU graph slots. A future
command-list implementation must introduce a separately named R4-only backend
or command-context ID.

Guard rules for the later command-list work:

- Deferred-context, command-list, and other DX11 API code uses
  `#if defined(USE_DX11)`. In the current build matrix this also identifies
  R4, so combining it with `RENDER == R_R4` is redundant.
- Use `#if RENDER == R_R4` only for renderer-generation behavior that does not
  reference DX11 API types and is compiled where `RENDER` is already defined.
- Files compiled only by `xrRenderPC_R4` may rely on their module boundary,
  but DX11 API types should still be guarded explicitly.
- Do not use `RENDER` to guard members in `HW.h`; renderer PCH files currently
  include `HW.h` before defining `RENDER`.
- R2 and R3 retain CPU multithreaded calculation but always submit through
  their existing immediate rendering path.

### Subsequent R4 Command-List Prerequisites

The later deferred-context PR must not attach a D3D context directly to a
`CDSGraphManager`. It should first:

1. Pass a `CBackend&` through dsgraph render functions and visual render calls.
   R2 and R3 always pass the existing immediate backend; R4 may select an
   immediate or deferred backend.
2. Remove direct `HW.pContext` access from backend runtime, state-manager,
   constant-buffer, texture-binding, and render-target operations. Route those
   calls through the selected R4 backend context.
3. Give every R4 deferred backend independent mutable state:
   - State-manager tracking.
   - Shader-resource and sampler tracking.
   - Constant caches and mapped constant-buffer state.
   - Transform, tree, hemi, and object state.
   - Dynamic vertex and index stream ownership or explicitly synchronized
     allocation.
4. Keep immutable D3D state-object caches shared only when their lookup and
   creation paths are thread-safe.
5. Finish command lists on worker contexts and execute them only on the R4
   immediate context, in the original pass order.
6. Keep resource creation, readback, immediate-only queries, and unsupported
   deferred-context operations off worker recording threads.

The relevant OpenXRay follow-up sequence includes removal of global `RCache`,
removal of direct D3D11 context access, render-task introduction, backend
separation, and only then parallel sun/rain command recording.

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

- Introduce a CPU-only `CDSGraphManager` context pool for R2, R3, and R4.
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
- Split rain calculations from rain GPU submission, initially calculating
  synchronously until the explicit scheduling phase.
- Split cascade transform and scene-gather calculations from sun shadow-map rendering.
- Expand directional-light render data to three slots so near, middle, and far
  cascades retain independent transforms and viewport state.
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
  - `r2_mt_render`, range `0..1`, only for R4/DX11 compatibility and initially
    unused.
- Do not add render-recording state or command-list task groups to R2 or R3.
- Keep `r2_mt` controlling the existing HOM and detail calculation behavior.
- Default the new calculation option to disabled until stabilization is complete.

### 5. Context-Safe Visibility and Deduplication

Upstream commit: `c946b53d3`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE5_PROGRESS.md`](OPENXRAY_PR_1317_PHASE5_PROGRESS.md).

- Retain Monolith's per-manager `m_static_seen` instead of copying OpenXRay's
  `vis.marker[context_id]` array.
- Verify that each pooled graph manager owns and clears its own static
  insertion set, so one context cannot suppress another.
- Preserve Monolith's multi-frustum static deduplication.
- Leave `hom_frame` and `hom_tested` unchanged; upstream commit `c946b53d3`
  does not modify their behavior.

### 6. Parallel Sun Cascade Gathering

Upstream commit: `93f691340`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE6_PROGRESS.md`](OPENXRAY_PR_1317_PHASE6_PROGRESS.md).

- Calculate cascade transforms sequentially where ray chaining requires ordering.
- Allocate one context per cascade.
- Gather cascade geometry concurrently.
- Wait before the first cascade is submitted.
- Render and release contexts in the original near, middle, and far order.
- Preserve grass shadows, sunshafts, min/max shadow maps, and SSFX cascade sizes.

### 7. Main Render Phase and Gather Template

Upstream commits: `33c1b0304`, `66b4ba55e`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE7_PROGRESS.md`](OPENXRAY_PR_1317_PHASE7_PROGRESS.md).

- Add a dedicated main calculation phase using the immediate context.
- Capture static, dynamic, HUD, cam-attached, wallmark, emissive, water,
  scope, transparent, and distortion queues through the graph manager.
- Keep light capture after the OCCQ phase until the secondary light traversal
  is addressed in Phase 9.
- Preserve the upstream disabled template for inner static-geometry parallelization.
- Do not enable multiple workers writing into one graph's queue containers.
- Consider worker-partitioned queues only as a later optimization.

### 8. Renderable Synchronization

Upstream commits: `69de1b004`, `813d3c1aa`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE8_PROGRESS.md`](OPENXRAY_PR_1317_PHASE8_PROGRESS.md).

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

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE9_PROGRESS.md`](OPENXRAY_PR_1317_PHASE9_PROGRESS.md).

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

Upstream commit: `e5c5b8bfb`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE10_PROGRESS.md`](OPENXRAY_PR_1317_PHASE10_PROGRESS.md).

- Separate shadow-light visibility, packing, gathering, and rendering.
- Gather shadowed lights concurrently in fixed batches of up to three, matching
  the three shadow graph slots available at this point in the upstream series.
- Wait and submit shadows in shadow-map packing order.
- Reuse the existing fixed shadow context IDs for each completed batch.
- Preserve:
  - Omnipart visibility behavior.
  - Decorative lights.
  - Cached static light geometry.
  - Dynamic ignore objects.
  - Grass shadows.
  - Volumetric lights.
  - HUD light transforms.
- Do not introduce allocator-driven light context pooling in this phase.
- Defer `ef6b175c0` (`Proper lights pooling`) to Phase 12. It depends on
  `e356c4df7` (`Pooled contexts`) and replaces this fixed three-slot batching
  with leases from the completed context pool.

### 11. Menu Rendering Separation

Upstream commit: `4284a1b10`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE11_PROGRESS.md`](OPENXRAY_PR_1317_PHASE11_PROGRESS.md).

- Add `RenderMenu()` to the renderer interface and every renderer backend.
- Make `CMainMenu::OnRender()` call `RenderMenu()` directly without invoking
  world `Calculate()` or `Render()`.
- Keep deferred menu rendering in its existing dedicated full-screen path.
- Split R1 distortion setup and post-process combination so its menu path no
  longer depends on world rendering.
- Keep PP-UI distortion submission owned by `RenderMenu()` instead of the
  world combine pass.
- Preserve save screenshots, post-process UI, ReShade integration, and dialog
  rendering.
- Do not add lifecycle barriers in this phase. Commit `4284a1b10` does not
  change level unload, device reset, renderer destruction, or first-frame
  reset handling.

### 12. Stabilization and Final Pooling

Upstream commits: `378f88f79`, `e356c4df7`, `ec568d4d7`, `ef6b175c0`, `5bb0694e8`

Status: implemented. See
[`OPENXRAY_PR_1317_PHASE12_PROGRESS.md`](OPENXRAY_PR_1317_PHASE12_PROGRESS.md).
Commit `378f88f79` also has a detailed note in
[`OPENXRAY_PR_1317_PHASE12_378F88F79_PROGRESS.md`](OPENXRAY_PR_1317_PHASE12_378F88F79_PROGRESS.md).

- Replace embedded `GMCascade` and `GMRainWet` instances with pooled contexts.
- After `e356c4df7` establishes pooled contexts, adapt `ef6b175c0` to replace
  Phase 10's fixed three-slot light batches with allocator-driven context
  leases.
- Complete pooled context ownership for lights and release every lease after
  ordered shadow submission.
- Remove `light::GMLight` only after the pooled light path is complete.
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

- Deferred Direct3D command-list recording and execution. When implemented by
  the subsequent PR, this is R4/DX11-only.
- Parallel writes into a single dsgraph's queue containers.
- Replacing PPL with OpenXRay's task scheduler.
- Unrelated renderer refactors.
- Enabling `r2_mt_render` on R4, or exposing it as an effective option on R2
  and R3.

