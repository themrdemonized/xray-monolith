# OpenXRay PR #1317 Phase 9 Progress

## Status

Phase 9, **Remove Secondary Scene Traversals**, is implemented in the current
working tree.

Upstream reference:

- PR: `OpenXRay/xray-16#1317`
- `51326e9dd` (`Get rid of secondary scene traversal for transparents and distortion`)

## Upstream Behavior

Upstream changed the main gather to capture both shader priorities and
distortion in one camera traversal. Its later stabilization commit then removed
the obsolete traversal from `render_forward()`.

## Monolith Adaptation

This repository had already removed the physical late camera traversal during
Phase 3. `render_forward()` only consumes queues from `GMBase`.

The immediate graph contexts for R2, R3, and R4 are already configured with:

- Deferred priority 0.
- Forward priority 1.
- Wallmarks.
- Normal-phase gathering.

Distortion is also inserted independently of the mutable `o.distortion` flag.
That behavior predates this phase in commit `dd427ebf9`, so the main gather
already captures distortion alongside opaque and forward geometry.

The stale per-frame and render-stage writes to `o.distortion` were removed.
Distortion availability remains controlled by `o.distortion_enabled` when the
combine stage decides whether to render the populated distortion queues.

## Queue Coverage

The single main gather populates queues consumed later for:

- Static and dynamic priorities 0 and 1.
- Static, dynamic, HUD, and camera-attached sorted geometry.
- Distortion.
- Emissive and R4 bloom-emissive rendering.
- Wallmarks.
- R4 water and water SSR.
- R4 scope geometry.

No extra camera traversal is required for these queues.

## Traversals Retained

The remaining traversals have different visibility volumes and are not
secondary main-scene traversals:

- Sun cascade shadow frustums.
- Rain wet-surface shadow frustum.
- Per-light shadow frustums.
- R1-specific light shadow paths.

They must remain until their respective pipeline phases are changed.

## Source Verification

- `render_forward()` for R2, R3, and R4 only consumes the main graph.
- Main graph masks include priorities 0 and 1 plus wallmarks.
- Distortion queues are populated during normal graph insertion.
- Combine stages consume distortion using `o.distortion_enabled`.
- Specialized Monolith queues retain their existing consumers.
- No secondary camera-frustum traversal remains in deferred render-forward
  paths.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
