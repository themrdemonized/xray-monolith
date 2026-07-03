# OpenXRay PR #1331 Commit `5204d1462` Sub-Plan

Commit: `5204d14626cede50828ad1602fc0bf9054536346`  
Title: `R4: Use of different command list in render phases`

Status: complete locally.

## Purpose

This commit is the first large pass where command-list ownership becomes visible across real draw paths. It does not yet make the whole renderer safely parallel, but it starts replacing immediate/global `RCache` use with an explicit `CBackend& cmd_list` through render phases, visual rendering, textures, constants, state managers, render targets, lights, particles, details, and dsgraph rendering.

The important upstream intent is:

- every graph/render context owns a backend command list
- backend-owned state mutation should happen through the active `CBackend&`
- shader constants and constant buffers must be selected from the active backend, not global `RCache`
- texture binding and shader resource state must be written into the active backend
- visual `Render` methods receive a `CBackend&`
- R4 render-target phases receive a `CBackend&`
- sun/rain render phases can render into their context command list and restore immediate state in `flush()`

## Current Local Status

Phase 1 and Phase 2 of PR #1331 prepared part of this foundation:

- `CDSGraphManager` owns `CBackend cmd_list`
- dsgraph render paths use their selected `cmd_list`
- `CBackend::context_id` exists
- DX11 backend calls route through `HW.get_context(context_id)`
- state application and constant flush paths are context-aware for the ported paths
- Phase 3 added `sync_*` / `flush_*` lifecycle hooks

This commit is now locally complete as serial command-list plumbing:

- graph, visual, texture, constant, target, sun, rain, and light paths use explicit `CBackend&` where this commit requires it
- remaining `RCache` usage is classified as immediate-only, deferred follow-up, or temporary state bridge
- `r2_mt_render` must not spawn worker draw yet

OpenXRay creates real DX11 deferred contexts at this commit, but there is still no command-list submission path (`FinishCommandList` / `ExecuteCommandList`) in this commit. Recording worker draw without submission has no rendering benefit and only expands the crash surface locally, so this port keeps the render-task hook present but gated.

## Local Adaptation Notes

OpenXRay paths in this commit use `xrRenderDX11`; this repo keeps shared DX10/DX11 backend code under `src/Layers/xrRenderDX10` and R4 render phases under `src/Layers/xrRenderPC_R4`.

Expected local mappings:

- `xrRenderDX11/dx11R_Backend_Runtime.h` -> `src/Layers/xrRenderDX10/dx10R_Backend_Runtime.h`
- `xrRenderDX11/dx11r_constants_cache.*` -> `src/Layers/xrRenderDX10/dx10r_constants_cache.*`
- `xrRenderDX11/dx11SH_Texture.cpp` -> `src/Layers/xrRenderDX10/dx10SH_Texture.cpp`
- `xrRenderDX11/StateManager/*` -> `src/Layers/xrRenderDX10/StateManager/*`
- `xrRender_R2/*rendertarget*` upstream maps across local R2/R3/R4 render target files
- R4-specific target declarations remain in `src/Layers/xrRenderPC_R4`

Important guard rules:

- shared renderer code should keep DX11 worker behavior behind `RENDER == R_R4`
- DX10/R3 must keep immediate-context behavior
- serial explicit-command-list rendering should be validated before re-enabling any worker draw task
- do not remove the `RCache` compatibility path until all call sites in the current slice are explicitly routed

## Sub-Phase 1 - Backend State Ownership Split

Status: complete locally for backend helper ownership. Constant cache and state manager ownership continue in Sub-Phase 2 and Sub-Phase 4.

Goal: make each `CBackend` own mutable command-list state, while immutable/device-wide caches are safe for multiple command lists.

Tasks:

- Audit current `CBackend` members after PR #1321 and earlier #1331 phases.
- Ensure mutable backend helpers store `CBackend&`:
  - `R_xforms`
  - `R_tree`
  - `R_hemi`
- Replace remaining internal `RCache.set_c`, `RCache.set_xform`, and `RCache.StateManager` usage inside these helpers with `cmd_list`.
- Decide how to adapt upstream's global immutable state caches:
  - upstream removes RS/DSS/BS/sampler caches from `CBackend`
  - local PR #1321 moved state object caches into `CBackend`
  - for this phase, either split immutable caches back to device/global ownership with locking, or keep them backend-owned only if every graph backend is correctly initialized and the memory cost/race profile is acceptable
- Keep `CBackend::Invalidate()` resetting only mutable state for the selected backend.

Local result:

