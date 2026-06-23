# OpenXRay PR #1331 Phase 1 Progress

Phase: `73b423eb9` - `Removed global RCache instance`

Date: 2026-06-21

## Implemented

- Added `CBackend cmd_list` to `CDSGraphManager`.
- Made `CBackend::Invalidate()` public so graph contexts can reset backend state.
- Updated `CDSGraphManager::clear()` to invalidate its owned command list.
- Removed the real global `CBackend RCache` storage from `R_Backend.cpp`.
- Added `GetRCache()` and changed `RCache` into a compatibility macro:
  - R1 returns `RImplementation.GMBase.cmd_list`
  - R2/R3/R4 return `RImplementation.DSGraphPool.get_immediate_context().cmd_list`
- Added per-object material state to `CBackend`.
- Added `CBackend::apply_lmaterial()` with the existing R2/R3/R4 material behavior.
- Removed duplicate R2/R3/R4 renderer-owned object material fields.
- Changed R1/R2/R3/R4 `apply_object()` implementations to take explicit `CBackend& cmd_list`.
- R2/R3/R4 `apply_object()` now populate object material/light fields on the passed backend.
- R1 `apply_object()` now writes `L_dynamic_props` through the passed backend.
- Changed `R_hemi` to store its owning `CBackend&`; hemi constant setters now write through the owning backend instead of immediate `RCache`.
- Replaced current R2/R3/R4 `CRender::apply_lmaterial()` use with direct `RCache.apply_lmaterial()` call sites and removed the renderer-owned wrappers.
- Changed `R_xforms` to store its owning `CBackend&`.
- Changed transform constant updates and fixed-function transform forwarding to use the owning backend instead of immediate `RCache`.
- Changed `R_constant_setup::setup` to accept `CBackend&`.
- Updated all local constant binder override signatures.
- Updated DX9/DX10 backend constant dispatch and R4 compute shader constant dispatch to pass the active backend.
- Ported constant binder bodies to use the passed `CBackend&` in:
  - standard global bindings
  - texture descriptor bindings
  - R2/R3/R4 renderer-specific bindings
  - R1 light PPA bindings
  - DX10 fluid bindings
- Moved renderer-owned constant-name fields out of `CRender`:
  - R2/R3/R4 `c_sbase` and `c_lmaterial` are now renderer-local `LPCSTR` constants declared from `r2_types.h`.
  - R1 `c_ldynamic_props` is now a renderer-local `LPCSTR` constant declared from `FStaticRender.h`.
  - `CBackend::apply_lmaterial()` now uses `c_sbase` directly.
- Deduplicated R2/R3/R4 `r2_types.h` into shared `src/Layers/xrRender/r2_types.h`; renderer-local files are compatibility wrappers.
- Added backend-owned viewport application through `CBackend::SetViewport`.
- Changed render mode helpers to `rmNear(CBackend&)`, `rmFar(CBackend&)`, and `rmNormal(CBackend&)`, with current call sites passing `RCache` for immediate-context compatibility.

## Local Adaptation

OpenXRay stores command lists in `R_dsgraph_structure` and routes `RCache` to `RImplementation.get_imm_context().cmd_list`.

Our repo uses `CDSGraphManager` / `CDSGraphManagerPool`, so the local equivalent is:

- `CDSGraphManager::cmd_list`
- `CDSGraphManagerPool::get_immediate_context().cmd_list`
- R1 direct `CRender::GMBase.cmd_list`

## Not Done Yet

The detailed completion checklist for this commit now lives in
`OPENXRAY_PR_1331_73B423EB9_SUBPLAN.md`.

- Most render paths still call `RCache` as immediate-context compatibility.
- Tree helper internals still need a later backend-ownership audit; the standard binder call sites now use `cmd_list.tree`, and `R_hemi` is backend-owned.
- Worker graph command lists are not device-lifetime initialized yet.
- No DX11 deferred contexts or command submission have been added.
- No render target helpers have been converted to explicit `CBackend&`.

These belong to later phases, especially `a021e5281`, `24f4dba5b`, and `5204d1462`.

## Sanity Checks

- `rg "CBackend\\s+RCache|extern.*RCache"` no longer finds a real global backend symbol.
- `rg "GetRCache|#define\\s+RCache"` finds the accessor and compatibility macro.
- `rg "RImplementation\\.c_" src` returns no matches.

No project compilation was run.
