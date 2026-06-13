# OpenXRay PR #1317 Phase 8 Progress

## Status

Phase 8, **Renderable Synchronization**, is implemented in the current working
tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `69de1b004` (`Some locks in game objects`)
- `813d3c1aa` (`Particles lock`)

## Frame Ordering

Normal `seqFrame` object processing completes before renderer calculation
starts. Locks are still required because main, rain, and sun graph gathering
can call the same renderable concurrently. The background bones task also
overlaps those gather tasks.

## Per-Renderable Synchronization

`IRenderable` now owns a render lock and exposes
`renderable_Render_safed()`. The synchronized entry:

1. Locks only the renderable being gathered.
2. Calculates its skeleton on demand when it has one.
3. Invokes its existing `renderable_Render()` implementation.

Dynamic scene gathering, HUD shadow rendering, active inventory items,
attachments, actor shadow attachments, and decorative light objects use this
synchronized entry. Different renderables remain free to gather concurrently.

`CalculateBonesThread()` takes the same renderable lock before calculating a
skeleton. Whichever path reaches an object first performs the current-frame
calculation; later calls return through the existing `UCalc_Time` fast path.

## Removed Broad Barrier

`CRender::Calculate()` no longer waits for the complete
`Device.calculate_bones_tasks` group before scheduling renderer calculation.
The previous barrier waited for every skeleton selected by the fog-distance
query, even when the current gather did not need it yet.

The device-level end-of-frame and shutdown waits remain unchanged so task
lifetime is still bounded.

## Additional Guards

- HUD first/last gathering is serialized because both paths touch shared HUD
  and current-view-entity state.
- Crow scheduler mutation uses the renderable lock, matching the upstream
  intent when scheduler work overlaps rendering.
- `CObject::MakeMeCrow()` uses the same lock.

## Existing Particle Protection

Monolith already protects particle-group updates and graph expansion with
`CParticleGroup::onframe_lock`. This covers the mutable item vectors that
upstream protected through its later particle-action lock, so no duplicate
particle lock was added.

## Submission Boundary

The renderable lock is held only during CPU-side graph gathering and skeleton
preparation. GPU submission occurs later from graph queues and continues to
use the skeleton's existing `UCalc_Mutex` where bone transforms are read.

## Source Verification

Completed source-level checks:

- The broad renderer-side bones wait is removed.
- Background and on-demand bone calculation share the renderable lock.
- Main, rain, and sun dynamic gathering use synchronized render callbacks.
- Direct HUD, nested inventory/attachment, and decorative-light callbacks use
  synchronized rendering.
- Existing particle-group locks remain in place.
- End-of-frame and shutdown task waits remain in place.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