- `R_xforms` was already backend-owned from the earlier port.
- `R_hemi` was already backend-owned from the earlier port.
- `R_tree` now stores `CBackend& cmd_list` and writes constants through that backend instead of global `RCache`.
- `CBackend` constructs `tree(*this)` together with `xforms(*this)` and `hemi(*this)`.
- Following upstream, immutable RS/DSS/BS/sampler caches were moved out of `CBackend` to device-wide managers:
  - `RSManager`
  - `DSSManager`
  - `BSManager`
  - `SSManager`
- `CBackend` keeps mutable `StateManager` and `SRVSManager` ownership.
- `CBackend::OnDeviceDestroy()` now resets only per-backend mutable state. Device-wide RS/DSS/BS/sampler caches are cleared in `CHW::DestroyDevice()` before the D3D device is released.
- `R_constants` and DX10/DX11 state manager ownership are intentionally left to Sub-Phase 2 and Sub-Phase 4.

Validation:

- `rg "RCache\\.set_c|RCache\\.set_xform|RCache\\.StateManager" src/Layers/xrRender/R_Backend* src/Layers/xrRenderDX10`
- `rg "R_constants::GetCBuffer|flush_cache" src/Layers/xrRenderDX10`
- `rg "RSManager|DSSManager|BSManager|SSManager" src/Layers/xrRender src/Layers/xrRenderDX10`

## Sub-Phase 2 - Constant Cache Uses Owning Backend

Status: complete locally.

Goal: stop constant buffer lookup and flushing from dereferencing global `RCache`.

Tasks:

- Give `R_constants` a `CBackend& cmd_list` owner.
- Initialize `CBackend::constants(*this)`.
- Change `R_constants::GetCBuffer` to read:
  - `cmd_list.m_aPixelConstants`
  - `cmd_list.m_aVertexConstants`
  - `cmd_list.m_aGeometryConstants`
  - R4/DX11 hull/domain/compute buffers
- Change `R_constants::flush_cache()` to use `cmd_list.context_id`.
- Change backend render/compute paths from `constants.flush(context_id)` to `constants.flush()` if ownership makes the context implicit.
- Verify all direct constant writes in visual/detail/particle code go through the passed `cmd_list`.

Local result:

- `R_constants` now stores `CBackend& cmd_list`.
- `CBackend` initializes `constants(*this)` for DX10/DX11 builds.
- `R_constants::GetCBuffer()` reads constant buffers from the owning backend instead of global `RCache`.
- `R_constants::flush_cache()` flushes the owning backend's constant buffers with `cmd_list.context_id`.
- DX10/DX11 render and compute paths now call `constants.flush()` without passing `context_id`.
- The stale commented DX10 constant-flush block with old `RCache.m_p*Constants` references was removed so future searches stay meaningful.

Validation:

- `rg "RCache\\.m_a.*Constants|RCache\\.m_p.*Constants" src/Layers/xrRenderDX10`
- `rg "flush\\(context_id\\)|flush_cache\\(u32" src/Layers`
- launch with `r2_mt_render 0` first after this sub-phase; worker render still stays guarded

## Sub-Phase 3 - Texture Binding Is Command-List Aware

Status: complete locally.

Goal: make texture binding and SRV state writes target the active backend.

Tasks:

- Change `CTexture::bind` delegate signatures to accept `CBackend&`.
- Change `CTexture::apply_load`, `apply_normal`, `apply_seq`, `apply_avi`, and `apply_theora` to accept `CBackend&`.
- Change `CTexture::Apply` to write through `cmd_list.SRVSManager`.
- Change `CBackend::set_Textures` to call `load_surf->bind(*this, load_id)`.
- Preserve immediate-only texture update behavior where required, but avoid writing SRV state to global `RCache`.

Local result:

- `CTexture::bind` now takes `CBackend& cmd_list` plus the texture stage.
- `CBackend::set_Textures()` passes `*this` into every texture bind, so SRV updates target the active backend.
- DX10/DX11 `CTexture::Apply()` now writes through `cmd_list.SRVSManager` instead of global `RCache.SRVSManager`.
- DX10/DX11 texture apply variants (`load`, `normal`, `seq`, `avi`, `theora`, `gif`) forward the active backend to `Apply()`.
- DX9 texture apply variants accept the backend parameter but keep their existing direct `SetTexture` behavior.
- The few direct DX10 fluid render-target texture binds were updated to pass `RCache`, preserving their existing immediate-backend behavior until that subsystem is explicitly command-list routed.

Validation:

- `rg "bind\\(|Apply\\(" src/Layers/xrRender/SH_Texture.* src/Layers/xrRenderDX10/dx10SH_Texture.cpp`
- `rg "RCache\\.SRVSManager" src/Layers/xrRender src/Layers/xrRenderDX10`

