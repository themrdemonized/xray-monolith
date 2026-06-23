# OpenXRay PR #1331 Commit `73b423eb9` Sub-Plan

Commit: `73b423eb927ada5df5c4b72e3ef80a6d624a6a22`  
Title: `Removed global RCache instance`

Status: complete locally.

## Purpose

This commit is larger than its title suggests. It does not only remove the exported global `CBackend RCache`; it starts converting renderer state from one process-wide backend cache into command-list-owned backend state.

The important upstream intent is:

- each dsgraph/render context owns a `CBackend cmd_list`
- `RCache` becomes immediate-context compatibility only
- render helpers that mutate backend state receive `CBackend& cmd_list`
- shader constant binders are invoked against the backend that is currently setting constants
- per-object lighting/material state moves from `CRender` to `CBackend`
- selected dsgraph render paths use the passed graph context command list instead of global immediate `RCache`

## Current Local Status

The local port of this commit is complete. The initial storage/compatibility pass was documented in `OPENXRAY_PR_1331_PHASE1_PROGRESS.md`, and the full command-list plumbing audit is captured below.

- `CDSGraphManager` owns `CBackend cmd_list`
- `CDSGraphManager::clear()` invalidates the command list
- real global `CBackend RCache` storage was removed
- `RCache` resolves through `GetRCache()`

That is not the full upstream commit. The remaining work is the command-list plumbing below.

## Sub-Phase 1 - Backend Ownership Shape

Status: material/backend ownership implemented locally as a compatibility step. Backend sub-object ownership continues in Sub-Phase 2.

Goal: make `CBackend` self-contained enough to be used as a real command-list state object.

Tasks:

- Keep the local `RCache` compatibility accessor temporarily.
- Ensure `CBackend::Invalidate()` remains public or otherwise callable by context reset code.
- Add per-object material state to `CBackend`:
  - `float o_hemi`
  - `float o_sun`
  - `float o_hemi_cube[6]`
- Move `apply_lmaterial()` from renderer classes into `CBackend`.
- Make `CBackend` construct backend sub-objects with ownership references where required.
- Confirm `CBackend` is default-constructible inside `CDSGraphManager`.

Local result:

- `CBackend` now owns `o_hemi`, `o_sun`, and `o_hemi_cube`.
- `CBackend::Invalidate()` clears the object material fields.
- `CBackend::apply_lmaterial()` contains the old R2/R3/R4 material logic.
- R2/R3/R4 `apply_object()` now takes explicit `CBackend& cmd_list` and writes object lighting state into that backend.
- R2/R3/R4 call sites now use `RCache.apply_lmaterial()` directly; renderer-owned `apply_lmaterial()` wrappers were removed.
- R1 remains unchanged because its material path is different and uses `L_dynamic_props`.

Local adaptation notes:

- OpenXRay uses `RImplementation.get_imm_context().cmd_list`.
- Our immediate command list currently maps to:
  - R1: `RImplementation.GMBase.cmd_list`
  - R2/R3/R4: `RImplementation.DSGraphPool.get_immediate_context().cmd_list`

Validation:

- `rg "CBackend\\s+RCache|extern.*RCache" src`
- `rg "apply_lmaterial" src/Layers/xrRender src/Layers/xrRender_R2 src/Layers/xrRenderPC_R1`

## Sub-Phase 2 - `R_xforms` Owns Its Backend

Status: implemented locally.

Goal: remove hidden dependence on immediate `RCache` from transform constant binding.

Tasks:

- Change `R_xforms` constructor to take `CBackend&`.
- Store `CBackend& cmd_list` inside `R_xforms`.
- Initialize `CBackend::xforms` with `*this`.
- Replace internal `RCache.set_c(...)` calls inside `R_xforms` with `cmd_list.set_c(...)`.

Local result:

- `R_xforms` stores `CBackend& cmd_list`.
- `CBackend` initializes `xforms(*this)`.
- Current and previous transform constant hooks write through `cmd_list`.
- Fixed-function transform forwarding in `R_xforms::set_W/set_V/set_P` calls `cmd_list.set_xform(...)`.
- Focused search confirms no `RCache.set_c` or `RCache.set_xform` remains inside `R_xforms`.

Files to adapt:

- `src/Layers/xrRender/R_Backend.h`
- `src/Layers/xrRender/R_Backend_Runtime.h`
- `src/Layers/xrRender/R_Backend_xform.h`
- `src/Layers/xrRender/R_Backend_xform.cpp`

Validation:

- `rg "R_xforms::R_xforms" src`
- `rg "RCache\\.set_c" src/Layers/xrRender/R_Backend_Runtime.h`

