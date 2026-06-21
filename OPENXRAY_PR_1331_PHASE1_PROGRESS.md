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

## Local Adaptation

OpenXRay stores command lists in `R_dsgraph_structure` and routes `RCache` to `RImplementation.get_imm_context().cmd_list`.

Our repo uses `CDSGraphManager` / `CDSGraphManagerPool`, so the local equivalent is:

- `CDSGraphManager::cmd_list`
- `CDSGraphManagerPool::get_immediate_context().cmd_list`
- R1 direct `CRender::GMBase.cmd_list`

## Not Done Yet

The detailed completion checklist for this commit now lives in
`OPENXRAY_PR_1331_73B423EB9_SUBPLAN.md`.

- Render mode helpers still use their old signatures.
- Most render paths still call `RCache` as immediate-context compatibility.
- Worker graph command lists are not device-lifetime initialized yet.
- No DX11 deferred contexts or command submission have been added.
- No render target helpers have been converted to explicit `CBackend&`.

These belong to later phases, especially `a021e5281`, `24f4dba5b`, and `5204d1462`.

## Sanity Checks

- `rg "CBackend\\s+RCache|extern.*RCache"` no longer finds a real global backend symbol.
- `rg "GetRCache|#define\\s+RCache"` finds the accessor and compatibility macro.

No project compilation was run.