## Sub-Phase 4 - State Manager Plumbing

Status: complete locally.

Goal: route state-manager mutation and application through the active backend.

Tasks:

- Change DX10/DX11 state manager constructors to take `CBackend&`.
- Store `CBackend& cmd_list` in the state manager.
- Change `dx10State::Apply` / local equivalent to take `CBackend& cmd_list` rather than only `context_id`.
- Route alpha-ref constants through `cmd_list.set_c`.
- Route runtime state application through `cmd_list.StateManager.Apply()` using `cmd_list.context_id`.
- Reconcile global immutable state caches with local PR #1321 backend-owned cache work.
- Keep shared state object caches aligned with upstream. This commit makes them device-wide but does not add cache-level locking.

Local result:

- `dx10StateManager` now stores `CBackend& cmd_list` and is initialized as `StateManager(*this)` by `CBackend`.
- `dx10StateManager::Apply()` now uses `cmd_list.context_id` internally instead of receiving a raw context id.
- Alpha-ref constant writes now go through `cmd_list.set_c(...)` instead of global `RCache.set_c(...)`.
- `dx10State::Apply()` now takes `CBackend& cmd_list` and mutates `cmd_list.StateManager`.
- `CBackend::set_States()` passes `*this` into DX10/DX11 state application.
- Global immutable RS/DSS/BS/sampler caches remain lock-free, matching upstream `5204d1462`.
- Remaining `RCache.StateManager.*` hits are immediate render-target/UI paths that still explicitly operate on `RCache`; they are outside this backend state-object plumbing slice and should be addressed when those render phases receive explicit command lists.
- `dx10ShaderResourceStateCache::Apply(u32 context_id)` still takes a context id; SRV ownership was addressed in Sub-Phase 3, and changing this helper's signature is not required for state-manager ownership.

Validation:

- `rg "dx10State::Apply\\(u32|HRESULT Apply\\(u32|state->Apply\\(context_id\\)|StateManager\\.Apply\\(context_id\\)|RCache\\.set_c\\(m_cAlphaRef|RCache\\.StateManager" src/Layers/xrRenderDX10/StateManager src/Layers/xrRenderDX10 src/Layers/xrRender/R_Backend_Runtime.h`
- `rg "RCache\\.SSManager|RCache\\.RSManager|RCache\\.DSSManager|RCache\\.BSManager" src/Layers`

## Sub-Phase 5 - Visual Render API Takes `CBackend&`

Status: complete locally.

Goal: make actual visual draw calls operate on the backend passed by the dsgraph.

Tasks:

- Change base visual render signature:
  - Upstream shape: `Render(float LOD, bool use_fast_geo)` -> `Render(CBackend& cmd_list, float LOD, bool use_fast_geo)`
  - Local adaptation: `Render(float LOD, u32 phase)` -> `Render(CBackend& cmd_list, float LOD, u32 phase)`, preserving existing phase-dependent behavior such as shadow fast-geometry selection and motion-vector handling.
- Update overrides in:
  - `FVisual`
  - `FProgressive`
  - `FLOD`
  - `FTreeVisual`
  - `FSkinned`
  - `ParticleEffect`
  - other local derived visuals found by compiler/search
- Change skeleton helper paths:
  - `CSkeletonX::_Render`
  - `_Render_soft`
  - bone constant upload
- Replace draw-time `RCache` calls inside those methods with `cmd_list`.
- Preserve compatibility wrappers only where needed for immediate-only systems.

Local notes:

- Converted `FVisual`, `FProgressive`, `FLOD`, `FTreeVisual`, `FSkinned`, `SkeletonX`, `ParticleEffect`, and local `dx103DFluidVolume` visual paths.
- Converted direct legacy callers in R1 light projector/shadow code, pixel calculator, and model-pool preview paths to pass `RCache`.
- Sorted dsgraph visual calls now pass `CDSGraphManager::cmd_list`.
- Normal static/dynamic graph visual calls still pass `RCache` because that queue still binds shaders, constants, textures, LOD, and object state on `RCache`; passing `cmd_list` there leaves it without an input signature. This is the main target of Sub-Phase 6.
- Water visual calls still pass `RCache` because the surrounding water setup is still immediate/global-state code in this sub-phase; this belongs to Sub-Phase 6.
- `ParticleEffect` HUD near/normal mode switches were later routed through the passed backend in Sub-Phase 7.

Validation:

