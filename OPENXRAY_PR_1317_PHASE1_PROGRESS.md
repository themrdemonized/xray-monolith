# OpenXRay PR #1317 Phase 1 Progress

## Status

Phase 1, **Phase-Local Rendering State**, is implemented in the current working tree.

Upstream reference:

- PR: `OpenXRay/xray-16#1317`
- Primary commit: `543b7e6b7` (`Access to current phase moved out of visual`)

The implementation follows the upstream intent while adapting it to Monolith's
`CDSGraphManager` and `IDSGraphManager*` render submission model.

Runtime observation: the rendered image is stable after the phase-state changes.

## Implemented

### Graph-Local Phase

- Added phase state to each `CDSGraphManager`.
- Added `IDSGraphManager::get_phase()`.
- Removed the global `IRender_interface::phase` member.
- Removed the obsolete `IRender_interface::active_phase()` API.
- Removed all global renderer phase assignments and reads.

The graph manager that captures and renders a queue now owns the phase associated
with that queue.

### Visual Rendering

Visual render entry points now receive an explicit phase:

```cpp
Render(float LOD, u32 phase)
```

This was propagated through:

- Basic, static, progressive, LOD, tree, skinned, and particle visuals.
- DX10/DX11 fluid visuals.
- Dsgraph sorted and regular render queues.
- Pixel calculator and R1 direct visual draws.

Fast shadow geometry is selected only when the supplied phase is `PHASE_SMAP`.

### Shader Selection

R1, R2, R3, and R4 shader selectors now receive phase explicitly:

```cpp
rimp_select_sh_static(visual, distance, phase)
rimp_select_sh_dynamic(visual, distance, phase)
```

Dsgraph construction passes its local phase into shader selection. Shader
selection no longer depends on global `RImplementation.phase`.

### Skeletal Motion Vectors

Skeletal rendering now uses the explicit visual phase when deciding whether to
upload previous-frame bone transforms. Normal rendering retains motion-vector
data, while shadow rendering uses the current transform array.

### Detail Rendering

Detail rendering now receives phase explicitly through:

- `CDetailManager::Render(u32 phase)`
- `CDetailManager::hw_Render(u32 phase, light* light)`
- Both DX9 and DX10/DX11 detail dump paths.

Phase sources:

| Detail pass | Phase source |
| --- | --- |
| Main scene | `GMBase.get_phase()` |
| Sun cascade shadow | `GMCascade.get_phase()` |
| Shadowed spot light | `GMLight.get_phase()` |

Shadow-map details continue to skip the still-detail variant and preserve
visibility lists where required by the existing grass-shadow behavior.

### Actor Rendering

First-person body, legs, attachments, and actor-shadow decisions now inspect the
phase of the supplied `IDSGraphManager`.

This removes the previous race-prone dependency on a renderer-global active
phase while preserving Monolith's explicit graph-manager propagation.

## Phase Mapping

The current graph phase assignments match OpenXRay's R2+ context behavior:

| Context | Phase |
| --- | --- |
| Main scene (`GMBase`) | `PHASE_NORMAL` |
| Shadowed spot light (`GMLight`, R2+) | `PHASE_SMAP` |
| Sun cascade (`GMCascade`) | `PHASE_SMAP` |
| Rain shadow map (`GMRainWet`) | `PHASE_SMAP` |
| R1 point-light graph | `PHASE_POINT` |
| R1 spot-light graph | `PHASE_SPOT` |

R1 `LightShadows` and `LightProjector` direct visual draws use
`PHASE_NORMAL`. Although these paths generate shadow textures, upstream
`543b7e6b7` effectively passed `use_fast_geo = false` in these calls. Using
`PHASE_SMAP` would incorrectly change visual geometry selection.

## R1 Adaptations

- R1 point and spot graph managers receive `PHASE_POINT` and `PHASE_SPOT`
  explicitly before capture.
- Each R1 light owns its `GMLight`, so the light phase is intentionally not
  restored to `PHASE_NORMAL` after rendering. The phase remains valid for any
  retained queues and is refreshed before the next capture. If a light changes
  type, its next point or spot submission updates the graph phase accordingly.
- `GMBase` is a separate graph and remains `PHASE_NORMAL`; persistent light
  phase therefore cannot leak into main-scene rendering.
- The R1 dynamic-light position binder derives point-versus-spot behavior from
  the active light type rather than global renderer phase.
- R1 direct shadow and projector draws explicitly preserve normal visual
  geometry behavior.

## Source Verification

Completed source-level checks:

- No remaining `RImplementation.phase` references.
- No remaining `active_phase()` references.
- No remaining renderer-global `phase = PHASE_*` assignments.
- Visual render declarations and discovered call sites use the explicit phase.
- Detail render declarations and call sites agree.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being handled
separately by the repository owner.

## Current Scope

This completes Stage 1 from `OPENXRAY_PR_1317_IMPLEMENTATION_PLAN.md`.

It does not yet implement:

- The pooled `CDSGraphManager` context system.
- Context allocation, reset, release, or leak checks.
- Separate main, sun, rain, or light calculation tasks.
- Parallel static and dynamic scene gathering.
- Batched light calculation.
- Command-list recording.

The next planned stage is **Context Pool Foundation**, based on upstream commits
`740af82e5` and `11162b5cf`.
