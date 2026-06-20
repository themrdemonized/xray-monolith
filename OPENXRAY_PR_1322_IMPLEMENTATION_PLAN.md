# OpenXRay PR #1322 Port Plan

Upstream PR: https://github.com/OpenXRay/xray-16/pull/1322

Reference merge commit: `5612419801d986e45ac6727673d8202306dbcc71`

Theme: sun-render refactor after the command-list groundwork. This PR mainly separates old/new sun code in OpenXRay, simplifies cascade calculations, and cleans up accumulator leftovers.

## Upstream Commit Series

PR-local commits in chronological order:

1. `9ae99a4b6` - `Some leftovers and GL sun code alignment to R4`
2. `91f53cf92` - `Cascades computations simplified`
3. `6731314fe` - `Old and new sun code are separated`

## What Upstream Actually Does

### `9ae99a4b6` - Leftovers and GL/R4 Alignment

OpenXRay cleans up leftover sun references and aligns GL with R4:

- old direct accumulation reads from `RImplementation.r_sun_old.sun`
- cascade direct accumulation uses the directional-light cascade index instead of hardcoded `X.D[0]`
- GL sun code is aligned with the R4 path

Our repo has no GL target here, and our cascade accumulation already uses `X.D[sub_phase]`.

### `91f53cf92` - Cascade Computation Cleanup

The new sun path avoids recalculating frame-invariant data once per cascade.

Upstream changes include:

- use `Device.mInvFullTransform` instead of rebuilding and inverting the view-projection matrix
- compute the sun light basis once before the cascade loop
- compute the light top-plane distance once before the cascade loop
- compute viewport transform/inverse once before the cascade loop
- remove an unused `proj_view` block

This is the most directly useful part for our current code.

### `6731314fe` - Old/New Sun Split

OpenXRay splits the previous `r2_R_sun.cpp` implementation into two paths:

- `render_phase_sun_old.cpp`
- `render_phase_sun.cpp`

The old path already existed before this PR as `render_sun_old` inside `r2_R_sun.cpp`, with `r_sun_old` and `o.oldshadowcascades` already present in R2. This commit separates that existing old implementation into its own file, while the new path owns the refactored cascade renderer. `CRender::Calculate` chooses between them through `o.oldshadowcascades`.

It also moves shared sun helpers into `r2_R_sun_support.h`, including:

- cascade-related constants
- clip-space corner tables
- face index tables
- `wform`
- shared convex-volume helper code

## Do We Need This PR?

Yes, but not as a literal file split.

Our current renderer already represents the new sun path in shared code:

- `src/Layers/xrRender/R_sun.cpp`
- `src/Layers/xrRender/R_sun_support.h`
- `src/Layers/xrRender/r_sun_cascades.h`

We do not currently have OpenXRay's `r_sun_old`, `render_sun_old`, or `o.oldshadowcascades` model. Adding the old path now would add duplicate sun-rendering code without a current gameplay or stability need.

Recommended port scope:

- port shared helper extraction where it reduces duplication
- port cascade computation simplification
- verify accumulator leftovers are already handled
- defer the old-cascade compatibility path unless we explicitly need it later

## Local Architecture Notes

Our equivalents are not one-to-one with OpenXRay:

- OpenXRay `render_phase_sun.cpp` maps to our current `src/Layers/xrRender/R_sun.cpp`.
- OpenXRay `r2_R_sun_support.h` maps to our `src/Layers/xrRender/R_sun_support.h`.
- OpenXRay R2/R4 project split maps to our shared `xrRender` files compiled by R2/R3/R4 projects.
- OpenXRay `Lights.sun` / `r_sun_old.sun` maps to our adapted sun path through `Lights.sun_adapted`.
- OpenXRay old/new cascade selector `o.oldshadowcascades` has no local equivalent.

Because of that, the port should preserve our existing public renderer shape and avoid adding old/new sun classes unless we decide that old cascade compatibility is required.

## Implementation Phases

The phases below follow the PR-local commit order strictly. Each phase should be evaluated against our repo before porting, because our renderer already diverges from OpenXRay's exact R2/R4 file layout.

### 1. `9ae99a4b6` - Some Leftovers and GL Sun Code Alignment to R4

Status: complete locally; no code changes required.

Upstream change:

- updates old direct accumulation to read from `RImplementation.r_sun_old.sun`
- updates cascade direct accumulation to use the directional-light cascade index instead of hardcoded `X.D[0]`
- aligns GL sun code with R4
- adjusts GL new/old sun setup

