# OpenXRay PR #1322 Phase 3 Progress

Phase: `6731314fe` - `Old and new sun code are separated`

Status: partially implemented locally; helper extraction ported, old/new file split intentionally skipped.

## Upstream Scope

This commit separates OpenXRay's mixed sun implementation into:

- `render_phase_sun.cpp`
- `render_phase_sun_old.cpp`

It also moves shared sun helpers into `r2_R_sun_support.h`.

## Local Decision

Our repo already has the active/new sun path in shared `src/Layers/xrRender/R_sun.cpp`.

We still do not have:

- `render_sun_old`
- `r_sun_old`
- `oldshadowcascades`

So the old/new file split was intentionally not ported. Adding it now would introduce an unused second sun implementation and more project churn.

## Local Implementation

Ported helper extraction:

- moved `tweak_COP_initial_offs` into `src/Layers/xrRender/R_sun_support.h`
- moved sun frustum `corners` into `namespace sun`
- moved sun frustum `facetable` into `namespace sun`
- moved `wform(Fmatrix&, const Fvector3&)` into `R_sun_support.h` as an inline helper
- updated `src/Layers/xrRender/R_sun.cpp` to use `sun::corners` and `sun::facetable`

The `wform` signature intentionally remains non-const on the matrix argument because R3/R4 rain code declares and uses that exact helper shape.

## Intentionally Skipped

- no `render_phase_sun.cpp` rename
- no `render_phase_sun_old.cpp`
- no `r_sun_old`
- no `oldshadowcascades`
- no project-file split for old/new sun files

## Validation

Source checks performed:

- confirmed `R_sun.cpp` no longer owns local sun `corners`, `facetable`, or `wform`
- confirmed `R_sun.cpp` uses `sun::corners` and `sun::facetable`
- confirmed R3/R4 rain declarations still match `wform(Fmatrix&, const Fvector3&)`
- ran `git diff --check`

No compile was run.

