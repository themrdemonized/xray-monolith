# OpenXRay PR #1317 Phase 4 Progress

## Status

Phase 4, **Task Scheduling and Console Controls**, is implemented in the
current working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `b671c70a3` (`Basic tasks`)
- `3a0555423` (`r2_mt_* console options`)

## Scheduling

The renderer now has explicit CPU calculation task groups for:

- Main scene gathering.
- Sun cascade gathering.
- Rain gathering in R3 and R4.

When `r2_mt_calculate` is disabled, `CRender::Calculate()` invokes the
calculation functions directly. When enabled, it schedules those same
functions on their task groups.

Synchronization happens at each consumer:

- Main rendering waits before consuming `GMBase`.
- Sun rendering waits before consuming cascade contexts.
- Rain rendering waits before consuming the auxiliary context.
- `discard_calculations()` joins all calculation tasks before clearing queues
  or releasing pooled contexts.

This allows sun and rain calculations to overlap main gathering and early main
rendering without changing their render submission order.

## Console Controls

- `r2_mt_calculate`, range `0..1`, default `0`.
- `r2_mt_render`, range `0..1`, default `0`, registered only for R4.

`r2_mt_render` is intentionally unused in this phase. It is reserved for the
later R4/DX11 deferred-context and command-list implementation.

The existing `r2_mt` option is unchanged and continues to control HOM and
detail calculation behavior.

## Boundaries

This phase does not create deferred device contexts or command lists. The
dsgraph pool remains CPU-only in R2, R3, and R4.

Parallel calculation remains opt-in because the later visibility and
renderable synchronization phases have not yet been implemented.

Shadow-light calculation is not split at this stage. Its task scheduling and
explicit synchronization belong to Phase 10, after the light gathering path
has separate calculation and submission stages.

## Source Verification

Completed source-level checks:

- Serial and parallel modes call the same calculation functions.
- Main, sun, and rain task waits exist at their consumer points.
- Early discard paths join tasks before releasing contexts.
- R2 and R3 do not register `r2_mt_render`.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