## Sub-Phase 3 - Constant Binder API Takes `CBackend&`

Status: implemented locally.

Goal: make automatic shader constant setup run against the backend that is setting constants.

Tasks:

- Change `R_constant_setup::setup(R_constant* C)` to `setup(CBackend& cmd_list, R_constant* C)`.
- Forward declare `class CBackend` in `r_constants.h`.
- Update backend constant dispatch:
  - DX9: `Cs->handler->setup(*this, Cs)`
  - DX11/R4: `Cs->handler->setup(*this, Cs)`
  - any local DX10/R3 runtime equivalent
  - GL only if present locally
- Update `ComputeShader::Dispatch` if local compute shader code invokes constant handlers.

Local result:

- `R_constant_setup::setup` now takes `CBackend& cmd_list`.
- All local constant binder overrides were mechanically migrated to the new signature.
- DX9 and DX10/DX11 backend constant dispatch now calls `setup(*this, Cs)`.
- R4 `ComputeShader::Dispatch` now takes `CBackend& cmd_list` and passes it to constant handlers.
- Binder bodies still mostly use `RCache`; replacing those with the passed `cmd_list` is Sub-Phase 4.

Files to inspect/adapt:

- `src/Layers/xrRender/r_constants.h`
- `src/Layers/xrRenderDX9/dx9R_Backend_Runtime.h`
- `src/Layers/xrRenderDX10/*R_Backend_Runtime*` if present locally
- `src/Layers/xrRenderDX11/dx11R_Backend_Runtime.h`
- `src/Layers/xrRenderPC_R4/ComputeShader.cpp`
- `src/Layers/xrRenderPC_R4/ComputeShader.h`

Validation:

- `rg "void setup\\(R_constant\\*" src`
- `rg "handler->setup\\(" src`

## Sub-Phase 4 - Port All Constant Binders

Goal: replace binder-internal global `RCache` writes with the passed `cmd_list`.

Status: implemented locally.

Required conversion pattern:

```cpp
void setup(R_constant* C) override
{
    RCache.set_c(C, value);
}
```

becomes:

```cpp
void setup(CBackend& cmd_list, R_constant* C) override
{
    cmd_list.set_c(C, value);
}
```

Files from upstream commit:

- `src/Layers/xrRender/Blender_Recorder_StandartBinding.cpp`
- `src/Layers/xrRender/TextureDescrManager.cpp`
- `src/Layers/xrRender_R2/r2.cpp`
- `src/Layers/xrRenderPC_R1/LightPPA.cpp`
- `src/Layers/xrRenderPC_R1/LightPPA.h`
- `src/Layers/xrRenderDX11/3DFluid/dx113DFluidBlenders.cpp`
- GL binder files only if present locally

Special binder cases:

- transform binders use `cmd_list.xforms`
- tree binders use `cmd_list.tree`
- hemi/material binders use `cmd_list.hemi`
- alpha-ref binder uses `cmd_list.StateManager`
- texgen binders use `cmd_list.xforms.m_wvp` / `m_vp`

Validation:

- `rg "RCache\\." src/Layers/xrRender/Blender_Recorder_StandartBinding.cpp`
- `rg "setup\\(CBackend" src/Layers`
- `rg "void setup\\(R_constant\\*" src/Layers`

Local result:

- `Blender_Recorder_StandartBinding.cpp` standard binders now route through the active backend:
  - transform binders use `cmd_list.xforms`
  - tree binders use `cmd_list.tree`
  - hemi/material binders use `cmd_list.hemi`
  - texgen binders read `cmd_list.xforms.m_wvp` / `m_vp`
  - scalar/vector/matrix constants use `cmd_list.set_c`
- `TextureDescrManager.cpp`, R2/R3/R4 renderer binders, R1 light PPA binders, and DX10 fluid binders now use the passed `cmd_list`.
- R3/R4 alpha-ref and R4 LOD binders now use `cmd_list.StateManager` and `cmd_list.LOD`.
- R1 `LightPPA.cpp` render-path `RCache` calls after the binder setup functions were intentionally left as immediate-context compatibility.
- `git diff --check` reports no whitespace errors; it only reports the existing LF-to-CRLF warning for `LightPPA.cpp`.

## Sub-Phase 5 - Move Constant Names Out of `CRender`

Goal: remove renderer-owned shared string fields that are now used by backend-owned material setup and immediate/UI code.

Status: implemented locally.

Tasks:

- Move R2 constants to `r2_types.h` or local equivalent:
  - `c_lmaterial`
  - `c_sbase`
  - `c_snoise`
  - `c_ssky0`
  - `c_ssky1`
  - `c_sclouds0`
  - `c_sclouds1`