- `rg "virtual void Render\\(float|void [A-Za-z0-9_:]+::Render\\(float|Render\\(float LOD" src`
- `rg -n -- "->Render\\(" src`
- `rg "RCache\\.(set_Geometry|Render|stat|set_ca|get_c\\(|set_c\\(|xforms|get_xform_view|tree|get_ConstantDirect|set_CullMode)" src/Layers/xrRender/FVisual.cpp src/Layers/xrRender/FProgressive.cpp src/Layers/xrRender/FLOD.cpp src/Layers/xrRender/FTreeVisual.cpp src/Layers/xrRender/FSkinned.cpp src/Layers/xrRender/SkeletonX.cpp src/Layers/xrRender/ParticleEffect.cpp src/Layers/xrRenderDX10/3DFluid/dx103DFluidVolume.cpp`

## Sub-Phase 6 - Dsgraph Render Paths Use Their `cmd_list`

Status: complete locally.

Prerequisite slice completed before this sub-phase:

- Added `CRenderTarget::u_setrt(CBackend& cmd_list, ...)` overloads for local R3/R4 render targets.
- Removed the old `u_setrt(...)` overloads without `CBackend&`, so render-target setup now has to name the backend explicitly.
- Immediate paths should pass `RCache`; command-list-aware paths should pass their local `cmd_list`.
- `CHudInitializer` now requires `CBackend&` and writes HUD/camera/default xforms into that backend instead of calling the global render-device cache xform helpers.
- Current call sites intentionally pass `RCache`; replacing those with the graph `cmd_list` belongs to Sub-Phase 6 together with the rest of dsgraph render-path conversion.
- This intentionally does not convert the full render-target API yet; it only gives dsgraph/HUD paths a command-list-aware target setup entry point for Sub-Phase 6 while preventing new implicit immediate-backend call sites.

Goal: make dsgraph queue rendering use `CDSGraphManager::cmd_list`, except for shadow-map draws whose target setup still lives on `RCache`.

Tasks:

- Convert normal static/dynamic render queues from `RCache` to `cmd_list`.
- Convert sorted, HUD, emissive, distort, wallmark, water, LOD, and R1 box paths where applicable.
- Pass `cmd_list` to `RImplementation.apply_object`.
- Pass `cmd_list` to `RImplementation.rmNear` / `rmNormal`.
- Pass `cmd_list` into visual `Render`.
- Ensure temporary comments about internal `RCache` use are removed only once the call chain is truly converted.

Local result:

- `r_dsgraph_render_graph()` now binds packet state, shaders, constants, textures, object transforms, object lighting, LOD, and visual draws through `CDSGraphManager::cmd_list` for normal and shadow-map phases.
- The temporary `PHASE_SMAP` fallback to `RCache` was removed after the first Sub-Phase 8 shadow-map target conversion.
- Sorted, HUD, camera-attached, emissive, wallmark, distort, water, SSR water, and LOD impostor render wrappers now use `cmd_list` for their local render state.
- Dsgraph HUD/camera projection setup now constructs `CHudInitializer(cmd_list, ...)`.
- Dsgraph near/normal mode switches now call `RImplementation.rmNear(cmd_list)` / `RImplementation.rmNormal(cmd_list)`.
- The temporary Sub-Phase 5 comment in `r_dsgraph_render_graph()` was removed once the shadow-map target setup accepted `CBackend&`.
- Existing HUD UI calls such as `g_hud->RenderActiveItemUI()` and `g_hud->RenderCamAttachedUI()` are not converted here because their internals are not yet backend-aware; keep them in the later helper/API cleanup bucket.

Validation:

- `rg "RCache" src/Layers/xrRender/r__dsgraph_render.cpp src/Layers/xrRender/r__dsgraph_render_lods.cpp`
  - No `PHASE_SMAP` fallback should remain in `r_dsgraph_render_graph()`.
- `rg "pVisual->Render\\(" src/Layers/xrRender/r__dsgraph_render*`
- visual stability with `r2_mt_render 0`

## Sub-Phase 7 - Detail, Particles, Wallmarks, Environment, and Light Visibility

Status: complete locally.

Goal: convert secondary draw helpers called from command-list-aware render phases.

Tasks:

- Change `DetailManager::Render` and VS detail paths to accept/use `CBackend&`.
- Change particle rendering helpers to accept/use `CBackend&`.
- Change light visibility preparation to accept/use `CBackend&` where upstream does.
- Update environment/HUD helper calls only where they are part of command-list-aware paths.
- Audit wallmarks and distortion paths for hidden immediate `RCache` usage.

Local result so far:

- `CDetailManager::Render(CBackend& cmd_list, u32 phase)` was added, while `Render(u32 phase)` remains as the immediate `RCache` wrapper for shadow/legacy paths.
- The VS detail renderers now route geometry, constants, constant-cache writes/direct constant mapping, draw calls, and stats through the passed backend:
  - `xrRender/DetailManager_VS.cpp`
  - `xrRenderDX10/dx10DetailManager_VS.cpp`