Local relevance:

- mostly audit-only
- our repo has no GL target in this area
- our cascade accumulation is expected to already use `X.D[sub_phase]`
- our old direct `accum_direct` should remain on `Lights.sun_adapted`, because we are not adding `r_sun_old`

Local action:

- inspect:
  - `src/Layers/xrRenderPC_R2/r2_rendertarget_accum_direct.cpp`
  - `src/Layers/xrRenderPC_R3/r3_rendertarget_accum_direct.cpp`
  - `src/Layers/xrRenderPC_R4/r4_rendertarget_accum_direct.cpp`
- confirm cascade direct accumulation uses `X.D[sub_phase]`
- confirm no cascade path still uses hardcoded `X.D[0]`
- leave old direct `accum_direct` on `Lights.sun_adapted`
- do not introduce `RImplementation.r_sun_old.sun`

Decision for this commit:

- follow the indexing fix if any local hardcoded cascade usage remains
- skip GL-only changes
- skip old-sun reference changes unless optional old cascade mode is later implemented

Local result:

- R2 cascade direct accumulation already uses `fuckingsun->X.D[sub_phase].combine`
- R3 cascade direct accumulation already uses `fuckingsun->X.D[sub_phase].combine`
- R4 cascade direct accumulation already uses `fuckingsun->X.D[sub_phase].combine`
- remaining `X.D[0].combine` usages are in non-cascade direct/fallback paths
- no local `oldshadowcascades`, `r_sun_old`, or `render_sun_old` symbols exist

### 2. `91f53cf92` - Cascades Computations Simplified

Status: implemented locally.

Upstream change:

- simplifies the new sun cascade calculation
- uses `Device.mInvFullTransform` instead of rebuilding and inverting the view-projection matrix
- computes the sun light basis once before the cascade loop
- computes the light top-plane distance once before the cascade loop
- computes viewport transform/inverse once before the cascade loop
- removes an unused `proj_view` block

Local relevance:

- directly relevant
- our current `R_sun.cpp` still has several frame-invariant calculations inside `calculate_sun_cascade`
- this commit is the main functional cleanup we should port

Local action:

- update `CRender::calculate_sun_cascades` / `CRender::calculate_sun_cascade`
- compute `fullxform_inv` from `Device.mInvFullTransform`
- compute `mdir_View`, `L_dir`, `L_up`, `L_right`, and `L_pos` once per sun calculation
- compute the light top-plane distance once per sun calculation
- compute viewport transform and inverse once per sun calculation
- remove the unused `proj_view` block

Adaptation options:

- keep `calculate_sun_cascade(u32 cascade_index)` and pass a small frame-data struct into a private helper
- or move the cascade loop body into `calculate_sun_cascades`, closer to upstream

Preferred local approach:

- introduce a small local frame-data struct in `R_sun.cpp`
- keep the existing public/member method layout unless there is a strong reason to rename
- preserve `CDSGraphManagerPool` and existing per-cascade context handling from PR #1317

Preserve local behavior:

- `ps_ssfx_shadow_cascades`
- `light::DirectionalDataCount`
- `Lights.sun_adapted`
- `m_sun_pending`
- `mt_calculate` behavior

Decision for this commit:

- follow this commit closely, adapted to our shared `xrRender/R_sun.cpp`
- do not pull in old-sun split work while doing the math cleanup

Local result:

- `calculate_sun_cascades` now prepares one `sun::cascade_frame` per sun calculation
- `calculate_sun_cascade` receives the frame data instead of rebuilding it per cascade
- cascade calculation now uses `Device.mInvFullTransform`
- sun light basis, light top-plane distance, and viewport transform/inverse are computed once per sun calculation
- the unused `proj_view` block was removed
- per-cascade cuboid state is now local instead of static

### 3. `6731314fe` - Old and New Sun Code Are Separated

Status: partially implemented locally; helper extraction ported, old/new file split intentionally skipped.

Upstream change:

- splits the old mixed `r2_R_sun.cpp` into:
  - `render_phase_sun_old.cpp`
  - `render_phase_sun.cpp`
- keeps the already-existing `render_sun_old` path, but moves it into its own file
- keeps `o.oldshadowcascades` as the runtime selector
- moves shared helper data/functions into `r2_R_sun_support.h`
- updates project files to compile both old and new sun files
- updates `CRender::Calculate` so old cascades call `r_sun_old.calculate()` and new cascades call `r_sun.calculate()`

