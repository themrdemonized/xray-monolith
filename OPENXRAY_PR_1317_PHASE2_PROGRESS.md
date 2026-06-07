# OpenXRay PR #1317 Phase 2 Progress

## Status

Phase 2, **Context Pool Foundation**, is implemented in the current working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `740af82e5` (`Added contexts pool`)
- `11162b5cf` (`Separate contexts`)

The implementation keeps OpenXRay's fixed graph-slot and explicit lifetime
model while adapting the pool to Monolith's full `CDSGraphManager` objects.
These are CPU scene-gathering contexts, not Direct3D device contexts.

## Pool Layout

R2, R3, and R4 now own a `CDSGraphManagerPool` with five slots:

| Context | Lifetime | Intended use |
| --- | --- | --- |
| `ContextImmediate` | Permanent | Main scene and immediate rendering |
| `ContextSunCascade0` | Leased | Near sun cascade |
| `ContextSunCascade1` | Leased | Middle sun cascade |
| `ContextSunCascade2` | Leased | Far sun cascade |
| `ContextAuxiliary` | Leased | Rain or shadowed-light calculation |

R1 retains its existing standalone `GMBase`. The context pool is only wired
into R2, R3, and R4, matching the scope of the multithreaded renderer work.

## Implemented API

`CDSGraphManagerPool` provides:

- `allocate_context()`
- `get_context()`
- `reset_context()`
- `release_context()`
- `reset_all()`
- `get_immediate_context()`

Its slot type is named `GraphContextID` to keep it distinct from the future
R4-only DX11 deferred-context and command-list IDs.

Allocation configures the selected manager's culling options, spatial types,
render masks, and phase. Release clears transient graph data and restores an
empty configuration.

## Lifetime Checks

Assertions cover:

- Invalid context IDs.
- Allocation of the permanent immediate context.
- Double allocation.
- Access to an unallocated context.
- Release of the permanent immediate context.
- Double release.
- Worker contexts still leased during reset, destruction, or pool teardown.

`reset_all()` reports leaked worker leases in assertion-enabled builds and then
clears all slots, preserving recovery behavior in builds where assertions do not
stop execution.

## Renderer Integration

R2, R3, and R4 now:

- Store `GMBase` as a reference to the permanent immediate context.
- Initialize all pooled graph-manager resources during renderer creation.
- Destroy all pooled resources during renderer destruction.
- Reset pooled state during level unload.

Existing `GMBase` call sites remain unchanged because they still receive a
`CDSGraphManager&`.

## Operational Worker Contexts

The worker slots are now used by the serial renderer paths introduced by the
`11162b5cf` adaptation:

- `render_sun_cascades()` leases all three cascade contexts, assigns one to
  each cascade, and releases them after cascade submission.
- R3 and R4 rain lease `ContextAuxiliary` for traversal, static capture, and
  shadow-map submission.
- Shadowed local lights lease `ContextAuxiliary` one light at a time after rain
  and sun submission have completed.

These remain CPU-side dsgraph contexts for R2, R3, and R4. All `RCache` and
Direct3D work still runs on the existing render thread; no deferred device
contexts or command lists are created. Future DX11 recording state must live
outside this pool and be compiled only for R4.

The serial execution order permits the auxiliary slot to be reused:

```text
rain -> sun cascades -> shadowed local lights
```

R2 has no dynamic-rain pass, so its auxiliary slot is used only by shadowed
local lights at this stage.

## Light Static Cache Adaptation

Monolith caches each light's static shadow geometry in `light::GMLight` after
the light has remained stable. Removing that behavior at this stage would add
a full static traversal for every shadowed light on every frame.

The adapted path therefore:

- Uses the pooled auxiliary context for current traversal, dynamic capture,
  decorative objects, phase state, and rendering.
- Keeps only retained static queue containers in `light::GMLight`.
- Temporarily transfers those static queues into the leased context during
  rendering and returns them afterward.
- Passes the active pooled context to detail rendering for light-sector
  visibility checks.

`GMLight` is no longer the active R2+ shadow rendering context. R1 continues to
use its light-owned graph manager unchanged.

## Reset Semantics

`CDSGraphManager::clear()` now also clears:

- Portal clipping scratch polygons.
- The current renderable pointer.
- The traversal start sector.

Queue containers, sector/frustum state, renderable and light lists, portal
state, and static-visual deduplication were already cleared by this operation.

Configuration is retained by `reset_context()` and replaced explicitly by
`allocate_context()` or `release_context()`.

## Deliberate Stage Boundary

The following embedded members remain temporarily present:

- `sun::cascade::GMCascade`
- `CRender::GMRainWet`
- `light::GMLight`

`GMCascade` and `GMRainWet` are no longer used by their active render paths and
can be removed during final pooling cleanup. `GMLight` remains necessary only
for Monolith's retained static-light queue cache until the later batched-light
stage gives that cache explicit ownership.

Calculation is still serial. Parallel task scheduling and concurrent leases are
introduced by later PR commits.

## Source Verification

Completed source-level checks:

- R1 ownership and lifecycle calls remain unchanged.
- R2, R3, and R4 no longer directly initialize, destroy, or clear `GMBase`.
- The immediate context is permanently allocated.
- Four worker slots are initially unallocated and leased only around their
  active pass.
- Sun, rain, and shadowed-light paths access their selected pooled manager.
- Every operational worker lease has a matching release.
- Pool reset and destruction check for outstanding leases.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.

## Next Stage

The next planned stage is **Separate Main, Rain, and Sun Calculation**, based on
upstream commits `5ee5df4fe`, `d7b055e3d`, and `1db605ca9`.
