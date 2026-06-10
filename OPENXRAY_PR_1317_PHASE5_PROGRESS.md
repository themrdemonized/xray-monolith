# OpenXRay PR #1317 Phase 5 Progress

## Status

Phase 5, **Context-Safe Visibility and Deduplication**, requires no additional
renderer code in the current working tree.

Upstream references:

- PR: `OpenXRay/xray-16#1317`
- `c946b53d3` (`Proper update of visuals markers`)

## Upstream Change

OpenXRay changed `vis_data::marker` from one shared value to an array indexed
by render context. Static and dynamic graph insertion, shadow-map visibility
marking, and copied visibility data then use the selected context's marker.

The commit does not change `hom_frame` or `hom_tested`.

## Monolith Adaptation

Monolith does not use OpenXRay's visual-marker insertion scheme. Static graph
deduplication is already owned by `CDSGraphManager::m_static_seen`.

Every pooled graph context contains a distinct `CDSGraphManager`, therefore:

- Main, rain, sun cascade, and auxiliary contexts have independent static
  insertion sets.
- One graph context cannot suppress static insertion in another.
- `CDSGraphManager::clear()` clears the context's set.
- A new traversal also clears the set before collecting geometry.
- Multi-frustum traversal retains its existing per-manager deduplication.

OpenXRay's dynamic marker is also not copied. Monolith gathers dynamic
spatials through each manager's frustum query and has no equivalent shared
dynamic insertion marker to make context-local.

## Deliberate Non-Changes

Phase 5 does not:

- Add a marker array to `vis_data`.
- Change `hom_frame` or `hom_tested`.
- Add HOM locks or renderer-interface visibility helpers.
- Change dynamic insertion semantics.
- Add deferred DX11 contexts or command lists.

## Source Verification

Completed source-level checks:

- `m_static_seen` is a `CDSGraphManager` member.
- Each pooled graph slot owns a distinct manager.
- Manager clear and traversal reset the static insertion set.
- Static insertion checks only the active manager's set.
- Multi-frustum insertion still deduplicates through that same set.
- `git diff --check` reports no patch formatting errors.

Compilation was intentionally not performed. Build verification is being
handled separately by the repository owner.
