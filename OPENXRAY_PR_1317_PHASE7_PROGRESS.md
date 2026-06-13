# OpenXRay PR #1317 Phase 7 Progress

## Status

Phase 7, **Main Render Phase and Gather Template**, is implemented in the
current working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `33c1b0304` (`Separate main render phase`)
- `66b4ba55e` (`A template for parallel static and dynamic geometry gathering`)

## Main Calculation

The dedicated `calculate_main()` task was already established by the earlier
task-scheduling work. It uses the permanent immediate graph context, traverses
the camera frustum, and completes before any renderer consumes the main graph.

Main queue gathering is now represented explicitly by
`CDSGraphManager::r_dsgraph_capture_main()`. It preserves the existing order:

1. Static geometry.
2. Dynamic renderables.
3. HUD and camera-attached renderables.

## Queue Coverage

This repository does not gather every render category through a separate
top-level function. Static, dynamic, and HUD insertion routes visuals into the
appropriate queues of the same `DynamicSceneRgraph`.

The main gather therefore populates:

- Static and dynamic pass queues.
- Sorted transparent queues.
- Distortion queues.
- Wallmark queues.
- Emissive queues.
- HUD and HUD-sorted queues.
- Camera-attached queues.
- R4 water and water-SSR queues.
- R4 scope queues.

The render stages continue to consume those queues in their established order.

## Light Capture Boundary

Light collection remains in each renderer after `Target->phase_occq()`.
`r_dsgraph_capture_lights()` exports visible lights into the global normal and
pending light packages, so moving it into the asynchronous main calculation
would change OCCQ ordering and introduce shared-package writes.

This exception is intentional. Removal or consolidation of the secondary
light traversal belongs to Phase 10, where shadow-light calculation and graph
ownership are addressed explicitly.

## Parallel Gather Template

The upstream inner static-geometry gather was committed as disabled code. It
cannot be enabled directly against this repository's graph manager because one
`CDSGraphManager` owns one mutable `DynamicSceneRgraph`.

Parallel workers would currently share:

- Pass and sorted queue vectors.
- HUD, distortion, emissive, water, scope, and wallmark queues.
- Static-visual deduplication state.
- Current render-object and traversal scratch state.

The manager records this boundary next to the serial main gather. A viable
future implementation requires one graph fragment per worker followed by a
deterministic merge into the main graph. Locking every insertion would largely
serialize the gather and could alter queue ordering.

## Source Verification

Completed source-level checks:

- `calculate_main()` uses the manager-owned main gather entry point.
- Main gathering remains on the permanent immediate graph context.
- Static, dynamic, and HUD capture order is unchanged.
- Specialized queues continue to be populated by existing insertion paths.
- Light capture remains after OCCQ.
- No multiple workers write into one `RGraph`.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
