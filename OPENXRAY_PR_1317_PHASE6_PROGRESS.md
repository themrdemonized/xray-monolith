# OpenXRay PR #1317 Phase 6 Progress

## Status

Phase 6, **Parallel Sun Cascade Gathering**, is implemented in the current
working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `93f691340` (`Parallel cascades calculation`)

## Calculation Split

Sun calculation now has two explicit stages:

1. Cascade transforms, culling frustums, and chained rays are calculated
   sequentially with `calculate_sun_cascade()`.
2. Each prepared cascade traverses and captures geometry through its own
   pooled `CDSGraphManager`.

The first stage remains ordered because a cascade writes the rays consumed by
the following cascade. The second stage has no cascade-to-cascade dependency.

## Parallel Gathering

When `r2_mt_calculate` is enabled, the three gather operations run through
`xr_parallel_for`. Each operation uses the matching graph context:

- `ContextSunCascade0`
- `ContextSunCascade1`
- `ContextSunCascade2`

When multithreaded calculation is disabled, the same gather body runs
serially. This keeps serial and parallel modes on the same code path.

The existing outer `sun_calculate_task` owns the full calculation. Its
completion therefore also represents completion of all nested cascade
gathers.

## Submission And Lifetime

`render_sun_cascades()` waits for `sun_calculate_task` before accessing the
prepared graphs. It then:

- Submits near, middle, and far cascades in their original order.
- Releases the three graph contexts only after all submissions complete.
- Clears `m_sun_pending` after release.

Discard and reset paths continue to wait for calculation before releasing
pending contexts.

## Preserved Behavior

The parallel split does not change:

- Cascade sizes from `ps_ssfx_shadow_cascades`.
- Chained-ray and sunshaft reset behavior.
- Grass-shadow rendering.
- Transparent shadow submission.
- Min/max shadow-map generation.
- Near, middle, and far accumulation order.
- GPU submission, which remains on the render thread.

## Deliberate Stage Boundary

This phase does not add renderable-level locking. Dynamic objects may be
visited by multiple cascade gathers, as in the upstream commit. Narrow
renderable synchronization remains assigned to Phase 8.

This phase also does not create DX11 deferred contexts or command lists. The
parallel work is CPU scene gathering for R2, R3, and R4.

## Source Verification

Completed source-level checks:

- Cascade transform calculation remains sequential.
- Only traversal and graph capture run in `xr_parallel_for`.
- Every gather uses a distinct allocated graph context.
- Serial mode invokes the same gather body.
- Rendering waits before the first cascade submission.
- Submission and context release remain near-to-far.
- Feature-specific render paths are unchanged.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
