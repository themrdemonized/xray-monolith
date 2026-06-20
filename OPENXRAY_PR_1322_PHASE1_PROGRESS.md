# OpenXRay PR #1322 Phase 1 Progress

Phase: `9ae99a4b6` - `Some leftovers and GL sun code alignment to R4`

Status: complete locally; no code changes required.

## Upstream Scope

This commit changes:

- GL direct sun accumulation old-sun reference
- GL cascade direct accumulation directional-light index
- GL sun setup/alignment with R4
- R4 old direct accumulation old-sun reference

## Local Audit Result

Our repo has no GL renderer path for this port, so the GL changes are not applicable.

Our repo also does not have:

- `oldshadowcascades`
- `r_sun_old`
- `render_sun_old`

Therefore the upstream `RImplementation.r_sun_old.sun` changes are not applicable. The local old/direct path should continue using `Lights.sun_adapted`.

## Cascade Accumulation Check

The relevant cascade direct accumulation paths are already using the cascade index:

- `src/Layers/xrRenderPC_R2/r2_rendertarget_accum_direct.cpp`: `fuckingsun->X.D[sub_phase].combine`
- `src/Layers/xrRenderPC_R3/r3_rendertarget_accum_direct.cpp`: `fuckingsun->X.D[sub_phase].combine`
- `src/Layers/xrRenderPC_R4/r4_rendertarget_accum_direct.cpp`: `fuckingsun->X.D[sub_phase].combine`

Remaining `X.D[0].combine` usages are in non-cascade direct/fallback paths and were left unchanged.

## Validation

Code search performed:

- checked `r2_rendertarget_accum_direct.cpp`
- checked `r3_rendertarget_accum_direct.cpp`
- checked `r4_rendertarget_accum_direct.cpp`
- confirmed no local `oldshadowcascades`, `r_sun_old`, or `render_sun_old`

No compile was run.

