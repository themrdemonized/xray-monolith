# OpenXRay PR #1317 Phase 2 Progress

## Status

Phase 2, **Context Pool Foundation**, is implemented in the current working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `740af82e5` (`Added contexts pool`)
- `11162b5cf` (`Separate contexts`)

The implementation keeps OpenXRay's fixed context-slot and explicit lifetime
model while adapting the pool to Monolith's full `CDSGraphManager` objects.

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

This phase does not yet replace:

- `sun::cascade::GMCascade`
- `CRender::GMRainWet`
- `light::GMLight`

Those paths continue using their existing managers, so rendering behavior is
unchanged while the pool foundation is established. Their migration belongs to
the later sun, rain, and batched-light stages after calculation and
synchronization lifetimes are explicit.

## Source Verification

Completed source-level checks:

- R1 ownership and lifecycle calls remain unchanged.
- R2, R3, and R4 no longer directly initialize, destroy, or clear `GMBase`.
- The immediate context is permanently allocated.
- Four worker slots are initially unallocated.
- Pool reset and destruction check for outstanding leases.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.

## Next Stage

The next planned stage is **Separate Main, Rain, and Sun Calculation**, based on
upstream commits `5ee5df4fe`, `d7b055e3d`, and `1db605ca9`.