- R3/R4 main scene detail rendering now calls `Details->Render(GMBase.cmd_list, GMBase.get_phase())`.
- Shadow detail rendering was moved to the shadow graph backend together with the first Sub-Phase 8 shadow-map target conversion:
  - sun cascade grass shadows call `Details->Render(dsgraph.cmd_list, dsgraph.get_phase())`
  - spot grass shadows call `Details->hw_Render(dsgraph.cmd_list, dsgraph.get_phase(), L, &dsgraph)`
- `CParticleEffect::Render(CBackend& cmd_list, ...)` now uses `cmd_list` for HUD initializer and rmNear/rmNormal handling instead of switching those pieces through `RCache`.
- `CRenderTarget::draw_volume(CBackend& cmd_list, light* L)` was added for R2/R3/R4 and now routes volume geometry and draw calls through the passed backend.
- `light::vis_prepare(CBackend& cmd_list)` now routes world transform, stencil state, and occlusion volume drawing through the passed backend.
- Existing light export and accumulator target paths pass `RCache` explicitly, keeping current visibility queries and immediate accumulation behavior unchanged until the broader render-target phase conversion.
- Wallmarks were checked against upstream `5204d1462`; `CWallmarksEngine::Render()` intentionally remains immediate and still uses `RCache` there. Local wallmark rendering follows the same model: `Target->phase_wallmarks()` and `Wallmarks->Render()` stay immediate, while the dsgraph wallmark bucket uses `GMBase.cmd_list` through `r_dsgraph_render_wmarks()`.
- Software detail rendering remains immediate-only through `soft_Render()` and asserts if a non-`RCache` backend reaches that legacy path.
- Remaining `RCache` hits in `dx10DetailManager_VS.cpp` are historical commented-out examples, not active draw/state calls.

Validation:

- `rg "Details->Render\\(|DetailManager::Render" src/Layers`
- `rg "vis_prepare\\(" src/Layers`
- `rg "RCache" src/Layers/xrRender/DetailManager* src/Layers/xrRender/ParticleEffect* src/Layers/xrRender/light_vis.cpp`

## Sub-Phase 8 - Render Target API Takes `CBackend&`

Status: complete locally.

Goal: make render-target setup and R4/R2/R3 phase functions mutate the caller's backend.

Tasks:

- Add `CBackend& cmd_list` overloads/parameters to target helpers:
  - `u_setrt`
  - `u_stencil_optimize`
  - `u_compute_texgen_screen`
  - `u_compute_texgen_jitter`
  - `phase_smap_direct`
  - `phase_smap_direct_tsh`
  - `phase_smap_spot*`
  - `phase_accumulator`
  - `phase_vol_accumulator`
  - `phase_rain`
  - `draw_rain`
  - `create_minmax_SM`
  - `accum_direct*`
  - `accum_point`
  - `accum_spot`
  - `accum_reflected`
  - `accum_volumetric`
  - light marker helpers
- Do not keep immediate convenience overloads for converted helpers; immediate-only call sites must pass `RCache` explicitly.
- Convert implementation bodies from `RCache` to `cmd_list`.
- Use the correct local R2/R3/R4 files instead of blindly following upstream's merged `xrRender_R2` layout.

Local result so far:

- `phase_smap_direct(CBackend& cmd_list, light* L, u32 sub_phase)` was added for R2/R3/R4.
- `phase_smap_direct_tsh(CBackend& cmd_list, light* L, u32 sub_phase)` was added for R2/R3/R4.
- `phase_smap_spot_clear(CBackend& cmd_list)`, `phase_smap_spot(CBackend& cmd_list, light* L)`, and `phase_smap_spot_tsh(CBackend& cmd_list, light* L)` were added for R2/R3/R4.
- R3/R4 shadow-map target setup, viewport, stencil/cull/color-write state, depth/color clears, and transparent-shadow fill draws now use the passed backend.
- R2 target setup and render state now use the passed backend; DX9 clears remain direct `HW.pDevice->Clear` calls because this repo does not provide DX9 `CBackend::Clear*` helpers.
- Sun cascade, rain shadow-map, and spot-light shadow render paths pass their `CDSGraphManager::cmd_list` into `phase_smap_*` and set shadow-map xforms on that same backend.
- `r_dsgraph_render_graph()` no longer falls back to `RCache` for `PHASE_SMAP`; shadow-map graph draws now use the graph backend.
- Spot shadow-map atlas clearing stays on the immediate backend. Upstream passes `get_imm_context().cmd_list` there, which is equivalent to `RCache` in OpenXRay; local code passes `RCache` with an explanatory comment.
- Sun direct accumulation now keeps using the cascade graph backend:
  - `phase_accumulator(CBackend&)` / `phase_vol_accumulator(CBackend&)`
  - `create_minmax_SM(CBackend&)` for R3/R4
  - `accum_direct_cascade(CBackend&, ...)`
  - filtered/volumetric sun helper overloads used by the cascade path
  - `u_compute_texgen_screen(CBackend&, ...)` and `u_stencil_optimize(CBackend&, ...)`