- Move R1 constants to `FStaticRender_Types.h` or local equivalent:
  - `c_ldynamic_props`
  - `c_sbase`
  - `c_ssky0`
  - `c_ssky1`
  - `c_sclouds0`
  - `c_sclouds1`
- Remove assignments from renderer `create()` methods.
- Update users from `RImplementation.c_sbase` to `c_sbase`, etc.

Files from upstream commit:

- `src/Layers/xrRender_R2/r2.h`
- `src/Layers/xrRender_R2/r2.cpp`
- `src/Layers/xrRender_R2/r2_types.h`
- `src/Layers/xrRenderPC_R1/FStaticRender.h`
- `src/Layers/xrRenderPC_R1/FStaticRender.cpp`
- `src/Layers/xrRenderPC_R1/FStaticRender_Types.h`
- `src/Layers/xrRender/dxEnvironmentRender.cpp`
- `src/Layers/xrRender/dxFontRender.cpp`
- `src/Layers/xrRender/dxUIRender.cpp`
- `src/Layers/xrRender/dxUISequenceVideoItem.cpp`
- `src/Layers/xrRender_R2/r2_rendertarget_phase_PP.cpp`

Validation:

- `rg "RImplementation\\.c_" src`
- `rg "c_sbase|c_snoise|c_ssky|c_sclouds|c_ldynamic_props" src/Layers`

Local result:

- Local R2/R3/R4 only had renderer-owned `c_sbase` and `c_lmaterial`; the other upstream sky/cloud/snoise names are literal shader resource names here, not `CRender` fields.
- `c_sbase` and `c_lmaterial` are now file-scope `LPCSTR` constants declared from each renderer's `r2_types.h`.
- R2/R3/R4 `r2_types.h` duplication was collapsed into shared `src/Layers/xrRender/r2_types.h`; renderer-local headers are now compatibility wrappers with renderer-specific definitions guarded by `RENDER`.
- Local R1 only had renderer-owned `c_ldynamic_props`; it is now a file-scope `LPCSTR` constant declared from `FStaticRender.h`.
- Renderer `create()` methods no longer assign those constant names.
- `CBackend::apply_lmaterial()` now resolves `c_sbase` directly instead of reaching through `RImplementation`.
- `rg "RImplementation\\.c_" src` returns no matches.
- `git diff --check` reports no whitespace errors; it only reports LF-to-CRLF warnings for touched files.

## Sub-Phase 6 - Explicit Render Mode Helpers

Goal: viewport/render-mode changes must be applied to the selected backend, not always immediate `RCache`.

Status: implemented locally.

Tasks:

- Change render interface:
  - `rmNear(CBackend& cmd_list)`
  - `rmFar(CBackend& cmd_list)`
  - `rmNormal(CBackend& cmd_list)`
- Update R1 and R2/R3/R4 implementations to call `cmd_list.SetViewport(...)`.
- Update all call sites in this commit to pass `RCache` for now.

Files from upstream commit:

- `src/xrEngine/Render.h`
- `src/Layers/xrRender_R2/r2.h`
- `src/Layers/xrRender_R2/r2.cpp`
- `src/Layers/xrRenderPC_R1/FStaticRender.h`
- `src/Layers/xrRenderPC_R1/FStaticRender.cpp`
- `src/Layers/xrRenderPC_R1/FStaticRender_Loader.cpp`
- `src/Layers/xrRender/R_Backend_DBG.cpp`
- `src/Layers/xrRender/HOM.cpp`
- `src/Layers/xrRender/ParticleEffect.cpp`
- `src/Layers/xrRender/r__sector.cpp`
- `src/Layers/xrRender/dxEnvironmentRender.cpp`
- `src/Layers/xrRender_R2/r2_R_render.cpp`
- `src/Layers/xrRender_R2/r2_rendertarget_phase_accumulator.cpp`
- `src/Layers/xrRender_R2/r3_rendertarget_phase_rain.cpp`
- `src/Layers/xrRender_R2/r3_rendertarget_phase_smap_D.cpp`
- `src/Layers/xrRenderPC_R2/r2_rendertarget_accum_point.cpp`
- `src/Layers/xrRenderDX11/3DFluid/dx113DFluidManager.cpp`
- `src/Layers/xrRenderDX11/3DFluid/dx113DFluidRenderer.cpp`

Validation:

- `rg "rmNear\\(\\)" src`
- `rg "rmFar\\(\\)" src`
- `rg "rmNormal\\(\\)" src`