Local relevance:

- partially relevant
- our repo already has the new sun path in shared `src/Layers/xrRender/R_sun.cpp`
- our repo does not currently have `render_sun_old`, `r_sun_old`, or `o.oldshadowcascades`
- a literal file split would mostly add unused old-path code and project churn

Local action:

- audit:
  - `src/Layers/xrRender/R_sun.cpp`
  - `src/Layers/xrRender/R_sun_support.h`
  - `src/Layers/xrRender/R_sun_support.cpp`
  - `src/Layers/xrRender/r_sun_cascades.h`
  - `src/Layers/xrRender/R_calculate.cpp`
- port only the shared-helper extraction:
  - move reusable sun helpers from `R_sun.cpp` into `R_sun_support.h`
  - candidates: `tweak_COP_initial_offs`, clip-space `corners`, `facetable`, `wform`
  - place corner and face tables under namespace `sun`
  - prefer header-safe `constexpr`, `inline`, or `static inline` definitions
  - make `wform` accept `const Fmatrix&`
  - remove duplicate local statics from `R_sun.cpp`
  - do not add GL-only helpers
  - do not add `render_phase_sun_old.cpp` or `o.oldshadowcascades` in this phase

Decision for this commit:

- follow the helper extraction
- do not follow the old/new file split unless we later need old cascade compatibility
- keep `R_sun.cpp` as our local equivalent of upstream `render_phase_sun.cpp`

Local result:

- moved `tweak_COP_initial_offs` into `R_sun_support.h`
- moved sun frustum `corners` and `facetable` into `namespace sun` in `R_sun_support.h`
- moved `wform(Fmatrix&, const Fvector3&)` into `R_sun_support.h` as an inline helper
- updated `R_sun.cpp` to use `sun::corners` and `sun::facetable`
- preserved the original non-const `wform` signature used by rain code
- skipped `render_phase_sun_old.cpp`, `r_sun_old`, and `oldshadowcascades`

Deferred optional work from this commit:

- add a local `render_sun_old` equivalent
- add `o.oldshadowcascades`
- route `CRender::Calculate` between old and new sun paths
- route old direct accumulation to the old sun object
- add project entries for old/new sun files
- validate both paths independently

Only do this optional block if we discover a compatibility regression that requires the old cascade code.

## Cross-Commit Validation

These checks apply after all commit-ordered phases are evaluated:

- `rg "oldshadowcascades|r_sun_old|render_sun_old"` should remain empty unless optional old cascade mode is intentionally implemented
- `rg "X\\.D\\[0\\]\\.combine" src/Layers/xrRenderPC_R*` should not find cascade-path usage
- helper tables should have a single owner in `R_sun_support.h`

## Validation Checklist

User-side compile and runtime validation:

- R2, R3, and R4 compile
- `r2_sun on/off`
- `mt_calculate 0/1`
- different `ps_ssfx_shadow_cascades` values
- sunshafts enabled/disabled
- stable image when rotating camera across cascade boundaries
- no shadow flicker on HUD model
- no regression in rain or main render gather from PR #1317
- no device destroy/resource leak warnings after level reload

Code checks:

- `rg "oldshadowcascades|r_sun_old|render_sun_old"` should remain empty unless optional old cascade mode is intentionally implemented
- `rg "X\\.D\\[0\\]\\.combine" src/Layers/xrRenderPC_R*` should not find cascade-path usage
- helper tables should have a single owner in `R_sun_support.h`

## Risk Notes

- The useful optimization in this PR is small but touches fragile shadow math. Keep edits narrow and compare visuals carefully.
- Replacing computed inverse view-projection with `Device.mInvFullTransform` assumes it is valid at the same point in the frame. This matches upstream, but it should be visually checked around FOV changes and camera transitions.
- Moving constants to `R_sun_support.h` must avoid duplicate symbols across R2/R3/R4 projects. Prefer header-safe `constexpr`, `inline`, or `static inline` definitions.
- Do not introduce the old sun path unless we need it. It increases maintenance cost and complicates the already-stable PR #1317 command-list groundwork.

## Completion Criteria

The PR #1322 port is complete when:

- sun helper extraction is done without duplicate definitions
- cascade calculation uses frame-level precomputed data instead of per-cascade recomputation
- accumulator paths are verified against upstream leftovers
- R2/R3/R4 compile for the user
- image remains stable in normal and sun-heavy scenes