- The sun-side `RCache.Invalidate()` bridge is intentionally kept at the sun cascade -> later immediate-render boundary.
  - Shadow-map rendering and cascade accumulation use graph/cascade backends, but later main render passes still resume through `RCache`.
  - These backends mutate the same real immediate D3D context while keeping separate software state caches.
  - Without invalidating `RCache`, it may trust stale cached RT/state/shader bindings after `dsgraph.cmd_list` changed the device, causing flickering accumulator/stencil-like artifacts.
  - This matches OpenXRay's temporary boundary strategy: `render_sun::render()` invalidates/clears the cascade command list before cascade rendering, and `render_sun::flush()` invalidates the immediate command list before returning to main rendering.
  - Keep this bridge until later command-list submission/deferred-context phases make ownership boundaries explicit enough to replace it with command-list-local `Invalidate()`/`ClearState()` calls.
- Rain accumulation is now strict-backend:
  - `phase_rain(CBackend&)`
  - `draw_rain(CBackend&, light&)`
  - R3/R4 rain flush passes `RCache` explicitly and no longer uses the temporary rain invalidation bridge.
- Light accumulation is now strict-backend for the current light render path:
  - `u_compute_texgen_jitter(CBackend&, ...)`
  - `accum_point(CBackend&, light*)`
  - `accum_spot(CBackend&, light*)`
  - `accum_reflected(CBackend&, light*)`
  - `accum_volumetric(CBackend&, light*)`
  - `accum_volumetric_lv(CBackend&, light*)`
  - `lights_render.cpp` passes `RCache` explicitly and no longer uses the temporary light invalidation bridge.
- Remaining Sub-Phase 8 helper work after this slice:
  - none for the backend-aware helper set ported in this sub-phase.
- `accum_direct(CBackend&, u32)` and `accum_direct_blend(CBackend&)` are now strict-backend for R3/R4.
- Light marker helpers are now strict-backend for R3/R4:
  - `reset_light_marker(CBackend&, bool)`
  - `increment_light_marker(CBackend&)`
  - `phase_accumulator(CBackend&)`, point lights, spot lights, and direct sun blend pass their active backend explicitly.
- R2 was also converted locally for uniform API shape:
  - `accum_direct(CBackend&, u32)`
  - `accum_direct_blend(CBackend&)`
  - `reset_light_marker(CBackend&, bool)`
  - `increment_light_marker(CBackend&)`
  - current immediate R2 call sites pass `RCache` explicitly.
- `mark_msaa_edges()` is intentionally left immediate/no-backend. OpenXRay keeps this helper as `mark_msaa_edges()` and calls it from the immediate main render path in this commit, so converting it to `CBackend&` would be ahead of the upstream shape rather than a faithful port.

Completion decision:

- Sub-Phase 8 can be considered complete for this repo stage.
- All targeted render-target helpers that mutate backend state now take `CBackend&` where applicable across R2/R3/R4.
- Converted helpers no longer keep no-backend convenience overloads; immediate paths pass `RCache` explicitly.
- Known remaining immediate `RCache` use is either outside this helper set, intentionally immediate (`mark_msaa_edges`), or a documented temporary state-cache bridge (`RCache.Invalidate()` after sun graph/cascade work until the later lifecycle phase fully owns command-list submission).
- Sub-Phase 9 handles the broader render-loop routing so normal main render, sun flush, rain flush, and lights consistently use the selected immediate graph/backend instead of mixing explicit helper ownership with `RCache` call sites.

Validation:

- `rg "Target->.*\\(" src/Layers/xrRender src/Layers/xrRenderPC_R2 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R4`
- `rg "void CRenderTarget::.*\\(" src/Layers/xrRenderPC_R4 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R2`
- `rg "RCache" src/Layers/xrRenderPC_R4/r4_rendertarget* src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R2`

## Sub-Phase 9 - Main Render, Sun, Rain, and Lights Call Sites

Status: complete locally.

Goal: route high-level render phases to the correct backend while keeping worker draw disabled.

Tasks:

- [x] Use the immediate graph/backend for normal serial render flow:
  - `CDSGraphManager& dsgraph = DSGraphPool.get_immediate_context()`
  - `CBackend& cmd_list = dsgraph.cmd_list`
- [x] Convert R2/R3/R4 render loops to call target/light accumulation helpers with `cmd_list`.
- [x] Convert sun cascade rendering:
  - each cascade uses its dsgraph context's `cmd_list`
  - `phase_smap_direct`, details, graph render, minmax, and accum direct cascade receive that backend
  - `flush_sun_cascades()` restores immediate backend state
- [x] Convert rain rendering:
  - rain shadow-map uses rain dsgraph `cmd_list`
  - `render_rain()` restores immediate backend and performs accumulation/draw rain through immediate backend while `flush_rain()` remains a later submission hook
- [x] Convert light rendering and visibility paths to receive the correct backend.
- [x] Keep Phase 3 guard: do not spawn worker draw tasks yet.

Result:

- R2/R3/R4 main render now route sun blend, self-illum accumulator state, and light accumulation through `GMBase.cmd_list`.
- `render_lights(CBackend&, light_Package&)` and `render_indirect(CBackend&, light*)` now receive the selected backend explicitly, including shadowed, unshadowed, volumetric, and reflected/indirect light accumulation.
- Spot shadow-map atlas clear now receives the selected immediate backend instead of using `RCache`.
- Rain shadow-map rendering still uses the rain graph backend; rain accumulation now invalidates/restores `GMBase.cmd_list` and calls `phase_rain()` / `draw_rain()` with it.
- `flush_sun_cascades()` now invalidates/restores `GMBase.cmd_list` after cascade contexts have rendered into immediate device state. Actual deferred-context command-list submission remains Sub-Phase 10/later work.
- Remaining global target phases/post effects that still call `RCache` internally are intentionally left for later lifecycle/cleanup work; this subphase only routes the high-level call sites whose helper APIs already accept `CBackend&`.

Validation:

- `rg "sync_sun_cascades|render_sun_cascade|flush_sun_cascades|sync_rain|flush_rain" src/Layers`
- `rg "Target->accum|Target->phase|Target->draw_rain|Target->u_setrt" src/Layers/xrRenderPC_R2 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R4 src/Layers/xrRender`
- `rg "Target->(increment_light_marker|phase_accumulator|accum_direct_blend|accum_point|accum_spot|accum_reflected|accum_volumetric|accum_volumetric_lv|phase_rain|draw_rain)\\(RCache" src/Layers/xrRender src/Layers/xrRenderPC_R2 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R4` returns no matches.
- `rg "render_lights\\(|render_indirect\\(" src/Layers/xrRender src/Layers/xrRenderPC_R2 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R4` shows only `CBackend&` signatures/call sites.
- test serial image with `r2_mt_render 0`

## Sub-Phase 10 - Command List Lifecycle on Device Render

Status: complete locally.

Goal: initialize and reset every graph/backend command list consistently.

Tasks:

- [x] Adapt upstream lifecycle work around local `dxRenderDeviceRender`.
- [x] Ensure all graph command lists receive the equivalent of:
  - `OnDeviceCreate`
  - `OnDeviceDestroy`
  - `SetupStates`
  - `OnFrameBegin`
  - `OnFrameEnd`
  - cache xform setup for current and previous matrices
- [x] Keep immediate-only device render behavior intact for menu/UI paths.
- [x] Avoid calling worker backend frame functions before graph pool initialization.

Result:

- `CBackend::SetupStates()` now owns the backend state setup that was previously embedded in `dxRenderDeviceRender::SetupStates()`.
- `CDSGraphManagerPool` now provides lifecycle fan-out helpers for graph backend command lists:
  - `on_device_create()`
  - `on_device_destroy()`
  - `setup_states()`
  - `on_frame_begin()`
  - `on_frame_end()`
  - `set_cache_xform()`
  - `set_cache_xform_prev()`
- Local startup order differs from OpenXRay: `CRenderDevice::_SetupStates()` runs before `dxRenderDeviceRender::OnDeviceCreate()`, and `DSGraphPool.initialize()` happens inside `CRender::create()`. To preserve that order:
  - the immediate backend is still created/setup from `dxRenderDeviceRender::OnDeviceCreate()`;
  - worker graph backends are created/setup immediately after `DSGraphPool.initialize()`;
  - frame begin/end and cache xforms fan out to the pool only when the pool is initialized.
- `CRender::destroy()` now destroys graph backend device state before destroying the graph pool. `dxRenderDeviceRender::OnDeviceDestroy()` skips a second `RCache.OnDeviceDestroy()` for R2/R3/R4 because `RCache` is the immediate graph backend there.

