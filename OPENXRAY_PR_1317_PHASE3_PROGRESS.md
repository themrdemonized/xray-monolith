# OpenXRay PR #1317 Phase 3 Progress

## Status

Phase 3, **Separate Main, Rain, and Sun Calculation**, is implemented in the
current working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `5ee5df4fe` (`Separate rain calculation`)
- `d7b055e3d` (`Moved main scene geometry traversal into calculate phase`)
- `1db605ca9` (`Decoupled sun rendering`)

The implementation follows the upstream calculation/submission split while
adapting ownership to Monolith's `CDSGraphManagerPool` and existing
`xr_task_group` members.

The split is intentionally renderer-agnostic CPU groundwork. R2 and R3 keep
their immediate GPU submission paths; only a later R4/DX11 implementation may
attach deferred device contexts and command lists to render phases.

Current dsgraph render functions still use global `RCache`. This is expected
for Phase 3. Before R4 command recording is enabled, the later PR must pass a
selected `CBackend&` through dsgraph and visual rendering, while keeping R2 and
R3 bound to their single immediate backend.

## Main Scene Calculation

R2, R3, and R4 now gather the main scene in `CRender::Calculate()`:

- Build `ViewBase`.
- Run HOM visibility preparation.
- Traverse the main sector graph.
- Capture static geometry.
- Capture dynamic geometry.
- Capture HUD geometry.

The renderer-specific `Render()` functions now consume those prepared queues
without repeating scene traversal or queue capture.

Menu rendering, missing-world frames, skipped scene rendering, and the first
frame after a device reset remain excluded from world calculation.

## Sun Calculation

Sun cascade work is split into two stages:

- `calculate_sun_cascades()` leases the three dedicated cascade contexts,
  computes cascade transforms and culling volumes, traverses sectors, and
  captures shadow geometry.
- `render_sun_cascades()` submits shadow maps and lighting in near, middle,
  and far order, then releases all three contexts.

`light::X.D` now contains three directional-data slots. Sun cascade indices
match `SE_SUN_NEAR`, `SE_SUN_MIDDLE`, and `SE_SUN_FAR`, so calculation stores
each cascade transform independently and accumulation reads the matching slot.
Rain and legacy single-directional paths use slot zero.

All GPU submission and `RCache` operations remain in the render stage.
Cascade calculation remains sequential because the current ray chain feeds
each cascade into the next one. Parallel cascade gathering is reserved for
Phase 6 and upstream commit `93f691340`.

## Rain Calculation

R3 and R4 rain work is split into:

- `calculate_rain()`: rain-light setup, culling-volume construction, sector
  traversal, static shadow geometry capture, and final rain transform.
- `render_rain()`: shadow-map submission, transform restoration, and wet
  surface drawing.

`CRender::Calculate()` leases `ContextAuxiliary` and schedules
`calculate_rain()` on `rain_calculate_task`. The render thread continues
through early main-scene submission and waits for that task only when it
reaches the rain pass.

The rain worker does not access `Target`, `RCache`, `HW`, device contexts, or
GPU resources. It only uses CPU-side D3DX matrix math. Debug-plane submission
was removed from the worker path because it mutates renderer target state.

Rain is launched after main and sun CPU gathering. This provides useful
overlap with GPU submission without introducing concurrent main/sun scene
gathering before the visibility and renderable synchronization stages are
implemented.

## Context Lifetime

Prepared work is tracked with:

- `m_sun_calculated`
- `m_rain_calculation_pending`

`discard_calculations()` waits for pending rain work, releases every leased
worker context, and clears transient immediate-context queues. It is used by:

- Render early-return paths.
- Device reset.
- Level unload.
- Renderer destruction.

Normal submission releases rain and sun contexts immediately after their
prepared queues are consumed. Assertions prevent a new calculation frame from
starting while work from the previous frame is still pending.

## Deliberate Stage Boundary

This phase does not yet:

- Run main gathering on a task group.
- Run sun cascades concurrently.
- Add `r2_mt_calculate` or `r2_mt_render`.
- Parallelize static and dynamic main gathering.
- Add the later renderable and visibility synchronization changes.
- Create deferred device contexts or command lists. Those are not part of the
  graph pool and will be R4/DX11-only.

Those changes remain assigned to Phases 4 through 8, following the upstream
commit order.

## Source Verification

Completed source-level checks:

- Main traversal and static, dynamic, and HUD capture occur only in
  `CRender::Calculate()`.
- R2, R3, and R4 render loops consume the prepared main queues.
- Rain calculation uses `rain_calculate_task` and waits at the rain submission
  point.
- Rain worker code has no `Target`, `RCache`, `HW`, device-context, or GPU
  resource access.
- Sun calculation and submission use the same three retained pooled contexts.
- Early returns, device reset, level unload, and renderer destruction release
  pending contexts.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