Local result:

- Added `CBackend::SetViewport(const D3D_VIEWPORT&)`.
- DX9 implementation calls `HW.pDevice->SetViewport`.
- DX10/DX11 implementation calls `HW.pContext->RSSetViewports`.
- `IRender_interface` and R1/R2/R3/R4 renderers now expose `rmNear(CBackend&)`, `rmFar(CBackend&)`, and `rmNormal(CBackend&)`.
- R1/R2/R3/R4 implementations now build the same viewport values as before and apply them through `cmd_list.SetViewport(...)`.
- Current call sites pass `RCache`, except `CBackend::OnFrameBegin()` which passes `*this`.
- Exact zero-argument `rmNear()` / `rmFar()` / `rmNormal()` calls are gone from active code; remaining exact `rmNormal()` matches are commented-out historical snippets.
- `git diff --check` reports no whitespace errors; it only reports LF-to-CRLF warnings for touched files.

## Sub-Phase 7 - Explicit Object Lighting Application

Status: implemented locally.

Goal: object lighting state must be stored on the backend that will render the object.

Tasks:

- Change R2/R3/R4 `CRender::apply_object` to `apply_object(CBackend& cmd_list, IRenderable* O)`.
- Change R1 `CRender::apply_object` to `apply_object(CBackend& cmd_list, IRenderable* O)`.
- R2/R3/R4:
  - write `cmd_list.o_hemi`
  - write `cmd_list.o_sun`
  - copy `LT.get_hemi_cube()` into `cmd_list.o_hemi_cube`
- R1:
  - write `L_dynamic_props` with `cmd_list.set_c(...)`
- Replace `RImplementation.apply_lmaterial()` calls with `cmd_list.apply_lmaterial()` or `RCache.apply_lmaterial()` depending on context.

Files from upstream commit:

- `src/Layers/xrRender_R2/r2.h`
- `src/Layers/xrRenderPC_R1/FStaticRender.h`
- `src/Layers/xrRenderPC_R1/FStaticRender.cpp`
- `src/Layers/xrRender/r__dsgraph_render.cpp`
- `src/Layers/xrRender/DetailManager_VS.cpp`
- `src/Layers/xrRenderDX11/dx11DetailManager_VS.cpp`
- GL detail manager only if present locally

Validation:

- `rg "apply_object\\(" src/Layers`
- `rg "apply_lmaterial\\(" src/Layers`
- `rg "RImplementation\\.o_hemi|RImplementation\\.o_sun|RImplementation\\.o_hemi_cube" src`

Local result:

- R1/R2/R3/R4 `CRender::apply_object` now takes `CBackend& cmd_list`.
- R2/R3/R4 object hemi/sun/hemi-cube state is written into the passed backend.
- R3/R4 heat/glow object constants now route through `cmd_list.hemi`.
- R1 `L_dynamic_props` object constant now uses `cmd_list.set_c(...)`.
- `R_hemi` now owns `CBackend& cmd_list`; its constant setters no longer fall back to global immediate `RCache`.
- Current dsgraph render paths pass `RCache` intentionally for immediate-context compatibility. Sub-Phase 8 will switch context-aware paths to `dsgraph.cmd_list`.
- Focused searches confirm no `RCache.o_hemi`, `RCache.o_sun`, `RCache.o_hemi_cube`, `RCache.hemi`, or `RCache.set_c` in `R_Backend_hemi.cpp` remain in this object-lighting path.

## Sub-Phase 8 - Dsgraph Render Paths Use Context Command List

Goal: where a graph context is explicitly passed, use that context's backend.

Tasks:

- In context-aware render helpers, fetch:
  - `auto& dsgraph = RImplementation.get_context(context_id)`
  - `auto& cmd_list = dsgraph.cmd_list`
- Replace immediate `RCache` calls with `cmd_list` for:
  - `set_Element`
  - `set_xform_world`
  - `set_Constants(nullptr)` in R1 light graph rendering
  - `apply_object`
  - `apply_lmaterial`
- Keep non-context immediate render graph paths using `RCache` until later commits route them fully.

Files from upstream commit:

- `src/Layers/xrRender/r__dsgraph_render.cpp`
- `src/Layers/xrRenderPC_R1/LightPPA.cpp`

Important boundary:

- This commit does not convert every render call in the engine.
- It converts places where the context ID already tells us which backend should be used.
- `RCache` remains immediate compatibility for legacy/immediate-only code.

Validation:

- inspect context-aware `render_item` and R1 light paths manually
- confirm no worker/context-aware function writes transforms/material state through immediate `RCache`

Local port status:

- `CDSGraphManager::r_dsgraph_render_graph_sorted` now uses the manager-owned `cmd_list` for element selection, world transform, object lighting, and material constants.
- R1 `CLightR_Manager::render_point` / `render_spot` now clear constants through `L->GMLight.cmd_list`.
- The broader queued graph and water render paths still use immediate `RCache`, matching the limited scope of upstream commit `73b423eb9`; those should only be revisited with the later command-list routing commits.

## Sub-Phase 9 - Cleanup Includes and State Manager Ownership

Goal: remove includes that were only needed because state managers/global cache construction lived in the wrong place.

Tasks:

- Remove obsolete state-manager includes from files where upstream removed them, but only if local code no longer needs them.
- Ensure DX11 state cache implementation is still compiled exactly once in the local build layout.
- Do not move unrelated #1321 state-manager lifecycle code unless required by the local tree.

Files from upstream commit:

- `src/Layers/xrRender/R_Backend_Runtime.cpp`
- `src/Layers/xrRender/R_Backend_Runtime.h`
- `src/Layers/xrRenderDX11/dx11HW.cpp`
- `src/Layers/xrRenderDX11/dx11R_Backend_Runtime.h`
- `src/Layers/xrRender_R2/r2.cpp`

Validation:

- manual include audit
- user-side compile

Local port status:

- Removed redundant state-manager includes from `R_Backend_Runtime.cpp`; backend state-manager types are owned by `R_Backend.h`.
- Removed unused state-cache/sampler-cache includes from `dx10HW.cpp`, the local equivalent of upstream's `dx11HW.cpp` cleanup.
- Confirmed `dx10StateCache.cpp` is compiled directly by the R3/R4 projects, so state-cache implementation is not being pulled in through backend runtime headers.

## Recommended Implementation Order

1. Sub-Phase 2: `R_xforms` owns backend.
2. Sub-Phase 3: change `R_constant_setup` API and backend dispatch.
3. Sub-Phase 4: port all binders.
4. Sub-Phase 5: move constant names out of renderer objects.
5. Sub-Phase 1 remaining: move `apply_lmaterial` and object material fields to `CBackend`.
6. Sub-Phase 7: port `apply_object` and material users.
7. Sub-Phase 6: port `rmNear/rmFar/rmNormal`.
8. Sub-Phase 8: use `dsgraph.cmd_list` in context-aware render paths.
9. Sub-Phase 9: include/lifetime cleanup.

Reason for this order:

- constant binder API is the widest compile break, so it should be done while behavior is still immediate-context compatible
- render-mode and dsgraph routing become clearer once `CBackend` owns xforms/material state
- this avoids mixing command-list routing with later DX11 deferred-context work

## What Not To Do In This Commit

- Do not create DX11 deferred contexts yet.
- Do not submit command lists yet.
- Do not parallelize sun/rain rendering yet.
- Do not replace every `RCache` call blindly.
- Do not conflate CPU dsgraph context IDs with future DX11 deferred-context IDs.

Those belong to later commits in PR #1331, especially `a021e5281`, `24f4dba5b`, `5204d1462`, and `509c1bf70`.

## Completion Criteria

This commit is fully ported when:

- there is no real global `CBackend RCache`
- immediate `RCache` compatibility still works
- every `R_constant_setup` receives `CBackend& cmd_list`
- `R_xforms` writes through its owning backend
- render mode helpers accept explicit `CBackend&`
- R1/R2 object lighting setup writes into the passed backend
- `apply_lmaterial()` is backend-owned
- context-aware dsgraph render helpers use `dsgraph.cmd_list`
- renderer-owned shader constant string fields removed by upstream are removed or replaced with local constexpr equivalents
- no DX11 deferred-context behavior has been introduced yet

## Final Validation Checklist

No local compile will be run by Codex; user will compile.

Search checks before handoff:

- `rg "CBackend\\s+RCache|extern.*RCache" src`
- `rg "void setup\\(R_constant\\*" src`
- `rg "handler->setup\\(" src`
- `rg "rmNear\\(\\)|rmFar\\(\\)|rmNormal\\(\\)" src`
- `rg "RImplementation\\.apply_lmaterial" src`
- `rg "RImplementation\\.c_" src`
- `rg "RCache\\.set_c" src/Layers/xrRender/Blender_Recorder_StandartBinding.cpp`

Runtime areas to watch after compile:

- HUD weapon shadows
- first-person visible body bone hiding
- detail grass/material lighting
- R1 dynamic lights
- R2/R3/R4 sky, clouds, font/UI texture sampling
- rain and sun still serial/stable