Validation:

- `rg "OnDeviceCreate\\(|OnDeviceDestroy\\(|OnFrameBegin\\(|OnFrameEnd\\(|SetupStates" src/Layers/xrRender src/Layers/xrRenderPC_R4 src/Layers/xrRender/dxRenderDeviceRender.cpp`
- verify no command-list backend has null constant buffers during serial rendering

## Sub-Phase 11 - Serial Stability Gate

Status: complete locally.

Goal: finish this commit in a stable serial state before enabling worker draw.

Tasks:

- [x] Keep `start_sun_render_task()` guarded.
- [x] Keep `sync_rain()` inline-only.
- [x] Keep `r2_mt_render` from spawning worker draw even if the cvar is set.
- [x] Run focused source audits for remaining `RCache` in paths that should be command-list-aware.
- [x] Document remaining immediate-only `RCache` uses as intentional.

Result:

- `start_sun_render_task()` still contains the upstream render-task lifecycle shape, but returns before scheduling. This keeps `r2_mt_render 1` from creating worker draw while this commit is still in a serial stability state.
- `sync_sun_cascades()` verifies that no sun render task is pending and renders cascades inline.
- `sync_rain()` waits calculation work and renders rain inline. Rain shadow/accumulation uses explicit command-list routing, but no worker render submission is enabled yet.
- `render_lights`, `render_indirect`, sun accumulation, rain accumulation, and light marker paths no longer use old direct `RCache` call sites where a graph `cmd_list` is now available.
- `RCache.Invalidate()` after sun cascade graph rendering is intentionally retained as a temporary immediate-backend cache repair. Removing it caused visible flickering/artifacts locally because later immediate phases reused stale cached state after cascade `dsgraph.cmd_list` mutated device state.

Remaining intentional `RCache` categories:

- Immediate render-device/application paths: menu rendering, UI/debug/stat/font paths, device begin/end setup, resource/device lifecycle, and other code that is not worker graph drawing.
- Immediate target/postprocess paths: combine, bloom, blur, SMAA/DOF/SSFX, MSAA edge marking, and other full-screen target phases that still execute on the immediate backend in this port stage.
- Scene setup/prepass bridges: terrain prepass, `phase_scene_*`, `u_setrt` callers that still pass `RCache`, and render mode setup such as `rmNormal(RCache)` while the surrounding target helpers still own immediate state internally.
- Explicit immediate fallbacks: software details and other paths guarded to run only through `RCache` until a later phase provides command-list-safe implementations.
- Temporary state bridges: `RCache.Invalidate()` around sun cascade graph rendering remains until real command-list submission/resource isolation owns this boundary.

Validation:

- `rg "render_lights\\(LP_|render_indirect\\(L\\)|Target->(increment_light_marker|phase_accumulator|accum_direct_blend|accum_point|accum_spot|accum_reflected|accum_volumetric|accum_volumetric_lv|phase_rain|draw_rain)\\(RCache" src/Layers/xrRender src/Layers/xrRenderPC_R2 src/Layers/xrRenderPC_R3 src/Layers/xrRenderPC_R4`
- manually classified remaining `RCache` hits as immediate-only, unconverted follow-up, or temporary bridge
- user-side compile and visual check with `r2_mt_render 0`
- user-side smoke check with `r2_mt_render 1` should not spawn worker draw yet

## Recommended Implementation Order

1. Sub-Phase 1: backend ownership split.
2. Sub-Phase 2: constant cache ownership.
3. Sub-Phase 3: texture binding ownership.
4. Sub-Phase 4: state manager plumbing.
5. Sub-Phase 5: visual render API.
6. Minimal target API prerequisite for dsgraph `u_setrt(CBackend&, ...)`.
7. Sub-Phase 6: dsgraph render paths.
8. Sub-Phase 7: detail/particle/light helper paths.
9. Sub-Phase 8: render target API.
10. Sub-Phase 9: main/sun/rain/lights call sites.
11. Sub-Phase 10: device render lifecycle.
12. Sub-Phase 11: serial stability gate.

## Completion Criteria

This phase can be considered complete locally when:

- serial rendering uses explicit `CBackend&` through graph, visual, texture, constants, target, sun, rain, and light paths
- `R_constants` no longer reads constant buffers through global `RCache`
- visual `Render` methods can draw through a non-immediate backend
- R4 render-target helpers have command-list-aware entry points
- remaining `RCache` usage is documented as immediate-only or deferred
- `r2_mt_render 1` does not crash because actual worker draw is still guarded

Actual parallel worker draw should remain disabled until later PR #1331 phases add the remaining command-list execution/resource isolation pieces.
