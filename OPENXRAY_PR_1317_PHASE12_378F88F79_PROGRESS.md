# OpenXRay PR #1317 Phase 12.1 Progress

## Status

Upstream commit `378f88f79` (`Stabilization commit`) is adapted in the current
working tree.

This is not the pooled-context commit yet. It is a stabilization pass between
menu separation and final pooling.

## What Upstream Does

The upstream commit groups several fixes:

- Turns `light::svis` into a three-entry array, one entry per shadow graph
  context.
- Stores the shadow-visibility context id inside `smapvis`, so feedback calls
  no longer pass a context id explicitly.
- Invalidates, flushes, and resets all three `svis` entries per light.
- Allocates rain and sun graph contexts only when the corresponding calculation
  is active.
- Removes the obsolete menu-PP branch from world `Render()`.
- Cleans graph contexts on the first frame after reset.
- Moves rain context release before rain accumulation.
- Avoids rendering empty shadow maps for local lights.
- Removes an obsolete secondary scene traversal from `render_forward()`.
- Adds particle manager locking and fixes a particle action unlock ordering
  issue.

## Monolith Mapping

Applied:

- Removed the menu-PP fallback from R2, R3, and R4 world `Render()`. After
  Phase 11, menu rendering enters through `RenderMenu()`, and world rendering
  only needs the existing `CanSkipSceneRendering()` early exit.
- Moved R3/R4 rain graph context release to happen immediately after rain
  shadow-map rendering and before rain accumulation.

Already covered:

- Sun contexts are allocated only when `m_sun_pending` is set by active sun
  calculation.
- Rain context is allocated only when dynamic wet-surface calculation is
  actually pending.
- First-frame-after-reset handling already calls `discard_calculations()`,
  waits for calculation tasks, releases pending contexts, clears the main graph,
  and resets light moving-frame counters.
- Local-light shadow-map rendering is already gated on actual shadow geometry.
- `render_forward()` already consumes the existing graph and no longer performs
  a secondary traversal.
- The particle manager already uses guarded shared maps and intrusive pointers,
  so the upstream vector-level lock does not apply.

Not applicable:

- Monolith does not carry upstream `light_smapvis.*` or active `light::svis`
  usage in the adapted shadow-light path, so the per-context `svis[3]` change
  is recorded as a no-op for this repo.
- Monolith's `ParticleActions` type no longer has the upstream `pa_lock` /
  `m_bLocked` unlock path.

## Verification

- R2, R3, and R4 world render paths no longer call `RenderMenu()` directly.
- R3/R4 rain still verifies `m_rain_pending`, waits for rain calculation, uses
  the auxiliary context for shadow-map rendering, and clears `m_rain_pending`
  after accumulation.
- No pooled-context changes from `e356c4df7` were introduced in this step.
- Compilation was intentionally not performed.
