# OpenXRay PR #1322 Phase 2 Progress

Phase: `91f53cf92` - `Cascades computations simplified`

Status: implemented locally.

## Upstream Scope

This commit simplifies the new sun cascade calculation by moving frame-invariant data out of the per-cascade loop:

- inverse full transform
- sun light basis
- light top-plane distance
- viewport transform and inverse
- unused `proj_view` block

## Local Implementation

Our repo keeps the shared `src/Layers/xrRender/R_sun.cpp` sun implementation instead of OpenXRay's R2-only `render_sun` class layout.

Implemented adaptation:

- added `sun::cascade_frame` in `src/Layers/xrRender/r_sun_cascades.h`
- changed `calculate_sun_cascade` declarations in R2/R3/R4 headers to accept the frame data
- changed `CRender::calculate_sun_cascades` to compute frame-level sun data once
- changed `CRender::calculate_sun_cascade` to reuse that frame data
- switched inverse view-projection input to `Device.mInvFullTransform`
- made `wform` accept `const Fmatrix&`
- removed the unused `proj_view` block
- changed the cascade cuboid from static local state to per-call local state

## Intentionally Preserved

- existing `CDSGraphManagerPool` flow from PR #1317
- existing serial cascade calculation followed by optional parallel gather
- existing `Lights.sun_adapted` usage
- existing `ps_ssfx_shadow_cascades` sizing
- existing `D3DXMatrixOrthoOffCenterLH` projection range behavior

## Validation

Source checks performed:

- confirmed `calculate_sun_cascade` call sites use the new frame argument
- confirmed stale per-cascade inverse view-projection rebuild was removed
- confirmed stale `proj_view` block was removed
- ran `git diff --check`

No compile was run.

