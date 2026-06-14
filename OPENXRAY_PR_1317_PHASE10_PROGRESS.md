# OpenXRay PR #1317 Phase 10 Progress

## Status

Phase 10, **Batched Shadow-Light Calculation**, is implemented in the current
working tree.

Upstream reference:

- PR: `OpenXRay/xray-16#1317`
- `e5c5b8bfb` (`Batched lights`)

## Fixed Three-Light Batches

Shadowed local lights are gathered in batches of up to three. Each batch uses
the three graph contexts currently assigned to sun cascades:

- `ContextSunCascade0`
- `ContextSunCascade1`
- `ContextSunCascade2`

The sun render path releases these contexts before local-light rendering
begins in R2, R3, and R4. A completed light batch also releases all contexts
before those slots are reused by the next batch.

This is the local equivalent of the three fixed shadow graph slots used by
upstream commit `e5c5b8bfb`. It is not allocator-driven context pooling.

## Calculation and Submission

When `mt_calculate` is enabled, each light in a batch gets a separate
calculation task and graph context. The task performs CPU-side work only:

- Decorative renderable callbacks.
- Light-frustum traversal.
- Static graph capture and `GMLight` cache updates.
- Dynamic graph capture with the light's ignored object.

The render thread waits for entries and submits them in their original
shadow-map packing order. Render-target changes, `RCache` state, graph drawing,
grass-shadow drawing, and accumulation remain on the render thread.

When `mt_calculate` is disabled, the same calculation path runs synchronously
and retains the same ordered submission behavior.

## Performance Adaptation

The initial port constructed three PPL task groups and retained three graph
contexts even when `mt_calculate` was disabled. It also scheduled a task for a
single-light remainder and immediately waited for it. Both differ materially
from the cost model of upstream's task scheduler.

The adapted path now:

- Uses a fixed stack batch instead of a dynamically allocated queue.
- Restores one-light-at-a-time calculation and rendering when
  `mt_calculate` is disabled.
- Uses `ContextAuxiliary` for that serial path, matching Phase 9.
- Reuses three independently waitable PPL task groups.
- Schedules tasks only when a batch contains at least two lights.
- Waits for each light immediately before submitting that light.
- Allows later light calculations to overlap rendering of earlier lights.

This keeps batching available for meaningful parallel work without charging
the serial or single-light paths for task scheduling.

`r2_mt_calculate_lights` controls light-batch parallelism independently within
the master `r2_mt_calculate` mode. It defaults to `0`, keeping Phase 9-style
light calculation serial while leaving other renderer calculation tasks
available. Setting it to `1` enables the experimental batched parallel path
for later profiling, but leads to 10-15% performance degradation which is needed
to be investigated later.

## Monolith Behavior Preserved

The adapted implementation retains:

- Omnipart visibility filtering and shadow-map atlas packing.
- Decorative-object-only shadow gathering.
- Per-light cached static graph data in `light::GMLight`.
- Dynamic `ignore_object` filtering.
- Deferred and forward/translucent shadow passes.
- Grass shadows.
- Volumetric-light retention when no regular shadow geometry is present.
- HUD light coordinate transforms and restoration.
- Existing light statistics and atlas-by-atlas accumulation.

Static queues are transferred from `GMLight` only while a light is submitted.
They are restored before the temporary graph context is released and cleared.

## Companion Hunks

The upstream commit also releases each sun graph context after cascade
submission. The local `render_sun_cascades()` path already releases all three
sun contexts after ordered cascade rendering, so no additional sun change was
needed.

The upstream `CGameObject::MakeMeCrow()` ordering change is applied to this
repository's equivalent `CObject::MakeMeCrow()`: the object is added to the
crow list before `Props.crow` records the completed operation.

## Deferred Work

This phase intentionally does not port `ef6b175c0` (`Proper lights pooling`).
That commit follows `e356c4df7` (`Pooled contexts`) upstream and belongs to
Phase 12.

Phase 12 will replace the fixed context IDs with allocator-provided leases and
can then reconsider the lifetime of `light::GMLight`.

## Source Verification

- Shadow-light calculation uses batches of no more than three entries.
- Every entry has a distinct graph context while its calculation is active.
- Submission follows the light queue and shadow-map packing order.
- There is no batch-wide calculation barrier before shadow submission.
- The serial path retains Phase 9 calculation/render locality.
- Light calculation defaults to the serial path.
- Single-light batches do not enter the task scheduler.
- GPU and render-target operations are outside calculation tasks.
- Cached static queues are restored before context release.
- All fixed contexts are released after each batch.
- R2, R3, and R4 render sun cascades before local lights.
- Sun cascade contexts are released after cascade submission.
- Crow registration is completed before its state flag is set.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
