# OpenXRay PR #1317 Phase 12 Progress

## Status

Phase 12, **Stabilization and Final Pooling**, is implemented in the current
working tree.

Upstream references:

- `378f88f79` (`Stabilization commit`)
- `e356c4df7` (`Pooled contexts`)
- `ec568d4d7` (`Build fixes and cosmetics`)
- `ef6b175c0` (`Proper lights pooling`)
- `5bb0694e8` (`Debug build fixed`)

Compilation was intentionally not performed.

## Context Pool

`CDSGraphManagerPool` now supports allocator-style worker leases in addition
to its existing named physical slots.

The physical slots remain:

- `ContextSunCascade0`
- `ContextSunCascade1`
- `ContextSunCascade2`
- `ContextAuxiliary`

Callers no longer assume a semantic meaning for those worker ids. They request
a free worker context, store the returned lease id, and release that same id
after ordered submission.

`reset_all()` now releases any still-allocated worker contexts before clearing
the immediate context, which matches the pooled lifetime model.

## Sun And Rain

Sun cascade calculation stores three leased context ids in
`m_sun_contexts`. Cascade gathering, rendering, discard, and final release all
use those stored ids.

R3/R4 rain stores its leased context id in `m_rain_context`. Rain releases the
graph context immediately after rain shadow-map rendering and before rain
accumulation.

The old embedded rain graph (`GMRainWet`) and cascade graph
(`sun::cascade::GMCascade`) are removed.

## Local Lights

Shadowed local lights now lease worker contexts from the pool instead of using
fixed sun-cascade ids.

The light path keeps the current Monolith behavior:

- Light calculation defaults to serial via `r2_mt_calculate_lights 0`.
- The experimental parallel path can fill all available worker contexts.
- If the pool is full, already queued lights are flushed before retrying.
- Static light cache transfer through `light::GMLight` is retained.

This adapts upstream `ef6b175c0` without removing `GMLight`; that cache remains
part of Monolith's current static-light behavior.

## Build-Fix Commits

`ec568d4d7` and `5bb0694e8` are mostly no-ops in this repo because the shared
renderer already uses `light::DirectionalDataCount` and does not carry
upstream `svis` arrays.

The matching debug fix was applied by using `RImplementation.Target` for the
sun debug plane call.

## Not Ported

The upstream `smapvis` changes are not applicable. Monolith does not have the
active `light_smapvis.*` path in this adapted renderer.

The upstream particle-manager locking changes are already represented by
Monolith's guarded shared maps and intrusive pointer ownership.

The upstream `R__NUM_*` engine macros were not introduced. Monolith keeps the
context-count constants local to `CDSGraphManagerPool` and continues to use
`light::DirectionalDataCount` for cascade count.

## Verification

- No remaining render path relies on fixed `ContextSunCascadeN` or
  `ContextAuxiliary` for phase ownership outside the pool implementation.
- Sun, rain, and local-light graph contexts are released through stored lease
  ids.
- Level unload, reset, destruction, and first-frame discard continue to call
  `discard_calculations()` before pool reset/destruction.
- `git diff --check` passes.
